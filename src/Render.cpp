// 软件光栅器实现：扫描线填充（even-odd）、纯色/渐变/位图填充、线描边、over 合成。
#include "swf/Render.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "swf/Decoder.hpp"
#include "swf/DisplayListSink.hpp"
#include "swf/GpuBlur.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"


namespace swf {

namespace {

inline std::uint8_t clampU8(int v) {
    return static_cast<std::uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v);
}
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }


struct Paint {
    FillKind kind = FillKind::Solid;
    Color solid;
    bool tiled = true;
    std::vector<GradientStop> grad;
    Matrix gmat;                // 形状局部 -> 渐变空间（gradientMatrix 的逆）
    float focalX = 0.0f, focalY = 0.0f;  // 焦点渐变焦点（相对渐变中心）
    std::uint8_t spread = 0;    // GRADIENT SpreadMode：0=Pad 1=Reflect 2=Repeat
    std::uint8_t interp = 0;    // GRADIENT InterpolationMode：0=sRGB 1=Linear RGB
    const Bitmap* bmp = nullptr;
    Matrix bmat;                // 形状局部 -> 位图像素
    ColorTransform cx;
    // DefineShape4 的 UsesFillWindingRule：为 true 时该形状按非零环绕填充
    bool winding = false;
};

// sRGB <-> 线性光查表。InterpolationMode=LinearRGB 时 Flash 在线性光空间
// 插值色停、再转回 sRGB；直接用字节域 lerp 会让中间色明显偏暗/偏色
// （门户页气泡标签的橙→黄→橙渐变即是这种情况）。
static const std::array<float, 256>& srgbToLinearLut() {
    static const std::array<float, 256> lut = [] {
        std::array<float, 256> a{};
        for (int i = 0; i < 256; ++i) {
            float c = i / 255.0f;
            a[static_cast<std::size_t>(i)] =
                c <= 0.04045f ? c / 12.92f
                              : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return a;
    }();
    return lut;
}
static const std::array<std::uint8_t, 4097>& linearToSrgbLut() {
    static const std::array<std::uint8_t, 4097> lut = [] {
        std::array<std::uint8_t, 4097> a{};
        for (int i = 0; i <= 4096; ++i) {
            float l = i / 4096.0f;
            float c = l <= 0.0031308f ? l * 12.92f
                                      : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
            a[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>(std::max(0.0f, std::min(255.0f, c * 255.0f + 0.5f)));
        }
        return a;
    }();
    return lut;
}

// GRADIENT SpreadMode 作用于归一化参数 t（规范：Pad / Reflect / Repeat）。
inline float applySpread(float t, std::uint8_t mode) {
    if (mode == 2) return t - std::floor(t);               // Repeat
    if (mode == 1) {                                        // Reflect
        float u = t - 2.0f * std::floor(t * 0.5f);          // [0,2)
        return u > 1.0f ? 2.0f - u : u;
    }
    return std::max(0.0f, std::min(1.0f, t));               // Pad（含保留值 3）
}

Color sampleGrad(const std::vector<GradientStop>& g, float t, bool linearRGB = false) {
    if (g.empty()) return Color(0, 0, 0, 255);
    if (t <= g[0].ratio / 255.0f) return g[0].color;
    if (t >= g.back().ratio / 255.0f) return g.back().color;
    for (std::size_t i = 1; i < g.size(); ++i) {
        if (t <= g[i].ratio / 255.0f) {
            float r0 = g[i - 1].ratio / 255.0f, r1 = g[i].ratio / 255.0f;
            float f = (r1 - r0) > 1e-6f ? (t - r0) / (r1 - r0) : 0.0f;
            const Color& a = g[i - 1].color; const Color& b = g[i].color;
            if (linearRGB) {
                const auto& s2l = srgbToLinearLut();
                const auto& l2s = linearToSrgbLut();
                auto ch = [&](std::uint8_t x, std::uint8_t y) {
                    float v = lerp(s2l[x], s2l[y], f);
                    int k = static_cast<int>(v * 4096.0f + 0.5f);
                    if (k < 0) k = 0; if (k > 4096) k = 4096;
                    return l2s[static_cast<std::size_t>(k)];
                };
                return Color(ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b),
                             clampU8(static_cast<int>(lerp(a.a, b.a, f))));
            }
            return Color(clampU8(static_cast<int>(lerp(a.r, b.r, f))),
                         clampU8(static_cast<int>(lerp(a.g, b.g, f))),
                         clampU8(static_cast<int>(lerp(a.b, b.b, f))),
                         clampU8(static_cast<int>(lerp(a.a, b.a, f))));
        }
    }
    return g.back().color;
}

// 平铺取模的快速版：fmodf 是 libm 调用、每像素两次时开销显著。
// 位图 uv 在正常变换下远小于 2^31 个平铺周期，整数商法足够。
inline float fastWrap(float v, float period) {
    float k = std::floor(v / period);
    return v - k * period;
}

// 在"填充空间"坐标（渐变空间 / 位图像素空间）直接取色，省一次仿射变换。
inline Color paintColorInPaintSpace(const Paint& p, float gx, float gy) {
    // SWF 渐变坐标空间的单位长度是 16384 twips（规范 GradRecord/渐变矩阵语义），
    // 不是可调参数。
    const float G = 16384.0f;
    Color c = p.solid;
    const bool linearRGB = (p.interp == 1);
    if (p.kind == FillKind::LinearGradient) {
        c = sampleGrad(p.grad, applySpread((gx + G) / (2.0f * G), p.spread), linearRGB);
    } else if (p.kind == FillKind::RadialGradient) {
        float r = std::sqrt(gx * gx + gy * gy) / G;
        c = sampleGrad(p.grad, applySpread(r, p.spread), linearRGB);
    } else if (p.kind == FillKind::FocalGradient) {
        gx /= G; gy /= G;                       // 归一化到半径 1
        const float fx = p.focalX, fy = p.focalY;
        const float fm = std::sqrt(fx * fx + fy * fy);
        float t;
        if (fm < 1e-6f) {
            t = std::sqrt(gx * gx + gy * gy);   // 无焦点偏移 == 径向
        } else {
            float vx = gx - fx, vy = gy - fy;
            float d = std::sqrt(vx * vx + vy * vy);
            if (d < 1e-6f) {
                t = 0.0f;                       // 正处焦点
            } else {
                float dx = vx / d, dy = vy / d; // 方向
                float fd = fx * dx + fy * dy;   // dot(f, dir)
                float disc = fd * fd + 1.0f - fm * fm;
                float s = -fd + std::sqrt(disc > 0.0f ? disc : 0.0f);
                t = (s > 1e-6f) ? (d / s) : d;
            }
        }
        c = sampleGrad(p.grad, applySpread(t, p.spread), linearRGB);
    } else if (p.kind == FillKind::Bitmap && p.bmp && p.bmp->width) {
        int w = p.bmp->width, h = p.bmp->height;
        float u = gx, v = gy;
        if (p.tiled) {
            u = fastWrap(u, static_cast<float>(w));
            v = fastWrap(v, static_cast<float>(h));
        } else if (u < 0 || v < 0 || u >= w || v >= h) {
            return Color(0, 0, 0, 0);
        }
        int ix = static_cast<int>(u), iy = static_cast<int>(v);
        if (ix < 0) ix = 0; if (ix >= w) ix = w - 1;
        if (iy < 0) iy = 0; if (iy >= h) iy = h - 1;
        const std::uint8_t* p4 = &p.bmp->rgba[static_cast<std::size_t>(iy) * w * 4 + ix * 4];
        c = Color(p4[0], p4[1], p4[2], p4[3]);
    }
    return p.cx.apply(c);
}

Color paintColor(const Paint& p, float lx, float ly) {
    // SWF 渐变空间：以渐变中心为原点、半径/半程 = 16384 twips（819.2px）的正方形。
    // 线性渐变沿 x 轴从 -16384 到 +16384；径向渐变为半径 16384 的圆。
    if (p.kind == FillKind::Solid) return p.cx.apply(p.solid);
    float gx, gy;
    if (p.kind == FillKind::Bitmap) p.bmat.apply(lx, ly, gx, gy);
    else p.gmat.apply(lx, ly, gx, gy);
    return paintColorInPaintSpace(p, gx, gy);
}

// 逐像素上色的设备空间预计算：把"设备->局部->填充空间"两次仿射合并为一次，
// 纯色样式完全免逐像素取色；不透明纯色 + Normal 混合可直写缓冲。
struct DevPaint {
    const Paint* pp = nullptr;
    Matrix Mu;                 // 设备 -> 填充空间（bmat/gmat ∘ Minv）
    bool solid = false;
    Color solidC;              // 已含 cxform 与 alphaMul
    bool opaqueDirect = false; // solid 且不透明且 Normal：可绕过 plot 直写
    void setup(const Paint& paint, const Matrix& Minv, float alphaMul, BlendMode bm) {
        pp = &paint;
        solid = (paint.kind == FillKind::Solid);
        if (solid) {
            solidC = paint.cx.apply(paint.solid);
            solidC.a = clampU8(static_cast<int>(solidC.a * alphaMul + 0.5f));
            opaqueDirect = (solidC.a == 255) && (bm == BlendMode::Normal);
        } else if (paint.kind == FillKind::Bitmap) {
            Mu = paint.bmat.post(Minv);
        } else {
            Mu = paint.gmat.post(Minv);
        }
    }
    inline Color color(float dx, float dy) const {
        if (solid) return solidC;
        float gx, gy; Mu.apply(dx, dy, gx, gy);
        return paintColorInPaintSpace(*pp, gx, gy);
    }
    // 行游标：填充空间坐标逐像素增量推进（2 次加法），替代每像素一次仿射变换。
    struct Cursor { float gx = 0, gy = 0, sx = 0, ry = 0; };
    inline Cursor cursor(float dx, float dy) const {
        Cursor c; Mu.apply(dx, dy, c.gx, c.gy); c.sx = Mu.sx; c.ry = Mu.r1; return c;
    }
    inline Color at(const Cursor& c) const { return paintColorInPaintSpace(*pp, c.gx, c.gy); }
};

// 行带并行：扫描线填充/遮罩合成各行互相独立（只写自己行的像素），按行带切给
// 多线程。逐像素着色是软件光栅器的帧率瓶颈，这是吞吐扩展的主要手段。
// 常驻线程池：每帧有成百上千个可并行行带（中尺寸形状居多），若每次提交都创建
// 线程，开销会吞掉收益；池化后单次提交仅一次条件变量唤醒。
// 约束：仅从单一渲染线程提交（run 阻塞至全部完成），工作线程不会嵌套提交。
struct BandPool {
    std::mutex mu;
    std::condition_variable cvWork, cvDone;
    std::deque<std::pair<int, int>> pending;
    std::function<void(const std::pair<int, int>&)>* job = nullptr;
    int remaining = 0;
    bool stop = false;
    std::vector<std::thread> workers;

    BandPool() {
        unsigned hw = std::thread::hardware_concurrency();
        int T = hw ? static_cast<int>(hw) : 2;
        if (T > 16) T = 16;   // 行带之间互不重叠，线程数上限只受硬件与内存带宽约束
        if (T < 2) T = 2;
        for (int i = 0; i < T - 1; ++i)
            workers.emplace_back([this] { loop(); });
    }
    ~BandPool() {
        { std::lock_guard<std::mutex> g(mu); stop = true; }
        cvWork.notify_all();
        for (auto& t : workers) t.join();
    }
    void loop() {
        for (;;) {
            std::pair<int, int> band;
            std::function<void(const std::pair<int, int>&)>* j;
            {
                std::unique_lock<std::mutex> g(mu);
                cvWork.wait(g, [this] { return stop || !pending.empty(); });
                if (stop && pending.empty()) return;
                band = pending.front();
                pending.pop_front();
                j = job;
            }
            (*j)(band);
            {
                std::lock_guard<std::mutex> g(mu);
                if (--remaining == 0) cvDone.notify_all();
            }
        }
    }
    template <class Fn>
    void run(int y0, int y1, int minRows, const Fn& fn) {
        const int rows = y1 - y0 + 1;
        const int T = static_cast<int>(workers.size()) + 1;
        if (rows < minRows || T < 2) { fn(y0, y1); return; }
        std::function<void(const std::pair<int, int>&)> wrapper =
            [&fn](const std::pair<int, int>& ab) { fn(ab.first, ab.second); };
        {
            std::lock_guard<std::mutex> g(mu);
            job = &wrapper;
            const int band = (rows + T - 1) / T;
            remaining = 0;
            for (int t = 0; t < T; ++t) {
                int a = y0 + t * band, b = std::min(y1, a + band - 1);
                if (a > b) break;
                pending.push_back({a, b});
                ++remaining;
            }
        }
        cvWork.notify_all();
        for (;;) {   // 提交线程也参与消费行带
            std::pair<int, int> ab;
            {
                std::lock_guard<std::mutex> g(mu);
                if (pending.empty()) break;
                ab = pending.front();
                pending.pop_front();
            }
            wrapper(ab);
            {
                std::lock_guard<std::mutex> g(mu);
                --remaining;
            }
        }
        std::unique_lock<std::mutex> g(mu);
        cvDone.wait(g, [this] { return remaining == 0; });
    }
};

template <class Fn>
void parallelBands(int y0, int y1, const Fn& fn) {
    static BandPool pool;
    pool.run(y0, y1, 32, fn);
}

// 把 (lx,ly) 设备像素反算为形状局部 twips，再上色并合成到 buf

void plot(std::uint8_t* buf, int W, int H, int px, int py, const Color& c, BlendMode bm = BlendMode::Normal) {
    if (px < 0 || py < 0 || px >= W || py >= H) return;

    float sa = c.a / 255.0f;
    std::uint8_t* d = buf + (static_cast<std::size_t>(py) * W + px) * 4;
    float da = d[3] / 255.0f;
    // 仅调制/削减 dst alpha 的混合模式
    if (bm == BlendMode::Erase) {
        float outA = da * (1.0f - sa);
        d[3] = clampU8(static_cast<int>(outA * 255.0f));
        return;
    }
    if (bm == BlendMode::Alpha) {
        float outA = da * sa;
        d[3] = clampU8(static_cast<int>(outA * 255.0f));
        return;
    }
    if (sa <= 0.0f) return;
    // 不透明源 + Normal：over 的结果就是源本身，直写可省掉每像素的浮点混合与除法。
    if (sa >= 1.0f && bm == BlendMode::Normal) {
        d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = 255;
        return;
    }
    // 计算混合后的源 RGB（src 与 dst 按模式混合）
    float sr = c.r, sg = c.g, sb = c.b;
    float dr = d[0], dg = d[1], db = d[2];
    float br = sr, bg = sg, bb = sb;
    switch (bm) {
        case BlendMode::Add:      br = sr + dr; bg = sg + dg; bb = sb + db; break;
        case BlendMode::Multiply: br = sr * dr / 255.0f; bg = sg * dg / 255.0f; bb = sb * db / 255.0f; break;
        case BlendMode::Screen:   br = 255.0f - (255.0f - sr) * (255.0f - dr) / 255.0f;
                                  bg = 255.0f - (255.0f - sg) * (255.0f - dg) / 255.0f;
                                  bb = 255.0f - (255.0f - sb) * (255.0f - db) / 255.0f; break;
        case BlendMode::Lighten:  br = std::max(sr, dr); bg = std::max(sg, dg); bb = std::max(sb, db); break;
        case BlendMode::Darken:   br = std::min(sr, dr); bg = std::min(sg, dg); bb = std::min(sb, db); break;
        case BlendMode::Difference: br = std::fabs(sr - dr); bg = std::fabs(sg - dg); bb = std::fabs(sb - db); break;
        case BlendMode::Subtract: br = dr - sr; bg = dg - sg; bb = db - sb; break;
        case BlendMode::Invert:   br = 255.0f - dr; bg = 255.0f - dg; bb = 255.0f - db; break;
        default: break;   // Normal / Layer / Overlay / HardLight：标准 over
    }
    br = clampU8(static_cast<int>(br + 0.5f));
    bg = clampU8(static_cast<int>(bg + 0.5f));
    bb = clampU8(static_cast<int>(bb + 0.5f));
    if (sa >= 1.0f) {
        d[0] = static_cast<std::uint8_t>(br); d[1] = static_cast<std::uint8_t>(bg);
        d[2] = static_cast<std::uint8_t>(bb); d[3] = 255;
        return;
    }
    float outA = sa + da * (1.0f - sa);
    if (outA <= 0.0f) return;
    d[0] = static_cast<std::uint8_t>((br * sa + d[0] * da * (1.0f - sa)) / outA);
    d[1] = static_cast<std::uint8_t>((bg * sa + d[1] * da * (1.0f - sa)) / outA);
    d[2] = static_cast<std::uint8_t>((bb * sa + d[2] * da * (1.0f - sa)) / outA);
    d[3] = clampU8(static_cast<int>(outA * 255.0f));
}

// 同一形状内多个填充的覆盖率累积器。
//
// 逐个填充各自 plot() 时，接缝像素被相邻两侧各覆盖约一半：第一次 over 后不透明度
// 0.5、第二次 0.5 over 只剩 0.75，约 20%~25% 的背景色透出来，形成 1px 亮/灰虚线。
// 这里把一批相邻填充按像素累积「覆盖率 × alpha」与加权颜色，最后整批一次合成：
// 相邻两半覆盖率相加为 1，接缝不再漏背景；颜色是加权平均，而重叠处仍保持
// “后画在上”的覆盖关系（见 add() 的已覆盖分支）。
// 缓冲只覆盖「本批填充的设备包围盒」而不是整幅画布，并跨批次复用：
// AVM2 运行时路径每个显示对象都会新建一个软件 sink（renderItemInto），若按画布
// 尺寸分配（1280x768 约 15MB）并清零，这部分开销会在每个对象上重复一次。
// 每行还记录实际写过的 x 范围，合成与清零只处理真正被填充到的像素。
struct FillAccum {
    int x0 = 0, y0 = 0;   // 当前累积区域的设备左上角
    int w = 0, h = 0;     // 区域尺寸
    // 每像素 4 个 float：预乘颜色加权和 r,g,b 与覆盖率×alpha 加权和 w。
    // 交织存放让累积与合成都只碰一条 cache line（原来 rgb/wsum 分成两个数组）。
    std::vector<float> px;
    std::vector<int> rmin, rmax;   // 按**设备行号**（绝对 y）记录写过的 x 范围
    // 文本覆盖率整形（CSMTextSettings）：gamma 对应 Sharpness，dilatePx 对应
    // Thickness（正=膨胀加粗、负=腐蚀变细）。covSolid 为文本的单一实色，
    // 重塑后的像素按它重建预乘累积值；非文本填充保持 nullptr。
    float covGamma = 1.0f;
    float covDilatePx = 0.0f;
    const Color* covSolid = nullptr;

    void begin(int bx0, int by0, int bx1, int by1) {
        x0 = bx0; y0 = by0;
        w = bx1 - bx0 + 1; h = by1 - by0 + 1;
        const std::size_t n = static_cast<std::size_t>(w) * h;
        // 只在需要更大空间时增长；新元素由 resize 置 0，其余空间在上次合成后已清零。
        if (px.size() < n * 4) px.resize(n * 4, 0.0f);
        // 行范围按绝对行号索引：跨批次复用，不需要每批重新初始化整张表
        // （每组都 assign 一次 h 行的开销在每帧上万次分组累计下很可观）。
        if (rmin.size() < static_cast<std::size_t>(by1) + 1) {
            rmin.resize(static_cast<std::size_t>(by1) + 1, INT_MAX);
            rmax.resize(static_cast<std::size_t>(by1) + 1, -1);
        }
    }
    // a = 覆盖率 × alpha（0..1）。像素已被先前填充完全覆盖时按 over 覆盖，保持后画在上。
    inline void add(int x, int y, const Color& c, float a) {
        if (a <= 0.0f) return;
        const int lx = x - x0, ly = y - y0;
        if (lx < 0 || ly < 0 || lx >= w || ly >= h) return;
        if (x < rmin[y]) rmin[y] = x;
        if (x > rmax[y]) rmax[y] = x;
        const std::size_t q = (static_cast<std::size_t>(ly) * w + lx) * 4;
        float* p = &px[q];
        if (p[3] >= 1.0f) {
            float k = 1.0f - a;
            p[0] = p[0] * k + c.r * a;
            p[1] = p[1] * k + c.g * a;
            p[2] = p[2] * k + c.b * a;
            return;
        }
        p[0] += c.r * a;
        p[1] += c.g * a;
        p[2] += c.b * a;
        p[3] += a;
    }
    // 覆盖率后处理：先按 Thickness 做 3x3 覆盖率膨胀/腐蚀（小数半径按权重
    // 插值），再按 Sharpness 的 gamma 收紧边缘，最后重建预乘累积值。
    void shapeCoverage() {
        if (covGamma == 1.0f && covDilatePx == 0.0f) return;
        const std::size_t n = static_cast<std::size_t>(w) * h;
        std::vector<float> a(n);
        for (std::size_t i = 0; i < n; ++i) {
            const float v = px[i * 4 + 3];
            a[i] = v > 1.0f ? 1.0f : (v > 0.0f ? v : 0.0f);
        }
        const bool grow = covDilatePx > 0.0f;
        float t = grow ? covDilatePx : -covDilatePx;
        if (t > 1.0f) t = 1.0f;
        for (int ly = 0; ly < h; ++ly) {
            for (int lx = 0; lx < w; ++lx) {
                const std::size_t i = static_cast<std::size_t>(ly) * w + lx;
                float v = a[i];
                if (t > 0.0f) {
                    float m = v;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (!dx && !dy) continue;
                            const int nx = lx + dx, ny = ly + dy;
                            if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                            const float q = a[static_cast<std::size_t>(ny) * w + nx];
                            m = grow ? (q > m ? q : m) : (q < m ? q : m);
                        }
                    v += (m - v) * t;
                }
                if (covGamma != 1.0f) v = std::pow(v, covGamma);
                if (v > 1.0f) v = 1.0f;
                float* p = &px[i * 4];
                if (v <= 0.0f) { p[0] = p[1] = p[2] = p[3] = 0.0f; continue; }
                if (covSolid) {
                    p[0] = covSolid->r * v; p[1] = covSolid->g * v; p[2] = covSolid->b * v;
                } else {
                    const float old = p[3];
                    if (old > 1e-6f) { const float k = v / old; p[0] *= k; p[1] *= k; p[2] *= k; }
                }
                p[3] = v;
            }
        }
    }
    // 一次性合成到目标缓冲（覆盖率取各填充的并集，饱和到 1），然后清空写过的像素。
    void composite(std::uint8_t* buf, int W, int H) {
        shapeCoverage();
        covGamma = 1.0f; covDilatePx = 0.0f; covSolid = nullptr;
        for (int y = y0; y < y0 + h; ++y) {
            const int a = rmin[y], b = rmax[y];
            if (a > b) continue;
            const std::size_t rowBase = static_cast<std::size_t>(y - y0) * w;
            std::size_t i = rowBase + (a - x0);
            for (int x = a; x <= b; ++x, ++i) {
                const float* p = &px[i * 4];
                const float ws = p[3];
                if (ws <= 0.0f) continue;
                std::uint8_t r, g, bl;
                float al;
                if (ws == 1.0f) {   // 完全覆盖且无重叠：累积值即最终色，省掉除法
                    r = clampU8(static_cast<int>(p[0] + 0.5f));
                    g = clampU8(static_cast<int>(p[1] + 0.5f));
                    bl = clampU8(static_cast<int>(p[2] + 0.5f));
                    al = 1.0f;
                } else {
                    float inv = 1.0f / ws;
                    al = ws > 1.0f ? 1.0f : ws;
                    r = clampU8(static_cast<int>(p[0] * inv + 0.5f));
                    g = clampU8(static_cast<int>(p[1] * inv + 0.5f));
                    bl = clampU8(static_cast<int>(p[2] * inv + 0.5f));
                }
                if (al >= 1.0f) {   // 完全覆盖：直接写不透明像素
                    std::uint8_t* d = buf + (static_cast<std::size_t>(y) * W + x) * 4;
                    d[0] = r; d[1] = g; d[2] = bl; d[3] = 255;
                    continue;
                }
                plot(buf, W, H, x, y,
                     Color(r, g, bl, clampU8(static_cast<int>(al * 255.0f + 0.5f))),
                     BlendMode::Normal);
            }
            std::size_t q0 = (rowBase + (a - x0)) * 4;
            std::fill(px.begin() + q0, px.begin() + q0 + static_cast<std::size_t>(b - a + 1) * 4, 0.0f);
            rmin[y] = INT_MAX;
            rmax[y] = -1;
        }
    }
};

// even-odd 扫描线填充一组轮廓（设备坐标），按 Paint 上色
// alphaMul：对象级透明度（运行时 DisplayObject.alpha 等）乘到源色 alpha 上。
// acc 非空时只累积覆盖率与颜色，由调用方在形状全部填充后一次合成。
// 垂直方向子扫描线条数（抗锯齿采样）。细于一个像素的带（装饰细线、发丝、细描边）
// 在 2 条子扫描线下会整行漏采样，沿走向断成虚线；条数越多漏采样概率越低。
static int aaYThinSamples() {
    static const int n = [] {
        const char* e = std::getenv("SWF_AA_THIN");
        int v = e ? std::atoi(e) : 6;
        if (v < 1) v = 1;
        if (v > 16) v = 16;
        return v;
    }();
    return n;
}

static int aaYSamples() {
    static const int n = [] {
        const char* e = std::getenv("SWF_AA_Y");
        int v = e ? std::atoi(e) : 2;
        if (v < 1) v = 1;
        if (v > 16) v = 16;
        return v;
    }();
    return n;
}

// 字形（以及静态/动态文本）的垂直子扫描线条数。
// 文本是 8~15px 的小形状，一个像素的垂直量化误差就会把一横一竖糊成两行灰，
// 相邻笔画间的 1px 缝隙因此消失、字看起来“粘”在一起。Flash 对小字形用更密的
// 采样；这里同样给字形单独提高下限（面积小，开销可忽略），并保留环境覆盖。
static int aaYTextSamples() {
    static const int n = [] {
        const char* e = std::getenv("SWF_AA_TEXT");
        int v = e ? std::atoi(e) : 4;
        if (v < 1) v = 1;
        if (v > 16) v = 16;
        return v;
    }();
    return n;
}

void fillContours(const std::vector<Contour>& contours, const Matrix& M, const Matrix& Minv,
                  const Paint& paint, std::uint8_t* buf, int W, int H, float alphaMul = 1.0f,
                  BlendMode bm = BlendMode::Normal, FillAccum* acc = nullptr,
                  int minYSub = 0) {
    struct Edge { float x0, y0, x1, y1; };
    // 每个轮廓单独成组（保留下面的"嵌套 = 洞、部分重叠 = 并集"判定）。
    struct Poly {
        std::vector<Edge> edges;
        float xmin = 1e9f, ymin = 1e9f, xmax = -1e9f, ymax = -1e9f;
        int depth = 0;      // 嵌套层级：偶数=实体，奇数=洞
    };
    std::vector<Poly> polys;
    float ymin = 1e9f, ymax = -1e9f, xmin = 1e9f, xmax = -1e9f;
    double area2 = 0.0;   // 2×有向面积（设备空间）：用于估计平均厚度，判断是否是细带
    for (const auto& ct : contours) {
        int n = static_cast<int>(ct.xs.size());
        if (n < 2) continue;
        std::vector<float> dx(n), dy(n);
        Poly p;
        for (int i = 0; i < n; ++i) {
            float X, Y; M.apply(ct.xs[i], ct.ys[i], X, Y);
            dx[i] = X; dy[i] = Y;
            p.xmin = std::min(p.xmin, X); p.xmax = std::max(p.xmax, X);
            p.ymin = std::min(p.ymin, Y); p.ymax = std::max(p.ymax, Y);
        }
        p.edges.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            int j = (i + 1) % n;
            p.edges.push_back({dx[i], dy[i], dx[j], dy[j]});
            area2 += static_cast<double>(dx[i]) * dy[j] - static_cast<double>(dx[j]) * dy[i];
        }
        ymin = std::min(ymin, p.ymin);
        ymax = std::max(ymax, p.ymax);
        xmin = std::min(xmin, p.xmin);
        xmax = std::max(xmax, p.xmax);
        polys.push_back(std::move(p));
    }
    if (polys.empty()) return;

    // 嵌套层级：统计有多少个"面积更大且外包住自己"的轮廓。
    // SWF 用**嵌套轮廓**表达洞（例如 swf.swf 里一个外框 + 恰好画布大小的内框的
    // 黑色填充，两条轮廓绕行方向相同，只有靠嵌套关系才能判成"环"），
    // 而角色的图形由大量**部分重叠**的笔触构成，那些必须取并集，否则 even-odd
    // 会把重叠处互相抵消、画面出现成片竖条纹。
    // 因此规则：嵌套（被更大轮廓完全包含）= 洞，从覆盖中扣除；
    //          部分重叠 = 并集，取最大覆盖。
    for (std::size_t i = 0; i < polys.size(); ++i) {
        int d = 0;
        for (std::size_t j = 0; j < polys.size(); ++j) {
            if (i == j) continue;
            const Poly& a = polys[j];
            const Poly& b = polys[i];
            float aArea = (a.xmax - a.xmin) * (a.ymax - a.ymin);
            float bArea = (b.xmax - b.xmin) * (b.ymax - b.ymin);
            if (aArea <= bArea) continue;                       // 必须面积更大
            // 包围盒外包只是**必要条件**，不能作为判据：斜置或凹形轮廓的
            // 包围盒可以落在另一个轮廓内，而轮廓本身大部分在外。只看包围盒
            // 会把这类轮廓误判成"洞"而整块扣除，地面因此出现成片楔形空洞。
            // 真正判定：统计 b 的顶点有多少落在 a 的内部。
            if (!(a.xmin <= b.xmin && a.ymin <= b.ymin &&
                  a.xmax >= b.xmax && a.ymax >= b.ymax)) continue;
            int inside = 0, total = 0;
            for (const auto& ed : b.edges) {
                ++total;
                float x = ed.x0, y = ed.y0;
                bool in = false;                 // 射线法（向 +x 方向）
                for (const auto& ea : a.edges) {
                    if ((ea.y0 > y) != (ea.y1 > y)) {
                        float xi = ea.x0 + (y - ea.y0) * (ea.x1 - ea.x0) / (ea.y1 - ea.y0);
                        if (x < xi) in = !in;
                    }
                }
                if (in) ++inside;
            }
            if (total > 0 && inside * 2 > total) ++d;           // 过半顶点在内才算包含
        }
        // DefineShape4 明确要求非零环绕时，所有轮廓按并集处理（不做嵌套挖洞）
        polys[i].depth = paint.winding ? 0 : d;
    }

    int y0 = std::max(0, static_cast<int>(std::floor(ymin)));
    int y1 = std::min(H - 1, static_cast<int>(std::ceil(ymax)));
    int x0 = std::max(0, static_cast<int>(std::floor(xmin)));
    int x1 = std::min(W - 1, static_cast<int>(std::ceil(xmax)));
    if (x0 > x1) return;
    // 与有向边路径一致：平均厚度不足 2 像素的细带用更密的垂直子扫描线，
    // 否则连续细线会被 2 条子扫描线漏采样成虚线。
    const double bboxW = static_cast<double>(x1) - x0 + 1.0;
    const double avgThick = std::fabs(area2) * 0.5 / bboxW;
    int rowSub = avgThick < 2.0 ? aaYThinSamples() : aaYSamples();
    if (minYSub > rowSub) rowSub = minYSub;
    DevPaint dp; dp.setup(paint, Minv, alphaMul, bm);
    parallelBands(y0, y1, [&](int ya, int yb) {
        // 行缓冲按线程私有分配（行带内复用），避免跨线程共享写。
        std::vector<float> xs, solidCov(static_cast<std::size_t>(W), 0.0f),
            holeCov(static_cast<std::size_t>(W), 0.0f), cov(static_cast<std::size_t>(W), 0.0f);
        for (int y = ya; y <= yb; ++y) {
            std::fill(solidCov.begin() + x0, solidCov.begin() + x1 + 1, 0.0f);
            std::fill(holeCov.begin() + x0, holeCov.begin() + x1 + 1, 0.0f);
            for (const auto& p : polys) {
                // 该行两条子扫描线都不与轮廓 y 范围相交则跳过
                if (p.ymax <= y + 0.25f || p.ymin >= y + 0.75f) continue;
                std::fill(cov.begin() + x0, cov.begin() + x1 + 1, 0.0f);
                // 2x2 超采样：每像素行取 2 条子扫描线，各贡献 0.5 覆盖率（水平抗锯齿）
                const int nsub = rowSub;
                const float wsub = 1.0f / static_cast<float>(nsub);
                for (int sub = 0; sub < nsub; ++sub) {
                    float yy = y + (static_cast<float>(sub) + 0.5f) * wsub;
                    xs.clear();
                    for (const auto& e : p.edges) {
                        if ((e.y0 <= yy && e.y1 > yy) || (e.y1 <= yy && e.y0 > yy)) {
                            float t = (yy - e.y0) / (e.y1 - e.y0);
                            xs.push_back(e.x0 + t * (e.x1 - e.x0));
                        }
                    }
                    if (xs.size() < 2) continue;
                    std::sort(xs.begin(), xs.end());
                    for (std::size_t i = 0; i + 1 < xs.size(); i += 2) {
                        // 水平方向按**小数覆盖率**累加，而不是"整像素开关"：
                        // 按跨度与像素区间 [x-0.5, x+0.5) 的重叠长度计权，
                        // 细笔触会平滑成半透明过渡，避免 0/0.5/1.0 的硬跳变。
                        float A = xs[i] - 0.5f, B = xs[i + 1] - 0.5f;
                        if (B <= A) continue;
                        int xa = std::max(x0, static_cast<int>(std::floor(A - 0.5f)));
                        int xb = std::min(x1, static_cast<int>(std::ceil(B + 0.5f)));
                        for (int x = xa; x <= xb; ++x) {
                            float l = std::max(A, static_cast<float>(x) - 0.5f);
                            float r = std::min(B, static_cast<float>(x) + 0.5f);
                            if (r > l) cov[x] += wsub * (r - l);
                        }
                    }
                }
                std::vector<float>& dst = (p.depth & 1) ? holeCov : solidCov;
                for (int x = x0; x <= x1; ++x)
                    if (cov[x] > dst[x]) dst[x] = cov[x];
            }
            // 用像素中心采样上色，按覆盖率调制 alpha 后合成
            DevPaint::Cursor cur{};
            if (!dp.solid) cur = dp.cursor(x0 + 0.5f, y + 0.5f);
            for (int x = x0; x <= x1; ++x, cur.gx += cur.sx, cur.gy += cur.ry) {
                float cover = solidCov[x] - holeCov[x];
                if (cover <= 0.0f) continue;
                if (cover > 1.0f) cover = 1.0f;
                if (!acc && dp.opaqueDirect && cover >= 1.0f) {   // 不透明纯色内部像素：直写
                    std::uint8_t* d = buf + (static_cast<std::size_t>(y) * W + x) * 4;

                    d[0] = dp.solidC.r; d[1] = dp.solidC.g; d[2] = dp.solidC.b; d[3] = 255;
                    continue;
                }
                Color c = dp.solid ? dp.solidC : dp.at(cur);
                if (!dp.solid)
                    c.a = clampU8(static_cast<int>(c.a * alphaMul + 0.5f));   // 对象级透明度
                if (acc) {
                    float a = (c.a / 255.0f) * (cover < 1.0f ? cover : 1.0f);
                    acc->add(x, y, c, a);
                    continue;
                }
                if (cover < 1.0f) {
                    float a = (c.a / 255.0f) * cover;
                    c.a = clampU8(static_cast<int>(a * 255.0f + 0.5f));
                    if (c.a == 0) continue;
                } else if (c.a == 255 && bm == BlendMode::Normal) {
                    // 采样结果不透明（位图/渐变内部像素常见）：免浮点混合直写
                    std::uint8_t* d = buf + (static_cast<std::size_t>(y) * W + x) * 4;

                    d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = 255;
                    continue;
                }
                plot(buf, W, H, x, y, c, bm);
            }
        }
    });
}

// 非零环绕（non-zero winding）扫描线填充：每条边带符号（+1 = 该样式在边右侧，
// -1 = 在边左侧）。扫描线从左到右累加环绕数，环绕数 != 0 的区间即为该样式的区域。
// 与"嵌套=洞 / 部分重叠=并集"启发式相比，此规则天然同时正确处理两种情况：
//   同向重叠轮廓 -> 环绕数累加（并集）；反向嵌套轮廓 -> 环绕数抵消（洞）。
struct DEdge { float x0, y0, x1, y1; int sign; };

// 对一组设备坐标边，计算扫描线行 y 的覆盖率（2 条子扫描线，水平抗锯齿）。
// rule: 0 = 带符号非零环绕（默认）；1 = 偶奇；2 = 无符号并集（忽略侧号）。

static void edgesCoverageRow(const std::vector<DEdge>& es, const std::vector<int>& act, int y,
                             int x0, int x1, float* cov, int rule,
                             std::vector<std::pair<float, int>>& xs, int nsub) {
    std::fill(cov + x0, cov + x1 + 1, 0.0f);
    const float wsub = 1.0f / static_cast<float>(nsub);
    for (int sub = 0; sub < nsub; ++sub) {
        float yy = y + (static_cast<float>(sub) + 0.5f) * wsub;
        xs.clear();
        for (int ei : act) {
            const DEdge& e = es[ei];
            if ((e.y0 <= yy && e.y1 > yy) || (e.y1 <= yy && e.y0 > yy)) {
                float t = (yy - e.y0) / (e.y1 - e.y0);
                float x = e.x0 + t * (e.x1 - e.x0);
                int s = (rule == 2) ? ((e.y1 > e.y0) ? 1 : -1)      // 无符号并集
                                    : ((e.y1 > e.y0) ? e.sign : -e.sign);
                xs.push_back({x, s});
            }
        }
        if (xs.size() < 2) continue;
        std::sort(xs.begin(), xs.end(),
                  [](const std::pair<float, int>& a, const std::pair<float, int>& b) {
                      return a.first < b.first;
                  });
        int w = 0;
        bool inEO = false;
        for (std::size_t k = 0; k + 1 < xs.size(); ++k) {
            if (rule == 1) { inEO = !inEO; if (!inEO) continue; }   // 偶奇
            else { w += xs[k].second; if (w == 0) continue; }       // 环绕数归零 = 区间外
            float A = xs[k].first - 0.5f, B = xs[k + 1].first - 0.5f;
            if (B <= A) continue;
            int xa = std::max(x0, static_cast<int>(std::floor(A - 0.5f)));
            int xb = std::min(x1, static_cast<int>(std::ceil(B + 0.5f)));
            for (int x = xa; x <= xb; ++x) {
                float l = std::max(A, static_cast<float>(x) - 0.5f);
                float r = std::min(B, static_cast<float>(x) + 0.5f);
                if (r > l) cov[x] += wsub * (r - l);
            }
        }
    }
}

void fillEdgesWinding(const std::vector<FillEdge>& edges, const Matrix& M, const Matrix& Minv,
                      const Paint& paint, std::uint8_t* buf, int W, int H,
                      float alphaMul = 1.0f, BlendMode bm = BlendMode::Normal,
                      FillAccum* acc = nullptr, int minYSub = 0) {
    if (edges.empty()) return;
    typedef DEdge E;
    // 边表按整次填充一次性构建：变换后的边与包围盒只算一遍，行带内复用。
    std::vector<E> es;
    es.clear();
    es.reserve(edges.size());
    float ymin = 1e9f, ymax = -1e9f, xmin = 1e9f, xmax = -1e9f;
    double area2 = 0.0;   // 2×有向面积（设备空间），用来估计这条填充的平均厚度
    for (const auto& e : edges) {
        // 只有在**变换后**（设备空间）仍水平、不参与扫描线相交的边才可跳过。
        // 形状局部为水平、但经旋转/斜切后变为斜边的情况必须保留，否则会漏交点。
        float X0, Y0, X1, Y1;
        M.apply(e.x0, e.y0, X0, Y0);
        M.apply(e.x1, e.y1, X1, Y1);
        if (Y0 == Y1) continue;
        es.push_back({X0, Y0, X1, Y1, e.sign});
        area2 += static_cast<double>(X0) * Y1 - static_cast<double>(X1) * Y0;
        ymin = std::min(ymin, std::min(Y0, Y1));
        ymax = std::max(ymax, std::max(Y0, Y1));
        xmin = std::min(xmin, std::min(X0, X1));
        xmax = std::max(xmax, std::max(X0, X1));
    }
    if (es.empty()) return;

    int yy0 = std::max(0, static_cast<int>(std::floor(ymin)));
    int yy1 = std::min(H - 1, static_cast<int>(std::ceil(ymax)));
    // 水平包围盒裁剪：复杂形状（数百个填充样式）里每个样式只覆盖局部区域，
    // 若仍按整幅宽度清覆盖率并逐像素上色，绝大部分时间花在空白像素上。
    int xx0 = std::max(0, static_cast<int>(std::floor(xmin)));
    int xx1 = std::min(W - 1, static_cast<int>(std::ceil(xmax)));
    if (xx0 > xx1) return;
    // 平均厚度 = 面积 / 包围盒宽度。厚度不足 2 像素的带（细装饰线、发丝）在
    // 2 条垂直子扫描线下会整行漏采样、断成虚线，改用更密的子扫描线。
    const double bboxW = static_cast<double>(xx1) - xx0 + 1.0;
    const double avgThick = std::fabs(area2) * 0.5 / bboxW;
    int nsub = avgThick < 2.0 ? aaYThinSamples() : aaYSamples();
    if (minYSub > nsub) nsub = minYSub;
    DevPaint dp; dp.setup(paint, Minv, alphaMul, bm);
    // 默认按非零环绕规则（规范 UsesFillWindingRule 决定，形状级已在 Paint::winding 中处理）。
    const int rule = 0;

    // 活动边表：按边起始扫描线排序。行带内逐行"加入新边、移除已结束边"，
    // 单行只遍历当前与该行相交的边。原实现每行遍历形状全部边，复杂形状
    // （边数可达上千）时每帧耗时随行数×边数增长，是填充的主要瓶颈。
    std::vector<int> yStart, yEnd, order;
    yStart.resize(es.size()); yEnd.resize(es.size()); order.resize(es.size());
    for (std::size_t i = 0; i < es.size(); ++i) {
        yStart[i] = static_cast<int>(std::floor(std::min(es[i].y0, es[i].y1)));
        yEnd[i]   = static_cast<int>(std::ceil(std::max(es[i].y0, es[i].y1)));
        order[i]  = static_cast<int>(i);
    }
    std::sort(order.begin(), order.end(),
              [&](int a, int b) { return yStart[a] < yStart[b] || (yStart[a] == yStart[b] && a < b); });

    parallelBands(yy0, yy1, [&](int a, int b) {
        // 行带任务运行在工作线程上，故这里声明的缓冲天然是每线程一份、跨任务复用。
        static thread_local std::vector<std::pair<float, int>> xs;
        static thread_local std::vector<float> cov;
        static thread_local std::vector<int> act;
        if (cov.size() < static_cast<std::size_t>(W)) cov.resize(static_cast<std::size_t>(W));
        act.clear();
        xs.clear();
        std::size_t next = 0;
        while (next < order.size() && yStart[order[next]] <= a) act.push_back(order[next++]);
        for (int y = a; y <= b; ++y) {
            while (next < order.size() && yStart[order[next]] <= y) act.push_back(order[next++]);
            if (!act.empty())
                act.erase(std::remove_if(act.begin(), act.end(),
                                         [&](int i) { return yEnd[i] <= y; }), act.end());
            edgesCoverageRow(es, act, y, xx0, xx1, cov.data(), rule, xs, nsub);
            DevPaint::Cursor cur{};
            if (!dp.solid) cur = dp.cursor(xx0 + 0.5f, y + 0.5f);
            for (int x = xx0; x <= xx1; ++x, cur.gx += cur.sx, cur.gy += cur.ry) {
                float cover = cov[x];
                if (cover <= 0.0f) continue;
                if (cover > 1.0f) cover = 1.0f;
                if (!acc && dp.opaqueDirect && cover >= 1.0f) {   // 不透明纯色内部像素：直写
                    std::uint8_t* d = buf + (static_cast<std::size_t>(y) * W + x) * 4;

                    d[0] = dp.solidC.r; d[1] = dp.solidC.g; d[2] = dp.solidC.b; d[3] = 255;
                    continue;
                }
                Color c = dp.solid ? dp.solidC : dp.at(cur);
                if (!dp.solid)
                    c.a = clampU8(static_cast<int>(c.a * alphaMul + 0.5f));
                if (acc) {
                    float a = (c.a / 255.0f) * (cover < 1.0f ? cover : 1.0f);
                    acc->add(x, y, c, a);
                    continue;
                }
                if (cover < 1.0f) {
                    float a2 = (c.a / 255.0f) * cover;
                    c.a = clampU8(static_cast<int>(a2 * 255.0f + 0.5f));
                    if (c.a == 0) continue;
                } else if (c.a == 255 && bm == BlendMode::Normal) {
                    std::uint8_t* d = buf + (static_cast<std::size_t>(y) * W + x) * 4;

                    d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = 255;
                    continue;
                }
                plot(buf, W, H, x, y, c, bm);
            }
        }
    });
}

// 光栅化形状的第 i 个填充样式：优先使用有向边 + 非零环绕（权威几何）；
// 缺边时回退到轮廓 + 启发式（用于变形插值等没有边数据的场合）。
void fillStyleOf(const Shape& shape, std::size_t i, const Matrix& M, const Matrix& Minv,
                 const Paint& p, std::uint8_t* buf, int W, int H, float alphaMul, BlendMode bm,
                 FillAccum* acc = nullptr, int minYSub = 0) {
    if (i < shape.fillEdges.size() && !shape.fillEdges[i].empty()) {
        fillEdgesWinding(shape.fillEdges[i], M, Minv, p, buf, W, H, alphaMul, bm, acc, minYSub);
    } else if (i < shape.fillPaths.size() && !shape.fillPaths[i].empty()) {
        fillContours(shape.fillPaths[i], M, Minv, p, buf, W, H, alphaMul, bm, acc, minYSub);
    }
}

// 直接光栅化一段粗线：对线段外接矩形内的像素求"到线段的距离"，
// 用距离与半宽的比值做覆盖率。相比"每段拼一个四边形再走通用填充"，
// 这条路是有界的、不会因为退化/自交四边形而糊出大片色块。
static void drawThickSegment(float axp, float ayp, float bxp, float byp, float hw,
                             const Color& color, std::uint8_t* buf, int W, int H,
                             float alphaMul, BlendMode bm, int bandLo, int bandHi) {
    float dx = bxp - axp, dy = byp - ayp;
    float len2 = dx * dx + dy * dy;
    int x0 = std::max(0, static_cast<int>(std::floor(std::min(axp, bxp) - hw - 1)));
    int x1 = std::min(W - 1, static_cast<int>(std::ceil(std::max(axp, bxp) + hw + 1)));
    int y0 = std::max(std::max(0, bandLo), static_cast<int>(std::floor(std::min(ayp, byp) - hw - 1)));
    int y1 = std::min(std::min(H - 1, bandHi), static_cast<int>(std::ceil(std::max(ayp, byp) + hw + 1)));
    if (x0 > x1 || y0 > y1) return;
    // 覆盖率 > 0 的像素恰为「到线段距离 < r」的胶囊：r = 半宽 + 半像素。
    Color base = color;
    base.a = clampU8(static_cast<int>(base.a * alphaMul + 0.5f));
    if (base.a == 0) return;
    const float r = hw + 0.5f;
    const float rInner = hw - 0.5f;               // 该半径内覆盖率恒为 1（可整片实心填充）
    const float len = std::sqrt(len2);
    // 胶囊 = 以线段为轴的矩形 ∪ 两端圆盘。逐行求它们的并集 x 区间：
    // 胶囊是凸的，故该行并集就是一个区间，取各分量区间的 min/max 即完整覆盖范围，
    // 斜线段因此不必再扫过轴对齐包围盒里的空白角落。
    float nx = 0.0f, ny = 0.0f;
    if (len > 1e-6f) { nx = -dy / len; ny = dx / len; }
    // 预生成外缘/内缘两条胶囊的矩形四角；圆盘半径在逐行时使用。
    float qxO[4], qyO[4], qxI[4], qyI[4];
    auto buildQuad = [&](float R, float* qx, float* qy) {
        qx[0] = axp + nx * R; qy[0] = ayp + ny * R;
        qx[1] = bxp + nx * R; qy[1] = byp + ny * R;
        qx[2] = bxp - nx * R; qy[2] = byp - ny * R;
        qx[3] = axp - nx * R; qy[3] = ayp - ny * R;
    };
    buildQuad(r, qxO, qyO);
    const bool hasInner = rInner > 0.0f;
    if (hasInner) buildQuad(rInner, qxI, qyI);
    auto rowSpan = [&](float py, float R, const float* qx, const float* qy, float& lo, float& hi) {
        lo = 1e9f; hi = -1e9f;
        for (int k = 0; k < 4; ++k) {
            int k2 = (k + 1) & 3;
            float ea = qy[k], eb = qy[k2];
            if ((ea <= py && eb > py) || (eb <= py && ea > py)) {
                float t = (py - ea) / (eb - ea);
                float xx = qx[k] + t * (qx[k2] - qx[k]);
                lo = std::min(lo, xx);
                hi = std::max(hi, xx);
            }
        }
        const float R2 = R * R;
        float d0 = py - ayp;
        if (d0 > -R && d0 < R) {
            float s = std::sqrt(R2 - d0 * d0);
            lo = std::min(lo, axp - s); hi = std::max(hi, axp + s);
        }
        float d1 = py - byp;
        if (d1 > -R && d1 < R) {
            float s = std::sqrt(R2 - d1 * d1);
            lo = std::min(lo, bxp - s); hi = std::max(hi, bxp + s);
        }
    };

    auto plotDist = [&](int x, int y, float py) {
        float px = x + 0.5f;
        float t = 0.0f;
        if (len2 > 1e-9f) {
            t = ((px - axp) * dx + (py - ayp) * dy) / len2;
            if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        }
        float cx = axp + t * dx, cy = ayp + t * dy;
        float ddx = px - cx, ddy = py - cy;
        float d = std::sqrt(ddx * ddx + ddy * ddy);
        float cover = hw + 0.5f - d;      // 半宽 + 半像素做简单抗锯齿
        if (cover <= 0.0f) return;
        if (cover > 1.0f) cover = 1.0f;
        Color c = base;
        float a = (c.a / 255.0f) * cover;
        c.a = clampU8(static_cast<int>(a * 255.0f + 0.5f));
        if (c.a == 0) return;
        plot(buf, W, H, x, y, c, bm);
    };
    for (int y = y0; y <= y1; ++y) {
        float py = y + 0.5f;
        float lo, hi;
        rowSpan(py, r, qxO, qyO, lo, hi);

        if (lo > hi) continue;
        int xa = std::max(x0, static_cast<int>(std::floor(lo)) - 1);
        int xb = std::min(x1, static_cast<int>(std::ceil(hi)) + 1);
        if (xa > xb) continue;   // 该行胶囊区间完全落在屏幕外，无可写像素
        // 内部满覆盖区：裁掉 1px 余量保证仍落在 cover>=1 的真实范围内，
        // 其余像素（仅两侧各约 1px 宽的抗锯齿边）才走距离场。
        int ia = xb + 1, ib = xa - 1;
        if (hasInner) {
            float loI, hiI;
            rowSpan(py, rInner, qxI, qyI, loI, hiI);
            if (loI <= hiI) {
                ia = std::max(xa, static_cast<int>(std::ceil(loI - 0.5f)) + 1);
                ib = std::min(xb, static_cast<int>(std::floor(hiI - 0.5f)) - 1);
            }
        }
        // 纵深防御：直写不经过 plot() 的边界检查，必须把区间夹回本行合法范围。
        // 否则 ia/ib 一旦因异常浮点值算出界，x >= W 会回绕写到下一行开头。
        ia = std::max(ia, xa);
        ib = std::min(ib, xb);
        if (ib >= ia) {
            for (int x = xa; x < ia; ++x) plotDist(x, y, py);
            if (base.a == 255 && alphaMul >= 1.0f && bm == BlendMode::Normal) {
                // 不透明描边内部：整行直写，避免每像素调用 plot 做浮点混合
                std::uint8_t* row = buf + (static_cast<std::size_t>(y) * W) * 4;
                for (int x = ia; x <= ib; ++x) {
                    std::uint8_t* d = row + x * 4;
                    d[0] = base.r; d[1] = base.g; d[2] = base.b; d[3] = 255;
                }
            } else {
                for (int x = ia; x <= ib; ++x) plot(buf, W, H, x, y, base, bm);
            }
            for (int x = ib + 1; x <= xb; ++x) plotDist(x, y, py);
        } else {
            for (int x = xa; x <= xb; ++x) plotDist(x, y, py);
        }

    }

}

void strokeContours(const std::vector<Contour>& contours, const Matrix& M, const Color& color,
                    float widthTwips, std::uint8_t* buf, int W, int H, float alphaMul = 1.0f,
                    BlendMode bm = BlendMode::Normal) {
    // 描边宽度随对象变换缩放（SWF 的普通描边会随放置矩阵等比缩放；只有
    // DefineShape4 的 UsesNonScalingStrokes 例外，这里按等比缩放近似）。
    // 用 |det(M)| 的平方根作为等效缩放系数（各向异性时取几何平均）。
    // M 把 twips 直接映射到设备像素，故 sqrt(|det M|) = 每 twip 对应的设备像素数。
    // 线宽(device px) = widthTwips * sqrt(|det M|)，半宽取一半。
    float scale = std::sqrt(std::fabs(M.sx * M.sy - M.r0 * M.r1));
    if (!(scale > 1e-9f)) scale = 0.05f;             // 退化矩阵：按 1px/20twip 兜底
    float hw = widthTwips * scale * 0.5f;
    if (hw < 0.25f) hw = 0.25f;
    // 线段先统一变换到设备空间并记录各自行范围；描边按行带并行（行之间互不重叠，
    // 同一行的像素只由同一条带的工作线程写入）。逐段串行在粗描边/长轮廓时是单线程
    // 瓶颈，按行分带后可直接用满线程池。
    struct Seg { float ax, ay, bx, by; int y0, y1; };
    std::vector<Seg> segs;
    float gy0 = 1e9f, gy1 = -1e9f;
    for (const auto& ct : contours) {
        int n = static_cast<int>(ct.xs.size());
        for (int i = 0; i < n - 1; ++i) {
            float axp, ayp, bxp, byp;
            M.apply(ct.xs[i], ct.ys[i], axp, ayp);
            M.apply(ct.xs[i + 1], ct.ys[i + 1], bxp, byp);
            int y0 = static_cast<int>(std::floor(std::min(ayp, byp) - hw - 1));
            int y1 = static_cast<int>(std::ceil(std::max(ayp, byp) + hw + 1));
            segs.push_back({axp, ayp, bxp, byp, y0, y1});
            gy0 = std::min(gy0, static_cast<float>(std::min(ayp, byp)));
            gy1 = std::max(gy1, static_cast<float>(std::max(ayp, byp)));
        }
    }
    if (segs.empty()) return;

    int by0 = std::max(0, static_cast<int>(std::floor(gy0 - hw - 1)));
    int by1 = std::min(H - 1, static_cast<int>(std::ceil(gy1 + hw + 1)));
    if (by0 > by1) return;
    parallelBands(by0, by1, [&](int ya, int yb) {
        for (const auto& s : segs) {
            if (s.y1 < ya || s.y0 > yb) continue;
            drawThickSegment(s.ax, s.ay, s.bx, s.by, hw, color, buf, W, H, alphaMul, bm, ya, yb);
        }
    });
}

void drawShapeSoftware(const Shape& shape, const Matrix& world, const ColorTransform& cx,
                        const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                        std::uint8_t* buf, int W, int H, float alphaMul,
                        BlendMode bm) {
    Matrix Minv; world.invert(Minv);

    // 填充
    auto drawFill = [&](std::size_t i) {
        if (i >= shape.fillStyles.size()) return;
        if (i >= shape.fillEdges.size() && i >= shape.fillPaths.size()) return;
        const FillStyle& fs = shape.fillStyles[i];
        Paint p;
        p.kind = fs.kind; p.solid = fs.color; p.cx = cx; p.tiled = fs.tiled;
        p.spread = fs.spreadMode; p.interp = fs.interpMode;
        p.winding = shape.usesWinding;
        if (fs.kind == FillKind::LinearGradient || fs.kind == FillKind::RadialGradient ||
            fs.kind == FillKind::FocalGradient) {
            p.grad = fs.gradient;
            // SWF 的 gradientMatrix 是「渐变空间 -> 形状空间」，采样需用其逆
            // 把形状局部坐标映射回渐变空间。旋转分量的存储约定已在 readMatrix
            // 中按矩阵布局归一（r0 = RotateSkew1、r1 = RotateSkew0），这里直接求逆。
            Matrix g = fs.gradientMatrix;
            if (!g.invert(p.gmat)) p.gmat = fs.gradientMatrix;
            p.focalX = fs.focalX; p.focalY = fs.focalY;
        } else if (fs.kind == FillKind::Bitmap) {
            auto it = dict.find(fs.bitmapId);
            if (it != dict.end() && it->second->bitmap) {
                p.bmp = it->second->bitmap.get();
                // 与渐变矩阵同约定：bitmapMatrix 是「位图空间 -> 形状空间」，
                // 采样需用其逆把形状局部（twips）映射回位图像素坐标。
                Matrix b = fs.gradientMatrix;
                if (!b.invert(p.bmat)) p.bmat = fs.gradientMatrix;
            }
        }
        fillStyleOf(shape, i, world, Minv, p, buf, W, H, alphaMul, bm);
    };
    auto drawStroke = [&](std::size_t i) {
        if (i >= shape.lineStyles.size() || shape.strokePaths[i].empty()) return;
        const LineStyle& ls = shape.lineStyles[i];
        // 颜色变换作用于对象整体，描边同样上色（与填充/位图一致）。
        strokeContours(shape.strokePaths[i], world, cx.apply(ls.color), ls.width, buf, W, H,
                       alphaMul, bm);
    };
    // 按形状记录流中样式路径被刷新的先后绘制（Flash 语义）：后出现的填充会盖住
    // 先出现的描边。形状 27（"开始"）的 StateNewStyles 追加渐变填充，Flash 中
    // 该渐变必须画在前一批的 45twips 描边之上，否则描边会压在渐变文字上使文字发暗。
    if (!shape.drawOrder.empty()) {
        for (const auto& op : shape.drawOrder) {
            if (op.style < 0) continue;
            if (op.isLine) drawStroke(static_cast<std::size_t>(op.style));
            else drawFill(static_cast<std::size_t>(op.style));
        }
        return;
    }
    // 无绘制顺序数据（例如手工构造的形状）：回退到"先填充后描边"。
    for (std::size_t i = 0; i < shape.fillStyles.size(); ++i) drawFill(i);
    for (std::size_t i = 0; i < shape.lineStyles.size(); ++i) drawStroke(i);
}

// 把一组填充路径光栅化为遮罩（255=内部，多路径 even-odd 合并），设备坐标。
void fillMask(const std::vector<std::vector<Contour>>& paths, const Matrix& M,
              std::uint8_t* mask, int W, int H) {
    struct Edge { float x0, y0, x1, y1; };
    std::vector<Edge> edges;
    float ymin = 1e9f, ymax = -1e9f;
    for (const auto& contours : paths) {
        for (const auto& ct : contours) {
            int n = static_cast<int>(ct.xs.size());
            if (n < 2) continue;
            std::vector<float> dx(n), dy(n);
            for (int k = 0; k < n; ++k) {
                float X, Y; M.apply(ct.xs[k], ct.ys[k], X, Y); dx[k] = X; dy[k] = Y;
            }
            for (int k = 0; k < n; ++k) {
                int m = (k + 1) % n;
                edges.push_back({dx[k], dy[k], dx[m], dy[m]});
                ymin = std::min(ymin, std::min(dy[k], dy[m]));
                ymax = std::max(ymax, std::max(dy[k], dy[m]));
            }
        }
    }
    if (edges.empty()) return;
    int y0 = std::max(0, static_cast<int>(std::floor(ymin)));
    int y1 = std::min(H - 1, static_cast<int>(std::ceil(ymax)));
    std::vector<float> xs;
    std::vector<float> cov(static_cast<std::size_t>(W), 0.0f);
    for (int y = y0; y <= y1; ++y) {
        std::fill(cov.begin(), cov.end(), 0.0f);
        // 与填充相同的 2x2 超采样，得到 0..1 覆盖率写入遮罩（裁剪边缘平滑）
        const int nsub = aaYSamples();
        const float wsub = 1.0f / static_cast<float>(nsub);
        for (int sub = 0; sub < nsub; ++sub) {
            float yy = y + (static_cast<float>(sub) + 0.5f) * wsub; xs.clear();
            for (const auto& e : edges) {
                if ((e.y0 <= yy && e.y1 > yy) || (e.y1 <= yy && e.y0 > yy)) {
                    float t = (yy - e.y0) / (e.y1 - e.y0);
                    xs.push_back(e.x0 + t * (e.x1 - e.x0));
                }
            }
            if (xs.size() < 2) continue;
            std::sort(xs.begin(), xs.end());
            for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
                int xa = std::max(0, static_cast<int>(std::ceil(xs[k] - 0.5f)));
                int xb = std::min(W - 1, static_cast<int>(std::floor(xs[k + 1] - 0.5f)));
                for (int x = xa; x <= xb; ++x) cov[x] += wsub;
            }
        }
        for (int x = 0; x < W; ++x) {
            if (cov[x] > 0.0f) mask[y * W + x] = clampU8(static_cast<int>(cov[x] * 255.0f + 0.5f));
        }
    }
}

// 由起始/终止形状按 ratio(0..1) 插值出中间形状（样式索引对齐；逐点线性插值）。
static Shape interpolateMorph(const MorphShape& m, float t) {
    Shape s;
    t = (t < 0.0f) ? 0.0f : (t > 1.0f ? 1.0f : t);
    if (!m.start) { if (m.end) return *m.end; return s; }
    if (!m.end) return *m.start;
    // 终止段几何尚未解码时退化为起始形状：Flash 中 Morph 总是可见的，
    // 让中间帧整体消失比停在起始形状离标准更远。
    if (m.end->fillEdges.empty() && m.end->fillPaths.empty()) return *m.start;
    // SWF 规范保证 Morph 两段的边记录一一对应；若终止段解码不完整（边/轮廓/
    // 点数不一致），截断插值会产生自相交的退化多边形（门户页整块黑斑即由此
    // 而来），此时整体退化为起始形状，等价于旧行为且无回归。
    auto contoursMatch = [](const std::vector<std::vector<Contour>>& a,
                            const std::vector<std::vector<Contour>>& b) {
        if (a.size() != b.size()) return false;
        for (std::size_t fi = 0; fi < a.size(); ++fi) {
            if (a[fi].size() != b[fi].size()) return false;
            for (std::size_t ci = 0; ci < a[fi].size(); ++ci)
                if (a[fi][ci].xs.size() != b[fi][ci].xs.size() ||
                    a[fi][ci].ys.size() != b[fi][ci].ys.size()) return false;
        }
        return true;
    };
    bool edgesMatch = m.start->fillEdges.size() == m.end->fillEdges.size();
    for (std::size_t fi = 0; edgesMatch && fi < m.start->fillEdges.size(); ++fi)
        if (m.start->fillEdges[fi].size() != m.end->fillEdges[fi].size()) edgesMatch = false;
    // 首选路径：逐**原始记录**插值后重新拍平。起止形态的曲线弯曲程度不同，拍平
    // 段数就不同，用拍平后的点数/轮廓比对结构会把合法 morph 误判为不可插值并退化
    // 成起始形状 —— loading_mc(c1269) 的扇形遮罩 c1252/1253/1258 正是如此（起始段
    // 曲线 N=1、终止段 N=60），表现为"进度扫过 14 帧后整段冻结"。
    Shape geom;
    const bool rawOk = interpolateMorphRecords(m, t, geom);
    if (!rawOk &&
        (!edgesMatch ||
         !contoursMatch(m.start->fillPaths, m.end->fillPaths) ||
         !contoursMatch(m.start->strokePaths, m.end->strokePaths)))
        return *m.start;
    s.bounds = m.start->bounds;
    s.usesWinding = m.start->usesWinding;
    s.drawOrder = m.start->drawOrder;
    // MORPHFILLSTYLE / MORPHLINESTYLE 的样式本身也要插值：颜色、渐变矩阵、
    // 渐变色停、焦点与线宽。只插值轮廓而沿用起始样式会让中间帧退化成起始
    // 形状（进度条 Bar 就是因此被迫固定在末帧再手工缩放填充层）。
    auto mixColor = [&](const Color& a, const Color& b) {
        return Color(clampU8(static_cast<int>(lerp(a.r, b.r, t))),
                     clampU8(static_cast<int>(lerp(a.g, b.g, t))),
                     clampU8(static_cast<int>(lerp(a.b, b.b, t))),
                     clampU8(static_cast<int>(lerp(a.a, b.a, t))));
    };
    auto mixMatrix = [&](const Matrix& a, const Matrix& b) {
        Matrix r;
        r.sx = lerp(a.sx, b.sx, t); r.r0 = lerp(a.r0, b.r0, t);
        r.r1 = lerp(a.r1, b.r1, t); r.sy = lerp(a.sy, b.sy, t);
        r.tx = lerp(a.tx, b.tx, t); r.ty = lerp(a.ty, b.ty, t);
        return r;
    };
    s.fillStyles = m.start->fillStyles;
    for (std::size_t i = 0; i < s.fillStyles.size(); ++i) {
        if (i >= m.end->fillStyles.size()) break;
        FillStyle& fs = s.fillStyles[i];
        const FillStyle& fe = m.end->fillStyles[i];
        if (fs.kind != fe.kind) continue;
        if (fs.kind == FillKind::Solid) {
            fs.color = mixColor(fs.color, fe.color);
        } else if (fs.kind == FillKind::Bitmap) {
            fs.gradientMatrix = mixMatrix(fs.gradientMatrix, fe.gradientMatrix);
        } else {
            fs.gradientMatrix = mixMatrix(fs.gradientMatrix, fe.gradientMatrix);
            fs.focalX = lerp(fs.focalX, fe.focalX, t);
            fs.focalY = lerp(fs.focalY, fe.focalY, t);
            for (std::size_t k = 0; k < fs.gradient.size() && k < fe.gradient.size(); ++k) {
                fs.gradient[k].ratio = static_cast<std::uint8_t>(
                    clampU8(static_cast<int>(lerp(fs.gradient[k].ratio, fe.gradient[k].ratio, t))));
                fs.gradient[k].color = mixColor(fs.gradient[k].color, fe.gradient[k].color);
            }
        }
    }
    s.lineStyles = m.start->lineStyles;
    for (std::size_t i = 0; i < s.lineStyles.size() && i < m.end->lineStyles.size(); ++i) {
        s.lineStyles[i].width = lerp(s.lineStyles[i].width, m.end->lineStyles[i].width, t);
        s.lineStyles[i].color = mixColor(s.lineStyles[i].color, m.end->lineStyles[i].color);
    }
    // 几何：逐记录插值成功时直接采用其拍平结果；否则退回按点插值（两段点数一致）。
    if (rawOk) {
        s.fillPaths = std::move(geom.fillPaths);
        s.fillEdges = std::move(geom.fillEdges);
        s.strokePaths = std::move(geom.strokePaths);
        s.drawOrder = geom.drawOrder;
        s.bounds = geom.bounds;
    } else {
    // 有向边同步插值，否则 fillEdges 为空会退回轮廓启发式，丢失洞/并集的
    // 非零环绕语义（MORPHSHAPE 的边记录是逐边一一对应的）。
    s.fillEdges.resize(m.start->fillEdges.size());
    for (std::size_t fi = 0; fi < s.fillEdges.size(); ++fi) {
        const auto& a = m.start->fillEdges[fi];
        const auto& b = (fi < m.end->fillEdges.size()) ? m.end->fillEdges[fi] : a;
        s.fillEdges[fi].resize(std::min(a.size(), b.size()));
        for (std::size_t k = 0; k < s.fillEdges[fi].size(); ++k) {
            FillEdge e = a[k];
            e.x0 = lerp(a[k].x0, b[k].x0, t); e.y0 = lerp(a[k].y0, b[k].y0, t);
            e.x1 = lerp(a[k].x1, b[k].x1, t); e.y1 = lerp(a[k].y1, b[k].y1, t);
            s.fillEdges[fi][k] = e;
        }
    }
    s.fillPaths.resize(m.start->fillPaths.size());
    for (std::size_t fi = 0; fi < s.fillPaths.size(); ++fi) {
        const auto& a = m.start->fillPaths[fi];
        const auto& b = (fi < m.end->fillPaths.size()) ? m.end->fillPaths[fi] : a;
        s.fillPaths[fi].resize(std::min(a.size(), b.size()));
        for (std::size_t ci = 0; ci < s.fillPaths[fi].size(); ++ci) {
            const Contour& ca = a[ci]; const Contour& cb = b[ci];
            Contour c; std::size_t n = std::min(ca.xs.size(), cb.xs.size());
            c.xs.resize(n); c.ys.resize(n);
            for (std::size_t k = 0; k < n; ++k) { c.xs[k] = lerp(ca.xs[k], cb.xs[k], t); c.ys[k] = lerp(ca.ys[k], cb.ys[k], t); }
            s.fillPaths[fi][ci] = c;
        }
    }
    s.strokePaths.resize(m.start->strokePaths.size());
    for (std::size_t li = 0; li < s.strokePaths.size(); ++li) {
        const auto& a = m.start->strokePaths[li];
        const auto& b = (li < m.end->strokePaths.size()) ? m.end->strokePaths[li] : a;
        s.strokePaths[li].resize(std::min(a.size(), b.size()));
        for (std::size_t ci = 0; ci < s.strokePaths[li].size(); ++ci) {
            const Contour& ca = a[ci]; const Contour& cb = b[ci];
            Contour c; std::size_t n = std::min(ca.xs.size(), cb.xs.size());
            c.xs.resize(n); c.ys.resize(n);
            for (std::size_t k = 0; k < n; ++k) { c.xs[k] = lerp(ca.xs[k], cb.xs[k], t); c.ys[k] = lerp(ca.ys[k], cb.ys[k], t); }
            s.strokePaths[li][ci] = c;
        }
    }
    }   // else（按点插值回退）
    return s;
}

// UTF-8 解码：SWF 6+ 的文本（EditText 内容、AVM1 字符串）以 UTF-8 存储，中文占 3 字节。
// 文本排版必须按**码点**推进，而不是按字节——按字节会把一个汉字拆成 3 个非法字符，
// 设备字体回退时每个字节都会拿到一个 '?' 字形（结算页/商品说明的乱码来源）。
static std::vector<std::uint32_t> utf8Codes(const std::string& s) {
    std::vector<std::uint32_t> out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) { out.push_back(c); ++i; continue; }
        int extra;
        std::uint32_t cp;
        if ((c & 0xE0) == 0xC0)      { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { out.push_back(c); ++i; continue; }   // 非法首字节：按 Latin-1 保留
        ++i;
        bool ok = true;
        for (int k = 0; k < extra; ++k) {
            if (i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (static_cast<unsigned char>(s[i]) & 0x3F);
            ++i;
        }
        out.push_back(ok ? cp : c);
    }
    return out;
}

#ifdef _WIN32
// UTF-8 -> UTF-16（字体名同样以 UTF-8 存储，如"黑体"）。
static std::wstring utf8ToWide(const std::string& s) {
    std::wstring w;
    if (s.empty()) return w;
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) { cp = CP_ACP; n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0); }
    if (n <= 0) return w;
    w.resize(static_cast<std::size_t>(n));
    MultiByteToWideChar(cp, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

// Flash 合成斜体的固定斜切系数 tan(12°)（规范常量，不是经验近似值）。
constexpr float kFlashSyntheticItalicShear = 0.207f;

// —— 设备字体（系统字体）回退 ——
// 嵌入字体（DefineFont2）只包含实际用到的那几个字形；Flash 遇到缺字形时会用
// **系统同名字体**（字体替换 / 设备字体）绘制该字符。我们用 GDI
// GetGlyphOutline(GGO_NATIVE) 取系统字体的 TrueType 二次样条轮廓，拍平成多边形，
// 再交给与嵌入字形完全相同的填充路径。坐标统一到 em = 1024（与嵌入字形一致）。
struct DeviceGlyph {
    std::vector<Contour> contours;
    float advanceEm = 0.0f;   // 前进宽度（em=1024）
    bool found = false;
};

// ---- M7：GDI 临时对象 RAII ----
// 只封装"临时创建"与"临时选入"的句柄：异常或提前返回时自动恢复 DC 状态并释放，
// 避免 GetGlyphOutline 轮廓解析路径（含 vector 分配）抛异常时 DC 停留在脏状态。
struct ScopedGdiObject {
    HGDIOBJ h = nullptr;
    explicit ScopedGdiObject(HGDIOBJ v) : h(v) {}
    ~ScopedGdiObject() { if (h) DeleteObject(h); }
    ScopedGdiObject(const ScopedGdiObject&) = delete;
    ScopedGdiObject& operator=(const ScopedGdiObject&) = delete;
};
struct ScopedGdiSelect {
    HDC dc = nullptr;
    HGDIOBJ old = nullptr;
    ScopedGdiSelect(HDC d, HGDIOBJ obj) : dc(d), old(obj ? SelectObject(d, obj) : nullptr) {}
    ~ScopedGdiSelect() { if (old) SelectObject(dc, old); }
    ScopedGdiSelect(const ScopedGdiSelect&) = delete;
    ScopedGdiSelect& operator=(const ScopedGdiSelect&) = delete;
};

// 把二次贝塞尔 (p0, c, p1) 拍平为折线点（不含起点）追加到 ct。
static void flattenQuadTo(Contour& ct, float x0, float y0, float cx, float cy,
                          float x1, float y1) {
    float len = std::fabs(cx - x0) + std::fabs(cy - y0) + std::fabs(x1 - cx) + std::fabs(y1 - cy);
    int steps = static_cast<int>(len / 16.0f) + 2;
    if (steps < 2) steps = 2;
    if (steps > 24) steps = 24;
    for (int i = 1; i <= steps; ++i) {
        float t = static_cast<float>(i) / steps, u = 1.0f - t;
        ct.xs.push_back(u * u * x0 + 2.0f * u * t * cx + t * t * x1);
        ct.ys.push_back(u * u * y0 + 2.0f * u * t * cy + t * t * y1);
    }
}

// 取得（并缓存）系统字体某个 Unicode 码点的轮廓。family 为空或不存在的字体返回 found=false。
// italic / bold 来自 SWF 的 FontFlags：粗体通过 GDI 的 FW_BOLD 选择/合成字重；
// 斜体不依赖系统是否存在对应斜体字面（SimHei 等无斜体），统一对轮廓做合成斜切，
// 这样设备字体与嵌入字形的倾斜方向/角度一致。
static const DeviceGlyph& deviceGlyph(const std::string& family, std::uint32_t code,
                                      bool italic = false, bool bold = false) {
    static DeviceGlyph none;
    if (family.empty()) return none;
    static std::map<std::string, DeviceGlyph> cache;
    char key[340];
    std::snprintf(key, sizeof key, "%s#%u#%d%d", family.c_str(), code, italic ? 1 : 0, bold ? 1 : 0);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;

    DeviceGlyph g;
    // M7：sdc / fonts 为进程级缓存，故意长期持有（由 OS 在进程退出时回收）；
    // 套 RAII 会引入静态析构顺序问题（缓存先于 DC 析构等），故不封装，仅封装临时句柄。
    static HDC sdc = CreateCompatibleDC(nullptr);
    static std::map<std::string, HFONT> fonts;
    // em（设计单位）是整数，过去被 reinterpret_cast 成 HFONT 塞进同一个 map；
    // 任何遍历 DeleteObject 的清理逻辑都会把它当句柄释放而崩溃。分开存放。
    static std::map<std::string, int> emCache;
    if (sdc) {
        HFONT hf = nullptr;
        const std::wstring wfam = utf8ToWide(family);
        const std::string styleKey = family + (bold ? "#b" : "#n");
        auto fit = fonts.find(styleKey);
        if (fit == fonts.end()) {
            // 先按任意高度建一次，读出该字体的 em（设计单位），再按 em 高度重建，
            // 这样 GGO_NATIVE 返回的坐标就是**设计单位**（scale = 1）。
            auto makeFont = [](const std::wstring& fam, int h, bool bold) {
                LOGFONTW lf = {};
                lf.lfHeight = -h;
                lf.lfWeight = bold ? FW_BOLD : FW_NORMAL;
                lf.lfCharSet = DEFAULT_CHARSET;
                lf.lfOutPrecision = OUT_TT_ONLY_PRECIS;   // GGO_NATIVE 需要 TrueType
                lf.lfQuality = ANTIALIASED_QUALITY;
                std::copy(fam.begin(), fam.begin() + std::min<std::size_t>(fam.size(), LF_FACESIZE - 1),
                          lf.lfFaceName);
                return CreateFontIndirectW(&lf);
            };
            // GetOutlineTextMetrics 不可用时按规范的 EM square 假设；正常情况下
            // 紧接的 OTM 查询会用字体真实设计单位覆盖它。
            int em = kFontEmSquare;
            HFONT tmp = makeFont(wfam, kFontEmSquare, bold);
            if (tmp) {
                ScopedGdiObject tmpGuard(tmp);   // 声明在前 → 析构在后（恢复选入后才删字体）
                ScopedGdiSelect sel(sdc, tmp);   // 析构在前 → 先恢复 DC 原选入对象
                OUTLINETEXTMETRICW otm = {};
                if (GetOutlineTextMetricsW(sdc, sizeof(otm), &otm) &&
                    otm.otmEMSquare > 0 && otm.otmEMSquare <= 16384)
                    em = static_cast<int>(otm.otmEMSquare);
            }
            hf = makeFont(wfam, em, bold);
            fonts[styleKey] = hf;
            emCache[styleKey] = em;
        } else {
            hf = fit->second;
        }
        int em = kFontEmSquare;   // 缓存缺失时的规范默认，正常路径由 emCache 给出真实设计单位
        auto eit = emCache.find(styleKey);
        if (eit != emCache.end()) em = eit->second;
        const float toEm = static_cast<float>(kFontEmSquare) / static_cast<float>(em);

        if (hf) {
            ScopedGdiSelect sel(sdc, hf);   // 自动恢复原选入对象（含向量分配异常路径）
            MAT2 mat = {};
            mat.eM11.value = 1; mat.eM22.value = 1;   // 单位矩阵（FIXED 16.16）
            GLYPHMETRICS gm = {};
            DWORD need = GetGlyphOutlineW(sdc, static_cast<UINT>(code), GGO_NATIVE, &gm, 0, nullptr, &mat);
            if (need != GDI_ERROR && need > 0) {
                std::vector<std::uint8_t> buf(need);
                if (GetGlyphOutlineW(sdc, static_cast<UINT>(code), GGO_NATIVE, &gm, need,
                                     buf.data(), &mat) != GDI_ERROR) {
                    auto fx = [toEm](const FIXED& f) {
                        return (static_cast<float>(f.value) + f.fract / 65536.0f) * toEm;
                    };
                    std::size_t p = 0;
                    while (p + sizeof(TTPOLYGONHEADER) <= buf.size()) {
                        const TTPOLYGONHEADER* ph =
                            reinterpret_cast<const TTPOLYGONHEADER*>(buf.data() + p);
                        if (ph->cb == 0) break;
                        Contour ct;
                        float px = fx(ph->pfxStart.x), py = -fx(ph->pfxStart.y);  // 系统字体 y 向上 -> 取反
                        ct.xs.push_back(px); ct.ys.push_back(py);
                        const std::uint8_t* q = buf.data() + p + sizeof(TTPOLYGONHEADER);
                        const std::uint8_t* end = buf.data() + p + ph->cb;
                        while (q + offsetof(TTPOLYCURVE, apfx) <= end) {
                            const TTPOLYCURVE* cu = reinterpret_cast<const TTPOLYCURVE*>(q);
                            if (cu->wType == TT_PRIM_LINE) {
                                for (int i = 0; i < cu->cpfx; ++i) {
                                    float x = fx(cu->apfx[i].x), y = -fx(cu->apfx[i].y);
                                    ct.xs.push_back(x); ct.ys.push_back(y); px = x; py = y;
                                }
                            } else if (cu->wType == TT_PRIM_QSPLINE) {
                                for (int i = 0; i + 1 < cu->cpfx; ++i) {
                                    float cx = fx(cu->apfx[i].x), cy = -fx(cu->apfx[i].y);
                                    float ex, ey;
                                    if (i + 1 < cu->cpfx - 1) {
                                        ex = 0.5f * (fx(cu->apfx[i].x) + fx(cu->apfx[i + 1].x));
                                        ey = -0.5f * (fx(cu->apfx[i].y) + fx(cu->apfx[i + 1].y));
                                    } else {
                                        ex = fx(cu->apfx[i + 1].x); ey = -fx(cu->apfx[i + 1].y);
                                    }
                                    flattenQuadTo(ct, px, py, cx, cy, ex, ey);
                                    px = ex; py = ey;
                                }
                            }
                            q += offsetof(TTPOLYCURVE, apfx) +
                                 static_cast<std::size_t>(cu->cpfx) * sizeof(POINTFX);
                        }
                        if (ct.xs.size() >= 3) g.contours.push_back(std::move(ct));
                        p += ph->cb;
                    }
                    g.advanceEm = static_cast<float>(gm.gmCellIncX) * toEm;
                    if (g.advanceEm <= 0.0f) {
                        float mx = 0;
                        for (const auto& ct : g.contours) for (float x : ct.xs) mx = std::max(mx, x);
                        g.advanceEm = mx;
                    }
                    g.found = !g.contours.empty();
                }
            }
        }
    }
    // 合成斜体：轮廓坐标为 em=1024、y 已向下取反（顶部为负 y），
    // 斜体要求顶部右移，故 x' = x - k*y（k = tan(12°)，与 Flash 的合成斜体角度一致）。
    if (italic) {
        for (auto& ct : g.contours)
            for (std::size_t i = 0; i < ct.xs.size(); ++i)
                ct.xs[i] -= kFlashSyntheticItalicShear * ct.ys[i];
    }
    it = cache.emplace(key, std::move(g)).first;
    return it->second;
}
#endif  // _WIN32

// ---------- 文本排版度量 ----------
// 系统（设备）字体的真实垂直度量，归一到字体的 EM square 设计单位。
// 仅当 SWF 的 FontFlagsHasLayout 未提供度量时，作为「字体自身度量」使用。
struct DeviceFontMetrics {
    float ascent = 0.0f, descent = 0.0f, lineGap = 0.0f;
    bool ok = false;
};

static const DeviceFontMetrics& deviceFontMetrics(const std::string& family, bool bold) {
    static std::map<std::string, DeviceFontMetrics> cache;
    std::string key = family + (bold ? "#b" : "#n");
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    DeviceFontMetrics m;
#ifdef _WIN32
    static HDC dc = CreateCompatibleDC(nullptr);
    if (dc) {
        const std::wstring wfam = utf8ToWide(family.empty() ? "Arial" : family);
        LOGFONTW lf = {};
        lf.lfHeight = -kFontEmSquare;     // 令逻辑单位高 = EM square，度量直接以设计单位表示
        lf.lfWeight = bold ? FW_BOLD : FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfOutPrecision = OUT_TT_ONLY_PRECIS;
        std::copy(wfam.begin(),
                  wfam.begin() + std::min<std::size_t>(wfam.size(), LF_FACESIZE - 1),
                  lf.lfFaceName);
        HFONT hf = CreateFontIndirectW(&lf);
        if (hf) {
            ScopedGdiObject keep(hf);     // 后析构：恢复选入后删除字体
            ScopedGdiSelect sel(dc, hf);  // 先析构：恢复 DC
            TEXTMETRICW tm = {};
            if (GetTextMetricsW(dc, &tm) && tm.tmHeight > 0) {
                const float k = static_cast<float>(kFontEmSquare) /
                                static_cast<float>(tm.tmHeight);
                m.ascent  = static_cast<float>(tm.tmAscent) * k;
                m.descent = static_cast<float>(tm.tmDescent) * k;
                m.lineGap = static_cast<float>(tm.tmExternalLeading) * k;
                m.ok = true;
            }
        }
    }
#endif
    return cache.emplace(std::move(key), m).first->second;
}

struct GlyphBox {
    float xMin = 0, xMax = 0, yMin = 0, yMax = 0;
    bool empty = true;
};

static GlyphBox glyphBox(const Shape& sh) {
    GlyphBox b;
    for (const auto& ct : sh.fillPaths)
        for (const auto& c : ct)
            for (std::size_t i = 0; i < c.xs.size(); ++i) {
                const float x = c.xs[i], y = c.ys[i];
                if (b.empty) { b.xMin = b.xMax = x; b.yMin = b.yMax = y; b.empty = false; }
                else {
                    b.xMin = std::min(b.xMin, x); b.xMax = std::max(b.xMax, x);
                    b.yMin = std::min(b.yMin, y); b.yMax = std::max(b.yMax, y);
                }
            }
    return b;
}

// 排版度量（单位 twips）：优先 SWF 的 HasLayout 表；没有该表时按字体自身数据推导——
// 升降部取所有嵌入字形的包围盒，行距取系统同名字体的真实 ExternalLeading。
struct TextMetrics {
    float scale = 1.0f;         // 嵌入字形坐标单位 -> twips
    float deviceScale = 1.0f;   // 设备字体轮廓（恒为 EM square 单位）-> twips
    float ascent = 0, descent = 0, leading = 0, lineH = 0;
};

static TextMetrics textMetrics(const FontGlyphs& fg, float fontHeight) {
    TextMetrics m;
    m.scale = fg.glyphsInTwips ? 1.0f
            : fontHeight / static_cast<float>(fg.unitsPerEm > 0 ? fg.unitsPerEm : kFontEmSquare);
    m.deviceScale = fontHeight / static_cast<float>(kFontEmSquare);
    const DeviceFontMetrics& dm = deviceFontMetrics(fg.name, fg.bold);
    if (fg.hasLayout) {
        m.ascent  = static_cast<float>(fg.ascent)  * m.scale;
        m.descent = static_cast<float>(fg.descent) * m.scale;
        m.leading = static_cast<float>(fg.leading) * m.scale;
    } else {
        float yMin = 0.0f, yMax = 0.0f;
        bool any = false;
        for (const auto& sh : fg.shapes) {
            if (!sh) continue;
            const GlyphBox b = glyphBox(*sh);
            if (b.empty) continue;
            yMin = std::min(yMin, b.yMin);
            yMax = std::max(yMax, b.yMax);
            any = true;
        }
        if (any) { m.ascent = -yMin * m.scale; m.descent = yMax * m.scale; }
        else if (dm.ok) {
            m.ascent  = dm.ascent  * m.scale;
            m.descent = dm.descent * m.scale;
        }
        m.leading = dm.ok ? dm.lineGap * m.scale : 0.0f;
    }
    m.lineH = m.ascent + m.descent + m.leading;
    if (m.lineH <= 0.0f) m.lineH = fontHeight;   // 完全无度量时以字号自身为行高
    return m;
}

// 前进宽度（twips）：SWF FontAdvanceTable -> 字形边界框 -> 设备字体 gmCellIncX。
static float glyphAdvanceTwips(const FontGlyphs& fg, int gi, const Shape* gs,
                               float deviceAdvEm, const TextMetrics& tm) {
    if (fg.hasLayout && gi >= 0 && gi < static_cast<int>(fg.advances.size()) &&
        fg.advances[static_cast<std::size_t>(gi)] != 0)
        return static_cast<float>(fg.advances[static_cast<std::size_t>(gi)]) * tm.scale;
    if (gs) {
        const GlyphBox b = glyphBox(*gs);
        if (!b.empty) return b.xMax * tm.scale;   // 无布局表时 Flash 以字形边界框推导
    }
    return deviceAdvEm * tm.deviceScale;          // 空格 / 缺字形：系统字体真实前进宽度
}

static float kerningUnits(const FontGlyphs& fg, std::uint32_t prev, std::uint32_t cur) {
    if (!fg.hasLayout || !prev) return 0.0f;
    const std::uint32_t key = ((prev & 0xFFFFu) << 16) | (cur & 0xFFFFu);
    auto it = fg.kerning.find(key);
    return it == fg.kerning.end() ? 0.0f : static_cast<float>(it->second);
}

// 文本框排版（DefineEditText）：字体/边界/对齐/边距/缩进/行距全部取自 SWF 字段，
// 字形缩放按字体的 EM square，度量由上面的算法给出。
// 软件光栅器与 GPU sink 共用这一份排版，避免两边的字形位置/字号/折行分叉。
// ---- DefineFontAlignZones / CSMTextSettings 的栅格化应用 ----
// grid-fit：把字形在设备空间的原点吸附到像素网格。Pixel(1) 吸附整像素，
// SubPixel(2)/SubPixelPositioning(3) 水平保留 1/3 像素定位、垂直仍吸附整像素。
// 有对齐区时先用 zone.align（em 比例、基线以上为正）把横笔画对齐到像素行，
// 位移限制在 zone.range 内，避免把整行文字拉歪。
static void snapTextGlyph(const FontGlyphs& fg, Matrix& gm) {
    if (!fg.gridFit) return;
    const float emPx = std::fabs(gm.sy) *
        static_cast<float>(fg.unitsPerEm > 0 ? fg.unitsPerEm : kFontEmSquare);
    if (fg.hasAlignZone && emPx > 0.0f) {
        const float ref = gm.ty - fg.zoneAlign * emPx;
        float d = std::round(ref) - ref;
        const float lim = std::fabs(fg.zoneRange) * emPx;
        if (lim > 0.0f) { if (d > lim) d = lim; else if (d < -lim) d = -lim; }
        gm.ty += d;
    }
    const float stepX = fg.gridFitMode >= 2 ? (1.0f / 3.0f) : 1.0f;
    gm.tx = std::round(gm.tx / stepX) * stepX;
    gm.ty = std::round(gm.ty);
}

// CSMTextSettings 的 Thickness / Sharpness -> 覆盖率整形参数。Thickness 的正负
// 决定膨胀/腐蚀的像素半径（负值让笔画变细），Sharpness 作覆盖率的 gamma。
// 两者都按 em 高度归一，与字号无关。
static void csmCoverage(const FontGlyphs& fg, float emPx, float& gamma, float& dilatePx) {
    gamma = 1.0f;
    dilatePx = 0.0f;
    float t = fg.csmThickness;
    if (t > 1.0f) t /= 200.0f;                 // Flash IDE 的 0..200 刻度
    if (t != 0.0f && emPx > 0.0f) {
        dilatePx = t * emPx * 0.05f;
        if (dilatePx > 1.5f) dilatePx = 1.5f;
        if (dilatePx < -1.5f) dilatePx = -1.5f;
    }
    if (fg.csmSharpness != 0.0f) {
        gamma = 1.0f + 0.75f * fg.csmSharpness;
        if (gamma < 0.25f) gamma = 0.25f;
        if (gamma > 4.0f) gamma = 4.0f;
    }
}

static void layoutEditTextCore(const EditText& et, const Matrix& world,
                              const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                              std::vector<EditTextGlyph>& out) {
    out.clear();
    // FontID 是 SWF 明确指定的字体角色；找不到就不排版（不再随便挑字典里某个字体）。
    auto fit = dict.find(et.fontId);
    if (fit == dict.end() || !fit->second || !fit->second->font ||
        et.text.empty() || et.fontHeight <= 0) return;
    const FontGlyphs& fg = *fit->second->font;

    const TextMetrics tm = textMetrics(fg, static_cast<float>(et.fontHeight));
    const float lineH  = tm.lineH + static_cast<float>(et.leading);
    // Flash TextField 的文本区域相对 Bounds 内缩 2px（40 twips）；右对齐时缺失
    // 这个内边距会让动态数字比同排的静态 DefineText（如 "%"）右移 2px、贴得过近。
    const float kPad   = 40.0f;
    const float left   = static_cast<float>(et.bounds.x0) + kPad
                         + static_cast<float>(et.leftMargin);
    const float availW = static_cast<float>(et.bounds.x1 - et.bounds.x0)
                         - 2.0f * kPad - static_cast<float>(et.leftMargin)
                         - static_cast<float>(et.rightMargin);
    const bool wrap      = et.wordWrap && availW > 0.0f;
    const bool multiline = et.multiline || et.wordWrap;

    struct Cell {
        std::uint32_t code = 0;
        const Shape* shape = nullptr;
        float adv = 0.0f;        // twips
        bool space = false;
    };
    std::vector<Cell> cells;
    std::uint32_t prev = 0;
    for (std::uint32_t ch : utf8Codes(et.text)) {
        if (ch == '\r') continue;
        if (ch == '\n') { if (multiline) cells.push_back({ch, nullptr, 0.0f, false}); prev = 0; continue; }
        const std::uint32_t draw = et.password ? static_cast<std::uint32_t>('*') : ch;
        int gi = -1;
        const Shape* gs = nullptr;
        auto it = fg.codeToGlyph.find(static_cast<int>(draw));
        if (it != fg.codeToGlyph.end() && it->second >= 0 &&
            it->second < static_cast<int>(fg.shapes.size())) {
            gi = it->second;
            gs = fg.shapes[static_cast<std::size_t>(gi)].get();
        }
        float deviceAdv = 0.0f;
#ifdef _WIN32
        if (!gs) deviceAdv = deviceGlyph(fg.name, draw, fg.italic, fg.bold).advanceEm;
#endif
        const float adv = glyphAdvanceTwips(fg, gi, gs, deviceAdv, tm) +
                          kerningUnits(fg, prev, draw) * tm.scale;
        cells.push_back({ch, gs, adv, ch == ' ' || ch == '\t'});
        prev = draw;
    }

    // 分行：显式换行 + WordWrap 按词贪心折行（不把词从中间断开）。
    std::vector<std::vector<Cell>> lines;
    std::vector<Cell> cur;
    float curW = 0.0f;
    auto flush = [&]() { lines.push_back(std::move(cur)); cur.clear(); curW = 0.0f; };
    for (const auto& c : cells) {
        if (c.code == '\n') { flush(); continue; }
        if (wrap && !cur.empty() && curW + c.adv > availW) {
            std::size_t brk = cur.size();
            while (brk > 0 && !cur[brk - 1].space) --brk;
            if (brk > 0 && brk < cur.size()) {
                std::vector<Cell> tail(cur.begin() + static_cast<std::ptrdiff_t>(brk), cur.end());
                cur.resize(brk);
                flush();
                for (const auto& t : tail) { cur.push_back(t); curW += t.adv; }
            } else flush();
        }
        cur.push_back(c);
        curW += c.adv;
    }
    if (!cur.empty() || lines.empty()) flush();

    const std::uint8_t align = et.align > 3 ? 0 : et.align;

    for (std::size_t li = 0; li < lines.size(); ++li) {
        auto& line = lines[li];
        while (!line.empty() && line.back().space) line.pop_back();   // 行尾空白不参与对齐
        float width = 0.0f;
        int spaces = 0;
        for (const auto& c : line) { width += c.adv; if (c.space) ++spaces; }
        float extra = 0.0f;
        float x = left + (li == 0 ? static_cast<float>(et.indent) : 0.0f);
        if (align == 1) x += availW - width;                         // Right
        else if (align == 2) x += (availW - width) * 0.5f;            // Center
        else if (align == 3 && li + 1 < lines.size() && spaces > 0)   // Justify
            extra = (availW - width) / static_cast<float>(spaces);
        // 首行基线按 SWF 的 FontHeight 落位，后续行以 lineH 递增。用字体 ascent
        // 会把首行抬高（本例 fontHeight=200 / ascent=148，约 2.6px），与同排静态
        // DefineText 的百分号基线错开。
        const float y = static_cast<float>(et.bounds.y0) + kPad
                        + static_cast<float>(li) * lineH
                        + static_cast<float>(et.fontHeight);
        for (const auto& c : line) {
            if (c.shape) {
                Matrix st; st.sx = tm.scale; st.sy = tm.scale; st.tx = x; st.ty = y;
                if (fg.italic) st.r0 = -kFlashSyntheticItalicShear * tm.scale;
                EditTextGlyph g;
                g.shape = c.shape; g.font = &fg; g.code = c.code;
                g.matrix = world.post(st);
                snapTextGlyph(fg, g.matrix);
                out.push_back(g);
            } else if (!c.space) {
                Matrix st; st.sx = tm.deviceScale; st.sy = tm.deviceScale;
                st.tx = x; st.ty = y;
                EditTextGlyph g;
                g.shape = nullptr; g.font = &fg; g.code = c.code;
                g.device = world.post(st);
                snapTextGlyph(fg, g.device);
                out.push_back(g);
            }
            x += c.adv + (c.space ? extra : 0.0f);
        }
    }
}

// 文本字形的软件光栅化：
// 1) 同一字形的所有填充样式共享一次覆盖率累积、最后整批合成。先前逐个填充各自
//    合成时，相邻/重叠填充的 1px 抗锯齿边缘会被多次叠加，字形边缘发胖，12px
//    小字的笔画之间本来就只有 1px 缝隙，一胖就粘成一团。
// 2) 垂直子扫描线数取 aaYTextSamples()（比普通图形更密）：小字形上每像素的
//    垂直量化误差都直接吃掉笔画缝隙。
static void fillTextShape(const Shape& shape, const Matrix& M, const Paint& p,
                          std::uint8_t* buf, int W, int H, float alpha, BlendMode bm,
                          float covGamma = 1.0f, float covDilatePx = 0.0f) {
    if (shape.fillStyles.empty()) return;
    float lx0 = 1e9f, ly0 = 1e9f, lx1 = -1e9f, ly1 = -1e9f;
    for (std::size_t i = 0; i < shape.fillStyles.size(); ++i) {
        if (i < shape.fillEdges.size() && !shape.fillEdges[i].empty()) {
            for (const auto& e : shape.fillEdges[i]) {
                lx0 = std::min(lx0, std::min(e.x0, e.x1)); ly0 = std::min(ly0, std::min(e.y0, e.y1));
                lx1 = std::max(lx1, std::max(e.x0, e.x1)); ly1 = std::max(ly1, std::max(e.y0, e.y1));
            }
        } else if (i < shape.fillPaths.size()) {
            for (const auto& ct : shape.fillPaths[i])
                for (std::size_t k = 0; k < ct.xs.size(); ++k) {
                    lx0 = std::min(lx0, ct.xs[k]); ly0 = std::min(ly0, ct.ys[k]);
                    lx1 = std::max(lx1, ct.xs[k]); ly1 = std::max(ly1, ct.ys[k]);
                }
        }
    }
    if (lx0 > lx1 || ly0 > ly1) return;
    float fx0 = 1e9f, fy0 = 1e9f, fx1 = -1e9f, fy1 = -1e9f;
    const float qx[4] = {lx0, lx1, lx0, lx1};
    const float qy[4] = {ly0, ly0, ly1, ly1};
    for (int k = 0; k < 4; ++k) {
        float X, Y;
        M.apply(qx[k], qy[k], X, Y);
        fx0 = std::min(fx0, X); fy0 = std::min(fy0, Y);
        fx1 = std::max(fx1, X); fy1 = std::max(fy1, Y);
    }
    if (fx0 > fx1 || fy0 > fy1) return;
    const int bx0 = std::max(0, static_cast<int>(std::floor(fx0)) - 2);
    const int by0 = std::max(0, static_cast<int>(std::floor(fy0)) - 2);
    const int bx1 = std::min(W - 1, static_cast<int>(std::ceil(fx1)) + 2);
    const int by1 = std::min(H - 1, static_cast<int>(std::ceil(fy1)) + 2);
    if (bx0 > bx1 || by0 > by1) return;
    // 累积缓冲按线程复用：每帧数千个字形，不能逐个分配。
    static thread_local FillAccum accum;
    FillAccum& acc = accum;
    acc.begin(bx0, by0, bx1, by1);
    const Color solid = p.cx.apply(p.solid);
    acc.covGamma = covGamma;
    acc.covDilatePx = covDilatePx;
    acc.covSolid = (p.kind == FillKind::Solid && (covGamma != 1.0f || covDilatePx != 0.0f))
                       ? &solid : nullptr;
    Matrix Minv;
    M.invert(Minv);
    const int subs = aaYTextSamples();
    for (std::size_t i = 0; i < shape.fillStyles.size(); ++i)
        fillStyleOf(shape, i, M, Minv, p, buf, W, H, alpha, bm, &acc, subs);
    acc.composite(buf, W, H);
}

// 设备字体（GDI 轮廓）文本的栅格化：走与嵌入字形相同的覆盖率累积/整形，
// 只是轮廓来源不同，且不需要逐样式拆分。
static void fillTextContours(const std::vector<Contour>& contours, const Matrix& M,
                             const Paint& p, std::uint8_t* buf, int W, int H, float alpha,
                             float covGamma, float covDilatePx) {
    if (contours.empty()) return;
    Matrix Minv; M.invert(Minv);
    if (covGamma == 1.0f && covDilatePx == 0.0f) {
        fillContours(contours, M, Minv, p, buf, W, H, alpha, BlendMode::Normal, nullptr,
                     aaYTextSamples());
        return;
    }
    float fx0 = 1e9f, fy0 = 1e9f, fx1 = -1e9f, fy1 = -1e9f;
    for (const auto& ct : contours)
        for (std::size_t k = 0; k < ct.xs.size(); ++k) {
            float X, Y; M.apply(ct.xs[k], ct.ys[k], X, Y);
            fx0 = std::min(fx0, X); fy0 = std::min(fy0, Y);
            fx1 = std::max(fx1, X); fy1 = std::max(fy1, Y);
        }
    if (fx0 > fx1 || fy0 > fy1) return;
    const int bx0 = std::max(0, static_cast<int>(std::floor(fx0)) - 2);
    const int by0 = std::max(0, static_cast<int>(std::floor(fy0)) - 2);
    const int bx1 = std::min(W - 1, static_cast<int>(std::ceil(fx1)) + 2);
    const int by1 = std::min(H - 1, static_cast<int>(std::ceil(fy1)) + 2);
    if (bx0 > bx1 || by0 > by1) return;
    static thread_local FillAccum accum;
    FillAccum& acc = accum;
    acc.begin(bx0, by0, bx1, by1);
    const Color solid = p.cx.apply(p.solid);
    acc.covGamma = covGamma;
    acc.covDilatePx = covDilatePx;
    acc.covSolid = &solid;
    fillContours(contours, M, Minv, p, buf, W, H, alpha, BlendMode::Normal, &acc,
                 aaYTextSamples());
    acc.composite(buf, W, H);
}

// 软件光栅：用镂空描边逐字符填充文本框（颜色取自 EditText.color）。
static void renderEditText(const EditText& et, const Matrix& world,
                           const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                           std::uint8_t* buf, int W, int H, float alpha) {
    std::vector<EditTextGlyph> glyphs;
    layoutEditTextCore(et, world, dict, glyphs);
    if (glyphs.empty()) return;
    Paint p; p.kind = FillKind::Solid; p.solid = et.color;
    for (const auto& g : glyphs) {
        float gamma = 1.0f, dilate = 0.0f;
        if (g.font) {
            const Matrix& dm = g.shape ? g.matrix : g.device;
            const float emPx = std::fabs(dm.sy) *
                static_cast<float>(g.font->unitsPerEm > 0 ? g.font->unitsPerEm : kFontEmSquare);
            csmCoverage(*g.font, emPx, gamma, dilate);
        }
        if (g.shape) {
            fillTextShape(*g.shape, g.matrix, p, buf, W, H, alpha, BlendMode::Normal,
                          gamma, dilate);
        } else if (g.font) {
#ifdef _WIN32
            const auto& dg = deviceGlyph(g.font->name, g.code, g.font->italic, g.font->bold);
            if (dg.found)
                fillTextContours(dg.contours, g.device, p, buf, W, H, alpha, gamma, dilate);
#endif
        }
    }
}

// 取出 clipDepth 层用作裁剪区域的形状集合（第二个分量是相对遮罩对象的局部矩阵）。
// 遮罩本体可以是形状、变形形状（FIX-2026-018：按 ratio 插值——loading 转盘的
// 扇形扫过动画 cid1250/1252... 就是 MorphShape 遮罩，只认 Shape 会把遮罩当
// 空集，被遮罩层整层直显、动画冻结），也可以是"单帧精灵包着的形状"——
// Loading 进度条的遮罩（cid721）就是逐帧平移的精灵，只认 Shape 会让整条遮罩
// 失效、进度条恒为满条。插值产生的中间形状由调用方通过 owned 持有，
// 存活期必须覆盖后续 fillMask 调用。
static void collectMaskShapes(const Character* ch, const Matrix& m, float ratio,
                              std::vector<std::pair<const Shape*, Matrix>>& out,
                              std::vector<std::shared_ptr<Shape>>& owned) {
    if (!ch) return;
    auto addMorph = [&](const Character* mc, const Matrix& mm, float morphRatio) {
        if (!mc->morph || !mc->morph->start) return;
        auto s = std::make_shared<Shape>(interpolateMorph(*mc->morph, morphRatio));
        if (s->fillPaths.empty() && s->fillEdges.empty()) return;
        out.push_back({s.get(), mm});
        owned.push_back(std::move(s));
    };
    if (ch->kind == Character::Kind::Shape && ch->shape)
        out.push_back({ch->shape.get(), m});
    else if (ch->kind == Character::Kind::Morph)
        addMorph(ch, m, ratio);
    else if (ch->kind == Character::Kind::Sprite && !ch->spriteFrames.empty())
        for (const auto& sub : ch->spriteFrames.front().items) {
            if (!sub.character) continue;
            if (sub.character->kind == Character::Kind::Shape && sub.character->shape)
                out.push_back({sub.character->shape.get(), m.post(sub.matrix)});
            else if (sub.character->kind == Character::Kind::Morph)
                addMorph(sub.character.get(), m.post(sub.matrix), sub.ratio);
        }
}


// 运行时显示对象（可能含嵌套精灵/子节点）的遮罩形状收集：
// 与 collectMaskShapes 不同，这里按 DisplayObject 树递归，使用当前帧/当前子树，
// 而不是只取库元件的首帧，避免 AS3 遮罩/clipDepth 遮罩在动画时退化成静止形状。
static Matrix displayLocalMatrix(const fvm::DisplayObject& d);

static void collectRuntimeMaskShapes(const fvm::DisplayObject& d, const Movie& movie,
                                    const Matrix& rel,
                                    std::vector<std::pair<const Shape*, Matrix>>& out,
                                    std::vector<std::shared_ptr<Shape>>& owned,
                                    bool root = true) {
    if (!d.visible) return;
    // 仅在递归子节点时跳过 clipDepth 宿主：根对象本身就是遮罩宿主，
    // 其几何必须被收集；子节点里 clipDepth>0 的对象是嵌套遮罩宿主，
    // 不应作为外层遮罩几何的一部分（由其所在层级单独处理）。
    if (!root && d.clipDepth > 0) return;
    if (d.characterId && !d.timelineBuilt) {
        auto mi = movie.characters.find(d.characterId);
        if (mi != movie.characters.end() && mi->second) {
            std::vector<std::pair<const Shape*, Matrix>> tmp;
            std::vector<std::shared_ptr<Shape>> tmpOwned;
            const Character* ch = mi->second.get();
            if (ch->kind == Character::Kind::Sprite && !ch->spriteFrames.empty()) {
                int idx = d.currentFrame;
                if (idx < 0 || idx >= (int)ch->spriteFrames.size()) idx = 0;
                for (const auto& sub : ch->spriteFrames[(size_t)idx].items) {
                    if (!sub.character) continue;
                    if (sub.character->kind == Character::Kind::Shape && sub.character->shape)
                        tmp.push_back({sub.character->shape.get(), rel.post(sub.matrix)});
                    else if (sub.character->kind == Character::Kind::Morph) {
                        if (!sub.character->morph || !sub.character->morph->start) continue;
                        auto shp = std::make_shared<Shape>(interpolateMorph(*sub.character->morph, sub.ratio));
                        if (shp->fillPaths.empty() && shp->fillEdges.empty()) continue;
                        tmp.push_back({shp.get(), rel.post(sub.matrix)});
                        owned.push_back(std::move(shp));
                    }
                }
            } else {
                collectMaskShapes(mi->second.get(), Matrix{}, d.ratio, tmp, tmpOwned);
                for (auto& mk : tmp) {
                    // collectMaskShapes 返回的是元件局部矩阵，这里折入到相对根矩阵。
                    // tmp 的 matrix 是 relative to character; compose with rel.
                    // (rel already identity for direct root, so post is fine)
                }
                // Transform collected matrices by rel.
                std::vector<std::pair<const Shape*, Matrix>> tmp2;
                for (auto& mk : tmp) {
                    Matrix m = rel.post(mk.second);
                    tmp2.push_back({mk.first, m});
                }
                tmp.swap(tmp2);
                for (auto& o : tmpOwned) owned.push_back(std::move(o));
            }
            for (auto& mk : tmp) out.push_back(mk);
        }
    }
    // 运行时 graphics 暂不作为遮罩几何（CPU 也不把 graphics 当遮罩层的外轮廓）。
    if (d.timelineBuilt || !d.children.empty()) {
        for (const auto& c : d.children) {
            if (!c) continue;
            Matrix childRel = rel.post(displayLocalMatrix(*c));
            collectRuntimeMaskShapes(*c, movie, childRel, out, owned, false);
        }
    }
}

// 渲染一组显示列表项并处理 clipDepth 裁剪组（主时间轴与精灵内部时间轴通用）。
// inheritedCx：祖先累积的颜色变换（Flash 中 ColorTransform 作用于整个子树），
// 逐层与每个对象自身 cxform 组合。
void renderItemsWithClip(const std::vector<DisplayItem>& items, const Matrix& root,
                         const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                         std::uint8_t* buf, int W, int H, int frameIndex,
                         std::size_t npix, float alpha,
                         const ColorTransform& inheritedCx = ColorTransform{});

// —— 渲染热点分段时间计测（SWF_RENDER_PERF=1 时启用，进程退出打印）——
namespace rperf {
double g_sec[8] = {0, 0, 0, 0, 0, 0, 0, 0};   // 0=按钮滤镜 1=静态滤镜 2=运行时滤镜 3=遮罩 4=模糊(RGBA) 5=包围盒扫描 6=模糊(单通道平面) 7=GPU模糊(H/V+读写回)
double g_aux[4] = {0, 0, 0, 0};          // 0=滤镜调用次数 1=窗口像素累计 2=最大窗口 3=核功累计
double g_winKind[8] = {0,0,0,0,0,0,0,0}; // 各 FilterKind 累计窗口像素（DropShadow..ColorMatrix）
double g_kindPx[8] = {0,0,0,0,0,0,0,0};  // [4]=最大半径 [5]=Σ半径 [6]=Σpasses [7]=最大passes
struct Reporter {
    Reporter() {
        std::atexit([] {
            if (!std::getenv("SWF_RENDER_PERF")) return;
            std::fprintf(stderr,
                         "[rperf] btnFilt=%.2fs statFilt=%.2fs rtFilt=%.2fs mask=%.2fs blur=%.2fs bbox=%.2fs plane=%.2fs gpuBlur=%.2fs\n"
                         "[rperf] calls=%.0f winPx_sum=%.0f winPx_max=%.0f winPx_kind[DS,Blur,Glow,Bevel,GG,GB,Cnv,CM]=%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f\n"
                         "[rperf] radius: max=%.0f sum=%.0f | passes: max=%.0f sum=%.0f\n",
                         g_sec[0], g_sec[1], g_sec[2], g_sec[3], g_sec[4], g_sec[5], g_sec[6], g_sec[7],
                         g_aux[0], g_aux[1], g_aux[2],
                         g_winKind[0], g_winKind[1], g_winKind[2], g_winKind[3],
                         g_winKind[4], g_winKind[5], g_winKind[6], g_winKind[7],
                         g_kindPx[4], g_kindPx[5], g_kindPx[7], g_kindPx[6]);
        });
    }
};
inline Reporter g_reporter;
struct Timer {
    int idx; std::chrono::steady_clock::time_point t0;
    explicit Timer(int i) : idx(i), t0(std::chrono::steady_clock::now()) {}
    ~Timer() { g_sec[idx] += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); }
};
}  // namespace rperf

// applyFilters 的窗口工作缓冲池：按递归深度取槽（滤镜可嵌套），避免每次调用 new/free
// 三块窗口缓冲（s / glow / glowA）。深度超出池大小时回退堆缓冲。
namespace winpool {
constexpr int kDepth = 8;
inline std::vector<std::uint8_t>* bufs() { static thread_local std::vector<std::uint8_t> b[kDepth][3]; return &b[0][0]; }
inline int& dep() { static thread_local int d = 0; return d; }
}  // namespace winpool
struct WinLease {
    int slot;
    std::vector<std::uint8_t> *s, *glow, *glowA;
    std::vector<std::uint8_t> heap[3];
    explicit WinLease(std::size_t bytes) {
        int& d = winpool::dep();
        if (d >= 0 && d < winpool::kDepth) {
            slot = d;
            s = &winpool::bufs()[slot * 3 + 0];
            glow = &winpool::bufs()[slot * 3 + 1];
            glowA = &winpool::bufs()[slot * 3 + 2];
        } else { slot = -1; s = &heap[0]; glow = &heap[1]; glowA = &heap[2]; }
        if (s->size() < bytes) s->resize(bytes);
        ++d;
    }
    WinLease(const WinLease&) = delete;
    WinLease& operator=(const WinLease&) = delete;
    ~WinLease() { if (slot >= 0) --winpool::dep(); }
};

// 渲染期离屏缓冲（滤镜/遮罩）的 thread_local 池。
// 此前每个带滤镜/遮罩的对象每帧 new+free 整幅 npix*4（1280x768≈3.9MB）缓冲，
// 5 个 logo 面板 + intro 遮罩同屏时每秒上百次大块分配 → 明显掉帧。
// 池采用占用位图 + RAII 租约，嵌套（遮罩内含滤镜等）各拿各的，互不覆盖；
// 池耗尽时自动回退堆分配，语义不变。
namespace scratch_pool {
constexpr int kSlots = 6;
inline std::vector<std::uint8_t>* pool() { static thread_local std::vector<std::uint8_t> p[kSlots]; return p; }
inline unsigned* usedBits() { static thread_local unsigned u = 0; return &u; }
// 每个槽上一使用期的脏矩形（行区间）：复用时只重清这些行，而不是整幅 3.9MB memset。
// 逐帧播放时脏区高度相近，省下的是「对象只占画面一小块」场景的绝大部分清零带宽。
struct SlotDirty { int y0 = 0, y1 = -1; };
inline SlotDirty* dirty() { static thread_local SlotDirty d[kSlots]; return d; }
}  // namespace scratch_pool
struct ScratchBuf {
    std::vector<std::uint8_t>* v = nullptr;
    std::vector<std::uint8_t> heap;   // 池耗尽时的后备
    int slot = -1;
    int rowBytes = 0;
    int ownY0 = 0, ownY1 = -1;
    bool declared = false;            // 调用方已 noteRows()
    explicit ScratchBuf(std::size_t bytes, int rbytes) : rowBytes(rbytes) {
        unsigned& used = *scratch_pool::usedBits();
        for (int i = 0; i < scratch_pool::kSlots; ++i) {
            if (!(used & (1u << i))) { used |= (1u << i); slot = i; v = &scratch_pool::pool()[i]; break; }
        }
        if (!v) { v = &heap; }
        const bool grew = v->size() < bytes;
        if (grew) v->resize(bytes);
        if (slot >= 0) {
            if (grew) {
                std::memset(v->data(), 0, bytes);   // 尺寸变化：旧段可能残留
            } else {
                const auto& d = scratch_pool::dirty()[slot];
                if (d.y1 >= d.y0)
                    std::memset(v->data() + static_cast<std::size_t>(d.y0) * rowBytes, 0,
                                static_cast<std::size_t>(d.y1 - d.y0 + 1) * rowBytes);
            }
        }
    }
    ScratchBuf(const ScratchBuf&) = delete;
    ScratchBuf& operator=(const ScratchBuf&) = delete;
    void noteRows(int y0, int y1) { ownY0 = y0; ownY1 = y1; declared = true; }
    ~ScratchBuf() {
        if (slot >= 0) {
            auto& d = scratch_pool::dirty()[slot];
            if (declared) { d.y0 = ownY0; d.y1 = ownY1; }
            else { d.y0 = 0; d.y1 = static_cast<int>(v->size() / std::max(1, rowBytes)) - 1; }
            *scratch_pool::usedBits() &= ~(1u << slot);
        }
    }
    std::vector<std::uint8_t>& vec() { return *v; }
    std::uint8_t* data() { return v->data(); }
};

// 把单个显示列表项（shape / bitmap / sprite / morph / text / edittext / button）渲染进 buf。
// alpha：累积的对象级透明度；bm：混合模式（运行时 DisplayObject.blend / PlaceObject3 blend）。
// 运行时覆盖（AVM1 SetProperty / EditText 输入）：item.hasRt 时以 rt* 字段合成矩阵/透明度。
namespace filtercache {
// applyFilters 内一次合成调用的完整快照（滤镜子树缓存 miss 时按序存入、hit 时
// 重放）。定义置于 applyFilters 之前（capture 直接写入）；头部注释在下方
// filtercache 块。
struct Composite {
    int op = 0;              // 0 = compositeOverRect，1 = compositeColorA
    int x0 = 0, y0 = 0, sw = 0, sh = 0;
    std::vector<std::uint8_t> pix;   // op0：窗口 RGBA（blur/build 后）；op1：alpha 平面
    unsigned char cr = 0, cg = 0, cb = 0, ca = 0;   // op1：滤镜颜色
    float strength = 0.0f;           // op1
};
}  // namespace filtercache
// capture（可空）：滤镜子树缓存的 miss 路径传入——记录每次合成调用的输入快照，
// 命中时用相同函数/顺序/参数重放（见 filtercache 头部注释）。
static void applyFilters(const std::vector<Filter>& filters, std::vector<std::uint8_t>& layer,
                         std::uint8_t* buf, int W, int H, std::size_t npix,
                         int* outRowY0 = nullptr, int* outRowY1 = nullptr,
                         std::vector<filtercache::Composite>* capture = nullptr);
//
// s_rtClockMode：AVM2 运行时显示树的"整段角色静态绘制"路径置位。
// 回退分支里的 spInit/spStopped 是 AVM1 Player 运行态字段；AVM2 路径每帧新建 di，
// 这些字段恒为默认值，若不区分，按钮/包装精灵里嵌套的多帧剪辑会被判"未初始化"
// 而归零到第 0 帧（swf2.swf 元件3_24→Button198→194→193→177/180 的 p5 扫光动画
// 因此静止）。置位时改按传入的 frameIndex 时钟取内部帧。
// ---------------------------------------------------------------------------
// IDisplayListSink 的软件光栅器实现：命令直接落到 CPU RGBA 缓冲。
// 像素运算全部复用本文件既有函数（fillStyleOf / strokeContours / fillMask /
// renderEditText / applyFilters），与拆分前的渲染路径逐像素一致。
// ---------------------------------------------------------------------------


class SoftwareSink final : public IDisplayListSink {
public:
    SoftwareSink(std::uint8_t* buf, int W, int H) : m_buf(buf), m_W(W), m_H(H) {}

    void beginFrame(int width, int height,
                    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict) override {
        m_W = width;
        m_H = height;
        m_dict = &dict;
    }
    void endFrame() override { m_dict = nullptr; }

    void drawFill(const Shape& shape, std::size_t index, const Matrix& world,
                  const ColorTransform& cx, BlendMode blend, float alpha) override {
        if (!m_buf) return;
        Paint p;
        if (!fillPaint(shape, index, cx, p)) return;
        Matrix Minv;
        world.invert(Minv);
        fillStyleOf(shape, index, world, Minv, p, m_buf, m_W, m_H, alpha, blend);
    }

    // 同一形状内相邻填充的接缝修复：
    // 逐个填充各自 alpha 合成时，共享边界的像素被两侧各覆盖约一半，两次 over 后
    // 只剩约 80% 不透明度，约 20% 背景色透出，形成 1px 亮/灰虚线。
    // 这里按 drawOrder 把「连续的一批填充」累积覆盖率与颜色后一次合成；
    // 描边处切断批次，保持原有叠放顺序（填充仍会盖住先画的描边）。
    void drawShape(const Shape& shape, const Matrix& world, const ColorTransform& cx,
                   BlendMode blend, float alpha) override {
        if (!m_buf || blend != BlendMode::Normal || shape.fillStyles.size() < 2) {
            IDisplayListSink::drawShape(shape, world, cx, blend, alpha);
            return;
        }
        std::vector<char> isLine;
        std::vector<std::size_t> styles;
        if (!shape.drawOrder.empty()) {
            for (const auto& op : shape.drawOrder) {
                if (op.style < 0) continue;
                isLine.push_back(op.isLine ? 1 : 0);
                styles.push_back(static_cast<std::size_t>(op.style));
            }
        } else {
            for (std::size_t i = 0; i < shape.fillStyles.size(); ++i) {
                isLine.push_back(0);
                styles.push_back(i);
            }
            for (std::size_t i = 0; i < shape.lineStyles.size(); ++i) {
                isLine.push_back(1);
                styles.push_back(i);
            }
        }
        for (std::size_t i = 0; i < styles.size();) {
            if (isLine[i]) {
                drawStroke(shape, styles[i], world, cx, blend, alpha);
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j < styles.size() && !isLine[j]) ++j;
            if (j - i >= 2)
                drawFillGroup(shape, styles, i, j, world, cx, blend, alpha);
            else
                drawFill(shape, styles[i], world, cx, blend, alpha);
            i = j;
        }
    }

    void drawStroke(const Shape& shape, std::size_t index, const Matrix& world,
                    const ColorTransform& cx, BlendMode blend, float alpha) override {
        if (!m_buf || index >= shape.lineStyles.size()) return;
        if (index >= shape.strokePaths.size() || shape.strokePaths[index].empty()) return;
        const LineStyle& ls = shape.lineStyles[index];
        // 颜色变换作用于对象整体，描边同样上色（与填充/位图一致）。
        strokeContours(shape.strokePaths[index], world, cx.apply(ls.color), ls.width, m_buf, m_W,
                       m_H, alpha, blend);
    }

    void drawGlyph(const Shape& glyph, const Matrix& world, const Color& color,
                   const ColorTransform& cx, BlendMode blend, float alpha) override {
        drawGlyphHinted(glyph, world, color, cx, blend, alpha, 1.0f, 0.0f);
    }

    void drawGlyphHinted(const Shape& glyph, const Matrix& world, const Color& color,
                         const ColorTransform& cx, BlendMode blend, float alpha,
                         float covGamma, float covDilatePx) override {
        if (!m_buf) return;
        Paint p;
        p.kind = FillKind::Solid;
        p.solid = color;
        p.cx = cx;
        fillTextShape(glyph, world, p, m_buf, m_W, m_H, alpha, blend, covGamma, covDilatePx);
    }

    void drawEditText(const EditText& text, const Matrix& world, float alpha) override {
        if (!m_buf || !m_dict) return;
        renderEditText(text, world, *m_dict, m_buf, m_W, m_H, alpha);
    }

    void drawBitmap(const Bitmap& bmp, const Matrix& world,
                    const ColorTransform& cx, BlendMode blend, float alpha) override {
        if (!m_buf || bmp.width <= 0 || bmp.height <= 0) return;
        for (int j = 0; j < bmp.height; ++j) {
            for (int i = 0; i < bmp.width; ++i) {
                float lx = static_cast<float>(i * 20), ly = static_cast<float>(j * 20);
                float dx, dy; world.apply(lx, ly, dx, dy);
                int px = static_cast<int>(std::round(dx)), py = static_cast<int>(std::round(dy));
                const std::uint8_t* p4 = &bmp.rgba[static_cast<std::size_t>(j) * bmp.width * 4 + i * 4];
                Color col = cx.apply(Color(p4[0], p4[1], p4[2], p4[3]));
                col.a = clampU8(static_cast<int>(col.a * alpha + 0.5f));
                plot(m_buf, m_W, m_H, px, py, col, blend);
            }
        }
    }

    // 运行时 BitmapData：直接用指针绘制（地图帧每帧会被它的上百个
    // 16×16 子位图引用，拷贝整块像素开销太大）。
    void drawRuntimeBitmap(const std::uint8_t* rgba, int width, int height, double scale,
                           const Matrix& world, const ColorTransform& cx,
                           BlendMode blend, float alpha) override {
        if (!m_buf || !rgba || width <= 0 || height <= 0 || !(scale > 0)) return;
        const float inv = static_cast<float>(1.0 / scale);
        for (int j = 0; j < height; ++j) {
            for (int i = 0; i < width; ++i) {
                const std::uint8_t* p4 = rgba + (static_cast<std::size_t>(j) * width + i) * 4;
                if (p4[3] == 0) continue;
                float lx = static_cast<float>(i * 20) * inv;
                float ly = static_cast<float>(j * 20) * inv;
                float dx, dy; world.apply(lx, ly, dx, dy);
                int px = static_cast<int>(std::round(dx)), py = static_cast<int>(std::round(dy));
                Color col = cx.apply(Color(p4[0], p4[1], p4[2], p4[3]));
                col.a = clampU8(static_cast<int>(col.a * alpha + 0.5f));
                plot(m_buf, m_W, m_H, px, py, col, blend);
            }
        }
    }

    void pushMask(const std::vector<MaskShape>& masks) override {
        auto frame = std::make_unique<MaskFrame>();
        frame->parent = m_buf;
        frame->masks = masks;

        // 与旧实现相同：只在遮罩形状的设备包围盒内清零/合成。
        float fbx0 = 1e9f, fby0 = 1e9f, fbx1 = -1e9f, fby1 = -1e9f;
        for (const MaskShape& mk : masks) {
            if (!mk.shape) continue;
            for (const auto& contours : mk.shape->fillPaths)
                for (const auto& ct : contours)
                    for (int k = 0; k < static_cast<int>(ct.xs.size()); ++k) {
                        float X, Y; mk.matrix.apply(ct.xs[k], ct.ys[k], X, Y);
                        fbx0 = std::min(fbx0, X); fby0 = std::min(fby0, Y);
                        fbx1 = std::max(fbx1, X); fby1 = std::max(fby1, Y);
                    }
        }
        frame->x0 = std::max(0, static_cast<int>(std::floor(fbx0)));
        frame->y0 = std::max(0, static_cast<int>(std::floor(fby0)));
        frame->x1 = std::min(m_W - 1, static_cast<int>(std::ceil(fbx1)));
        frame->y1 = std::min(m_H - 1, static_cast<int>(std::ceil(fby1)));

        const std::size_t npix = static_cast<std::size_t>(m_W) * m_H;
        frame->layer.assign(npix * 4, 0);
        frame->coverage.assign(npix, 0);

        m_buf = frame->layer.data();
        m_masks.push_back(std::move(frame));
    }

    void popMask() override {
        if (m_masks.empty()) return;
        std::unique_ptr<MaskFrame> frame = std::move(m_masks.back());
        m_masks.pop_back();
        m_buf = frame->parent;

        const int bx0 = frame->x0, by0 = frame->y0, bx1 = frame->x1, by1 = frame->y1;
        if (!m_buf || bx0 > bx1 || by0 > by1) return;

        for (const MaskShape& mk : frame->masks)
            if (mk.shape)
                fillMask(mk.shape->fillPaths, mk.matrix, frame->coverage.data(), m_W, m_H);

        const int bw = bx1 - bx0 + 1;
        const std::uint8_t* layer = frame->layer.data();
        parallelBands(by0, by1, [&](int ya, int yb) {
            for (int y = ya; y <= yb; ++y) {
                std::size_t p = static_cast<std::size_t>(y) * m_W + bx0;
                for (int x = 0; x < bw; ++x, ++p) {
                    std::uint8_t mv = frame->coverage[p];
                    if (!mv) continue;
                    const std::uint8_t* ls = &layer[p * 4];
                    std::uint8_t* d = &m_buf[p * 4];
                    float sa = (ls[3] / 255.0f) * (mv / 255.0f);
                    if (sa <= 0.0f) continue;
                    float da = d[3] / 255.0f;
                    float outA = sa + da * (1.0f - sa);
                    if (outA <= 0.0f) continue;
                    d[0] = static_cast<std::uint8_t>((ls[0] * sa + d[0] * da * (1.0f - sa)) / outA);
                    d[1] = static_cast<std::uint8_t>((ls[1] * sa + d[1] * da * (1.0f - sa)) / outA);
                    d[2] = static_cast<std::uint8_t>((ls[2] * sa + d[2] * da * (1.0f - sa)) / outA);
                    d[3] = static_cast<std::uint8_t>(outA * 255.0f);
                }
            }
        });
    }

    void beginFilteredLayer(const std::vector<Filter>& filters) override {
        auto frame = std::make_unique<FilterFrame>();
        frame->parent = m_buf;
        frame->filters = &filters;
        // 与拆分前一致：离屏层取自 scratch_pool（只清脏行），避免每帧整屏清零。
        frame->scratch = std::make_unique<ScratchBuf>(
            static_cast<std::size_t>(m_W) * m_H * 4, m_W * 4);
        m_buf = frame->scratch->data();
        m_filters.push_back(std::move(frame));
    }

    void endFilteredLayer() override {
        if (m_filters.empty()) return;
        std::unique_ptr<FilterFrame> frame = std::move(m_filters.back());
        m_filters.pop_back();
        m_buf = frame->parent;
        if (!m_buf) return;
        const std::size_t npix = static_cast<std::size_t>(m_W) * m_H;
        int ry0 = 0, ry1 = -1;
        applyFilters(*frame->filters, frame->scratch->vec(), m_buf, m_W, m_H, npix, &ry0, &ry1);
        frame->scratch->noteRows(ry0, ry1);
    }

private:
    // 构造某个填充样式的 Paint（位图需要帧字典）。样式或几何缺失时返回 false。
    bool fillPaint(const Shape& shape, std::size_t index, const ColorTransform& cx, Paint& p) {
        if (index >= shape.fillStyles.size()) return false;
        if (index >= shape.fillEdges.size() && index >= shape.fillPaths.size()) return false;
        const FillStyle& fs = shape.fillStyles[index];
        p.kind = fs.kind; p.solid = fs.color; p.cx = cx; p.tiled = fs.tiled;
        p.spread = fs.spreadMode; p.interp = fs.interpMode;
        p.winding = shape.usesWinding;
        if (fs.kind == FillKind::LinearGradient || fs.kind == FillKind::RadialGradient ||
            fs.kind == FillKind::FocalGradient) {
            p.grad = fs.gradient;
            // SWF 的 gradientMatrix 是「渐变空间 -> 形状空间」，采样需用其逆。
            Matrix g = fs.gradientMatrix;
            if (!g.invert(p.gmat)) p.gmat = fs.gradientMatrix;
            p.focalX = fs.focalX; p.focalY = fs.focalY;
        } else if (fs.kind == FillKind::Bitmap && m_dict) {
            auto it = m_dict->find(fs.bitmapId);
            if (it != m_dict->end() && it->second && it->second->bitmap) {
                p.bmp = it->second->bitmap.get();
                Matrix b = fs.gradientMatrix;
                if (!b.invert(p.bmat)) p.bmat = fs.gradientMatrix;
            }
        }
        return true;
    }
    // 一批连续填充：按像素累积覆盖率与颜色，最后一次性合成（消除接缝亮线）。
    void drawFillGroup(const Shape& shape, const std::vector<std::size_t>& styles,
                       std::size_t begin, std::size_t end, const Matrix& world,
                       const ColorTransform& cx, BlendMode blend, float alpha) {
        int bx0 = 0, by0 = 0, bx1 = -1, by1 = -1;
        if (!fillGroupBounds(shape, styles, begin, end, world, bx0, by0, bx1, by1)) return;
        // 累积缓冲按线程复用：AVM2 运行时路径每个显示对象新建一个 sink，
        // 把缓冲挂在 sink 上会让每个对象都重新分配一次。
        static thread_local FillAccum accum;
        FillAccum& acc = accum;
        acc.begin(bx0, by0, bx1, by1);
        Matrix Minv;
        world.invert(Minv);
        bool any = false;
        for (std::size_t i = begin; i < end; ++i) {
            Paint p;
            if (!fillPaint(shape, styles[i], cx, p)) continue;
            fillStyleOf(shape, styles[i], world, Minv, p, m_buf, m_W, m_H, alpha, blend, &acc);
            any = true;
        }
        if (any) acc.composite(m_buf, m_W, m_H);
    }
    // 这批填充的设备包围盒（裁剪到画布，留 2px 抗锯齿余量）。
    bool fillGroupBounds(const Shape& shape, const std::vector<std::size_t>& styles,
                         std::size_t begin, std::size_t end, const Matrix& world,
                         int& bx0, int& by0, int& bx1, int& by1) const {
        // 只在**局部坐标**里取 min/max（纯比较，无矩阵变换），最后变换一次四角。
        // 逐边变换会与 fillEdgesWinding 里的变换重复：每帧两遍全部边、每帧上万次
        // 矩阵乘法。旋转/斜切时四角包围盒是真实包围盒的超集，只会多算几个像素，
        // 对正确性无影响（累积缓冲本来还要留 2px 抗锯齿余量）。
        float lx0 = 1e9f, ly0 = 1e9f, lx1 = -1e9f, ly1 = -1e9f;
        for (std::size_t i = begin; i < end; ++i) {
            const std::size_t idx = styles[i];
            if (idx < shape.fillEdges.size() && !shape.fillEdges[idx].empty()) {
                for (const auto& e : shape.fillEdges[idx]) {
                    lx0 = std::min(lx0, std::min(e.x0, e.x1)); ly0 = std::min(ly0, std::min(e.y0, e.y1));
                    lx1 = std::max(lx1, std::max(e.x0, e.x1)); ly1 = std::max(ly1, std::max(e.y0, e.y1));
                }
            } else if (idx < shape.fillPaths.size()) {
                for (const auto& ct : shape.fillPaths[idx])
                    for (std::size_t k = 0; k < ct.xs.size(); ++k) {
                        lx0 = std::min(lx0, ct.xs[k]); ly0 = std::min(ly0, ct.ys[k]);
                        lx1 = std::max(lx1, ct.xs[k]); ly1 = std::max(ly1, ct.ys[k]);
                    }
            }
        }
        if (lx0 > lx1 || ly0 > ly1) return false;
        float fx0 = 1e9f, fy0 = 1e9f, fx1 = -1e9f, fy1 = -1e9f;
        const float cxs[4] = {lx0, lx1, lx0, lx1};
        const float cys[4] = {ly0, ly0, ly1, ly1};
        for (int k = 0; k < 4; ++k) {
            float X, Y;
            world.apply(cxs[k], cys[k], X, Y);
            fx0 = std::min(fx0, X); fy0 = std::min(fy0, Y);
            fx1 = std::max(fx1, X); fy1 = std::max(fy1, Y);
        }
        if (fx0 > fx1 || fy0 > fy1) return false;
        bx0 = std::max(0, static_cast<int>(std::floor(fx0)) - 2);
        by0 = std::max(0, static_cast<int>(std::floor(fy0)) - 2);
        bx1 = std::min(m_W - 1, static_cast<int>(std::ceil(fx1)) + 2);
        by1 = std::min(m_H - 1, static_cast<int>(std::ceil(fy1)) + 2);
        return bx0 <= bx1 && by0 <= by1;
    }

    struct MaskFrame {
        std::uint8_t* parent = nullptr;
        std::vector<MaskShape> masks;
        std::vector<std::uint8_t> layer;
        std::vector<std::uint8_t> coverage;
        int x0 = 0, y0 = 0, x1 = -1, y1 = -1;
    };
    struct FilterFrame {
        std::uint8_t* parent = nullptr;
        const std::vector<Filter>* filters = nullptr;
        std::unique_ptr<ScratchBuf> scratch;
    };

    std::uint8_t* m_buf = nullptr;
    int m_W = 0, m_H = 0;
    const std::map<std::uint16_t, std::shared_ptr<Character>>* m_dict = nullptr;
    std::vector<std::unique_ptr<MaskFrame>> m_masks;
    std::vector<std::unique_ptr<FilterFrame>> m_filters;
};

// 显示列表遍历（定义见下方）。
void renderItemIntoSink(IDisplayListSink& sink, const DisplayItem& item, const Matrix& root,
                        const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                        int frameIndex, float alpha, BlendMode bm,
                        const ColorTransform& inheritedCx);
void renderItemsWithSink(IDisplayListSink& sink, const std::vector<DisplayItem>& items,
                         const Matrix& root,
                         const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                         int frameIndex, float alpha, const ColorTransform& inheritedCx);

// 按 drawOrder 顺序把形状的填充/描边送到 sink（无 drawOrder 时先填充后描边）。
static void drawShapeToSink(IDisplayListSink& sink, const Shape& shape, const Matrix& world,
                            const ColorTransform& cx, float alpha, BlendMode bm) {
    // 形状作为一个整体提交：软件后端据此把多个填充的覆盖率累积后一次合成，
    // GPU 等后端沿用默认的逐样式绘制。
    sink.drawShape(shape, world, cx, bm, alpha);
}

static thread_local bool s_rtClockMode = false;

void renderItemIntoSink(IDisplayListSink& sink, const DisplayItem& item, const Matrix& root,
                        const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                        int frameIndex, float alpha, BlendMode bm,
                        const ColorTransform& inheritedCx) {
    if (item.hasRt && !item.rtVisible) return;      // AVM1 _visible = false
    // 世界矩阵：静态 matrix 或运行时覆盖合成（T(x,y) * R(rot) * S(sx,sy)，单位像素->twips）
    Matrix world;
    if (item.hasRt) {
        double rad = item.rtRotation * 3.141592653589793 / 180.0;
        double ca = std::cos(rad), sa = std::sin(rad);
        Matrix rt;
        rt.sx  = static_cast<float>(item.rtScaleX * ca);
        rt.r0  = static_cast<float>(-item.rtScaleX * sa);
        rt.r1  = static_cast<float>(item.rtScaleY * sa);
        rt.sy  = static_cast<float>(item.rtScaleY * ca);
        rt.tx  = static_cast<float>(item.rtX * 20.0);
        rt.ty  = static_cast<float>(item.rtY * 20.0);
        world = root.post(rt);
        alpha *= static_cast<float>(item.rtAlpha);
    } else {
        world = root.post(item.matrix);
    }
    if (!item.character) return;
    // Flash 语义：对象的 ColorTransform 作用于自身及其整个子树。
    // 本项最终变换 = 祖先累积变换 ∘ 自身变换；子项渲染时以本变换为祖先继续下传。
    const ColorTransform cx = inheritedCx.post(item.cxform);



    if (item.character->kind == Character::Kind::Shape && item.character->shape) {
        drawShapeToSink(sink, *item.character->shape, world, cx, alpha, bm);
    } else if (item.character->kind == Character::Kind::Morph && item.character->morph) {
        // 变形形状：按当前 ratio 插值后渲染
        Shape interp = interpolateMorph(*item.character->morph, item.ratio);
        drawShapeToSink(sink, interp, world, cx, alpha, bm);
    } else if (item.character->kind == Character::Kind::Button && item.character->button) {
        // 按钮：按交互态（0=Up 1=Over 2=Down 3=Hit）选桶；Hit 态不渲染（仅命中区域）
        const auto& bd = *item.character->button;
        const std::vector<DisplayItem>* bucket = &bd.up;
        switch (item.buttonState) {
            case 1: if (!bd.over.empty()) bucket = &bd.over; break;
            case 2: if (!bd.down.empty()) bucket = &bd.down; break;
            case 3: return;                            // Hit 态不绘制
            default: break;
        }
        // 按钮各状态桶的记录在文件中**不保证**按 depth 升序（实测退出本关按钮的 Over 桶
        // 顺序为 1,3,2），若直接按定义顺序绘制，depth 小的图形会覆盖 depth 大的文字，
        // 导致悬停时按钮文字消失。此处与时间轴一致，按 depth 升序渲染。
        std::vector<const DisplayItem*> order;
        order.reserve(bucket->size());
        for (const auto& sub : *bucket) order.push_back(&sub);
        std::stable_sort(order.begin(), order.end(),
                         [](const DisplayItem* a, const DisplayItem* b) { return a->depth < b->depth; });
        for (const auto* sub : order) {
            // BUTTONRECORD2 可以携带 FILTERS（DefineButton2 SWF8+）：
            // swf2.swf 的 play 按钮 150 第 2 条 Over 记录挂 GlowFilter（黄色），
            // 悬停时的"黄边"就是它。与静态路径 (renderItemsWithClip) 一致：
            // 先画进离屏层、应用滤镜、再合成回主缓冲。
            if (!sub->filters.empty()) {
                rperf::Timer tmr(0);
                // 离屏层 -> 应用滤镜 -> 合成回主缓冲（sink 负责层缓冲的生命周期）。
                sink.beginFilteredLayer(sub->filters);
                renderItemIntoSink(sink, *sub, world, dict, frameIndex, alpha, bm, cx);
                sink.endFilteredLayer();
            } else {
                renderItemIntoSink(sink, *sub, world, dict, frameIndex, alpha, bm, cx);
            }
        }
    } else if (item.character->kind == Character::Kind::Sprite) {
        // 精灵：递归渲染其运行态内部帧子树（children 由 Player 每帧同步；支持嵌套精灵、
        // 嵌套按钮与各自的独立播放头/按钮态）。
        const auto& sf = item.character->spriteFrames;
        if (!item.children.empty()) {
            // 用带 clipDepth 处理的渲染器渲染精灵内部帧（支持精灵内遮罩）。
            renderItemsWithSink(sink, item.children, world, dict, frameIndex, alpha, cx);
            return;
        }
        // 回退（children 尚未同步，例如按钮内部的静态子项）：按放置帧对齐即时取帧。
        if (sf.empty()) return;
        int idx;
        if (item.rtFrame >= 0) {
            idx = item.rtFrame % static_cast<int>(sf.size());
        } else if (!item.spInit && !s_rtClockMode) {
            idx = 0;   // 尚未初始化的新精灵：按首帧渲染（下一 tick 由 initTree 接管）
        } else if (item.spStopped && !s_rtClockMode) {
            idx = 0;   // 首帧脚本 stop()：停在内部第 0 帧
        } else {
            idx = frameIndex - item.birthFrame;
            if (idx < 0) idx = 0;
            idx %= static_cast<int>(sf.size());
        }
        // 单帧包装精灵没有本地时间轴：把上层时钟原样下传，否则内嵌的多帧剪辑
        // （swf2.swf 元件3_24→Button198→194→193→177/180 的 "p5" 扫光动画）会把
        // idx=0 当成 frameIndex，永远冻结在第 0 帧。多帧精灵仍按本地帧对齐
        // （内嵌内容的 birthFrame 以本精灵帧号为基准）。
        const int childFrame = sf.size() == 1 ? frameIndex : idx;
        renderItemsWithSink(sink, sf[static_cast<std::size_t>(idx)].items, world, dict, childFrame, alpha, cx);
    } else if (item.character->kind == Character::Kind::Text && item.character->text) {
        // 文本：逐字形按文本矩阵+笔位放置，用字形颜色实心填充字形轮廓
        const TextDef& td = *item.character->text;
        Matrix tm = world.post(td.textMatrix);
        for (const auto& tg : td.glyphs) {
            auto fit = dict.find(tg.fontId);
            if (fit == dict.end() || !fit->second || !fit->second->font) continue;
            const FontGlyphs& fg = *fit->second->font;
            if (tg.glyphIndex >= fg.shapes.size()) continue;
            const auto& gs = fg.shapes[tg.glyphIndex];
            if (!gs) continue;
            float gx, gy; tm.apply(static_cast<float>(tg.x), static_cast<float>(tg.y), gx, gy);

            // 字形坐标单位由字体定义：DefineFont(10) 是 twips（无需缩放），
            // DefineFont2/3 是 EM square（字号 twips / unitsPerEm）。TEXTRECORD 的
            // FontHeight 是本 run 的字号；缺失时没有可依据的缩放，跳过该字形。
            const float gs_ = fg.glyphsInTwips ? 1.0f
                : static_cast<float>(tg.fontHeight) /
                  static_cast<float>(fg.unitsPerEm > 0 ? fg.unitsPerEm : kFontEmSquare);
            if (gs_ <= 0.0f) continue;
            // 字形缩放作用于**整个线性部分**（含旋转/斜切分量 r0/r1），平移则取笔位经
            // 文本矩阵映射后的设备坐标，等价于 tm ∘ T(x,y) ∘ Scale(gs_)。
            Matrix gm = tm; gm.sx *= gs_; gm.sy *= gs_; gm.r0 *= gs_; gm.r1 *= gs_;
            // 字体带 Italic 标志：在字形空间叠加合成斜切（x' = x - k*y，再经文本矩阵）。
            if (fg.italic) gm.r0 = (tm.r0 - kFlashSyntheticItalicShear * tm.sx) * gs_;
            gm.tx = gx; gm.ty = gy;
            snapTextGlyph(fg, gm);
            float gamma = 1.0f, dilate = 0.0f;
            csmCoverage(fg, std::fabs(gm.sy) *
                            static_cast<float>(fg.unitsPerEm > 0 ? fg.unitsPerEm : kFontEmSquare),
                        gamma, dilate);
            sink.drawGlyphHinted(*gs, gm, tg.color, cx, bm, alpha, gamma, dilate);
        }
    } else if (item.character->kind == Character::Kind::EditText && item.character->editText) {
        // 文本框：运行时写入的 text / TextFormat 覆盖 tag 的初始文本与格式。
        // 排版仍走 tag 的文本域（bounds/边距/换行），因此位置与 Flash 一致。
        if (item.hasTextOverride || item.hasTextFormat) {
            EditText et = *item.character->editText;   // 拷贝并替换文本/格式
            if (item.hasTextOverride) et.text = item.textOverride;
            if (item.hasTextFormat) {
                et.color = Color(static_cast<std::uint8_t>((item.tfColor >> 16) & 0xFF),
                                 static_cast<std::uint8_t>((item.tfColor >> 8) & 0xFF),
                                 static_cast<std::uint8_t>(item.tfColor & 0xFF),
                                 static_cast<std::uint8_t>((item.tfColor >> 24) & 0xFF));
                if (item.tfSize > 0) et.fontHeight = static_cast<std::uint16_t>(item.tfSize * 20);
                if (item.tfAlign >= 0) { et.hasLayout = true; et.align = static_cast<std::uint8_t>(item.tfAlign); }
            }
            sink.drawEditText(et, world, alpha);
        } else {
            sink.drawEditText(*item.character->editText, world, alpha);
        }
    } else if (item.character->kind == Character::Kind::Bitmap && item.character->bitmap) {
        sink.drawBitmap(*item.character->bitmap, world, cx, bm, alpha);
    } else if (item.character->kind == Character::Kind::Video && item.character->video) {
        // 视频流：按当前时间轴帧选择已解码帧（frameNum <= frameIndex+1 的最大者；无则首帧）
        const auto& vs = *item.character->video;
        std::shared_ptr<Bitmap> frame;
        auto pit = vs.decoded.upper_bound(static_cast<std::uint16_t>(frameIndex + 1));
        if (pit != vs.decoded.begin()) { --pit; frame = pit->second; }
        else if (!vs.decoded.empty()) frame = vs.decoded.begin()->second;
        if (frame) sink.drawBitmap(*frame, world, cx, bm, alpha);
    }
}

// 软件光栅器入口（保持既有签名）：用 SoftwareSink 执行同一条遍历。
void renderItemInto(const DisplayItem& item, const Matrix& root,
                    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                    std::uint8_t* buf, int W, int H, int frameIndex, float alpha = 1.0f,
                    BlendMode bm = BlendMode::Normal,
                    const ColorTransform& inheritedCx = ColorTransform{}) {
    SoftwareSink sink(buf, W, H);
    sink.beginFrame(W, H, dict);
    renderItemIntoSink(sink, item, root, dict, frameIndex, alpha, bm, inheritedCx);
    sink.endFrame();
}

// ---- 位图滤镜（PlaceObject3 FilterList）----
// over 合成：src 覆盖到 dst
static void compositeOver(const std::uint8_t* src, std::uint8_t* dst, std::size_t npix) {
    for (std::size_t p = 0; p < npix; ++p) {
        const std::uint8_t* s = &src[p * 4]; std::uint8_t* d = &dst[p * 4];
        float sa = s[3] / 255.0f; if (sa <= 0.0f) continue;
        float da = d[3] / 255.0f;
        float outA = sa + da * (1.0f - sa); if (outA <= 0.0f) continue;
        d[0] = static_cast<std::uint8_t>((s[0] * sa + d[0] * da * (1.0f - sa)) / outA);
        d[1] = static_cast<std::uint8_t>((s[1] * sa + d[1] * da * (1.0f - sa)) / outA);
        d[2] = static_cast<std::uint8_t>((s[2] * sa + d[2] * da * (1.0f - sa)) / outA);
        d[3] = static_cast<std::uint8_t>(outA * 255.0f);
    }
}
static void compositeOverRect(const std::uint8_t* src, std::uint8_t* dst, int W,
                              int x0, int y0, int sw, int sh) {
    for (int y = 0; y < sh; ++y) {
        std::size_t p = static_cast<std::size_t>(y0 + y) * W + x0;
        const std::uint8_t* s = src + static_cast<std::size_t>(y) * sw * 4;
        for (int x = 0; x < sw; ++x, ++p, s += 4) {
            float sa = s[3] / 255.0f; if (sa <= 0.0f) continue;
            std::uint8_t* d = &dst[p * 4];
            float da = d[3] / 255.0f;
            float outA = sa + da * (1.0f - sa); if (outA <= 0.0f) continue;
            d[0] = static_cast<std::uint8_t>((s[0] * sa + d[0] * da * (1.0f - sa)) / outA);
            d[1] = static_cast<std::uint8_t>((s[1] * sa + d[1] * da * (1.0f - sa)) / outA);
            d[2] = static_cast<std::uint8_t>((s[2] * sa + d[2] * da * (1.0f - sa)) / outA);
            d[3] = static_cast<std::uint8_t>(outA * 255.0f);
        }
    }
}
// 可分离盒式模糊（RGBA）。
// 用前缀和滑窗代替逐像素内层循环：每个方向 O(W*H)，与原实现逐点取
// [x-r, x+r] 窗口均值（边界按有效样本数取平均）结果完全一致。
// 直通↔预乘转换（规范要点 1：模糊必须在预乘 alpha 空间进行，否则半透明边缘
// 会被透明像素的 RGB=0 拖出暗边/色溢）。
static void premultiplyRGBA(std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        std::uint8_t* d = &p[i * 4];
        const float a = d[3] / 255.0f;
        d[0] = clampU8(static_cast<int>(d[0] * a + 0.5f));
        d[1] = clampU8(static_cast<int>(d[1] * a + 0.5f));
        d[2] = clampU8(static_cast<int>(d[2] * a + 0.5f));
    }
}
static void unpremultiplyRGBA(std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        std::uint8_t* d = &p[i * 4];
        const int a = d[3];
        if (a <= 0) { d[0] = d[1] = d[2] = 0; continue; }
        const float inv = 255.0f / static_cast<float>(a);
        d[0] = clampU8(static_cast<int>(d[0] * inv + 0.5f));
        d[1] = clampU8(static_cast<int>(d[1] * inv + 0.5f));
        d[2] = clampU8(static_cast<int>(d[2] * inv + 0.5f));
    }
}

// 归一化一维高斯核：k̃i=exp(−i²/2σ²)，i∈[−r,r]，r=⌈3σ⌉（覆盖 99.7% 能量），Σk=1。
// σ<0.01 退化为恒等核。归一化保证常数图像卷积后不变（不整体提亮/压暗）。
static std::vector<float> gaussianKernel(float sigma) {
    if (sigma < 0.01f) return std::vector<float>{1.0f};
    const int r = std::max(1, static_cast<int>(std::ceil(3.0f * sigma)));
    std::vector<float> k(static_cast<std::size_t>(2 * r + 1));
    const double inv2s2 = 1.0 / (2.0 * static_cast<double>(sigma) * sigma);
    double sum = 0.0;
    for (int i = -r; i <= r; ++i) {
        const double v = std::exp(-static_cast<double>(i) * i * inv2s2);
        k[static_cast<std::size_t>(i + r)] = static_cast<float>(v);
        sum += v;
    }
    const float in = static_cast<float>(1.0 / sum);
    for (auto& x : k) x *= in;
    return k;
}

// 方案 B GPU 快路尝试：把两趟卷积交给 GPU（严格浮点，逐位复现目标），
// 计时槽 7（gpuBlur）。失败（未初始化/尺寸<阈值/驱动错误）返回 false →
// 调用方执行原 CPU 路径，输出不受影响。
// SWF_GPUBLUR_STAT=1：调用方在 CPU 回退段累计同构直方图（与 GpuBlur 的 bin
// 对齐），用于确定 GPU 有净收益的 min_px 交叉点。
static bool gpublurTry(std::uint8_t* buf, int W, int H,
                       const std::vector<float>& kx, const std::vector<float>& ky,
                       bool plane) {
    rperf::Timer tmr(7);
    return plane ? gpublur::blurPlane(buf, W, H, kx, ky)
                 : gpublur::blurRgba(buf, W, H, kx, ky);
}

// 可分离高斯模糊（RGBA，预乘空间）。sx/sy = 标准差 σ（像素），quality = 逼近迭代次数。
// 规范 §2.2 方差守恒：n 趟 σ/√n 高斯叠加 = 一趟 σ 高斯（高斯卷积可结合、方差相加
// n·(σ²/n)=σ²）。因本实现用**真高斯核**而非盒核，多趟迭代在数学上与单趟 σ 等价，
// 故直接单趟 σ（quality 仅保留语义，不再放大代价）——扫描类滤镜 quality=8 由此快 8×。
// 规范 §2.3/①④：σ 大时先降采样 d 倍、σ 同步缩小、模糊后双线性还原（高斯是低通，
// 软光晕下降采样视觉不可辨），代价约降 d³。边缘采样 clamp（要点 3）。
static void blurBufferCore(std::uint8_t* buf, int W, int H, float sx, float sy, int quality) {
    if (sx < 0.01f && sy < 0.01f) return;
    (void)quality;
    int d = 1;
    const float smax = std::max(sx, sy);
    // 降采样阈值：σ≥4 缩 2 倍、σ≥16 缩 4 倍。实测 σ=10 按钮黄环经 d=2 降/升采样后
    // 径向衰减逐点吻合(389→276→134→53 vs 377→263→125→48)，软光晕视觉无损。
    if (smax >= 16.0f) d = 4; else if (smax >= 4.0f) d = 2;
    // —— 降采样（2×2 盒均值，逐通道）——
    int sw = W, sh = H;
    static thread_local std::vector<std::uint8_t> smallBuf, tmpBuf;
    std::uint8_t* work = buf;
    if (d > 1) {
        sw = std::max(1, W / d); sh = std::max(1, H / d);
        smallBuf.assign(static_cast<std::size_t>(sw) * sh * 4, 0);
        for (int y = 0; y < sh; ++y) {
            for (int x = 0; x < sw; ++x) {
                int acc[4] = {0,0,0,0}, n = 0;
                for (int yy = y*d; yy < std::min(H,(y+1)*d); ++yy)
                    for (int xx = x*d; xx < std::min(W,(x+1)*d); ++xx) {
                        const std::uint8_t* s = &buf[(static_cast<std::size_t>(yy)*W+xx)*4];
                        for (int c=0;c<4;++c) acc[c]+=s[c];
                        ++n;
                    }
                std::uint8_t* o = &smallBuf[(static_cast<std::size_t>(y)*sw+x)*4];
                const float in = 1.0f / static_cast<float>(n>0?n:1);
                for (int c=0;c<4;++c) o[c]=clampU8(static_cast<int>(acc[c]*in+0.5f));
            }
        }
        work = smallBuf.data();
    }
    const float sxi = sx / static_cast<float>(d), syi = sy / static_cast<float>(d);
    const std::vector<float> kx = gaussianKernel(sxi);
    const std::vector<float> ky = gaussianKernel(syi);
    const int rx = static_cast<int>(kx.size()) / 2;
    const int ry = static_cast<int>(ky.size()) / 2;
    tmpBuf.assign(static_cast<std::size_t>(sw) * sh * 4, 0);
    std::uint8_t* tmp = tmpBuf.data();
    // 水平/垂直：work -> tmp -> work。
    // 方案 B：GPU 做两趟卷积（A→B→A），成功后 tmp 恒为有效副本、work 即结果；
    // 失败则 tmp 为 work 原样副本，下方 CPU 路径（原样）接管。
    if (gpublurTry(work, sw, sh, kx, ky, false)) {
        std::memcpy(tmp, work, static_cast<std::size_t>(sw) * sh * 4);
    } else {
        // CPU 回退（原样路径）
        // 水平：work -> tmp
        if (rx >= 1) {
            for (int y = 0; y < sh; ++y) {
                const std::uint8_t* row = &work[static_cast<std::size_t>(y) * sw * 4];
                std::uint8_t* o = &tmp[static_cast<std::size_t>(y) * sw * 4];
                for (int x = 0; x < sw; ++x) {
                    float acc[4] = {0,0,0,0};
                    for (int i = -rx; i <= rx; ++i) {
                        const int xx = std::min(sw-1, std::max(0, x+i));
                        const float kv = kx[static_cast<std::size_t>(i+rx)];
                        const std::uint8_t* s = &row[xx*4];
                        for (int c=0;c<4;++c) acc[c]+=s[c]*kv;
                    }
                    for (int c=0;c<4;++c) o[x*4+c]=clampU8(static_cast<int>(acc[c]+0.5f));
                }
            }
        } else {
            std::memcpy(tmp, work, static_cast<std::size_t>(sw)*sh*4);
        }
        // 垂直：tmp -> work
        if (ry >= 1) {
            for (int y = 0; y < sh; ++y) {
                std::uint8_t* o = &work[static_cast<std::size_t>(y) * sw * 4];
                for (int x = 0; x < sw; ++x) {
                    float acc[4] = {0,0,0,0};
                    for (int j = -ry; j <= ry; ++j) {
                        const int yy = std::min(sh-1, std::max(0, y+j));
                        const float kv = ky[static_cast<std::size_t>(j+ry)];
                        const std::uint8_t* s = &tmp[(static_cast<std::size_t>(yy)*sw+x)*4];
                        for (int c=0;c<4;++c) acc[c]+=s[c]*kv;
                    }
                    for (int c=0;c<4;++c) o[x*4+c]=clampU8(static_cast<int>(acc[c]+0.5f));
                }
            }
        } else {
            std::memcpy(work, tmp, static_cast<std::size_t>(sw)*sh*4);
        }
    }
    // —— 升采样（双线性，规范④）——
    if (d > 1) {
        const float fx = static_cast<float>(sw - 1) / static_cast<float>(std::max(1, W - 1));
        const float fy = static_cast<float>(sh - 1) / static_cast<float>(std::max(1, H - 1));
        for (int y = 0; y < H; ++y) {
            const float syv = y * fy; const int y0 = std::min(sh-1, std::max(0, static_cast<int>(syv)));
            const int y1 = std::min(sh-1, y0+1); const float ty = syv - y0;
            for (int x = 0; x < W; ++x) {
                const float sxv = x * fx; const int x0 = std::min(sw-1, std::max(0, static_cast<int>(sxv)));
                const int x1 = std::min(sw-1, x0+1); const float tx = sxv - x0;
                const std::uint8_t* p00=&work[(static_cast<std::size_t>(y0)*sw+x0)*4];
                const std::uint8_t* p10=&work[(static_cast<std::size_t>(y0)*sw+x1)*4];
                const std::uint8_t* p01=&work[(static_cast<std::size_t>(y1)*sw+x0)*4];
                const std::uint8_t* p11=&work[(static_cast<std::size_t>(y1)*sw+x1)*4];
                std::uint8_t* dstd=&buf[(static_cast<std::size_t>(y)*W+x)*4];
                for (int c=0;c<4;++c){
                    const float top=p00[c]+(p10[c]-p00[c])*tx;
                    const float bot=p01[c]+(p11[c]-p01[c])*tx;
                    dstd[c]=clampU8(static_cast<int>(top+(bot-top)*ty+0.5f));
                }
            }
        }
    }
}
// Flash 滤镜模糊语义（据 SPEC-SWF-GLOW-CPU-2026 + 字节 + Flash 截图定案）：
//   blurX/blurY = 视觉扩散半径；映射到标准差 σ = blurX/2（规范 2.1，0.5 系数）。
//   quality/passes = 高斯逼近的迭代次数，方差守恒 σi=σ/√n（规范 2.2），
//                    故总扩散只由 σ 决定，与 n 无关；n 只让核更接近高斯。
//   核截断半径 = 3σ（规范 4），窗口支撑 = 3σ + 偏移。
//   证据：150 按钮 cid=147 GlowFilter = 纯黄(255,255,0)、blurX=blurY=20、
//   strength=2、passes=1 → σ=10、3σ 支撑 30px 的软黄环。
struct BlurShape { float sx = 0, sy = 0; int quality = 1; int extX = 0, extY = 0; };
static BlurShape blurShapeOf(const Filter& f) {
    static const float kScale = [] {
        if (const char* e = std::getenv("SWF_BLUR_SIGMA")) { float v = std::strtof(e, nullptr); if (v > 0.0f) return v; }
        return 0.5f;   // σ = blurX · kScale（规范 2.1：kScale=1/2）
    }();
    static const int kQualityOverride = [] {
        if (const char* e = std::getenv("SWF_BLUR_PASSES")) { int v = std::atoi(e); if (v >= 1) return v; }
        return 0;
    }();
    const int q = kQualityOverride > 0 ? kQualityOverride : std::max(1, static_cast<int>(f.passes));
    const float bx = std::max(0.0f, f.blurX / 20.0f);   // twips -> px（内部约定）
    const float by = std::max(0.0f, f.blurY / 20.0f);
    BlurShape bs;
    bs.quality = q;
    bs.sx = bx * kScale; bs.sy = by * kScale;
    bs.extX = static_cast<int>(std::ceil(3.0f * bs.sx));
    bs.extY = static_cast<int>(std::ceil(3.0f * bs.sy));
    return bs;
}

// 模糊入口：忠实可分离高斯（σ 与 quality 由 blurShapeOf 给出）。
static void blurBuffer(std::uint8_t* buf, int W, int H, float sx, float sy, int quality) {
    if (sx < 0.01f && sy < 0.01f) return;
    rperf::Timer tmr(4);
    blurBufferCore(buf, W, H, sx, sy, quality);
}

// 由 layer 的 alpha 生成投影/辉光（偏移 offx/offy，着色为 c，alpha 乘 strength）
static void buildShadow(const std::uint8_t* layer, std::uint8_t* out, int W, int H,
                        const Color& c, int offx, int offy, float strength) {
    const float ca = c.a / 255.0f;   // 滤镜色 alpha 参与调制
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        const std::uint8_t* s = &layer[(static_cast<std::size_t>(y) * W + x) * 4];
        if (s[3] == 0) continue;
        int dx = x + offx, dy = y + offy;
        if (dx < 0 || dx >= W || dy < 0 || dy >= H) continue;
        std::uint8_t* d = &out[(static_cast<std::size_t>(dy) * W + dx) * 4];
        std::uint8_t na = clampU8(static_cast<int>(s[3] * strength * ca));
        if (na > d[3]) { d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = na; }
    }
}
// —— Glow/DropShadow 快路：二者只依赖源 alpha（输出恒为单色），
// 用单通道平面代替 RGBA，内存流量降约 4 倍（logo 面板每帧数十次模糊的主瓶颈）。
static void buildShadowA(const std::uint8_t* layer, std::uint8_t* plane, int W, int H,
                         int offx, int offy) {
    for (int y = 0; y < H; ++y) {
        const std::uint8_t* s = &layer[static_cast<std::size_t>(y) * W * 4 + 3];
        for (int x = 0; x < W; ++x) {
            std::uint8_t a = s[x * 4];
            if (!a) continue;
            int dx = x + offx, dy = y + offy;
            if (dx < 0 || dx >= W || dy < 0 || dy >= H) continue;
            std::uint8_t* d = &plane[static_cast<std::size_t>(dy) * W + dx];
            if (a > *d) *d = a;   // 仅取(偏移后的)源 alpha；strength 在模糊后施加
        }
    }
}
// 单通道可分离高斯模糊（辉光/投影的 alpha 平面）。语义同 blurBufferCore：
// 真高斯单趟 σ（quality 对方差冗余），σ 大时降采样 d 倍 + 双线性还原。边缘 clamp。
static void blurPlane(std::uint8_t* p, int W, int H, float sx, float sy, int quality) {
    if (sx < 0.01f && sy < 0.01f) return;
    (void)quality;
    rperf::Timer tmr(6);
    int d = 1;
    const float smax = std::max(sx, sy);
    if (smax >= 16.0f) d = 4; else if (smax >= 4.0f) d = 2;
    int sw = W, sh = H;
    static thread_local std::vector<std::uint8_t> smallA, tmpA;
    std::uint8_t* work = p;
    if (d > 1) {
        sw = std::max(1, W / d); sh = std::max(1, H / d);
        smallA.assign(static_cast<std::size_t>(sw) * sh, 0);
        for (int y = 0; y < sh; ++y)
            for (int x = 0; x < sw; ++x) {
                int acc = 0, n = 0;
                for (int yy = y*d; yy < std::min(H,(y+1)*d); ++yy)
                    for (int xx = x*d; xx < std::min(W,(x+1)*d); ++xx) { acc += p[static_cast<std::size_t>(yy)*W+xx]; ++n; }
                smallA[static_cast<std::size_t>(y)*sw+x] = clampU8(static_cast<int>(acc / (n>0?n:1) + 0.5f));
            }
        work = smallA.data();
    }
    const std::vector<float> kx = gaussianKernel(sx / static_cast<float>(d));
    const std::vector<float> ky = gaussianKernel(sy / static_cast<float>(d));
    const int rx = static_cast<int>(kx.size()) / 2;
    const int ry = static_cast<int>(ky.size()) / 2;
    tmpA.assign(static_cast<std::size_t>(sw) * sh, 0);
    if (gpublurTry(work, sw, sh, kx, ky, true)) {
        std::memcpy(tmpA.data(), work, static_cast<std::size_t>(sw) * sh);
    } else {
        // CPU 回退（原样路径）
        if (rx >= 1) {
            for (int y = 0; y < sh; ++y) {
                const std::uint8_t* row = &work[static_cast<std::size_t>(y) * sw];
                std::uint8_t* o = &tmpA[static_cast<std::size_t>(y) * sw];
                for (int x = 0; x < sw; ++x) {
                    float acc = 0.0f;
                    for (int i = -rx; i <= rx; ++i) {
                        const int xx = std::min(sw-1, std::max(0, x+i));
                        acc += row[xx] * kx[static_cast<std::size_t>(i+rx)];
                    }
                    o[x] = clampU8(static_cast<int>(acc + 0.5f));
                }
            }
        } else { std::memcpy(tmpA.data(), work, static_cast<std::size_t>(sw)*sh); }
        if (ry >= 1) {
            for (int y = 0; y < sh; ++y) {
                std::uint8_t* o = &work[static_cast<std::size_t>(y) * sw];
                for (int x = 0; x < sw; ++x) {
                    float acc = 0.0f;
                    for (int j = -ry; j <= ry; ++j) {
                        const int yy = std::min(sh-1, std::max(0, y+j));
                        acc += tmpA[static_cast<std::size_t>(yy)*sw+x] * ky[static_cast<std::size_t>(j+ry)];
                    }
                    o[x] = clampU8(static_cast<int>(acc + 0.5f));
                }
            }
        } else { std::memcpy(work, tmpA.data(), static_cast<std::size_t>(sw)*sh); }
    }
    if (d > 1) {
        const float fx = static_cast<float>(sw-1)/static_cast<float>(std::max(1,W-1));
        const float fy = static_cast<float>(sh-1)/static_cast<float>(std::max(1,H-1));
        for (int y = 0; y < H; ++y) {
            const float syv=y*fy; const int y0=std::min(sh-1,std::max(0,(int)syv)); const int y1=std::min(sh-1,y0+1); const float ty=syv-y0;
            for (int x = 0; x < W; ++x) {
                const float sxv=x*fx; const int x0=std::min(sw-1,std::max(0,(int)sxv)); const int x1=std::min(sw-1,x0+1); const float tx=sxv-x0;
                const float top=work[(size_t)y0*sw+x0]+(work[(size_t)y0*sw+x1]-work[(size_t)y0*sw+x0])*tx;
                const float bot=work[(size_t)y1*sw+x0]+(work[(size_t)y1*sw+x1]-work[(size_t)y1*sw+x0])*tx;
                p[(size_t)y*W+x]=clampU8(static_cast<int>(top+(bot-top)*ty+0.5f));
            }
        }
    }
}
// 单色平面按 alpha 混合进主缓冲（窗口坐标 → 全帧坐标）。
// 规范 ⑤：ag = clamp(平面alpha · strength · colorAlpha, 0, 1)；输出恒色预乘。
static void compositeColorA(const std::uint8_t* plane, const Color& c, float strength,
                            std::uint8_t* buf, int W, int x0, int y0, int sw, int sh) {
    const float ca = c.a / 255.0f;
    for (int y = 0; y < sh; ++y) {
        const std::uint8_t* prow = &plane[static_cast<std::size_t>(y) * sw];
        std::size_t p = static_cast<std::size_t>(y0 + y) * W + x0;
        for (int x = 0; x < sw; ++x, ++p) {
            std::uint8_t sa8 = prow[x];
            if (!sa8) continue;
            std::uint8_t* d = &buf[p * 4];
            float sa = std::min(1.0f, (sa8 / 255.0f) * strength * ca);
            float da = d[3] / 255.0f;
            float outA = sa + da * (1.0f - sa);
            if (outA <= 0.0f) continue;
            d[0] = static_cast<std::uint8_t>((c.r * sa + d[0] * da * (1.0f - sa)) / outA);
            d[1] = static_cast<std::uint8_t>((c.g * sa + d[1] * da * (1.0f - sa)) / outA);
            d[2] = static_cast<std::uint8_t>((c.b * sa + d[2] * da * (1.0f - sa)) / outA);
            d[3] = static_cast<std::uint8_t>(outA * 255.0f);
        }
    }
}
// 颜色矩阵滤镜（4x5）：对 layer 每像素应用矩阵（偏移项以 0..255 计），原位修改。
static void applyColorMatrix(std::vector<std::uint8_t>& layer, const float* m) {
    std::size_t n = layer.size() / 4;
    for (std::size_t p = 0; p < n; ++p) {
        std::uint8_t* d = &layer[p * 4];
        float r = d[0], g = d[1], b = d[2], a = d[3];
        float nr = m[0]*r + m[1]*g + m[2]*b + m[3]*a + m[4]*255.0f;
        float ng = m[5]*r + m[6]*g + m[7]*b + m[8]*a + m[9]*255.0f;
        float nb = m[10]*r+ m[11]*g+ m[12]*b+ m[13]*a+ m[14]*255.0f;
        float na = m[15]*r+ m[16]*g+ m[17]*b+ m[18]*a+ m[19]*255.0f;
        d[0] = clampU8(static_cast<int>(nr)); d[1] = clampU8(static_cast<int>(ng));
        d[2] = clampU8(static_cast<int>(nb)); d[3] = clampU8(static_cast<int>(na));
    }
}
// 卷积滤镜：对 layer 应用 mx×my 核（按除数缩放 + bias），越界按 clamp 或默认色处理。
static void applyConvolution(std::vector<std::uint8_t>& layer, int W, int H, const Filter& f) {
    std::vector<std::uint8_t> src = layer;     // 快照，避免就地累加污染
    int mx = f.convW > 0 ? f.convW : 1, my = f.convH > 0 ? f.convH : 1;
    float div = (f.convDivisor != 0.0f) ? f.convDivisor : 1.0f;
    int cx = mx / 2, cy = my / 2;
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        float sr = 0, sg = 0, sb = 0, sa = 0;
        for (int ky = 0; ky < my; ++ky) for (int kx = 0; kx < mx; ++kx) {
            int sx = x + kx - cx, sy = y + ky - cy;
            float w = f.convMatrix[static_cast<std::size_t>(ky) * mx + kx];
            if (sx < 0 || sx >= W || sy < 0 || sy >= H) {
                if (f.convClamp) { sx = std::max(0, std::min(W - 1, sx)); sy = std::max(0, std::min(H - 1, sy)); }
                else { sr += f.convColor.r * w; sg += f.convColor.g * w; sb += f.convColor.b * w; sa += f.convColor.a * w; continue; }
            }
            const std::uint8_t* q = &src[(static_cast<std::size_t>(sy) * W + sx) * 4];
            sr += q[0] * w; sg += q[1] * w; sb += q[2] * w; sa += q[3] * w;
        }
        std::uint8_t* d = &layer[(static_cast<std::size_t>(y) * W + x) * 4];
        d[0] = clampU8(static_cast<int>(sr / div + f.convBias * 255.0f));
        d[1] = clampU8(static_cast<int>(sg / div + f.convBias * 255.0f));
        d[2] = clampU8(static_cast<int>(sb / div + f.convBias * 255.0f));
        if (f.convPreserveAlpha) d[3] = src[(static_cast<std::size_t>(y) * W + x) * 4 + 3];
        else d[3] = clampU8(static_cast<int>(sa / div + f.convBias * 255.0f));
    }
}
// 按 alpha 强度(0..255) 在渐变色停间插值（ratio 升序：越大越靠内）。近似 Flash 渐变辉光着色。
static Color gradientColorAt(const Filter& f, std::uint8_t intensity) {
    int n = static_cast<int>(f.gradientColors.size());
    if (n == 0) return f.color;
    if (n == 1) return f.gradientColors[0];
    int t = intensity, lo = 0;
    while (lo < n - 1 && f.gradientRatios[lo + 1] <= t) ++lo;
    int hi = std::min(n - 1, lo + 1);
    int r0 = f.gradientRatios[lo], r1 = f.gradientRatios[hi];
    float u = (r1 > r0) ? static_cast<float>(t - r0) / (r1 - r0) : 0.0f;
    const Color& a = f.gradientColors[lo]; const Color& b = f.gradientColors[hi];
    return Color(static_cast<std::uint8_t>(a.r + (b.r - a.r) * u),
                 static_cast<std::uint8_t>(a.g + (b.g - a.g) * u),
                 static_cast<std::uint8_t>(a.b + (b.b - a.b) * u),
                 static_cast<std::uint8_t>(a.a + (b.a - a.a) * u));
}
// 渐变辉光：偏移+着色 layer alpha（按强度查渐变色），输出到 out。
static void buildGradientGlow(const std::uint8_t* layer, std::uint8_t* out, int W, int H,
                              const Filter& f, int offx, int offy) {
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        const std::uint8_t* s = &layer[(static_cast<std::size_t>(y) * W + x) * 4];
        if (s[3] == 0) continue;
        int dx = x + offx, dy = y + offy;
        if (dx < 0 || dx >= W || dy < 0 || dy >= H) continue;
        std::uint8_t* d = &out[(static_cast<std::size_t>(dy) * W + dx) * 4];
        Color c = gradientColorAt(f, s[3]);
        std::uint8_t na = clampU8(static_cast<int>(s[3] * f.strength));
        if (na > d[3]) { d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = na; }
    }
}
// 对离屏 layer 应用滤镜并合成回 buf：Blur 模糊本体；DropShadow/Glow 生成着色模糊阴影衬底。
// 性能：滤镜只在「内容包围盒 ⊕ 滤镜余量」的窗口内运算（复制到小缓冲→处理→回合成）。
// 单位换算修复后真实 blur 值生效，若仍全幅逐滤镜扫描，1280x768 每帧每个滤镜记录
// 都要整幅前缀和（实测播放从 ~15ms/帧 恶化到数百 ms/帧）。
static void applyFilters(const std::vector<Filter>& filters, std::vector<std::uint8_t>& layer,
                         std::uint8_t* buf, int W, int H, std::size_t npix,
                         int* outRowY0, int* outRowY1,
                         std::vector<filtercache::Composite>* capture) {
    // 内发光要画进对象层（合成顺序无法用平面合成操作序列记录），这类对象不走路
    // 径缓存，避免命中缓存时丢掉边缘那一圈。
    for (const auto& f : filters)
        if (f.inner) { capture = nullptr; break; }
    if (filters.empty()) {
        compositeOver(layer.data(), buf, npix);
        if (capture) {   // 无滤镜的调用方（嵌套/静态路径）同样可缓存：整层即输入
            filtercache::Composite c;
            c.op = 0; c.x0 = 0; c.y0 = 0; c.sw = W; c.sh = H;
            c.pix.assign(layer.begin(), layer.end());
            capture->push_back(std::move(c));
        }
        return;
    }
    // 1) 内容包围盒 + 恒色判定（单遍融合）：
    //    先用 u64 alpha 掩码快速定位非空行；再在非空行内逐字解码，一次同时得到
    //    x 范围与非零 alpha 像素的 RGB min/max（供 Blur 恒色快路用），避免多次全扫。
    int cx0, cy0, cx1, cy1;
    int rmin=255,gmin=255,bmin=255,rmax=0,gmax=0,bmax=0; bool anyPix=false;
    // 仅当滤镜列表含 Blur 时才需要 RGB min/max（恒色判定），避免纯 Glow 调用做多余解码。
    bool needRgb = false;
    for (const auto& f : filters) if (f.kind == FilterKind::Blur) { needRgb = true; break; }
    {
    rperf::Timer scanTmr(5);
    cx0 = W; cy0 = H; cx1 = -1; cy1 = -1;
    {
        const std::uint8_t* l = layer.data();
        const std::size_t rowBytes = static_cast<std::size_t>(W) * 4;
        for (int y = 0; y < H; ++y) {
            const std::uint8_t* row = l + static_cast<std::size_t>(y) * rowBytes;
            bool any = false;
            int x = 0;
            for (; x + 1 < W; x += 2) {
                std::uint64_t w;
                std::memcpy(&w, row + static_cast<std::size_t>(x) * 4, 8);
                if (w & 0xFF000000FF000000ull) { any = true; break; }
            }
            if (!any && x < W && row[static_cast<std::size_t>(x) * 4 + 3]) any = true;
            if (any) { if (y < cy0) cy0 = y; cy1 = y; }
        }
        if (cy1 >= cy0) {
            cx0 = W; cx1 = -1;
            for (int y = cy0; y <= cy1; ++y) {
                const std::uint8_t* row = l + static_cast<std::size_t>(y) * rowBytes;
                int x = 0;
                for (; x + 1 < W; x += 2) {
                    std::uint64_t w;
                    std::memcpy(&w, row + static_cast<std::size_t>(x) * 4, 8);
                    if (!(w & 0xFF000000FF000000ull)) continue;
                    if (w & 0x000000FF00000000ull) {
                        if (x < cx0) cx0 = x; if (x > cx1) cx1 = x;
                        if (needRgb) { const std::uint8_t* s = &row[x*4]; anyPix=true;
                            if(s[0]<rmin)rmin=s[0]; if(s[0]>rmax)rmax=s[0];
                            if(s[1]<gmin)gmin=s[1]; if(s[1]>gmax)gmax=s[1];
                            if(s[2]<bmin)bmin=s[2]; if(s[2]>bmax)bmax=s[2]; }
                    }
                    if (w & 0xFF00000000000000ull) {
                        if (x + 1 < cx0) cx0 = x + 1; if (x + 1 > cx1) cx1 = x + 1;
                        if (needRgb) { const std::uint8_t* s = &row[(x+1)*4]; anyPix=true;
                            if(s[0]<rmin)rmin=s[0]; if(s[0]>rmax)rmax=s[0];
                            if(s[1]<gmin)gmin=s[1]; if(s[1]>gmax)gmax=s[1];
                            if(s[2]<bmin)bmin=s[2]; if(s[2]>bmax)bmax=s[2]; }
                    }
                }
                if (x < W && row[static_cast<std::size_t>(x) * 4 + 3]) {
                    if (x < cx0) cx0 = x; if (x > cx1) cx1 = x;
                    if (needRgb) { const std::uint8_t* s = &row[x*4]; anyPix=true;
                        if(s[0]<rmin)rmin=s[0]; if(s[0]>rmax)rmax=s[0];
                        if(s[1]<gmin)gmin=s[1]; if(s[1]>gmax)gmax=s[1];
                        if(s[2]<bmin)bmin=s[2]; if(s[2]>bmax)bmax=s[2]; }
                }
            }
        }
    }
    }   // 包围盒扫描计测作用域
    if (outRowY0) *outRowY0 = (cx1 < 0) ? 0 : cy0;
    if (outRowY1) *outRowY1 = (cx1 < 0) ? -1 : cy1;   // 空内容：无需为下一租约保留任何行
    if (cx1 < 0) return;   // 本体全透明且无输入内容：滤镜输出也必为空
    // Blur 恒色快路：内容区非零 alpha 像素 RGB 恒定时，预乘模糊等价于只模糊 alpha +
    // 常数色（约 4× 提速，数学等价、无视觉差）。
    bool blurUniform = needRgb && anyPix && rmin==rmax && gmin==gmax && bmin==bmax;
    const int ur=rmin, ug=gmin, ub=bmin;
    // 2) 滤镜窗口余量：偏移距离 + 核支撑（passes·r = passes·σ·√(3/passes) = σ·√(3·passes)）+ 2。
    int margin = 2;
    for (const auto& f : filters) {
        const BlurShape bs = blurShapeOf(f);
        int ext = std::max(bs.extX, bs.extY);
        margin = std::max(margin, static_cast<int>(std::fabs(f.distance) / 20.0) + ext + 2);
    }
    const int x0 = std::max(0, cx0 - margin), y0 = std::max(0, cy0 - margin);
    const int x1 = std::min(W - 1, cx1 + margin), y1 = std::min(H - 1, cy1 + margin);
    const int sw = x1 - x0 + 1, sh = y1 - y0 + 1;
    const std::size_t snpix = static_cast<std::size_t>(sw) * sh;
    rperf::g_aux[0] += 1;
    rperf::g_aux[1] += static_cast<double>(snpix);
    if (static_cast<double>(snpix) > rperf::g_aux[2]) rperf::g_aux[2] = static_cast<double>(snpix);
    for (const auto& f : filters) {
        rperf::g_aux[3] += static_cast<double>(snpix) * std::max(1, f.passes) *
                          (std::max(static_cast<int>(f.blurX / 20.0f), static_cast<int>(f.blurY / 20.0f)) * 2 + 1);
        { int ki = static_cast<int>(f.kind); if (ki >= 0 && ki < 8) rperf::g_winKind[ki] += static_cast<double>(snpix); }
        // 半径/passes 分布（诊断大半径多次迭代的成本来源）
        int rxq = static_cast<int>(f.blurX / 20.0f), ryq = static_cast<int>(f.blurY / 20.0f);
        int rq = std::max(rxq, ryq);
        rperf::g_kindPx[6] += static_cast<double>(std::max(1, f.passes));   // Σpasses
        if (static_cast<double>(std::max(1, f.passes)) > rperf::g_kindPx[7]) rperf::g_kindPx[7] = std::max(1, f.passes);  // max
        rperf::g_kindPx[5] += rq;                                            // Σ半径
        if (static_cast<double>(rq) > rperf::g_kindPx[4]) rperf::g_kindPx[4] = rq;  // max半径
    }
    // 3) 小缓冲处理（blur/shadow/composite 全部按窗口尺寸运行，逻辑与全幅一致）。
    //    按递归深度取 thread_local 缓冲（滤镜可嵌套：遮罩内含滤镜），避免每次调用
    //    new/free 三块窗口缓冲；s 逐像素被 memcpy 覆盖，无需清零。
    WinLease win(snpix * 4);
    std::vector<std::uint8_t>& s = *win.s;
    std::vector<std::uint8_t>& glow = *win.glow;
    std::vector<std::uint8_t>& glowA = *win.glowA;
    for (int y = 0; y < sh; ++y)
        std::memcpy(&s[static_cast<std::size_t>(y) * sw * 4],
                    &layer[(static_cast<std::size_t>(y0 + y) * W + x0) * 4],
                    static_cast<std::size_t>(sw) * 4);
    for (const auto& f : filters) {
        if (f.kind == FilterKind::Blur) {
            const BlurShape bs = blurShapeOf(f);
            if (blurUniform) {
                // 恒色：只模糊 alpha 平面，再回填常数色（等价于预乘 4 通道模糊）
                glowA.assign(snpix, 0);
                for (std::size_t i = 0; i < snpix; ++i) glowA[i] = s[i * 4 + 3];
                blurPlane(glowA.data(), sw, sh, bs.sx, bs.sy, bs.quality);
                for (std::size_t i = 0; i < snpix; ++i) {
                    std::uint8_t* d = &s[i * 4];
                    d[0]=ur; d[1]=ug; d[2]=ub; d[3]=glowA[i];
                }
            } else {
                premultiplyRGBA(s.data(), snpix);
                blurBuffer(s.data(), sw, sh, bs.sx, bs.sy, bs.quality);
                unpremultiplyRGBA(s.data(), snpix);
            }
        } else if (f.kind == FilterKind::DropShadow || f.kind == FilterKind::Glow) {
            int offx = 0, offy = 0;
            if (f.kind == FilterKind::DropShadow) {
                double rad = f.angle * 3.141592653589793 / 180.0;
                offx = static_cast<int>(f.distance / 20.0 * std::cos(rad));
                offy = static_cast<int>(f.distance / 20.0 * std::sin(rad));
            }
            const float str = std::max(0.0f, f.strength);   // 规范 ⑤：模糊后再乘 strength·colorAlpha
            const BlurShape bs = blurShapeOf(f);
            if (!f.knockout && !f.inner) {
                // 单通道快路：Glow/DropShadow 输出恒色，只携带 alpha 信息（预乘等价）
                glowA.assign(snpix, 0);
                buildShadowA(s.data(), glowA.data(), sw, sh, offx, offy);   // 仅取(偏移)源 alpha
                blurPlane(glowA.data(), sw, sh, bs.sx, bs.sy, bs.quality);
                compositeColorA(glowA.data(), f.color, str, buf, W, x0, y0, sw, sh);
                if (capture) {
                    filtercache::Composite c;
                    c.op = 1; c.x0 = x0; c.y0 = y0; c.sw = sw; c.sh = sh;
                    c.cr = f.color.r; c.cg = f.color.g; c.cb = f.color.b; c.ca = f.color.a;
                    c.strength = str;
                    c.pix.assign(glowA.begin(), glowA.end());
                    capture->push_back(std::move(c));
                }
            } else {
                glow.assign(snpix * 4, 0);
                buildShadow(s.data(), glow.data(), sw, sh, f.color, offx, offy, str);
                blurBuffer(glow.data(), sw, sh, bs.sx, bs.sy, bs.quality);
                if (f.inner) {
                    // 内发光：只有「本体 alpha − 模糊后 alpha」的边缘内侧会亮，本体内部不受影响。
                    // 之前把整张本体 alpha 当阴影铺满，等于给对象盖了一层实心色
                    // （swf5 答题卡底板的 knockout 内发光被画成了一块深灰板）。
                    for (std::size_t i = 0; i < snpix; ++i) {
                        int v = static_cast<int>(s[i * 4 + 3]) - static_cast<int>(glow[i * 4 + 3]);
                        if (v < 0) v = 0;
                        v = static_cast<int>(v * str);
                        glow[i * 4 + 3] = static_cast<std::uint8_t>(v > 255 ? 255 : v);
                    }
                    // 内发光在对象内部，必须画进对象层，否则最后合成本体时被盖住
                    compositeOverRect(glow.data(), s.data(), sw, 0, 0, sw, sh);
                } else {
                    compositeOverRect(glow.data(), buf, W, x0, y0, sw, sh);   // 外阴影衬底先合成（在对象之后）
                    if (capture) {
                        filtercache::Composite c;
                        c.op = 0; c.x0 = x0; c.y0 = y0; c.sw = sw; c.sh = sh;
                        c.pix.assign(glow.begin(), glow.end());
                        capture->push_back(std::move(c));
                    }
                }
            }
        } else if (f.kind == FilterKind::ColorMatrix) {
            applyColorMatrix(s, f.colorMatrix);       // s 即窗口全尺寸，原位修改
        } else if (f.kind == FilterKind::Convolution) {
            applyConvolution(s, sw, sh, f);           // 同上，原地作用于窗口层
        } else if (f.kind == FilterKind::Bevel) {
            double rad = f.angle * 3.141592653589793 / 180.0;
            int offx = static_cast<int>(f.distance / 20.0 * std::cos(rad));
            int offy = static_cast<int>(f.distance / 20.0 * std::sin(rad));
            float str = std::min(1.0f, std::max(0.0f, f.strength));
            const BlurShape bs = blurShapeOf(f);
            std::vector<std::uint8_t> sh1(snpix * 4, 0), hi(snpix * 4, 0);
            buildShadow(s.data(), sh1.data(), sw, sh, f.color, offx, offy, str);       // 暗侧
            buildShadow(s.data(), hi.data(), sw, sh, f.highlight, -offx, -offy, str);  // 亮侧
            blurBuffer(sh1.data(), sw, sh, bs.sx, bs.sy, bs.quality);
            blurBuffer(hi.data(), sw, sh, bs.sx, bs.sy, bs.quality);
            compositeOverRect(sh1.data(), buf, W, x0, y0, sw, sh);
            compositeOverRect(hi.data(), buf, W, x0, y0, sw, sh);
            if (capture) {
                filtercache::Composite a;
                a.op = 0; a.x0 = x0; a.y0 = y0; a.sw = sw; a.sh = sh;
                a.pix.assign(sh1.begin(), sh1.end());
                capture->push_back(std::move(a));
                filtercache::Composite b;
                b.op = 0; b.x0 = x0; b.y0 = y0; b.sw = sw; b.sh = sh;
                b.pix.assign(hi.begin(), hi.end());
                capture->push_back(std::move(b));
            }
        } else if (f.kind == FilterKind::GradientGlow || f.kind == FilterKind::GradientBevel) {
            double rad = f.angle * 3.141592653589793 / 180.0;
            int offx = static_cast<int>(f.distance / 20.0 * std::cos(rad));
            int offy = static_cast<int>(f.distance / 20.0 * std::sin(rad));
            float str = std::min(1.0f, std::max(0.0f, f.strength));
            const BlurShape bs = blurShapeOf(f);
            std::vector<std::uint8_t> g(snpix * 4, 0);
            buildGradientGlow(s.data(), g.data(), sw, sh, f, offx, offy);
            if (f.kind == FilterKind::GradientBevel) {  // 反向再生成一侧，模拟斜角
                std::vector<std::uint8_t> g2(snpix * 4, 0);
                buildGradientGlow(s.data(), g2.data(), sw, sh, f, -offx, -offy);
                blurBuffer(g2.data(), sw, sh, bs.sx, bs.sy, bs.quality);
                compositeOverRect(g2.data(), buf, W, x0, y0, sw, sh);
                if (capture) {
                    filtercache::Composite g2c;
                    g2c.op = 0; g2c.x0 = x0; g2c.y0 = y0; g2c.sw = sw; g2c.sh = sh;
                    g2c.pix.assign(g2.begin(), g2.end());
                    capture->push_back(std::move(g2c));
                }
            }
            blurBuffer(g.data(), sw, sh, bs.sx, bs.sy, bs.quality);
            compositeOverRect(g.data(), buf, W, x0, y0, sw, sh);
            if (capture) {
                filtercache::Composite gc;
                gc.op = 0; gc.x0 = x0; gc.y0 = y0; gc.sw = sw; gc.sh = sh;
                gc.pix.assign(g.begin(), g.end());
                capture->push_back(std::move(gc));
            }
        }
    }
    // 挖空（knockout）：Flash 中本体像素不参与合成，只留滤镜结果。辉光/斜角/投影的
    // knockout 都是这个语义；此前一律把本体合回去，导致晕染层被一块实心色盖住
    // （swf5 答题卡片的灰色点击底板就是一例：它带 knockout 辉光，Flash 里完全不可见）。
    bool knockout = false;
    for (const auto& f : filters) {
        if ((f.kind == FilterKind::Glow || f.kind == FilterKind::DropShadow ||
             f.kind == FilterKind::Bevel || f.kind == FilterKind::GradientGlow ||
             f.kind == FilterKind::GradientBevel) && f.knockout) {
            knockout = true;
            break;
        }
    }
    if (!knockout) {
        compositeOverRect(s.data(), buf, W, x0, y0, sw, sh);   // 对象本体最后合成
        if (capture) {
            filtercache::Composite c;
            c.op = 0; c.x0 = x0; c.y0 = y0; c.sw = sw; c.sh = sh;
            c.pix.assign(s.begin(), s.end());
            capture->push_back(std::move(c));
        }
    }
}

// 渲染一组显示列表项；遇到 clipDepth 图层时，把其 depth+1..clipDepth 范围内的子项
// 渲染到离屏缓冲，并用该图层形状的填充区域作遮罩合成回主缓冲（实现 SWF 裁剪）。
// 主时间轴与精灵内部时间轴通用（精灵内遮罩由此获得支持）。
void renderItemsWithSink(IDisplayListSink& sink, const std::vector<DisplayItem>& items,
                         const Matrix& root,
                         const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                         int frameIndex, float alpha,
                         const ColorTransform& inheritedCx) {
    int n = static_cast<int>(items.size());
    int i = 0;
    while (i < n) {
        const DisplayItem& it = items[i];
        if (it.clipDepth > 0) {
            // SWF 语义：clipDepth 对象本身仍正常绘制（无填充的“隐形遮罩”自然不画像素），
            // 同时它定义了后续 depth+1..clipDepth 层的裁剪区域。
            if (it.character)
                renderItemIntoSink(sink, it, root, dict, frameIndex, alpha, it.blend, inheritedCx);

            std::vector<std::pair<const Shape*, Matrix>> rawMasks;
            std::vector<std::shared_ptr<Shape>> ownedMasks;
            collectMaskShapes(it.character.get(), Matrix{}, it.ratio, rawMasks, ownedMasks);
            int j = i + 1;
            while (j < n && items[j].depth <= it.clipDepth) ++j;
            if (!rawMasks.empty()) {
                rperf::Timer tmr(3);
                // 遮罩形状的设备空间矩阵 = 遮罩对象世界矩阵 ∘ 形状局部矩阵。
                const Matrix wm = root.post(it.matrix);
                std::vector<MaskShape> masks;
                masks.reserve(rawMasks.size());
                for (const auto& mk : rawMasks)
                    masks.push_back({mk.first, wm.post(mk.second)});

                if (std::getenv("SWF_MASK_DBG")) {
                    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                    for (const auto& mk : masks)
                        for (const auto& group : mk.shape->fillPaths)
                            for (const auto& ct : group)
                                for (int k = 0; k < static_cast<int>(ct.xs.size()); ++k) {
                                    float X, Y; mk.matrix.apply(ct.xs[k], ct.ys[k], X, Y);
                                    x0 = std::min(x0, X); y0 = std::min(y0, Y);
                                    x1 = std::max(x1, X); y1 = std::max(y1, Y);
                                }
                    std::fprintf(stderr, "[mask] frame=%d clipDepth=%d shapes=%zu items=%d bbox=(%.1f,%.1f)-(%.1f,%.1f)\n",
                                 frameIndex, static_cast<int>(it.clipDepth), masks.size(), j - i - 1,
                                 x0, y0, x1, y1);
                }

                sink.pushMask(masks);
                for (int q = i + 1; q < j; ++q)
                    if (items[q].clipDepth == 0 && items[q].character)
                        renderItemIntoSink(sink, items[q], root, dict, frameIndex, alpha,
                                           items[q].blend, inheritedCx);
                sink.popMask();
            }
            i = j;  // 跳过整个裁剪组
        } else {
            if (it.character) {
                if (!it.filters.empty()) {
                    // 带滤镜：先渲染到离屏层，应用滤镜（投影/模糊/辉光），再合成回主缓冲。
                    rperf::Timer tmr(1);
                    sink.beginFilteredLayer(it.filters);
                    renderItemIntoSink(sink, it, root, dict, frameIndex, alpha, it.blend, inheritedCx);
                    sink.endFilteredLayer();
                } else {
                    renderItemIntoSink(sink, it, root, dict, frameIndex, alpha, it.blend, inheritedCx);
                }
            }
            ++i;
        }
    }
}

// 软件光栅器入口（保持既有签名，Player/CLI/AVM2 调用点无需改动）。
void renderItemsWithClip(const std::vector<DisplayItem>& items, const Matrix& root,
                         const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                         std::uint8_t* buf, int W, int H, int frameIndex,
                         std::size_t npix, float alpha,
                         const ColorTransform& inheritedCx) {
    (void)npix;
    SoftwareSink sink(buf, W, H);
    sink.beginFrame(W, H, dict);
    renderItemsWithSink(sink, items, root, dict, frameIndex, alpha, inheritedCx);
    sink.endFrame();
}

// 运行时 TextField 没有显式 font（TextFormat 未给 font 字段）时，沿用其角色
// DefineEditText 声明的字体：Flash 里 new TextField 只有默认字体，而时间轴上
// 已存在的文本字段的初始格式来自 tag，setTextFormat 只覆盖它给出的字段。
static const FontGlyphs* editTextFont(const fvm::DisplayObject& d, const Movie& movie) {
    if (!d.characterId) return nullptr;
    auto it = movie.characters.find(d.characterId);
    if (it == movie.characters.end() || !it->second || !it->second->editText) return nullptr;
    auto fit = movie.characters.find(it->second->editText->fontId);
    if (fit != movie.characters.end() && fit->second && fit->second->font)
        return fit->second->font.get();
    return nullptr;
}

// 同上：tag 的设备字体类名（HasFontClass）。没有嵌入字体时据此回退到系统字体。
static std::string editTextFontClass(const fvm::DisplayObject& d, const Movie& movie) {
    if (!d.characterId) return std::string();
    auto it = movie.characters.find(d.characterId);
    if (it == movie.characters.end() || !it->second || !it->second->editText) return std::string();
    return it->second->editText->fontClass;
}

// 栅格化运行时 TextField（AS3 设置的 .text）。复用已解码的字体字形轮廓，
// 按字符码映射到字形，并以字号缩放（字形设计单位 em=1024）。
static void renderDynamicText(const fvm::DisplayObject& d, const Matrix& world,
                              const Movie& movie, std::uint8_t* buf, int W, int H, float alpha) {
    // AS3 TextField 的字体由 defaultTextFormat.font 指定：按名字找嵌入字体，
    // 找不到就用同名的系统（设备）字体，不再随便取字典里的第一个字体。
    const FontGlyphs* fg = nullptr;
    if (!d.textFont.empty())
        for (const auto& kv : movie.characters)
            if (kv.second && kv.second->font && kv.second->font->name == d.textFont) {
                fg = kv.second->font.get(); break;
            }
    if (!fg) fg = editTextFont(d, movie);
    FontGlyphs deviceFont;
    if (!fg) {
        deviceFont.name = d.textFont.empty() ? editTextFontClass(d, movie) : d.textFont;
        fg = &deviceFont;
    }

    // htmlText：按 run 自带样式逐字绘制（软件光栅路径）。
    if (!d.textRuns.empty()) {
        std::map<std::string, FontGlyphs> deviceFonts;
        auto findFont = [&](const std::string& face) -> const FontGlyphs* {
            if (!face.empty()) {
                const FontGlyphs* best = nullptr;
                for (const auto& kv : movie.characters) {
                    if (!kv.second || !kv.second->font) continue;
                    const std::string& n = kv.second->font->name;
                    if (n == face) return kv.second->font.get();
                    if (best == nullptr && n.find(face) != std::string::npos) best = kv.second->font.get();
                }
                if (best) return best;
            }
            FontGlyphs& df = deviceFonts[face];
            df.name = face;
            return &df;
        };
        struct SCell {
            std::uint32_t code = 0;
            const FontGlyphs* fg = nullptr;
            const Shape* shape = nullptr;
            float adv = 0.0f;
            TextMetrics tm;
            std::uint32_t color = 0;
            bool underline = false;
            int align = 0;
        };
        std::vector<std::vector<SCell>> lines(1);
        for (const auto& run : d.textRuns) {
            const std::string face = run.font.empty() ? d.textFont : run.font;
            const int px = run.size > 0 ? run.size : d.textSize;
            if (px <= 0 || run.text.empty()) continue;
            const FontGlyphs* rfg = findFont(face);
            const TextMetrics rtm = textMetrics(*rfg, static_cast<float>(px) * 20.0f);
            const std::uint32_t rcol = run.hasColor ? run.color : d.textColor;
            std::uint32_t prev = 0;
            for (std::uint32_t ch : utf8Codes(run.text)) {
                if (ch == '\r') continue;
                if (ch == '\n') { lines.emplace_back(); prev = 0; continue; }
                int gi = -1;
                const Shape* gs = nullptr;
                auto it = rfg->codeToGlyph.find(static_cast<int>(ch));
                if (it != rfg->codeToGlyph.end() && it->second >= 0 &&
                    it->second < static_cast<int>(rfg->shapes.size())) {
                    gi = it->second;
                    gs = rfg->shapes[static_cast<std::size_t>(gi)].get();
                }
                float deviceAdv = 0.0f;
#ifdef _WIN32
                if (!gs) deviceAdv = deviceGlyph(rfg->name, ch, run.italic, run.bold).advanceEm;
#endif
                SCell c;
                c.code = ch; c.fg = rfg; c.shape = gs;
                c.adv = glyphAdvanceTwips(*rfg, gi, gs, deviceAdv, rtm) +
                        kerningUnits(*rfg, prev, ch) * rtm.scale;
                c.tm = rtm; c.color = rcol; c.underline = run.underline; c.align = run.align;
                lines.back().push_back(c);
                prev = ch;
            }
        }
        float blockW = 0.0f;
        for (const auto& ln : lines) {
            float w = 0.0f;
            for (const auto& c : ln) w += c.adv;
            blockW = std::max(blockW, w);
        }
        float lineTop = 0.0f;
        for (const auto& ln : lines) {
            if (ln.empty()) { lineTop += 20.0f; continue; }
            int align = 0;
            for (const auto& c : ln) if (c.align >= 0) { align = c.align; break; }
            float lineW = 0.0f, ascent = 0.0f, lineH = 0.0f;
            for (const auto& c : ln) {
                lineW += c.adv;
                ascent = std::max(ascent, c.tm.ascent);
                lineH = std::max(lineH, c.tm.lineH);
            }
            float penX = align == 1 ? blockW - lineW : (align == 2 ? (blockW - lineW) * 0.5f : 0.0f);
            for (const auto& c : ln) {
                Paint cp;
                cp.kind = FillKind::Solid;
                cp.solid = Color(static_cast<std::uint8_t>((c.color >> 16) & 0xFF),
                                 static_cast<std::uint8_t>((c.color >> 8) & 0xFF),
                                 static_cast<std::uint8_t>(c.color & 0xFF));
                const float gsScale = c.shape ? c.tm.scale : c.tm.deviceScale;
                Matrix ms; ms.sx = gsScale; ms.sy = gsScale;
                Matrix mt; mt.tx = penX; mt.ty = lineTop + ascent;
                Matrix gm = world.post(ms).post(mt);
                snapTextGlyph(*c.fg, gm);   // 运行时 TextField 同样按字体对齐区做 grid-fit
                // CSMTextSettings 的 Thickness/Sharpness 覆盖率整形（与 tag 级文本同一套）。
                float gamma = 1.0f, dilate = 0.0f;
                csmCoverage(*c.fg, std::fabs(gm.sy) *
                                static_cast<float>(c.fg->unitsPerEm > 0 ? c.fg->unitsPerEm : kFontEmSquare),
                            gamma, dilate);
                if (c.shape) {
                    fillTextShape(*c.shape, gm, cp, buf, W, H, alpha, BlendMode::Normal, gamma, dilate);
#ifdef _WIN32
                } else if (c.code != ' ') {
                    const auto& dg = deviceGlyph(c.fg->name, c.code, c.fg->italic, c.fg->bold);
                    if (dg.found) fillTextContours(dg.contours, gm, cp, buf, W, H, alpha, gamma, dilate);
#endif
                }
                if (c.underline) {
                    Matrix ums; ums.tx = penX; ums.ty = lineTop + ascent + 2.0f;
                    Matrix ugm = world.post(ums);
                    Matrix uinv; ugm.invert(uinv);
                    Contour uct;
                    uct.xs = { 0.0f, c.adv, c.adv, 0.0f };
                    uct.ys = { 0.0f, 0.0f, 20.0f, 20.0f };
                    std::vector<Contour> uq{ uct };
                    fillContours(uq, ugm, uinv, cp, buf, W, H, alpha, BlendMode::Normal);
                }
                penX += c.adv;
            }
            lineTop += lineH;
        }
        return;
    }

    const float fontHeight = static_cast<float>(d.textSize) * 20.0f;   // px -> twips
    if (fontHeight <= 0.0f || d.textData.empty()) return;

    const TextMetrics tm = textMetrics(*fg, fontHeight);
    Color col(static_cast<std::uint8_t>((d.textColor >> 16) & 0xFF),
              static_cast<std::uint8_t>((d.textColor >> 8) & 0xFF),
              static_cast<std::uint8_t>(d.textColor & 0xFF),
              static_cast<std::uint8_t>((d.textColor >> 24) & 0xFF));
    Paint p; p.kind = FillKind::Solid; p.solid = col;
    // 先切行并测量每字前进量，再按 TextFormat 的 align 在文本域宽度内定位整行。
    // Flash 的文本域宽度来自 TextField.width（px）；未设置时退化为内容宽度。
    struct PChar { std::uint32_t code; const Shape* gs; float adv; };
    std::vector<std::vector<PChar>> lines(1);
    float fieldW = static_cast<float>(d.textFieldW) * 20.0f;
    {
        std::uint32_t prev = 0;
        for (std::uint32_t ch : utf8Codes(d.textData)) {
            if (ch == '\r') continue;
            if (ch == '\n') { lines.emplace_back(); prev = 0; continue; }
            int gi = -1;
            const Shape* gs = nullptr;
            auto it = fg->codeToGlyph.find(static_cast<int>(ch));
            if (it != fg->codeToGlyph.end() && it->second >= 0 &&
                it->second < static_cast<int>(fg->shapes.size())) {
                gi = it->second;
                gs = fg->shapes[static_cast<std::size_t>(gi)].get();
            }
            float deviceAdv = 0.0f;
#ifdef _WIN32
            if (!gs) deviceAdv = deviceGlyph(fg->name, ch, fg->italic, fg->bold).advanceEm;
#endif
            // 嵌入字体若没有该 CJK 字形（中文本地化文本常按字符子集嵌入，缺失时为
            // 占位 .notdef 方框），Flash 回退到系统（设备）字体：按 same-family 的
            // GDI 轮廓渲染，而不是画出方框/豆腐块。
            if (gs && ch >= 0x2E80u) gs = nullptr;
            const float adv = glyphAdvanceTwips(*fg, gi, gs, deviceAdv, tm) +
                              kerningUnits(*fg, prev, ch) * tm.scale;
            lines.back().push_back({ ch, gs, adv });
            prev = ch;
        }
    }
    float blockW = 0.0f;
    for (const auto& ln : lines) {
        float w = 0.0f;
        for (const auto& c : ln) w += c.adv;
        blockW = std::max(blockW, w);
    }
    if (fieldW <= 0.0f) fieldW = blockW;   // 未设置域宽：按内容宽度排版，对齐无位移
    const float marginL = static_cast<float>(d.textLeftMargin) * 20.0f;
    const float marginR = static_cast<float>(d.textRightMargin) * 20.0f;
    float availW = fieldW - marginL - marginR;
    if (availW < 0.0f) availW = 0.0f;
    const int align = d.textAlign;
    float penY = 0.0f;
    for (const auto& ln : lines) {
        float lineW = 0.0f;
        for (const auto& c : ln) lineW += c.adv;
        float penX = marginL;
        if (align == 1) penX += availW - lineW;
        else if (align == 2) penX += (availW - lineW) * 0.5f;
        for (const auto& c : ln) {
            const float gsScale = c.gs ? tm.scale : tm.deviceScale;
            Matrix ms; ms.sx = gsScale; ms.sy = gsScale;
            Matrix mt; mt.tx = penX; mt.ty = penY + tm.ascent;
            Matrix gm = world.post(ms).post(mt);
            snapTextGlyph(*fg, gm);     // 运行时 TextField 同样按字体对齐区做 grid-fit
            // CSMTextSettings 的 Thickness/Sharpness 覆盖率整形（与 tag 级文本同一套）。
            float gamma = 1.0f, dilate = 0.0f;
            csmCoverage(*fg, std::fabs(gm.sy) *
                            static_cast<float>(fg->unitsPerEm > 0 ? fg->unitsPerEm : kFontEmSquare),
                        gamma, dilate);
            if (c.gs) {
                fillTextShape(*c.gs, gm, p, buf, W, H, alpha, BlendMode::Normal, gamma, dilate);
#ifdef _WIN32
            } else {
                const auto& dg = deviceGlyph(fg->name, c.code, fg->italic, fg->bold);
                if (dg.found) fillTextContours(dg.contours, gm, p, buf, W, H, alpha, gamma, dilate);
#endif
            }
            penX += c.adv;
        }
        penY += tm.lineH;
    }
}

// 对象局部变换（parent twips -> parent twips）：显示树渲染与裁剪组共用。
static Matrix displayLocalMatrix(const fvm::DisplayObject& d) {
    Matrix Lt;
    if (d.hasFull) {
        Lt.sx = static_cast<float>(d.fullA);
        Lt.r0 = static_cast<float>(d.fullB);
        Lt.r1 = static_cast<float>(d.fullC);
        Lt.sy = static_cast<float>(d.fullD);
    } else {
        double rad = d.rotation * 3.141592653589793 / 180.0;
        double ca = std::cos(rad), sa = std::sin(rad);
        Lt.sx  = static_cast<float>(d.scaleX * ca);
        Lt.r0  = static_cast<float>(-d.scaleX * sa);
        Lt.r1  = static_cast<float>(d.scaleY * sa);
        Lt.sy  = static_cast<float>(d.scaleY * ca);
    }
    Lt.tx = static_cast<float>(d.x * 20.0);
    Lt.ty = static_cast<float>(d.y * 20.0);
    return Lt;
}

void renderDisplayObject(const std::shared_ptr<fvm::DisplayObject>& d, const Matrix& parent,
                         const Movie& movie, std::uint8_t* buf, int W, int H,
                         int frameIndex, float alpha, const ColorTransform& inheritedCx);


// AVM2 运行时子显示列表：按 depth 顺序绘制，并对 clipDepth 组做与静态
// renderItemsWithClip 相同的遮罩合成。品牌门户页的标语渐变色带就是靠
// 白色文字轮廓遮罩裁成彩色字形，缺了这步会溢出成一整条矩形色块。
static void renderRuntimeChildren(const std::vector<std::shared_ptr<fvm::DisplayObject>>& children,
                                  const Matrix& parent, const Movie& movie,
                                  std::uint8_t* buf, int W, int H, int frameIndex,
                                  float alpha, const ColorTransform& cx) {
    const int n = static_cast<int>(children.size());
    const std::size_t npix = static_cast<std::size_t>(W) * H;
    int i = 0;
    while (i < n) {
        const auto& c = children[static_cast<std::size_t>(i)];
        if (c && c->clipDepth > 0) {
            int j = i + 1;
            while (j < n && children[static_cast<std::size_t>(j)] &&
                   children[static_cast<std::size_t>(j)]->depth >= 0 &&
                   children[static_cast<std::size_t>(j)]->depth <= c->clipDepth) ++j;
            std::vector<std::pair<const Shape*, Matrix>> maskShapes;
            std::vector<std::shared_ptr<Shape>> ownedMasks;
            if (c->characterId) {
                auto mi = movie.characters.find(c->characterId);
                if (mi != movie.characters.end())
                    collectMaskShapes(mi->second.get(), Matrix{}, c->ratio,
                                      maskShapes, ownedMasks);
            }
            if (maskShapes.empty() || j == i + 1) {
                // 遮罩不可用：保持旧行为（遮罩层本身不绘制，组内对象直接画）
                for (int q = i + 1; q < j; ++q)
                    renderDisplayObject(children[static_cast<std::size_t>(q)], parent, movie,
                                        buf, W, H, frameIndex, alpha, cx);
                i = j;
                continue;
            }
            Matrix wm = parent.post(displayLocalMatrix(*c));
            float fbx0 = 1e9f, fby0 = 1e9f, fbx1 = -1e9f, fby1 = -1e9f;
            for (const auto& mk : maskShapes) {
                Matrix mm = wm.post(mk.second);
                for (const auto& contours : mk.first->fillPaths)
                    for (const auto& ct : contours)
                        for (int k = 0; k < static_cast<int>(ct.xs.size()); ++k) {
                            float X, Y; mm.apply(ct.xs[k], ct.ys[k], X, Y);
                            fbx0 = std::min(fbx0, X); fby0 = std::min(fby0, Y);
                            fbx1 = std::max(fbx1, X); fby1 = std::max(fby1, Y);
                        }
            }
            int bx0 = std::max(0, static_cast<int>(std::floor(fbx0)));
            int by0 = std::max(0, static_cast<int>(std::floor(fby0)));
            int bx1 = std::min(W - 1, static_cast<int>(std::ceil(fbx1)));
            int by1 = std::min(H - 1, static_cast<int>(std::ceil(fby1)));
            if (bx0 <= bx1 && by0 <= by1) {
                // 与静态遮罩路径一致：离屏层只清包围盒，合成按行带并行。
                // 整幅 4MB 零初始化 + 串行逐像素合成是运行时遮罩的主要开销。
                std::vector<std::uint8_t> mask(npix, 0);
                std::unique_ptr<std::uint8_t[]> layerBuf(new std::uint8_t[npix * 4]);
                std::uint8_t* layer = layerBuf.get();
                const int bw = bx1 - bx0 + 1;
                for (int y = by0; y <= by1; ++y)
                    std::memset(layer + (static_cast<std::size_t>(y) * W + bx0) * 4, 0,
                                static_cast<std::size_t>(bw) * 4);
                for (const auto& mk : maskShapes)
                    fillMask(mk.first->fillPaths, wm.post(mk.second), mask.data(), W, H);
                for (int q = i + 1; q < j; ++q) {
                    const auto& g = children[static_cast<std::size_t>(q)];
                    if (!g || g->clipDepth > 0) continue;
                    renderDisplayObject(g, parent, movie, layer, W, H,
                                        frameIndex, alpha, cx);
                }
                parallelBands(by0, by1, [&](int ya, int yb) {
                    for (int y = ya; y <= yb; ++y) {
                        std::size_t p = static_cast<std::size_t>(y) * W + bx0;
                        for (int x = 0; x < bw; ++x, ++p) {
                            std::uint8_t mv = mask[p];
                            if (!mv) continue;
                            const std::uint8_t* s = &layer[p * 4];
                            std::uint8_t* d = &buf[p * 4];
                            float sa = (s[3] / 255.0f) * (mv / 255.0f);
                            if (sa <= 0.0f) continue;
                            float da = d[3] / 255.0f;
                            float outA = sa + da * (1.0f - sa);
                            if (outA <= 0.0f) continue;
                            d[0] = static_cast<std::uint8_t>((s[0] * sa + d[0] * da * (1.0f - sa)) / outA);
                            d[1] = static_cast<std::uint8_t>((s[1] * sa + d[1] * da * (1.0f - sa)) / outA);
                            d[2] = static_cast<std::uint8_t>((s[2] * sa + d[2] * da * (1.0f - sa)) / outA);
                            d[3] = static_cast<std::uint8_t>(outA * 255.0f);
                        }
                    }
                });
            }
            i = j;
        } else {
            renderDisplayObject(c, parent, movie, buf, W, H, frameIndex, alpha, cx);
            ++i;
        }
    }
}

// 纯黑 alpha 渐变（色停 RGB 全为 0、仅靠 alpha 交替）是 SWF 常见的遮罩/闪光层：
// Flash 用它定义透明度，而不是可见的黑色。把它当普通渐变绘制会铺出实心黑条
// （品牌门户页标语处的黑块即由此产生），按遮罩语义跳过该对象。
static bool isAlphaMaskShape(const fvm::DisplayObject& d, const Movie& movie) {
    if (!d.characterId) return false;
    auto it = movie.characters.find(d.characterId);
    if (it == movie.characters.end() || !it->second) return false;
    // 普通形状与变形形状都可能是纯黑 alpha 遮罩层；Morph 用起始段样式判定
    // （门户页的闪光扫过层就是 DefineMorphShape 版本，终止段解码后才会画出）。
    const Shape* shp = nullptr;
    if (it->second->kind == Character::Kind::Shape && it->second->shape)
        shp = it->second->shape.get();
    else if (it->second->kind == Character::Kind::Morph && it->second->morph &&
             it->second->morph->start)
        shp = it->second->morph->start.get();
    if (!shp) return false;
    const auto& styles = shp->fillStyles;
    if (styles.empty()) return false;
    bool allBlack = true, hasTransparent = false;
    for (const auto& fs : styles) {
        if (fs.kind != FillKind::LinearGradient && fs.kind != FillKind::RadialGradient &&
            fs.kind != FillKind::FocalGradient) return false;
        if (fs.gradient.empty()) return false;
        for (const auto& gs : fs.gradient) {
            if (gs.color.r || gs.color.g || gs.color.b) allBlack = false;
            if (gs.color.a < 255) hasTransparent = true;
        }
    }
    return allBlack && hasTransparent;
}

// ---- AS3 Graphics 绘制命令回放（此前 VM 端整组方法为 no-op，动态绘制画不出来）----
// 命令坐标是对象局部像素；world 把"局部 twips"映射到设备像素（与角色渲染一致），
// 故局部像素先乘 20 转 twips 再进矩阵。填充用非零环绕（与 Flash UsesFillWindingRule
// 语义一致，子路径方向自然表达并集/洞）；描边按段生成垂直四边形（无 join/cap，最小可用）。
static void renderGraphicsInto(const fvm::DisplayObject& d, const Matrix& world,
                               std::uint8_t* buf, int W, int H,
                               float alphaMul, BlendMode bm) {
    if (!d.graphics || d.graphics->empty()) return;
    Matrix Minv;
    world.invert(Minv);
    auto toTw = [](double v) { return static_cast<float>(v * 20.0); };

    std::vector<FillEdge> group;                 // 当前填充组的全部有向边（多子路径共存）
    std::vector<std::pair<float, float>> cur;    // 进行中的子路径（局部 twips）
    bool fillOn = false;
    float fillAlpha = 1.0f;
    Paint fillPaint; fillPaint.kind = FillKind::Solid; fillPaint.winding = true;
    float strokeW = 0.0f;                        // 局部 twips；<=0/NaN = 无描边
    float strokeAlpha = 1.0f;
    Paint strokePaint; strokePaint.kind = FillKind::Solid; strokePaint.winding = true;

    auto setPaint = [](Paint& p, std::uint32_t argb) {
        p.solid = Color(static_cast<std::uint8_t>((argb >> 16) & 0xFF),
                        static_cast<std::uint8_t>((argb >> 8) & 0xFF),
                        static_cast<std::uint8_t>(argb & 0xFF),
                        static_cast<std::uint8_t>(argb >> 24));
    };
    auto closeSubpath = [&]() {
        if (cur.size() >= 3) {
            const std::size_t n = cur.size();
            for (std::size_t i = 0; i < n; ++i) {
                const auto& a = cur[i];
                const auto& b = cur[(i + 1) % n];
                group.push_back({a.first, a.second, b.first, b.second, 1});
            }
        }
        cur.clear();
    };
    auto flushFill = [&]() {
        closeSubpath();
        if (fillOn && !group.empty())
            fillEdgesWinding(group, world, Minv, fillPaint, buf, W, H,
                             alphaMul * fillAlpha, bm);
        group.clear();
        fillOn = false;
    };
    auto strokeSeg = [&](float x0, float y0, float x1, float y1) {
        if (!(strokeW > 0.0f)) return;
        const float dx = x1 - x0, dy = y1 - y0;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len <= 1e-6f) return;
        const float nx = -dy / len * strokeW * 0.5f, ny = dx / len * strokeW * 0.5f;
        const float px[4] = {x0 + nx, y0 + ny, x1 + nx, y1 + ny};
        const float py[4] = {y0 + ny, y1 + ny, y1 - ny, y0 - ny};
        std::vector<FillEdge> quad;
        quad.reserve(4);
        for (int i = 0; i < 4; ++i) {
            const int j = (i + 1) & 3;
            quad.push_back({px[i], py[i], px[j], py[j], 1});
        }
        fillEdgesWinding(quad, world, Minv, strokePaint, buf, W, H,
                         alphaMul * strokeAlpha, bm);
    };
    auto lineToPt = [&](float x, float y) {
        if (cur.empty()) { cur.emplace_back(x, y); return; }
        const auto p = cur.back();
        if (strokeW > 0.0f) strokeSeg(p.first, p.second, x, y);
        cur.emplace_back(x, y);
    };
    auto addLoop = [&](const std::vector<std::pair<float, float>>& pts) {
        if (pts.size() < 3) return;
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const auto& a = pts[i];
            const auto& b = pts[(i + 1) % pts.size()];
            group.push_back({a.first, a.second, b.first, b.second, 1});
        }
    };
    auto ellipseLoop = [&](float cx, float cy, float rx, float ry) {
        if (rx <= 0 || ry <= 0) return;
        std::vector<std::pair<float, float>> pts;
        pts.reserve(40);
        const int N = 40;
        for (int i = 0; i < N; ++i) {
            const float ang = static_cast<float>(i) * 6.28318530718f / N;
            pts.emplace_back(cx + std::cos(ang) * rx, cy + std::sin(ang) * ry);
        }
        addLoop(pts);
    };

    for (const auto& cmd : *d.graphics) {
        switch (cmd.op) {
            case fvm::GraphicsCmd::Op::BeginFill:
                closeSubpath();
                group.clear();
                fillOn = true;
                setPaint(fillPaint, cmd.color);
                fillAlpha = static_cast<float>(cmd.color >> 24) / 255.0f;
                break;
            case fvm::GraphicsCmd::Op::EndFill:
                flushFill();
                break;
            case fvm::GraphicsCmd::Op::LineStyle:
                strokeW = (cmd.a == cmd.a && cmd.a > 0.0) ? toTw(cmd.a) : 0.0f;
                setPaint(strokePaint, cmd.color);
                strokeAlpha = static_cast<float>(cmd.color >> 24) / 255.0f;
                break;
            case fvm::GraphicsCmd::Op::MoveTo:
                closeSubpath();
                cur.emplace_back(toTw(cmd.x), toTw(cmd.y));
                break;
            case fvm::GraphicsCmd::Op::LineTo:
                lineToPt(toTw(cmd.x), toTw(cmd.y));
                break;
            case fvm::GraphicsCmd::Op::CurveTo: {
                float x0 = 0, y0 = 0;
                if (!cur.empty()) { x0 = cur.back().first; y0 = cur.back().second; }
                const int N = 12;
                for (int i = 1; i <= N; ++i) {
                    const float t = static_cast<float>(i) / N;
                    const float u = 1.0f - t;
                    lineToPt(u * u * x0 + 2 * u * t * toTw(cmd.cx) + t * t * toTw(cmd.x),
                             u * u * y0 + 2 * u * t * toTw(cmd.cy) + t * t * toTw(cmd.y));
                }
                break;
            }
            case fvm::GraphicsCmd::Op::Rect: {
                closeSubpath();
                const float x = toTw(cmd.x), y = toTw(cmd.y);
                const float x1 = toTw(cmd.x + cmd.w), y1 = toTw(cmd.y + cmd.h);
                addLoop({{x, y}, {x1, y}, {x1, y1}, {x, y1}});
                break;
            }
            case fvm::GraphicsCmd::Op::RoundRect: {
                closeSubpath();
                const float x = toTw(cmd.x), y = toTw(cmd.y);
                const float x1 = toTw(cmd.x + cmd.w), y1 = toTw(cmd.y + cmd.h);
                const float r = toTw(cmd.r);
                const float rx = std::min(r, (x1 - x) * 0.5f), ry = std::min(r, (y1 - y) * 0.5f);
                if (rx <= 0 || ry <= 0) {
                    addLoop({{x, y}, {x1, y}, {x1, y1}, {x, y1}});
                    break;
                }
                std::vector<std::pair<float, float>> pts;
                auto arc = [&](float acx, float acy, float a0, float a1) {
                    const int N = 8;
                    for (int i = 0; i <= N; ++i) {
                        const float ang = a0 + (a1 - a0) * i / N;
                        pts.emplace_back(acx + std::cos(ang) * rx, acy + std::sin(ang) * ry);
                    }
                };
                arc(x1 - rx, y + ry, -1.57079632679f, 0.0f);
                arc(x1 - rx, y1 - ry, 0.0f, 1.57079632679f);
                arc(x + rx, y1 - ry, 1.57079632679f, 3.14159265359f);
                arc(x + rx, y + ry, 3.14159265359f, 4.71238898038f);
                addLoop(pts);
                break;
            }
            case fvm::GraphicsCmd::Op::Circle:
                closeSubpath();
                ellipseLoop(toTw(cmd.x), toTw(cmd.y), toTw(cmd.r), toTw(cmd.r));
                break;
            case fvm::GraphicsCmd::Op::Ellipse:
                closeSubpath();
                ellipseLoop(toTw(cmd.x + cmd.w * 0.5), toTw(cmd.y + cmd.h * 0.5),
                            toTw(cmd.w * 0.5), toTw(cmd.h * 0.5));
                break;
        }
    }
    flushFill();   // 命令流结束仍在填充中：Flash 语义会隐式提交
}

// 临时诊断：当前 renderFrameWithItems 调用序号（按输出帧计）。
static int g_dbgRenderCall = 0;

// ---- SWF_OBJ_PROF=1：按 characterId 累计渲染耗时（含子树，inclusive）----
// 用途：定位整帧 65ms 里哪些显示对象最贵。minDepth 越小表示该角色出现得越靠近
// 舞台根；同 cid 的嵌套调用会重复计入父侧，读榜时结合 minDepth 判断归属。
namespace objprof {
struct Ent { double us = 0; long long n = 0; int minDepth = 1 << 30; };
std::unordered_map<std::uint32_t, Ent> g_byCid;
double g_totalUs = 0;
long long g_frames = 0;
const bool* enabled() {
    static bool e = std::getenv("SWF_OBJ_PROF") != nullptr;
    return &e;
}
void report() {
    if (!*enabled()) return;
    std::fprintf(stderr, "[objprof] frames=%lld totalAvg=%.2fms/frame\n",
                 g_frames, g_totalUs / 1000.0 / (g_frames > 0 ? g_frames : 1));
    std::vector<std::pair<std::uint32_t, const Ent*>> v;
    for (const auto& kv : g_byCid) v.emplace_back(kv.first, &kv.second);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second->us > b.second->us; });
    for (std::size_t i = 0; i < v.size() && i < 40; ++i) {
        const auto& e = *v[i].second;
        std::fprintf(stderr, "[objprof] cid=%-5u minDepth=%-3d us=%9.0f avgPerCall=%.1fus n=%lld\n",
                     v[i].first, e.minDepth, e.us, e.us / (e.n > 0 ? e.n : 1), e.n);
    }
}
    // 分段版：到达 SWF_OBJ_PROF_SECS 指定的帧号（逗号分隔）时输出该段 top 榜并清零。
    // 用于定位"哪一段游戏的哪棵子树"最贵——整段求和会掩盖场景切换的差异。
    const std::unordered_set<int>* secMarkers() {
        static const std::unordered_set<int> m = [] {
            std::unordered_set<int> s;
            if (const char* e = std::getenv("SWF_OBJ_PROF_SECS")) {
                std::stringstream ss(e);
                std::string tok;
                while (std::getline(ss, tok, ','))
                    if (!tok.empty()) s.insert(std::atoi(tok.c_str()));
            }
            return s;
        }();
        return &m;
    }
    void maybeFlushSection(long long frameNo, int topN) {
        if (!secMarkers()->count(static_cast<int>(frameNo))) return;
        std::fprintf(stderr, "[objprof] === section frames<=%lld avg=%.2fms/frame ===\n",
                     frameNo, g_totalUs / 1000.0 / (g_frames > 0 ? g_frames : 1));
        std::vector<std::pair<std::uint32_t, const Ent*>> v;
        for (const auto& kv : g_byCid) v.emplace_back(kv.first, &kv.second);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second->us > b.second->us; });
        for (std::size_t i = 0; i < v.size() && i < static_cast<std::size_t>(topN); ++i) {
            const auto& e = *v[i].second;
            std::fprintf(stderr, "[objprof] cid=%-5u minDepth=%-4d us=%9.0f avgPerCall=%.1fus n=%lld\n",
                         v[i].first, e.minDepth, e.us, e.us / (e.n > 0 ? e.n : 1), e.n);
        }
        g_byCid.clear();
        g_totalUs = 0;
        g_frames = 0;
    }
}  // namespace objprof
struct ObjProfAtexit { ObjProfAtexit() { std::atexit(objprof::report); } };
static ObjProfAtexit g_objprofAtexit;

// ============================================================================
// 逐节点"自身内容"栅格缓存（SWF_RASTER_CACHE=1 启用；进程退出时打印命中统计）
// ----------------------------------------------------------------------------
// 游戏场景（Baby_Care_Spa_Salon）实测单帧渲染 65ms（预算 41.7ms）：~55ms 是反复
// 重栅格化内容静止的显示节点（背景/家具/服装列表等），只有悬停道具的缩放补间在动。
//
// 为什么按"节点自身内容"而不是"子树"缓存：renderDisplayObject 自根向叶递归、
// 逐节点探测；若缓存整棵子树，顶层节点（main，内含动画的 a6）的递归指纹每帧
// 变化 → 顶层每帧必 miss → 整棵子树每帧重画，子节点缓存永远用不上，零收益。
// 逐节点缓存则相反：内容静止的兄弟节点每帧命中（只合成包围盒），动画节点的
// 后代必须重栅格化（它们在动，无法避免）。
//
// 缓存内容 = 节点自身内容（角色 + AS3 Graphics + 动态文本，**不含子节点**）
// ============================================================================
// 滤镜子树缓存（方案 A 主项）：带滤镜的显示对象把"整棵子树离屏栅格 + 滤镜核"
// 整段缓存，命中时跳过模糊/阴影/发光的全部重算（实测占渲染 28s/96s ≈ 29%，
// 其中 btnFilt 21.1s 全是按钮上逐帧重复的高斯模糊）。
//
// 正确性 = 逐位等价的构造性保证（不依赖"误差 ≤1LSB"类论证）：
//  miss 时把 applyFilters 内部每个合成调用（compositeOverRect / compositeColorA）
//  的**精确输入**（blur/build 后的小缓冲快照 + 完整参数）按序存入条目；
//  hit 时用与 miss 帧完全相同的函数、相同顺序、相同参数重放这些调用到当前 buf。
//  Porter-Duff over 对 buf 的作用是逐像素独立的：fresh 帧里它作用在当帧 buf 上，
//  replay 帧里它作用在该帧 buf 上——两侧源像素与运算序列逐位一致，输出逐位一致。
//  唯一前提：子树输入（离屏层内容 + 滤镜参数 + 缓冲尺寸）没变，这正是缓存键。
//
// 与逐节点 rastercache 的区别（为何那个失败、这个成立）：rastercache 命中后
//  需要把整块内容 over 进 buf，命中区像素密集（面板/按钮底色），合成成本 ≈
//  重画成本（实测净亏 5-20%）。滤镜输出是**稀疏**的（对象本体 + 光晕/阴影，
//  bbox 内大量 alpha=0 像素直接 continue），重算却要跑整个高斯核
//  （O(npix·passes·r)）——计算成本 ≫ 合成成本，缓存净赚。
//
// 键 = (节点指针, 子树内容指纹, world 6 浮点, 有效 alpha, 累积 cxform 8 浮点,
//       滤镜序列指纹, W, H)。子树指纹与场景指纹 sceneFingerprint 的
//  sfpRuntimeNode 规则完全同构：节点自身 contentFingerprint + children 递归 +
//  mask 子树（mask 经宿主离屏路径参与滤镜输入）+ frameIndex 条件消费
//  （characterId && !timelineBuilt 且非带正播放头 MovieClip ⇒ 消费根帧号，
//  与 renderDisplayObjectImpl 的 fIdx 规则一致；mask 子树继承宿主 frameIndex）。
//  指纹不含"父节点之下"的内容——滤镜只作用于自身子树，兄弟节点无关。
//
// 保守排除（排除只是少缓存，不影响正确性）：
//  - 子树内任何节点带 AS3 mask（其裁剪结果依赖宿主离屏路径与帧号，不缓存）；
//  - 子树内任何节点 blend != Normal（混合进透明层捕获与直接混合不等价）；
//  - 节点自身 blend != Normal（同上，且滤镜后合成也走非 Normal）；
//  - 节点自身或子树带 filters 的节点之外……不，嵌套滤镜的**输入**仍是纯子树
//    渲染结果，applyFilters 对它线性（blur/矩阵/卷积只读输入）——可缓存；
//  - Video 角色节点（帧解码期才落定，键无法感知）；
//  - g_maskExcluded 引用的节点（renderDisplayObject 入口已 return，到不了这里）。
//
// 实测（1600 步 dress-up 基准，2026-11，tag-plan-a）：
//  - AVM2 节点级缓存（本实现）：hits=2222（80.8%）render 94.77→90.84s（−4.3%，
//    2.55ms/帧），像素 A/B 0/1600 逐位一致。净收益有限的原因：本游戏带
//    AVM2 d->filters 的节点仅 ~1.9 个/帧且多为小窗口。
//  - DisplayItem 级扩展（静态路径 / 按钮记录路径，曾实现后**回退**）：按钮
//    普遍内嵌逐帧动画（p5 扫光 / 悬停脉冲），内容真实地每帧变化 ⇒ 键无法跨帧
//    命中（512MB/4096 条上限实验：hits 不随容量提升，miss 风暴 + LRU 抖动，
//    render 反 +5.4s）。btnFilt 20.5s（渲染最大单项）属此类，CPU 缓存原理性
//    无解——消除它只能降低单次重算成本（方案 B 的 GPU 高斯模糊）。
//
// 开关：SWF_FILTER_CACHE 未设/"0"/"off"/"no" 关闭，其余非空值开启。
//       上限 SWF_FCACHE_ENTRIES（默认 256）/ SWF_FCACHE_MB（默认 64）。
namespace filtercache {
// struct Composite 定义在 applyFilters 之前（capture 直接写入；完整注释见其头部）。

struct Ent {
    std::vector<Composite> ops;
    long long last = 0;
};

// node = 滤镜宿主 DisplayObject*（AVM2 运行时节点，跨帧稳定）。
struct Key {
    const fvm::DisplayObject* node = nullptr;
    std::uint64_t subtree = 0;       // 子树内容指纹（递归）
    std::uint64_t filters = 0;       // 滤镜序列指纹
    float w0 = 0, w1 = 0, w2 = 0, w3 = 0, w4 = 0, w5 = 0;
    float alpha = 0;
    float cx0 = 0, cx1 = 0, cx2 = 0, cx3 = 0, cx4 = 0, cx5 = 0, cx6 = 0, cx7 = 0;
    int W = 0, H = 0;
    bool operator==(const Key& o) const {
        return node == o.node && subtree == o.subtree && filters == o.filters &&
                w0 == o.w0 && w1 == o.w1 && w2 == o.w2 && w3 == o.w3 &&
                w4 == o.w4 && w5 == o.w5 && alpha == o.alpha &&
                cx0 == o.cx0 && cx1 == o.cx1 && cx2 == o.cx2 && cx3 == o.cx3 &&
                cx4 == o.cx4 && cx5 == o.cx5 && cx6 == o.cx6 && cx7 == o.cx7 &&
                W == o.W && H == o.H;
    }
};
std::size_t keyHash(const Key& k) {
    static_assert(sizeof(Key) % 4 == 0, "Key 须可整体按 u32 哈希");
    const auto* w = reinterpret_cast<const std::uint32_t*>(&k);
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < sizeof(Key) / 4; ++i) {
        h ^= static_cast<std::uint64_t>(w[i]);
        h *= 1099511628211ull;
    }
    return static_cast<std::size_t>(h);
}
struct KeyHash { std::size_t operator()(const Key& k) const { return keyHash(k); } };

std::unordered_map<Key, Ent, KeyHash> g_map;
long long g_tickN = 0;
long long g_bytes = 0;
long long hits_ = 0, misses_ = 0, evictions_ = 0, skipMask_ = 0, skipBlend_ = 0, skipVideo_ = 0;

std::size_t kEntryCap() {
    static std::size_t v = [] {
        const char* e = std::getenv("SWF_FCACHE_ENTRIES");
        if (e && *e) { long n = std::atol(e); if (n > 0) return static_cast<std::size_t>(n); }
        return static_cast<std::size_t>(256);
    }();
    return v;
}
std::size_t kByteCap() {
    static std::size_t v = [] {
        const char* e = std::getenv("SWF_FCACHE_MB");
        if (e && *e) { long n = std::atol(e); if (n > 0) return static_cast<std::size_t>(n) * 1024u * 1024u; }
        return static_cast<std::size_t>(64u) * 1024u * 1024u;
    }();
    return v;
}
// 开关：**默认 ON**（tag-plan-a 起）。依据：1600 步基准 render 94.77→90.84s
// （−4.3%）且像素 A/B 0/1600 逐位一致（构造性重放，无误差容差项）。
// SWF_FILTER_CACHE="0"/"off"/"no" 回退基线（其余非空值 = ON）。
const bool* enabled() {
    static bool e = [] {
        const char* v = std::getenv("SWF_FILTER_CACHE");
        if (!v || !*v) return true;
        return std::strncmp(v, "0", 1) != 0 && std::strcmp(v, "off") != 0 &&
               std::strcmp(v, "no") != 0;
    }();
    return &e;
}
void report() {
    if (!*enabled()) return;
    std::fprintf(stderr, "[fcache] hits=%lld misses=%lld evict=%lld entries=%zu bytes=%lld "
                         "skip(mask=%lld blend=%lld video=%lld)\n",
                 hits_, misses_, evictions_, g_map.size(), g_bytes,
                 skipMask_, skipBlend_, skipVideo_);
}
struct CacheAtexit { CacheAtexit() { std::atexit(report); } };
static const CacheAtexit g_fcAtexit;   // 进程退出时打印 [fcache] 统计
}  // namespace filtercache

// AS3 运行时遮罩状态（声明上移至此供滤镜子树指纹使用；注释见下方"AS3 运行时
// 遮罩状态"段）。s_inMaskPass：正在把遮罩对象渲染进裁剪缓冲。
static thread_local bool s_inMaskPass = false;

// 栅格化进一张全帧透明层后裁剪出的紧致包围盒 RGBA（无背景）。
// 命中 = 用与 plot() 完全相同的 Porter-Duff Normal over 把包围盒合成回主缓冲
// （over 满足结合律：先画在透明层再合成 == 直接画在主缓冲，浮点/取整误差 ≤1 LSB）。
//
// 键 = (节点指针, 内容指纹, world 矩阵 6 浮点, 有效 alpha, 累积 ColorTransform 8 浮点,
//       帧号)。内容指纹只覆盖自身内容字段（非递归、不含 children）——父级/兄弟
// 变化不会使它失效；自身变换或内容一旦改变键即不同，缓存不会跨内容复用。
//
// 安全性（已逐一核对）：
//  1. AVM2 运行时显示树跨 tick 复用同一批 DisplayObject 实例
//     （applyTimelineFrame 按 depth+characterId 沿用 existing），指针可作键。
//  2. 渲染路径对显示树只读：s_rtClockMode 仅影响帧号选择；嵌套精灵的 children
//     与播放头由 Player 在 tick 内（syncChildrenTree/advanceTree）更新，
//     一帧内不变；Video 帧在解码期落定；mask 排除集每帧渲染前重建。
//  3. 只有走普通分支（无 mask、无滤镜）且 Normal 混合的节点参与缓存：mask/滤镜
//     分支先行 return（整子树离屏+滤镜，自身内容非平凡），非 Normal 混合进透明层
//     捕获与直接混合结果不同，均排除在外。
//  4. 全局失效：每帧渲染入口把内容指纹序列 +1（bumpFrame），帧内容变化（时间轴
//     帧号推进、gotoAndStop、按钮态等无法逐一建模的变化）使旧条目键不再命中。
//     静态节点每帧仍命中（其内容不随帧号变化）；帧号变化的节点按新键重建。
namespace rastercache {
struct Ent {
    std::vector<std::uint8_t> rgba;   // 紧致包围盒 RGBA（行主序，宽 = bx1-bx0+1）
    int bx0 = 0, by0 = 0, bx1 = -1, by1 = -1;
    long long last = 0;
    // bbox 内**每个像素** alpha 恒 255（无洞、无半透明）→ 命中时 "over" 的
    // 输出逐像素 = 源像素（sa=1 ⇒ out=s），可整行 memcpy 替代 float 混合。
    bool opaque = false;
};
struct Key {
    const fvm::DisplayObject* node = nullptr;
    std::uint64_t content = 0;        // 自身内容指纹（纯内容，不含帧号）
    float w0 = 0, w1 = 0, w2 = 0, w3 = 0, w4 = 0, w5 = 0;   // world：sx,r0,r1,sy,tx,ty
    float alpha = 0;
    float cx0 = 0, cx1 = 0, cx2 = 0, cx3 = 0, cx4 = 0, cx5 = 0, cx6 = 0, cx7 = 0;
    int W = 0, H = 0;                 // 缓冲尺寸：缓存 bbox 以缓冲像素为坐标系，GUI 窗口
                                      // resize 改 vw×vh 后旧 bbox 位置失效 → 须使键失效
    int fIdx = 0;                     // 角色帧选择：与 renderItemInto 的取帧必须一致，否则
                                      // 时间轴 2 帧循环下会拿第 0 帧缓存服务第 1 帧
                                      // （Sprite 用外层帧号，MovieClip 用自身播放头）。
                                      // 仅 characterId && !timelineBuilt 的节点有效，
                                      // 纯 AS3 Graphics / 已建时间轴节点恒为 0。
    bool operator==(const Key& o) const {
        return node == o.node && content == o.content &&
               w0 == o.w0 && w1 == o.w1 && w2 == o.w2 && w3 == o.w3 && w4 == o.w4 && w5 == o.w5 &&
               alpha == o.alpha && cx0 == o.cx0 && cx1 == o.cx1 && cx2 == o.cx2 && cx3 == o.cx3 &&
               cx4 == o.cx4 && cx5 == o.cx5 && cx6 == o.cx6 && cx7 == o.cx7 && W == o.W && H == o.H && fIdx == o.fIdx;
    }
};
std::size_t keyHash(const Key& k) {
    static_assert(sizeof(Key) % 4 == 0, "Key 须可整体按 u32 哈希");
    const auto* w = reinterpret_cast<const std::uint32_t*>(&k);
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < sizeof(Key) / 4; ++i) {
        h ^= static_cast<std::uint64_t>(w[i]);
        h *= 1099511628211ull;
    }
    return static_cast<std::size_t>(h);
}
struct KeyHash { std::size_t operator()(const Key& k) const { return keyHash(k); } };
std::unordered_map<Key, Ent, KeyHash> g_map;
long long g_tickN = 0;
long long g_bytes = 0;                          // 已用字节（所有条目 rgba 之和）
// 上限可经 SWF_RCACHE_ENTRIES / SWF_RCACHE_MB 覆盖（默认 512 条 / 48MB）。
// 菜单段每 tick 大量节点内容变化 → 小上限引发 LRU 驱逐风暴；游戏段 840 节点仅
// ~10 个变 → 大上限可容纳全部静止节点工作集，命中率应接近 100%。
std::size_t kEntryCap() {
    static std::size_t v = [] {
        const char* e = std::getenv("SWF_RCACHE_ENTRIES");
        if (e && *e) { long n = std::atol(e); if (n > 0) return static_cast<std::size_t>(n); }
        return static_cast<std::size_t>(512);
    }();
    return v;
}
std::size_t kByteCap() {
    static std::size_t v = [] {
        const char* e = std::getenv("SWF_RCACHE_MB");
        if (e && *e) { long n = std::atol(e); if (n > 0) return static_cast<std::size_t>(n) * 1024u * 1024u; }
        return static_cast<std::size_t>(48u) * 1024u * 1024u;
    }();
    return v;
}
// 开关：SWF_RASTER_CACHE 未设/空/"0"/"off"/"no" 均视为关闭，其余非空值开启。
// GUI（swfplayer）在启动时默认置 "1"，故可用 SWF_RASTER_CACHE=0 显式关闭对照。
const bool* enabled() {
    static bool e = [] {
        const char* v = std::getenv("SWF_RASTER_CACHE");
        if (!v || !*v) return false;
        return std::strncmp(v, "0", 1) != 0 && std::strcmp(v, "off") != 0 &&
               std::strcmp(v, "no") != 0;
    }();
    return &e;
}
long long hits_ = 0, hitsFast_ = 0, misses_ = 0, emptyMisses_ = 0, evictions_ = 0;
void report() {
    if (!*enabled()) return;
    std::fprintf(stderr, "[rcache] hits=%lld fast=%lld misses=%lld empty=%lld evict=%lld entries=%zu bytes=%lld\n",
                 hits_, hitsFast_, misses_, emptyMisses_, evictions_, g_map.size(), g_bytes);
}
struct CacheAtexit { CacheAtexit() { std::atexit(report); } };
static CacheAtexit g_rcacheAtexit;

// FNV-1a 追加工具（double 按二进制字节、指针按地址、字符串按字节）。
inline void f64le(std::uint64_t& h, double v) {
    std::uint64_t b;
    std::memcpy(&b, &v, 8);
    for (int i = 0; i < 8; ++i) {
        h ^= static_cast<std::uint8_t>((b >> (i * 8)) & 0xFFu);
        h *= 1099511628211ull;
    }
}
inline void fptr(std::uint64_t& h, const void* p) {
    const auto* b = reinterpret_cast<const std::uint8_t*>(&p);
    for (int i = 0; i < (int)sizeof(p); ++i) { h ^= b[i]; h *= 1099511628211ull; }
}
inline void fstr(std::uint64_t& h, const std::string& s) {
    for (char ch : s) { h ^= static_cast<std::uint8_t>(ch); h *= 1099511628211ull; }
    h ^= 0xFFu; h *= 1099511628211ull;
}

// 自身内容指纹：覆盖 renderDisplayObjectImpl 中"角色/图形/动态文本"用到的全部
// 可变输入（非递归，children 另行处理）。世界变换与有效 alpha 在 Key 里单列。
std::uint64_t contentFingerprint(const fvm::DisplayObject& d) {
    const std::uint64_t FNV = 1469598103934665603ull;
    std::uint64_t h = FNV;
    h ^= static_cast<std::uint32_t>(d.characterId); h *= 1099511628211ull;
    h ^= static_cast<std::uint32_t>(d.kind); h *= 1099511628211ull;
    f64le(h, d.x); f64le(h, d.y);
    f64le(h, d.scaleX); f64le(h, d.scaleY); f64le(h, d.rotation); f64le(h, d.alpha);
    h ^= static_cast<std::uint32_t>(d.hasFull); h *= 1099511628211ull;
    f64le(h, d.fullA); f64le(h, d.fullB); f64le(h, d.fullC); f64le(h, d.fullD);
    h ^= static_cast<std::uint32_t>(d.visible); h *= 1099511628211ull;
    h ^= static_cast<std::uint32_t>(d.buttonState); h *= 1099511628211ull;
    // ratio 是 float：直接 cast 到 u64 会截断小数（0.1/0.3/0.5 全变 0，只有 1.0 变 1），
    // Morph 补间整段动画指纹恒定 → 陈旧命中。必须按 4 字节位型哈希。
    std::uint32_t ratioBits; std::memcpy(&ratioBits, &d.ratio, sizeof(ratioBits));
    h ^= ratioBits; h *= 1099511628211ull;
    h ^= static_cast<std::uint32_t>(d.timelineBuilt); h *= 1099511628211ull;
    // 未构建时间轴的精灵：自身内容 = 角色第 currentFrame 帧的显示列表，帧号必入指纹。
    // 已构建（timelineBuilt）的节点自身内容只有 graphics/文本，与 currentFrame 无关
    // （其子树是独立节点、各自带键）。
    if (!d.timelineBuilt) { h ^= static_cast<std::uint32_t>(static_cast<unsigned>(d.currentFrame)); h *= 1099511628211ull; }
    f64le(h, d.cxMr); f64le(h, d.cxMg); f64le(h, d.cxMb);
    f64le(h, d.cxAr); f64le(h, d.cxAg); f64le(h, d.cxAb);
    h ^= static_cast<std::uint32_t>(static_cast<std::uint64_t>(d.blend)); h *= 1099511628211ull;
    // AS3 Graphics 命令列表：**逐条哈希**，不能只看指针+条数——AS3 每帧 clear() 后
    // 重放同一组命令（beginFill/lineStyle/moveTo/... 条数恒定）而数值（宽度/颜色/
    // 坐标）在变，指针与 size 都不变。进度条/血条正是这种模式：只看条数会拿首帧
    // 的旧内容永远命中。全列表 FNV 约 68B/条，典型节点几十条 ≈ 微秒级。
    fptr(h, d.graphics.get());
    if (d.graphics) {
        h ^= static_cast<std::uint32_t>(d.graphics->size()); h *= 1099511628211ull;
        for (const auto& c : *d.graphics) {
            h ^= static_cast<std::uint32_t>(c.op); h *= 1099511628211ull;
            f64le(h, c.x); f64le(h, c.y); f64le(h, c.w); f64le(h, c.h);
            f64le(h, c.r); f64le(h, c.a); f64le(h, c.cx); f64le(h, c.cy);
            h ^= c.color; h *= 1099511628211ull;
        }
    }
    // 动态文本
    h ^= static_cast<std::uint32_t>(d.hasText); h *= 1099511628211ull;
    fstr(h, d.textData);
    h ^= static_cast<std::uint32_t>(d.textSize); h *= 1099511628211ull;
    h ^= d.textColor; h *= 1099511628211ull;
    fstr(h, d.textFont);
    h ^= static_cast<std::uint32_t>(d.hasTextOverride); h *= 1099511628211ull;
    fstr(h, d.textOverride);
    // 运行时 TextFormat 覆盖与文本域宽度/对齐：任一变化都必须重新栅格化
    h ^= static_cast<std::uint32_t>(d.textFormatSet); h *= 1099511628211ull;
    h ^= static_cast<std::uint32_t>(d.textAlign); h *= 1099511628211ull;
    f64le(h, d.textFieldW);
    return h;
}

// 探测：命中 → 直接合成缓存包围盒到 buf，返回 true；未命中 → 返回 false（调用方
// 用 skipChildren=true 渲染进透明层，再调 finishMiss）。
bool begin(const fvm::DisplayObject* node, const Matrix& world, float effAlpha,
           const ColorTransform& cx, int fIdx, const Movie& movie, std::uint8_t* buf,
           int W, int H) {
    if (!*enabled() || !node) return false;
    if (node->blend != BlendMode::Normal) return false;   // 非 Normal 混合：透明层捕获不等价
    if (node->filters && !node->filters->empty()) return false; // 保险：滤镜走离屏分支
    // 视频角色的自身内容随 frameIndex 换帧（renderItemInto 按 frameIndex 选已解码帧），
    // 键里没有帧号 ⇒ 排除，避免用到上一帧的静止画面。
    if (node->characterId && !node->timelineBuilt) {
        auto cit = movie.characters.find(node->characterId);
        if (cit != movie.characters.end() && cit->second &&
            cit->second->kind == Character::Kind::Video)
            return false;
    }
    Key k;
    k.node = node;
    k.content = contentFingerprint(*node);
    k.w0 = world.sx; k.w1 = world.r0; k.w2 = world.r1;
    k.w3 = world.sy; k.w4 = world.tx; k.w5 = world.ty;
    k.alpha = effAlpha;
    k.cx0 = cx.mr; k.cx1 = cx.mg; k.cx2 = cx.mb; k.cx3 = cx.ma;
    k.cx4 = cx.ar; k.cx5 = cx.ag; k.cx6 = cx.ab; k.cx7 = cx.aa;
    k.W = W; k.H = H;
    auto it = g_map.find(k);
    if (it == g_map.end()) { ++misses_; return false; }
    Ent& e = it->second;
    e.last = ++g_tickN;   // LRU 记号：last 最大者最近使用（淘汰时找最小者）
    ++hits_;
    if (e.bx1 >= e.bx0 && e.by1 >= e.by0) {
        const int bw = e.bx1 - e.bx0 + 1;
        // 快路：缓存 bbox 全不透明 且 本节点有效 alpha=1、无颜色变换（键里
        // alpha 与 cx 均为恒等）。此时 Porter-Duff "over" 的每个输出像素 = 源
        // 像素（sa=1 ⇒ out= s），逐字节等价于直接取缓存行 → 整行 memcpy。
        // 这是实心填充形状（按钮底、面板、背景条）的合成主形态；float 混合
        // 每像素 ~10 次浮点运算 vs memcpy 每 4B 零运算，是缓存转正的关键。
        if (e.opaque) {
            for (int y = e.by0; y <= e.by1; ++y)
                std::memcpy(&buf[(static_cast<std::size_t>(y) * W + e.bx0) * 4],
                            &e.rgba[static_cast<std::size_t>(y - e.by0) * bw * 4],
                            static_cast<std::size_t>(bw) * 4);
            ++hitsFast_;
            return true;
        }
        // 慢路：与 plot() 相同的 Porter-Duff Normal over（按行带并行）。
        parallelBands(e.by0, e.by1, [&](int ya, int yb) {
            for (int y = ya; y <= yb; ++y) {
                const std::uint8_t* s = &e.rgba[static_cast<std::size_t>(y - e.by0) * bw * 4];
                std::uint8_t* d = &buf[(static_cast<std::size_t>(y) * W + e.bx0) * 4];
                for (int x = 0; x < bw; ++x, s += 4, d += 4) {
                    float sa = s[3] / 255.0f;
                    if (sa <= 0.0f) continue;
                    float da = d[3] / 255.0f;
                    float outA = sa + da * (1.0f - sa);
                    if (outA <= 0.0f) continue;
                    d[0] = static_cast<std::uint8_t>((s[0] * sa + d[0] * da * (1.0f - sa)) / outA);
                    d[1] = static_cast<std::uint8_t>((s[1] * sa + d[1] * da * (1.0f - sa)) / outA);
                    d[2] = static_cast<std::uint8_t>((s[2] * sa + d[2] * da * (1.0f - sa)) / outA);
                    d[3] = static_cast<std::uint8_t>(outA * 255.0f);
                }
            }
        });
    }
    return true;
}

// 未命中收尾：扫透明层的 alpha 求紧致包围盒 → 抽出 RGBA 入表（LRU 淘汰超额项）
// → 合成回主缓冲。层内无像素（空内容）则不入表。
void finishMiss(const Key& k, const std::uint8_t* layer, int W, int H,
                std::uint8_t* buf) {
    float fx0 = 1e9f, fy0 = 1e9f, fx1 = -1e9f, fy1 = -1e9f;
    bool any = false;
    {
        for (int y = 0; y < H; ++y) {
            const std::uint8_t* row = layer + static_cast<std::size_t>(y) * W * 4;
            bool r = false;
            int x = 0;
            for (; x + 1 < W; x += 2) {
                std::uint64_t w;
                std::memcpy(&w, row + static_cast<std::size_t>(x) * 4, 8);
                if (w & 0xFF000000FF000000ull) { r = true; break; }
            }
            if (!r && x < W && row[static_cast<std::size_t>(x) * 4 + 3]) r = true;
            if (r) {
                any = true;
                if (y < fy0) fy0 = y; fy1 = y;
                int xa = W, xb = -1;
                int x2 = 0;
                for (; x2 + 1 < W; x2 += 2) {
                    std::uint64_t w;
                    std::memcpy(&w, row + static_cast<std::size_t>(x2) * 4, 8);
                    if (w & 0x000000FF00000000ull) { if (x2 < xa) xa = x2; if (x2 > xb) xb = x2; }
                    if (w & 0xFF00000000000000ull) { if (x2 + 1 < xa) xa = x2 + 1; if (x2 + 1 > xb) xb = x2 + 1; }
                }
                if (x2 < W && row[static_cast<std::size_t>(x2) * 4 + 3]) { if (x2 < xa) xa = x2; if (x2 > xb) xb = x2; }
                if (xa < fx0) fx0 = xa; if (xb > fx1) fx1 = xb;
            }
        }
    }
    if (!any) { ++emptyMisses_; return; }   // 空内容：不入表（不破坏其它条目）
    Ent e;
    e.bx0 = std::max(0, static_cast<int>(std::floor(fx0)));
    e.by0 = std::max(0, static_cast<int>(std::floor(fy0)));
    e.bx1 = std::min(W - 1, static_cast<int>(std::ceil(fx1)));
    e.by1 = std::min(H - 1, static_cast<int>(std::ceil(fy1)));
    const int bw = e.bx1 - e.bx0 + 1;
    e.rgba.resize(static_cast<std::size_t>(e.by1 + 1 - e.by0) * static_cast<std::size_t>(bw) * 4);
    e.opaque = true;
    for (int y = e.by0; y <= e.by1; ++y) {
        const std::uint8_t* src = layer + (static_cast<std::size_t>(y) * W + e.bx0) * 4;
        std::uint8_t* dst = &e.rgba[static_cast<std::size_t>(y - e.by0) * bw * 4];
        std::memcpy(dst, src, static_cast<std::size_t>(bw) * 4);
        // 全不透明判定（每像素 alpha==255；有洞/半透明 ⇒ 落回 float 混合慢路）：
        // u64 成对检查 alpha 字节，任一行出现 <255 即整体非 opaque。
        for (int x = 0; x + 1 < bw; x += 2) {
            std::uint64_t w;
            std::memcpy(&w, dst + static_cast<std::size_t>(x) * 4, 8);
            // alpha 字节 = 每像素第 3 字节（u64 小端位 24-31 与 56-63）
            if ((w & 0xFF000000FF000000ull) != 0xFF000000FF000000ull) { e.opaque = false; break; }
        }
        if (e.opaque && (bw & 1) && dst[(bw - 1) * 4 + 3] != 0xFF) e.opaque = false;
        if (!e.opaque) break;
    }
    // miss 路径同样要把本节点自身内容合成进 buf（与命中路径同一 Normal-over 运算）：
    // 内容已栅格化进干净透明层 layer，"over" 满足结合律 ⇒ (内容 over 透明) over 背景
    // 与内容直接 over 背景逐像素一致（浮点重结合误差 ≤1–2/255）。漏掉这一步会让
    // miss 帧缺失该节点自身内容。
    parallelBands(e.by0, e.by1, [&](int ya, int yb) {
        for (int y = ya; y <= yb; ++y) {
            const std::uint8_t* s = &e.rgba[static_cast<std::size_t>(y - e.by0) * bw * 4];
            std::uint8_t* d = &buf[(static_cast<std::size_t>(y) * W + e.bx0) * 4];
            for (int x = 0; x < bw; ++x, s += 4, d += 4) {
                float sa = s[3] / 255.0f;
                if (sa <= 0.0f) continue;
                float da = d[3] / 255.0f;
                float outA = sa + da * (1.0f - sa);
                if (outA <= 0.0f) continue;
                d[0] = static_cast<std::uint8_t>((s[0] * sa + d[0] * da * (1.0f - sa)) / outA);
                d[1] = static_cast<std::uint8_t>((s[1] * sa + d[1] * da * (1.0f - sa)) / outA);
                d[2] = static_cast<std::uint8_t>((s[2] * sa + d[2] * da * (1.0f - sa)) / outA);
                d[3] = static_cast<std::uint8_t>(outA * 255.0f);
            }
        }
    });
    e.last = ++g_tickN;
    const std::size_t ebytes = e.rgba.size();
    // LRU 淘汰：超出条目/字节上限时反复移除最久未用（last 最小）的条目。
    // 键变化自然使旧条目变冷被淘汰（2 帧循环下每静态节点仅 2 个活跃键）。
    while (g_map.size() >= kEntryCap() ||
           g_bytes + static_cast<long long>(ebytes) > static_cast<long long>(kByteCap())) {
        auto victim = g_map.begin();
        long long oldest = victim->second.last;
        for (auto it = std::next(victim); it != g_map.end(); ++it)
            if (it->second.last < oldest) { oldest = it->second.last; victim = it; }
        g_bytes -= static_cast<long long>(victim->second.rgba.size());
        g_map.erase(victim);
        ++evictions_;
    }
    g_bytes += static_cast<long long>(ebytes);
    auto r = g_map.emplace(k, std::move(e));
    (void)r;
}
}  // namespace rastercache

// 全局作用域声明：g_maskExcluded 在本文件更下方定义，fcMaskExcluded 也定义于
// 该处（全局）；filtercache 内的子树指纹经此调用。
bool fcMaskExcluded(const fvm::DisplayObject* p);

// ---- 滤镜子树缓存实现（声明见上方 filtercache 命名空间头部注释）----
namespace filtercache {
namespace {
constexpr std::uint64_t kFNV64Fc = 1469598103934665603ull;
constexpr std::uint64_t kFNVPrimeFc = 1099511628211ull;
inline void fcFNV(std::uint64_t& h, std::uint64_t v) { h ^= v; h *= kFNVPrimeFc; }
inline void fcFNV32(std::uint64_t& h, std::uint32_t v) { h ^= v; h *= kFNVPrimeFc; }
inline void fcFNVd(std::uint64_t& h, double v) {
    std::uint64_t b; std::memcpy(&b, &v, 8); fcFNV(h, b);
}
inline void fcFNVf(std::uint64_t& h, float v) {
    std::uint32_t b; std::memcpy(&b, &v, 4); fcFNV32(h, b);
}
inline void fcFNVstr(std::uint64_t& h, const std::string& s) {
    for (char ch : s) { h ^= static_cast<std::uint8_t>(ch); h *= kFNVPrimeFc; }
    h ^= 0xFFu; h *= kFNVPrimeFc;
}
inline void fcFNVptr(std::uint64_t& h, const void* p) {
    const auto* b = reinterpret_cast<const std::uint8_t*>(&p);
    for (int i = 0; i < static_cast<int>(sizeof(p)); ++i) { h ^= b[i]; h *= kFNVPrimeFc; }
}
}  // namespace

// 单滤镜序列指纹（Filter 的全部可变字段，口径与场景指纹 sfpFilter 一致）。
void fcFpFilter(std::uint64_t& h, const Filter& f) {
    fcFNV32(h, static_cast<std::uint32_t>(f.kind));
    fcFNV(h, static_cast<std::uint64_t>(f.color.r) << 24 |
             static_cast<std::uint64_t>(f.color.g) << 16 |
             static_cast<std::uint64_t>(f.color.b) << 8 | f.color.a);
    fcFNV(h, static_cast<std::uint64_t>(f.highlight.r) << 24 |
             static_cast<std::uint64_t>(f.highlight.g) << 16 |
             static_cast<std::uint64_t>(f.highlight.b) << 8 | f.highlight.a);
    fcFNVf(h, f.blurX); fcFNVf(h, f.blurY); fcFNVf(h, f.angle);
    fcFNVf(h, f.distance); fcFNVf(h, f.strength);
    fcFNV32(h, static_cast<std::uint32_t>(f.inner) | (static_cast<std::uint32_t>(f.knockout) << 1) |
             (static_cast<std::uint32_t>(f.onTop) << 2) | (static_cast<std::uint32_t>(f.passes) << 3));
    fcFNV32(h, static_cast<std::uint32_t>(f.gradientColors.size()));
    for (const auto& c : f.gradientColors)
        fcFNV(h, static_cast<std::uint64_t>(c.r) << 24 | static_cast<std::uint64_t>(c.g) << 16 |
                static_cast<std::uint64_t>(c.b) << 8 | c.a);
    fcFNV32(h, static_cast<std::uint32_t>(f.gradientRatios.size()));
    for (auto r : f.gradientRatios) fcFNV32(h, static_cast<std::uint32_t>(r));
    fcFNV32(h, f.gradientType);
    fcFNV32(h, static_cast<std::uint32_t>(f.convMatrix.size()));
    for (float cf : f.convMatrix) fcFNVf(h, cf);
    fcFNV32(h, static_cast<std::uint32_t>(f.convW) | (static_cast<std::uint32_t>(f.convH) << 12));
    fcFNVf(h, f.convDivisor); fcFNVf(h, f.convBias);
    fcFNV(h, static_cast<std::uint64_t>(f.convColor.r) << 24 | static_cast<std::uint64_t>(f.convColor.g) << 16 |
             static_cast<std::uint64_t>(f.convColor.b) << 8 | f.convColor.a);
    fcFNV32(h, static_cast<std::uint32_t>(f.convClamp) | (static_cast<std::uint32_t>(f.convPreserveAlpha) << 1));
    for (float cm : f.colorMatrix) fcFNVf(h, cm);
}
void fcFpFilters(std::uint64_t& h, const std::vector<Filter>& fs) {
    fcFNV32(h, static_cast<std::uint32_t>(fs.size()));
    for (const auto& f : fs) fcFpFilter(h, f);
}

// 子树内容指纹：与 sceneFingerprint 的 sfpRuntimeNode 规则同构（节点自身
// contentFingerprint + children 递归 + mask 子树继承宿主 frameIndex +
// characterId&&!timelineBuilt 且非带正播放头 MovieClip ⇒ consumed 根帧号）。
// 不含父节点之下内容——滤镜只作用于自身子树。
// fcMaskExcluded 前向声明在全局作用域（g_maskExcluded 定义在文件下方）。
void fcFpNode(std::uint64_t& h, const std::shared_ptr<fvm::DisplayObject>& d, bool& consumed) {
    if (!d) { fcFNV32(h, 0); return; }
    fcFNVptr(h, d.get());
    if (fcMaskExcluded(d.get())) fcFNV32(h, 1);   // 节点自身被某对象引用为遮罩 ⇒ 子树渲染语义变化
    fcFNV(h, rastercache::contentFingerprint(*d));
    // contentFingerprint 不含 clipDepth（它不在节点内容里，但会跳过子节点渲染
    // ——renderDisplayObjectImpl L3487：clipDepth>0 时子节点不画）。同一子树结构下
    // 某节点 clipDepth 从 0 变 >0 会使滤镜输入变化，必须显式进指纹。
    fcFNV32(h, static_cast<std::uint32_t>(d->clipDepth));
    if (d->characterId && !d->timelineBuilt &&
        !(d->kind == fvm::ObjKind::MovieClip && d->currentFrame > 0))
        consumed = true;
    fcFNV32(h, static_cast<std::uint32_t>(d->children.size()));
    if (d->mask) { fcFNVptr(h, d->mask.get()); fcFpNode(h, d->mask, consumed); }
    if (d->filters) fcFpFilters(h, *d->filters);
    for (const auto& c : d->children) fcFpNode(h, c, consumed);
}
std::uint64_t fcSubtreeFp(const std::shared_ptr<fvm::DisplayObject>& d, int frameIndex) {
    std::uint64_t h = kFNV64Fc;
    bool consumed = false;
    fcFpNode(h, d, consumed);
    fcFNV32(h, static_cast<std::uint32_t>(consumed));
    if (consumed) fcFNV32(h, static_cast<unsigned>(frameIndex));
    // s_inMaskPass（isAlphaMaskShape 跳过开关的上下文位）：renderDisplayObjectImpl
    // 的早退条件含 !s_inMaskPass——同一节点在"作遮罩渲染"与"正常渲染"两种上下文的
    // 输出不同。滤镜子树只经 renderDisplayObject 普通分支到达（s_inMaskPass=false），
    // 恒等 false；仍显式入指纹以防调用上下文演化。
    fcFNV32(h, static_cast<std::uint32_t>(s_inMaskPass));
    return h;
}

// 保守资格检查：返回 false = 不缓存（走原路径，不影响正确性）。
bool fcEligible(const std::shared_ptr<fvm::DisplayObject>& d, const Movie& movie) {
    if (!d || !d->filters || d->filters->empty()) return false;
    if (d->mask) { ++filtercache::skipMask_; return false; }   // 宿主 AS3 遮罩路径整体排除
    if (d->blend != BlendMode::Normal) { ++filtercache::skipBlend_; return false; }
    std::vector<const fvm::DisplayObject*> stack{d.get()};
    while (!stack.empty()) {
        const fvm::DisplayObject* c = stack.back(); stack.pop_back();
        if (!c) continue;
        if (c->mask) { ++filtercache::skipMask_; return false; }   // 子树内 AS3 遮罩：不缓存
        if (c->blend != BlendMode::Normal) { ++filtercache::skipBlend_; return false; }
        if (c->characterId && !c->timelineBuilt) {
            auto it = movie.characters.find(c->characterId);
            if (it != movie.characters.end() && it->second &&
                it->second->kind == Character::Kind::Video) {
                ++filtercache::skipVideo_; return false;   // 视频帧解码期落定
            }
        }
        for (const auto& ch : c->children) stack.push_back(ch.get());
        if (c->mask) stack.push_back(c->mask.get());
    }
    return true;
}

// 探测：命中 → 按与 miss 帧完全相同的函数/顺序/参数重放合成序列到 buf，返回 true。
bool fcBegin(const Key& k, std::uint8_t* buf) {
    auto it = g_map.find(k);
    if (it == g_map.end()) { ++misses_; return false; }
    Ent& e = it->second;
    e.last = ++g_tickN;
    ++hits_;
    for (const Composite& c : e.ops) {
        if (c.op == 0)
            compositeOverRect(c.pix.data(), buf, k.W, c.x0, c.y0, c.sw, c.sh);
        else
            compositeColorA(c.pix.data(), Color{c.cr, c.cg, c.cb, c.ca}, c.strength,
                            buf, k.W, c.x0, c.y0, c.sw, c.sh);
    }
    return true;
}

// 未命中收尾：入表（LRU 淘汰）并合成回主缓冲。
void fcFinishMiss(const Key& k, std::vector<Composite>& ops, std::uint8_t* buf) {
    if (ops.empty()) {   // 空内容：滤镜输出为空，不入表（下帧重算成本极低）
        return;
    }
    long long bytes = 0;
    for (const Composite& c : ops) bytes += static_cast<long long>(c.pix.size());
    Ent e;
    e.ops = std::move(ops);
    e.last = ++g_tickN;
    while (g_map.size() >= kEntryCap() ||
           g_bytes + bytes > static_cast<long long>(kByteCap())) {
        auto victim = g_map.begin();
        long long oldest = victim->second.last;
        for (auto it = std::next(victim); it != g_map.end(); ++it)
            if (it->second.last < oldest) { oldest = it->second.last; victim = it; }
        for (const Composite& c : victim->second.ops)
            g_bytes -= static_cast<long long>(c.pix.size());
        g_map.erase(victim);
        ++evictions_;
    }
    g_bytes += bytes;
    g_map.emplace(k, std::move(e));
}
}  // namespace filtercache

// RAII 作用域计时：SWF_OBJ_PROF 未设置时仅一次 getenv 缓存判断，近零开销。
struct ObjProfScope {
    std::uint32_t cid;
    int depth;
    std::chrono::steady_clock::time_point t0;
    bool on;
    ObjProfScope(int d, std::uint32_t c) : cid(c), depth(d), on(*objprof::enabled()) {
        if (on) t0 = std::chrono::steady_clock::now();
    }
    ~ObjProfScope() {
        if (!on) return;
        double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        auto& e = objprof::g_byCid[cid];
        e.us += us; e.n += 1;
        if (depth < e.minDepth) e.minDepth = depth;
        objprof::g_totalUs += us;
    }
};

// ---- AS3 运行时遮罩状态（详见 renderDisplayObject 注释）----
// s_inMaskPass 声明已上移至 filtercache 头块之后（滤镜子树指纹需要它）。
// g_maskExcluded：被任何 d->mask 引用的对象集合——它们自身不绘制、不可命中。
static std::set<const fvm::DisplayObject*> g_maskExcluded;

static void addMaskExclusions(const std::shared_ptr<fvm::DisplayObject>& d) {
    if (!d) return;
    if (d->mask) g_maskExcluded.insert(d->mask.get());
    for (const auto& c : d->children) addMaskExclusions(c);
}
static void buildMaskExclusions(const std::vector<std::shared_ptr<fvm::DisplayObject>>& roots) {
    g_maskExcluded.clear();
    for (const auto& r : roots) addMaskExclusions(r);
}

// 滤镜子树缓存：节点是否在本帧被排除（作为某对象的 AS3 遮罩）。
// 定义在此（g_maskExcluded 之后），满足 filtercache 段的前向声明。
bool fcMaskExcluded(const fvm::DisplayObject* p) {
    return g_maskExcluded.count(p) > 0;
}

// AVM2 运行时显示列表（AS3 构建的场景）的渲染。
// parent：父级把"角色局部 twips"映射为设备像素的仿射矩阵；
// DisplayObject 的 x/y 单位 = 父级局部空间的像素（20 twips），scale/rotation 分解自其变换矩阵。
static void renderDisplayObjectImpl(const std::shared_ptr<fvm::DisplayObject>& d, const Matrix& parent,
                                    const Movie& movie, std::uint8_t* buf, int W, int H,
                                    int frameIndex, float alpha,
                                    const ColorTransform& inheritedCx, bool skipChildren = false) {
    if (d && g_dbgRenderCall == 180 && std::getenv("SWF_RENDER_DBG") &&
        (d->characterId == 370 || d->characterId == 372)) {
        static int _ln = 0;
        if (_ln < 12) {
            std::fprintf(stderr,
                         "[leaf] cid=%d depth=%d vis=%d clip=%u a=%.2f built=%d mask=%d filt=%d "
                         "x=%.1f y=%.1f sx=%.3f sy=%.3f kids=%zu\n",
                         d->characterId, d->depth, (int)d->visible, d->clipDepth, d->alpha,
                         (int)d->timelineBuilt, (int)isAlphaMaskShape(*d, movie),
                         (int)(d->filters && !d->filters->empty()), d->x, d->y,
                         d->scaleX, d->scaleY, d->children.size());
            ++_ln;
        }
    }
    if (!d || !d->visible) return;
    ObjProfScope profScope(d->depth, d->characterId);
    // 带 clipDepth 的层是遮罩：Flash 只把它当作裁剪区域，自身不绘制。
    // 运行时显示树此前丢了该字段，preloader 头像的黑色渐变遮罩会被画成实心黑块。
    if (d->clipDepth > 0) return;
    // 正在渲染 AS3 遮罩形状时不可跳过全黑 alpha 渐变层——扫光层本身就是遮罩内容
    if (!s_inMaskPass && isAlphaMaskShape(*d, movie)) return;
    if (std::getenv("SWF_NODE_DBG") &&
        (!std::getenv("SWF_NODE_CALL") ||
         g_dbgRenderCall == std::atoi(std::getenv("SWF_NODE_CALL"))))
        std::fprintf(stderr, "[cnode] cid=%u kind=%d clip=%u filt=%zu mask=%d txt=%d kids=%zu depth=%d name=%s vis=%d\n",
                     (unsigned)d->characterId, (int)d->kind, (unsigned)d->clipDepth,
                     d->filters ? d->filters->size() : 0, (int)(bool)d->mask,
                     (int)d->hasText, d->children.size(), d->depth, d->name.c_str(),
                     (int)d->visible);
    // 对象局部变换（parent twips -> parent twips）。
    // 时间轴放置的对象直接沿用 PlaceObject 的完整 2x2（hasFull），保留错切/旋转的
    // 非正交分量；仅 AS3 动态创建/改写 scaleX/scaleY/rotation 的对象才走分解模型。
    Matrix world = parent.post(displayLocalMatrix(*d));   // 角色局部 twips -> 设备像素
    float a = alpha * static_cast<float>(d->alpha);
    if (g_dbgRenderCall == 180 && std::getenv("SWF_RENDER_DBG") &&
        (d->characterId == 366 || d->characterId == 369 || d->characterId == 378 ||
         d->characterId == 381 || d->characterId == 385 || d->characterId == 386)) {
        static int _sn = 0;
        if (_sn < 30) {
            std::fprintf(stderr, "[spr] cid=%d depth=%d pos=(%.1f,%.1f) scale=%.4f a=%.2f cf=%d built=%d fi=%d\n",
                         d->characterId, d->depth, world.tx, world.ty,
                         std::sqrt(static_cast<double>(world.sx) * world.sx +
                                   static_cast<double>(world.r1) * world.r1), a,
                         d->currentFrame, (int)d->timelineBuilt, frameIndex);
            ++_sn;
        }
    }
    // 本对象最终 ColorTransform = 祖先累积 ∘ 自身（ma 已并入 alpha，避免重复应用）
    ColorTransform ownCx;
    ownCx.hasMult = true; ownCx.hasAdd = true;
    ownCx.mr = static_cast<float>(d->cxMr); ownCx.mg = static_cast<float>(d->cxMg);
    ownCx.mb = static_cast<float>(d->cxMb); ownCx.ma = 1.0f;
    ownCx.ar = static_cast<float>(d->cxAr); ownCx.ag = static_cast<float>(d->cxAg);
    ownCx.ab = static_cast<float>(d->cxAb);
    ownCx.aa = 0.0f;
    const ColorTransform cx = inheritedCx.post(ownCx);
    bool staticTextReplaced = false;
    // 运行时 BitmapData（AS3 动态位图）：把像素按 world 变换直接写入软件缓冲。
    // 地图由 MapData 画进 BitmapData 后切成 22×22 的 Bitmap 铺到屏幕上，
    // 此前这条路径完全没有实现，所以进入游戏后只有灰底。
    if (d->bdPixels && d->bdW > 0 && d->bdH > 0 && !d->bdPixels->empty()) {
        const auto& pxs = *d->bdPixels;
        const double sc = d->bdScale > 0 ? d->bdScale : 1.0;
        const int pw = static_cast<int>(std::lround(d->bdW * sc));
        const int ph = static_cast<int>(std::lround(d->bdH * sc));
        const float inv = static_cast<float>(1.0 / sc);
        for (int j = 0; j < ph; ++j) {
            for (int i = 0; i < pw; ++i) {
                const std::size_t o4 = (static_cast<std::size_t>(j) * pw + i) * 4;
                if (o4 + 3 >= pxs.size() || !pxs[o4 + 3]) continue;
                float lx = static_cast<float>(i * 20) * inv, ly = static_cast<float>(j * 20) * inv;
                float dx, dy; world.apply(lx, ly, dx, dy);
                const int X = static_cast<int>(std::round(dx));
                const int Y = static_cast<int>(std::round(dy));
                Color col = cx.apply(Color(pxs[o4], pxs[o4 + 1], pxs[o4 + 2], pxs[o4 + 3]));
                col.a = clampU8(static_cast<int>(col.a * a + 0.5f));
                plot(buf, W, H, X, Y, col, d->blend);
            }
        }
    }
    // 时间轴帧内容已由 AVM2 重建为子显示对象（timelineBuilt）时，不再重复绘制整段精灵
    if (d->characterId && !d->timelineBuilt) {
        auto it = movie.characters.find(d->characterId);
        if (it != movie.characters.end() && it->second) {
            DisplayItem di;
            di.depth = static_cast<std::uint16_t>(d->depth < 0 ? 0xFFFF : d->depth);
            di.characterId = d->characterId;
            di.character = it->second;
            di.buttonState = d->buttonState;   // 按钮悬停/按下态
            di.ratio = d->ratio;              // Morph 形状补间比例
            di.matrix = Matrix{};            // 单位矩阵：world 已含对象变换
            di.cxform = cx;                  // 祖先累积 + 自身调色
            if (d->hasTextOverride) {        // 运行时数值覆盖时间轴 EditText 的初始文本
                di.textOverride = d->textOverride;
                di.hasTextOverride = true;
            } else if (d->hasText && !d->textData.empty() &&
                       it->second->kind == Character::Kind::EditText) {
                // AS3 的 tf.text 必须替换 DefineEditText 的 InitialText；此前只额外叠加
                // 一层动态文本，静态初始文本（如进度条 "0%"）仍留在画面上，百分比不更新。
                di.textOverride = d->textData;
                di.hasTextOverride = true;
                if (d->textFormatSet) {
                    // 运行时 TextFormat 覆盖 tag 初始格式，但排版仍用 tag 的文本域
                    // （bounds/边距/字体），位置与 Flash 一致。
                    di.hasTextFormat = true;
                    di.tfColor = d->textColor;
                    di.tfSize = d->textSize;
                    di.tfAlign = d->textAlign;
                }
                staticTextReplaced = true;
            }
            // MovieClip 用自己的 currentFrame（动画），其余用外层帧号
            int fIdx = (d->kind == fvm::ObjKind::MovieClip && d->currentFrame > 0)
                           ? d->currentFrame : frameIndex;
            if (g_dbgRenderCall == 180 && std::getenv("SWF_RENDER_DBG") &&
                (d->characterId == 370 || d->characterId == 372)) {
                static int _gn = 0;
                if (_gn < 8) {
                    const Shape* shp = nullptr;
                    if (it->second->kind == Character::Kind::Shape && it->second->shape)
                        shp = it->second->shape.get();
                    else if (it->second->kind == Character::Kind::Morph && it->second->morph)
                        shp = it->second->morph->start.get();
                    float px = 0, py = 0;
                    world.apply(0, 0, px, py);
                    std::fprintf(stderr,
                                 "[geo] cid=%d ratio=%.2f a=%.2f world=(%.4f,%.4f,%.4f,%.4f,%.1f,%.1f) "
                                 "screen=(%.1f,%.1f) shp=%d fills=%zu paths=%zu edges=%zu strokes=%zu "
                                 "bounds=(%.0f,%.0f)-(%.0f,%.0f)\n",
                                 d->characterId, d->ratio, a, world.sx, world.r0, world.r1,
                                 world.sy, world.tx, world.ty, px, py, (int)(shp != nullptr),
                                 shp ? shp->fillStyles.size() : 0,
                                 shp ? shp->fillPaths.size() : 0,
                                 shp ? shp->fillEdges.size() : 0,
                                 shp ? shp->strokePaths.size() : 0,
                                 shp ? static_cast<double>(shp->bounds.x0) : 0.0,
                                 shp ? static_cast<double>(shp->bounds.y0) : 0.0,
                                 shp ? static_cast<double>(shp->bounds.x1) : 0.0,
                                 shp ? static_cast<double>(shp->bounds.y1) : 0.0);
                    ++_gn;
                }
            }
            const bool dbgPix = g_dbgRenderCall == 180 && std::getenv("SWF_RENDER_DBG") &&
                                (d->characterId == 370 || d->characterId == 372);
            long long s0 = 0;
            if (dbgPix) {
                for (std::size_t k = 0; k < static_cast<std::size_t>(W) * H * 4; k += 97) s0 += buf[k];
            }
            // AVM2 运行时路径的整段角色静态绘制：内部嵌套的多帧剪辑（按钮状态、
            // 包装精灵里的 p5 扫光等）没有独立 DisplayObject 播放头，统一以本节点的
            // 播放头 fIdx 作为时钟推进（详见 renderItemInto 的 s_rtClockMode 注释）。
            bool prevRtClock = s_rtClockMode;
            s_rtClockMode = true;
            renderItemInto(di, world, movie.characters, buf, W, H, fIdx, a, d->blend);
            s_rtClockMode = prevRtClock;
            if (dbgPix) {
                long long s1 = 0;
                for (std::size_t k = 0; k < static_cast<std::size_t>(W) * H * 4; k += 97) s1 += buf[k];
                static int _pn = 0;
                if (_pn < 10) { std::fprintf(stderr, "[pix] cid=%d delta=%lld\n", d->characterId, s1 - s0); ++_pn; }
            }
        }
    }
    // AS3 Graphics 绘制命令回放（对象自身内容，位于运行时文本与子对象之下）
    if (d->graphics && !d->graphics->empty())
        renderGraphicsInto(*d, world, buf, W, H, a, d->blend);
    if (d->hasText && !d->textData.empty() && !staticTextReplaced)
        renderDynamicText(*d, world, movie, buf, W, H, a);
    // skipChildren：逐节点栅格缓存的 miss 路径只栅格化"自身内容"（角色/图形/动态文本），
    // 子树由调用方单独递归（子节点各自参与缓存），避免整棵子树被当作一个不可复用的整体。
    if (!skipChildren)
        renderRuntimeChildren(d->children, world, movie, buf, W, H, frameIndex, a, cx);
}

// PlaceObject3 FilterList 在运行时显示树同样要生效：把对象（含整棵子树）画进
// 离屏层，应用滤镜后再合成。静态 renderItemsWithClip 早已如此处理，此前只有
// 运行时路径丢失，导致 AVM2 场景里的发光/投影/模糊全部消失。

// ---- AS3 运行时遮罩（DisplayObject.mask = 兄弟对象）----
// 与时间轴 clipDepth 不同的语义：intro_17 的 frame8 执行
//   s1.mask = s2; s1.cacheAsBitmap = s2.cacheAsBitmap = true;
// s2 是一个 106/117 帧的逐帧扫光精灵（内含全黑 alpha 渐变层 cid370/372）。
// Flash 行为：s2 作为遮罩**自身不绘制**，s1 只在 s2 渲染结果 alpha>0 处显示，
// 扫光动画因此"飘过" s1。此前 mask 赋值只落进通用 props slot，渲染器从不读取：
// 后果一，s2 被当普通可见层直接画 → logo 上"多出一个扫光元素"；
// 后果二，s1 不被裁剪 → 扫光揭示效果消失，动画看起来静止。
// （g_maskExcluded / s_inMaskPass / buildMaskExclusions 定义在文件上方。）

void renderDisplayObject(const std::shared_ptr<fvm::DisplayObject>& d, const Matrix& parent,
                         const Movie& movie, std::uint8_t* buf, int W, int H,
                         int frameIndex, float alpha = 1.0f,
                         const ColorTransform& inheritedCx = ColorTransform{}) {
    if (!d) return;
    // 被任何对象引用为运行时遮罩：Flash 语义下它只作为裁剪形状，自身不显示、不接鼠标
    if (g_maskExcluded.count(d.get())) return;

    // ---- 带 AS3 mask 的对象：自身(含滤镜)渲染到离屏层，按遮罩层 alpha>0 二值裁剪后合成 ----
    if (d->mask) {
        rperf::Timer tmr(3);
        const std::size_t npix = static_cast<std::size_t>(W) * H;
        // parallelBands 工作线程经指针读取（堆内存，租约期内有效）；
        // 脏行登记仅主线程访问，安全。
        ScratchBuf s_layer(npix * 4, W * 4), s_mbuf(npix * 4, W * 4);

        renderDisplayObjectImpl(d, parent, movie, s_layer.data(), W, H, frameIndex, alpha, inheritedCx);
        if (d->filters && !d->filters->empty()) {
            std::vector<std::uint8_t> filt(s_layer.vec());   // 滤镜输入源快照
            std::memset(s_layer.data(), 0, npix * 4);
            applyFilters(*d->filters, filt, s_layer.data(), W, H, npix);
        }
        // 遮罩形状：直接调 Impl（不走本函数，避免被 g_maskExcluded 跳过），并置
        // s_inMaskPass 使全黑 alpha 渐变扫光层不被 isAlphaMaskShape 误跳。坐标沿用
        // d 的 parent——s1/s2 是兄弟，设备空间天然对齐；跨层级遮罩少见，接受此近似。
        // Flash：遮罩对象 visible=false 时其渲染结果为空 ⇒ 宿主被完全裁掉，此处一致。
        bool prevMaskPass = s_inMaskPass;
        s_inMaskPass = true;
        renderDisplayObjectImpl(d->mask, parent, movie, s_mbuf.data(), W, H, frameIndex, 1.0f,
                                ColorTransform{});
        s_inMaskPass = prevMaskPass;

        // 求两缓冲的非零行区间：合成只在遮罩行范围内做；同时按各自真实写过的行
        // 登记脏区（下一租约只重清这些行，省下整幅 3.9MB memset）。
        int my0 = H, my1 = -1, ly0 = H, ly1 = -1;
        for (int y = 0; y < H; ++y) {
            const std::uint8_t* am = s_mbuf.data() + static_cast<std::size_t>(y) * W * 4 + 3;
            const std::uint8_t* al = s_layer.data() + static_cast<std::size_t>(y) * W * 4 + 3;
            bool anyM = false, anyL = false;
            for (int x = 0; x < W; ++x) { if (am[x * 4]) { anyM = true; break; } }
            for (int x = 0; x < W; ++x) { if (al[x * 4]) { anyL = true; break; } }
            if (anyM) { if (y < my0) my0 = y; my1 = y; }
            if (anyL) { if (y < ly0) ly0 = y; ly1 = y; }
        }
        s_mbuf.noteRows(my0, my1);
        s_layer.noteRows(ly0, ly1);
        if (my1 < 0) return;   // 空遮罩 ⇒ 全部裁掉
        const std::uint8_t* mbd = s_mbuf.data();
        const std::uint8_t* lyr = s_layer.data();
        parallelBands(my0, my1, [&](int ya, int yb) {
            for (int y = ya; y <= yb; ++y) {
                std::size_t p = static_cast<std::size_t>(y) * W;
                for (int x = 0; x < W; ++x, ++p) {
                    if (mbd[p * 4 + 3] == 0) continue;        // 二值裁剪（Flash 遮罩语义）
                    const std::uint8_t* s = &lyr[p * 4];
                    if (s[3] == 0) continue;
                    std::uint8_t* dst = &buf[p * 4];
                    float sa = s[3] / 255.0f, da = dst[3] / 255.0f;
                    float outA = sa + da * (1.0f - sa);
                    if (outA <= 0.0f) continue;
                    dst[0] = static_cast<std::uint8_t>((s[0] * sa + dst[0] * da * (1.0f - sa)) / outA);
                    dst[1] = static_cast<std::uint8_t>((s[1] * sa + dst[1] * da * (1.0f - sa)) / outA);
                    dst[2] = static_cast<std::uint8_t>((s[2] * sa + dst[2] * da * (1.0f - sa)) / outA);
                    dst[3] = static_cast<std::uint8_t>(outA * 255.0f);
                }
            }
        });
        return;
    }

    if (d->filters && !d->filters->empty()) {
        rperf::Timer tmr(2);
        const std::size_t npix = static_cast<std::size_t>(W) * H;

        // ---- 滤镜子树缓存：子树内容/滤镜/变换/缓冲尺寸不变 ⇒ 重放合成序列 ----
        // 命中时逐位等于当帧 fresh 计算（源快照 + 相同函数 + 相同顺序，见
        // filtercache 头部正确性论证）。不满足资格的子树（含 AS3 遮罩/非 Normal
        // 混合/Video）返回 false 走原路径，输出不受开关影响。
        if (*filtercache::enabled() && filtercache::fcEligible(d, movie)) {
            const Matrix world = parent.post(displayLocalMatrix(*d));
            const float effA = alpha * static_cast<float>(d->alpha);
            // 有效 ColorTransform 与 Impl 的构建方式逐字段一致（ancestry post own）
            ColorTransform cx2;
            {
                ColorTransform own;
                own.hasMult = true; own.hasAdd = true;
                own.mr = static_cast<float>(d->cxMr); own.mg = static_cast<float>(d->cxMg);
                own.mb = static_cast<float>(d->cxMb); own.ma = 1.0f;
                own.ar = static_cast<float>(d->cxAr); own.ag = static_cast<float>(d->cxAg);
                own.ab = static_cast<float>(d->cxAb); own.aa = 0.0f;
                cx2 = inheritedCx.post(own);
            }
            filtercache::Key k;
            k.node = d.get();
            k.subtree = filtercache::fcSubtreeFp(d, frameIndex);
            std::uint64_t fh = 1469598103934665603ull;
            filtercache::fcFpFilters(fh, *d->filters);
            k.filters = fh;
            k.w0 = world.sx; k.w1 = world.r0; k.w2 = world.r1;
            k.w3 = world.sy; k.w4 = world.tx; k.w5 = world.ty;
            k.alpha = effA;
            k.cx0 = cx2.mr; k.cx1 = cx2.mg; k.cx2 = cx2.mb; k.cx3 = cx2.ma;
            k.cx4 = cx2.ar; k.cx5 = cx2.ag; k.cx6 = cx2.ab; k.cx7 = cx2.aa;
            k.W = W; k.H = H;
            if (filtercache::fcBegin(k, buf)) return;
            // ---- miss：原路径 + 捕获合成序列 ----
            std::vector<filtercache::Composite> cap;
            ScratchBuf layer(npix * 4, W * 4);
            renderDisplayObjectImpl(d, parent, movie, layer.data(), W, H,
                                    frameIndex, alpha, inheritedCx);
            int ry0 = 0, ry1 = -1;
            applyFilters(*d->filters, layer.vec(), buf, W, H, npix, &ry0, &ry1, &cap);
            layer.noteRows(ry0, ry1);
            filtercache::fcFinishMiss(k, cap, buf);   // 未命中且非空才入表（内部处理）
            return;
        }

        ScratchBuf layer(npix * 4, W * 4);
        renderDisplayObjectImpl(d, parent, movie, layer.data(), W, H,
                                frameIndex, alpha, inheritedCx);
        int ry0 = 0, ry1 = -1;
        applyFilters(*d->filters, layer.vec(), buf, W, H, npix, &ry0, &ry1);
        layer.noteRows(ry0, ry1);
        return;
    }
    // ---- 逐节点自身内容栅格缓存（普通分支；mask/滤镜分支已先行 return）----
    // 命中：只合成缓存包围盒；未命中：自身内容画进全帧透明层、裁包围盒入表后合成。
    // 两种情况子节点都照常单独递归（各自参与缓存）。
    // 与 renderDisplayObjectImpl 的早退保持一致：不可见 / 裁剪层（clipDepth）自身
    // 不绘制也不递归子节点；全黑 alpha 渐变遮罩形状在普通通道不绘制——若无这些
    // 守卫，命中路径会对本应整体跳过的节点误递归子树或误画遮罩形状。
    if (!d->visible) return;
    if (d->clipDepth > 0) return;
    if (!s_inMaskPass && isAlphaMaskShape(*d, movie)) return;
    // 自身内容 = 角色(未 timelineBuilt) + AS3 Graphics + 动态文本；纯容器（只有子节点）
    // 没有可缓存内容，走直连 Impl（只递归子树），避免每帧为一空层付出整幅清零+扫描。
    const bool hasOwnContent = ((d->characterId && !d->timelineBuilt) ||
                               (d->graphics && !d->graphics->empty()) ||
                               (d->hasText && !d->textData.empty()));
    // 门控必须解引用：enabled() 返回 const bool*，指针在布尔上下文中永真，
    // 不解引用会让 SWF_RASTER_CACHE 开关失效（每个有自身内容的节点每帧都走
    // miss 路径：4MB 层分配 + 全帧 alpha 扫描 + 合成），表现为 5.5× 渲染回退。
    if (*rastercache::enabled() && hasOwnContent) {
        const Matrix world = parent.post(displayLocalMatrix(*d));
        const float a = alpha * static_cast<float>(d->alpha);
        ColorTransform ownCx;
        ownCx.hasMult = true; ownCx.hasAdd = true;
        ownCx.mr = static_cast<float>(d->cxMr); ownCx.mg = static_cast<float>(d->cxMg);
        ownCx.mb = static_cast<float>(d->cxMb); ownCx.ma = 1.0f;
        ownCx.ar = static_cast<float>(d->cxAr); ownCx.ag = static_cast<float>(d->cxAg);
        ownCx.ab = static_cast<float>(d->cxAb); ownCx.aa = 0.0f;
        const ColorTransform cx = inheritedCx.post(ownCx);
        // 角色帧选择：必须与 renderDisplayObjectImpl 取 renderItemInto 的帧号一致，
        // 否则时间轴 2 帧循环下会拿第 0 帧缓存服务第 1 帧（多帧 Sprite/Button 角色
        // 按外层 frameIndex 取帧；MovieClip 用自身播放头）。纯 AS3 Graphics / 动态文本
        // 与帧号无关，恒取 0 以合并为单一键（压缩工作集）。
        const bool rendersCharacter = (d->characterId && !d->timelineBuilt);
        const int fIdx = rendersCharacter
                             ? ((d->kind == fvm::ObjKind::MovieClip && d->currentFrame > 0)
                                    ? d->currentFrame : frameIndex)
                             : 0;
        const bool _rcHit = rastercache::begin(d.get(), world, a, cx, fIdx, movie, buf, W, H);
        if (_rcHit) {
            renderRuntimeChildren(d->children, world, movie, buf, W, H, frameIndex, a, cx);
            return;
        }
        std::vector<std::uint8_t> layer(static_cast<std::size_t>(W) * H * 4, 0);
        renderDisplayObjectImpl(d, parent, movie, layer.data(), W, H, frameIndex, alpha,
                                inheritedCx, /*skipChildren=*/true);
        // 重建 Key（begin 已按同一算法计算过各分量）
        rastercache::Key k;
        k.node = d.get();
        k.content = rastercache::contentFingerprint(*d);
        k.w0 = world.sx; k.w1 = world.r0; k.w2 = world.r1;
        k.w3 = world.sy; k.w4 = world.tx; k.w5 = world.ty;
        k.alpha = a;
        k.cx0 = cx.mr; k.cx1 = cx.mg; k.cx2 = cx.mb; k.cx3 = cx.ma;
        k.cx4 = cx.ar; k.cx5 = cx.ag; k.cx6 = cx.ab; k.cx7 = cx.aa;
        k.W = W; k.H = H;
        k.fIdx = fIdx;
        rastercache::finishMiss(k, layer.data(), W, H, buf);
        renderRuntimeChildren(d->children, world, movie, buf, W, H, frameIndex, a, cx);
        return;
    }
    renderDisplayObjectImpl(d, parent, movie, buf, W, H, frameIndex, alpha, inheritedCx);
}

}  // namespace

// ---- 静态帧跳过：渲染输入集指纹（sceneFingerprint）----
// renderFrameWithItems 的输出是"渲染输入集"的确定性函数：同一输入集必产出
// 相同像素。Player::render 逐 tick 重算本指纹，与上一帧相同即复用旧缓冲，
// 跳过整帧软件光栅化（dress-up 等大量静止帧的主要收益来源）。
// 完备性原则：多含一项只导致多余重绘（安全），漏一项可能导致陈旧画面（危险）。
// 因此凡进入 renderFrameWithItems 任一分支且影响输出的输入都必须进指纹：
//   * 背景色、frameSize（根矩阵）、targetW/H（setupSurface 全部输入）；
//   * runtimeStage 整棵树：每个节点经 renderDisplayObject/Impl 的全部读取面
//     （rastercache::contentFingerprint 覆盖自身内容项，世界变换由祖先节点的
//     变换项经 parent 递推隐含——祖先变了世界必变），外加 children/mask/
//     filters（contentFingerprint 非递归，须显式补齐）；
//   * AVM1 遗留分支（runtimeStage 为空时才渲染）的 items 递归；
//   * frameIndex：当且仅当它确实被消费。消费点（逐一核对）：
//       - 遗留 Sprite：idx = frameIndex - birthFrame / childFrame = frameIndex；
//       - 遗留 Video：upper_bound(frameIndex + 1)；
//       - 运行时节点：renderDisplayObjectImpl 的 fIdx 规则——仅
//         characterId && !timelineBuilt 且非"带正播放头 MovieClip"的节点
//         用根帧号取帧（MovieClip 用自身 currentFrame，已进内容指纹）；
//       - clipDepth 遮罩组不读 frameIndex；mask 子树继承宿主 frameIndex，
//         由同一规则经 mask 节点自身的 characterId/timelineBuilt/kind 判定。
//     过度包含（consumed 误判为真）只是每帧重绘、安全；漏判才会陈旧，
//     故判定按"最宽"口径。
namespace {

constexpr std::uint64_t kFNV64 = 1469598103934665603ull;
constexpr std::uint64_t kFNVPrime = 1099511628211ull;

// SWF_FP_DBG 诊断：逐 tick 保存运行时树节点快照（内容指纹 + 身份字段），
// 指纹变化时输出"新增/消失/内容变化"的节点明细，定位 0% 跳过率的来源
// （节点指针每帧重建？frameIndex 被消费？还是真实动画）。
struct FpDbg {
    struct Snap { std::uint64_t fp = 0; std::uint16_t cid = 0; int kind = 0; int curFrame = 0; bool built = false; };
    std::map<const fvm::DisplayObject*, Snap> prev, cur;
    bool on = false;
    int n = 0;
    long long stable = 0;   // 连续"树逐节点完全相同"的 tick 数
    std::uint64_t lastH = 0; bool haveH = false; long long hChanged = 0;
    FpDbg() { const char* v = std::getenv("SWF_FP_DBG"); on = v && v[0] != '0' && v[0] != '\0'; }
};
FpDbg g_fpdbg;

inline void sfp(std::uint64_t& h, std::uint64_t v) { h ^= v; h *= kFNVPrime; }
inline void sfp32(std::uint64_t& h, std::uint32_t v) { h ^= v; h *= kFNVPrime; }
inline void sfdbl(std::uint64_t& h, double v) {
    std::uint64_t b; std::memcpy(&b, &v, 8); sfp(h, b);
}
inline void sfptr(std::uint64_t& h, const void* p) {
    const auto* b = reinterpret_cast<const std::uint8_t*>(&p);
    for (int i = 0; i < static_cast<int>(sizeof(p)); ++i) { h ^= b[i]; h *= kFNVPrime; }
}
inline void sfstr(std::uint64_t& h, const std::string& s) {
    for (char ch : s) { h ^= static_cast<std::uint8_t>(ch); h *= kFNVPrime; }
    h ^= 0xFFu; h *= kFNVPrime;   // 与 rastercache::fstr 一致：定界，避免前缀歧义
}

void sfpFilter(std::uint64_t& h, const Filter& f) {
    sfp32(h, static_cast<std::uint32_t>(f.kind));
    sfp(h, static_cast<std::uint64_t>(f.color.r) << 24 | static_cast<std::uint64_t>(f.color.g) << 16 |
          static_cast<std::uint64_t>(f.color.b) << 8 | f.color.a);
    sfp(h, static_cast<std::uint64_t>(f.highlight.r) << 24 | static_cast<std::uint64_t>(f.highlight.g) << 16 |
          static_cast<std::uint64_t>(f.highlight.b) << 8 | f.highlight.a);
    float v;
    std::memcpy(&v, &f.blurX, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    std::memcpy(&v, &f.blurY, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    std::memcpy(&v, &f.angle, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    std::memcpy(&v, &f.distance, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    std::memcpy(&v, &f.strength, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    sfp32(h, static_cast<std::uint32_t>(f.inner) | (static_cast<std::uint32_t>(f.knockout) << 1) |
            (static_cast<std::uint32_t>(f.onTop) << 2) | (static_cast<std::uint32_t>(f.passes) << 3));
    sfp32(h, static_cast<std::uint32_t>(f.gradientColors.size()));
    for (const auto& c : f.gradientColors)
        sfp(h, static_cast<std::uint64_t>(c.r) << 24 | static_cast<std::uint64_t>(c.g) << 16 |
              static_cast<std::uint64_t>(c.b) << 8 | c.a);
    sfp32(h, static_cast<std::uint32_t>(f.gradientRatios.size()));
    for (auto r : f.gradientRatios) sfp32(h, r);
    sfp32(h, f.gradientType);
    sfp32(h, static_cast<std::uint32_t>(f.convMatrix.size()));
    for (float cf : f.convMatrix) {
        std::memcpy(&v, &cf, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    }
    sfp32(h, static_cast<std::uint32_t>(f.convW) | (static_cast<std::uint32_t>(f.convH) << 12));
    std::memcpy(&v, &f.convDivisor, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    std::memcpy(&v, &f.convBias, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    sfp(h, static_cast<std::uint64_t>(f.convColor.r) << 24 | static_cast<std::uint64_t>(f.convColor.g) << 16 |
          static_cast<std::uint64_t>(f.convColor.b) << 8 | f.convColor.a);
    sfp32(h, static_cast<std::uint32_t>(f.convClamp) | (static_cast<std::uint32_t>(f.convPreserveAlpha) << 1));
    for (float cm : f.colorMatrix) {
        std::memcpy(&v, &cm, 4); sfp32(h, *reinterpret_cast<std::uint32_t*>(&v));
    }
}

void sfpLegacyItem(std::uint64_t& h, const DisplayItem& it) {
    sfp32(h, it.depth);
    sfptr(h, it.character.get());
    sfp32(h, it.characterId);
    // 静态 matrix 或运行时覆盖（hasRt 时 matrix 不参与，rt* 接管）
    sfdbl(h, it.matrix.sx); sfdbl(h, it.matrix.sy); sfdbl(h, it.matrix.r0);
    sfdbl(h, it.matrix.r1); sfdbl(h, it.matrix.tx); sfdbl(h, it.matrix.ty);
    sfp32(h, static_cast<std::uint32_t>(it.cxform.hasMult) | (static_cast<std::uint32_t>(it.cxform.hasAdd) << 1));
    sfdbl(h, it.cxform.mr); sfdbl(h, it.cxform.mg); sfdbl(h, it.cxform.mb); sfdbl(h, it.cxform.ma);
    sfdbl(h, it.cxform.ar); sfdbl(h, it.cxform.ag); sfdbl(h, it.cxform.ab); sfdbl(h, it.cxform.aa);
    sfp32(h, it.clipDepth);
    sfp32(h, static_cast<std::uint32_t>(it.birthFrame));
    float rb; std::memcpy(&rb, &it.ratio, 4);
    sfp32(h, *reinterpret_cast<std::uint32_t*>(&rb));
    sfp32(h, static_cast<std::uint64_t>(it.blend) & 0xFFFFFFFFu);
    sfp32(h, static_cast<std::uint32_t>(it.hasMask));
    sfp32(h, static_cast<std::uint32_t>(it.filters.size()));
    for (const auto& f : it.filters) sfpFilter(h, f);
    sfstr(h, it.name);
    sfp32(h, static_cast<std::uint32_t>(it.clipInited));
    sfptr(h, it.clipVars.get());
    sfp32(h, static_cast<unsigned>(it.buttonState));
    sfp32(h, static_cast<std::uint32_t>(it.hasRt));
    sfdbl(h, it.rtX); sfdbl(h, it.rtY); sfdbl(h, it.rtScaleX); sfdbl(h, it.rtScaleY);
    sfdbl(h, it.rtRotation); sfdbl(h, it.rtAlpha);
    sfp32(h, static_cast<std::uint32_t>(it.rtVisible));
    sfp32(h, static_cast<unsigned>(it.rtFrame));
    sfp32(h, static_cast<std::uint32_t>(it.rtPlaying));
    sfp32(h, static_cast<std::uint32_t>(it.hasTextOverride));
    sfstr(h, it.textOverride);
    sfp32(h, static_cast<std::uint32_t>(it.hasTextFormat));
    sfp32(h, it.tfColor);
    sfp32(h, static_cast<std::uint32_t>(it.tfSize));
    sfp32(h, static_cast<std::uint32_t>(it.tfAlign));
    sfp32(h, static_cast<std::uint32_t>(it.spInit) | (static_cast<std::uint32_t>(it.spStopped) << 1));
    sfp32(h, static_cast<std::uint32_t>(it.dynamic));
    sfstr(h, it.maskName);
    sfp32(h, static_cast<std::uint32_t>(it.maskSource));
    sfp32(h, static_cast<std::uint32_t>(it.children.size()));
    for (const auto& c : it.children) sfpLegacyItem(h, c);
}

// 运行时节点：contentFingerprint 覆盖 renderDisplayObjectImpl 自身内容的全部读取面
// （变换/alpha/cx/visible/buttonState/ratio/timelineBuilt/currentFrame/graphics/文本/blend）。
// 这里补齐其非递归部分：children、mask、filters，并登记 frameIndex 消费。
// 早退守卫（!visible / clipDepth>0 / isAlphaMaskShape）只影响"画不画"，不影响
// "输入集"：画与不画的分支由已哈希字段（visible/clipDepth/characterId）决定，
// 同输入同分支，无需额外项。
void sfpRuntimeNode(std::uint64_t& h, const std::shared_ptr<fvm::DisplayObject>& d,
                    bool& consumed) {
    if (!d) return;
    sfptr(h, d.get());
    sfp(h, rastercache::contentFingerprint(*d));
    if (g_fpdbg.on) {
        FpDbg::Snap s;
        s.fp = h; s.cid = d->characterId; s.kind = static_cast<int>(d->kind);
        s.curFrame = d->currentFrame; s.built = d->timelineBuilt;
        g_fpdbg.cur[d.get()] = s;
    }
    // fIdx 规则：characterId && !timelineBuilt 且非"带正播放头 MovieClip"的节点
    // 按根帧号取帧（renderDisplayObjectImpl L3497-3499）。宽口径：mask 子树
    // 同样继承根帧号，经其自身字段走同一判定。
    if (d->characterId && !d->timelineBuilt &&
        !(d->kind == fvm::ObjKind::MovieClip && d->currentFrame > 0))
        consumed = true;
    sfp32(h, static_cast<std::uint32_t>(d->children.size()));
    // AS3 mask：宿主画完按遮罩 alpha 裁剪；遮罩形状自身不绘制、由
    // renderDisplayObjectImpl(d->mask, ...) 以 root frameIndex 绘制，故其
    // 整棵子树（含字符帧选择）都是渲染输入。
    if (d->mask) {
        sfptr(h, d->mask.get());
        sfpRuntimeNode(h, d->mask, consumed);
    }
    if (d->filters) {
        sfp32(h, static_cast<std::uint32_t>(d->filters->size()));
        for (const auto& f : *d->filters) sfpFilter(h, f);
    }
    for (const auto& c : d->children) sfpRuntimeNode(h, c, consumed);
}

// ---- 运行时显示树 -> sink（GPU 路径）------------------------------------

static void renderRuntimeChildrenToSink(IDisplayListSink& sink,
    const std::vector<std::shared_ptr<fvm::DisplayObject>>& children,
    const Matrix& parent, const Movie& movie,
    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
    int frameIndex, float alpha, const ColorTransform& cx);

static void renderRuntimeObjectToSink(IDisplayListSink& sink,
    const std::shared_ptr<fvm::DisplayObject>& d,
    const Matrix& parent, const Movie& movie,
    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
    int frameIndex, float alpha, const ColorTransform& inheritedCx,
    bool skipChildren = false);

static void renderRuntimeObjectImplToSink(IDisplayListSink& sink,
    const std::shared_ptr<fvm::DisplayObject>& d,
    const Matrix& parent, const Movie& movie,
    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
    int frameIndex, float alpha, const ColorTransform& inheritedCx,
    bool skipChildren = false);

static void renderGraphicsToSink(IDisplayListSink& sink, const fvm::DisplayObject& d,
                                 const Matrix& world, float alphaMul, BlendMode bm) {
    if (!d.graphics || d.graphics->empty()) return;
    auto toTw = [](double v) { return static_cast<float>(v * 20.0); };
    ColorTransform noCx;
    struct SubPath { std::vector<std::pair<float,float>> pts; bool closed = false; };
    std::vector<SubPath> curFillPaths;
    SubPath curSub;
    bool fillOn = false; float fillAlpha = 1.0f; Color fillColor(0,0,0,255);
    float strokeW = 0.0f; float strokeAlpha = 1.0f; Color strokeColor(0,0,0,255);
    auto drawTransient = [&](const Shape& sh, float aMul) {
        for (std::size_t i = 0; i < sh.fillStyles.size(); ++i)
            sink.drawTransientFill(sh, i, world, noCx, bm, aMul);
        for (std::size_t i = 0; i < sh.lineStyles.size(); ++i)
            sink.drawTransientStroke(sh, i, world, noCx, bm, aMul);
    };
    auto setColor = [](Color& c, std::uint32_t argb) {
        c = Color((std::uint8_t)((argb>>16)&0xFF),(std::uint8_t)((argb>>8)&0xFF),(std::uint8_t)(argb&0xFF),(std::uint8_t)(argb>>24));
    };
    auto closeSubpath = [&]() { if (curSub.pts.size() >= 2) curFillPaths.push_back(curSub); curSub = SubPath{}; };
    auto flushFill = [&]() {
        closeSubpath();
        if (fillOn && !curFillPaths.empty()) {
            Shape shape; shape.usesWinding = true;
            FillStyle fs; fs.kind = FillKind::Solid; fs.color = fillColor; shape.fillStyles.push_back(fs);
            std::vector<Contour> contours;
            for (auto& sp : curFillPaths) {
                if (sp.pts.size() < 3) continue;
                Contour fc; for (auto& p : sp.pts) { fc.xs.push_back(p.first); fc.ys.push_back(p.second); }
                contours.push_back(std::move(fc));
            }
            if (!contours.empty()) { shape.fillPaths.push_back(std::move(contours)); drawTransient(shape, alphaMul * fillAlpha); }
        }
        curFillPaths.clear(); fillOn = false;
    };
    auto addStrokeSeg = [&](float x0,float y0,float x1,float y1){
        if(!(strokeW>0.0f)) return; float dx=x1-x0,dy=y1-y0,len=std::sqrt(dx*dx+dy*dy); if(len<=1e-6f) return;
        float nx=-dy/len*strokeW*0.5f, ny=dx/len*strokeW*0.5f;
        Shape ss; ss.usesWinding=true; FillStyle fs; fs.kind=FillKind::Solid; fs.color=strokeColor; ss.fillStyles.push_back(fs);
        Contour fc; fc.xs={x0+nx,x1+nx,x1-nx,x0-nx}; fc.ys={y0+ny,y1+ny,y1-ny,y0-ny}; ss.fillPaths.push_back({fc});
        drawTransient(ss, alphaMul*strokeAlpha);
    };
    auto lineToPt = [&](float x,float y){ if(curSub.pts.empty()){curSub.pts.emplace_back(x,y);return;} auto p=curSub.pts.back(); addStrokeSeg(p.first,p.second,x,y); curSub.pts.emplace_back(x,y); };
    auto addLoop = [&](const std::vector<std::pair<float,float>>& pts){ if(pts.size()<3) return; SubPath sp; sp.pts=pts; sp.closed=true; curFillPaths.push_back(std::move(sp)); };
    auto ellipseLoop = [&](float cxp,float cyp,float rx,float ry){ if(rx<=0||ry<=0) return; std::vector<std::pair<float,float>> pts; for(int i=0;i<40;++i){float a=(float)i*6.28318530718f/40; pts.emplace_back(cxp+std::cos(a)*rx,cyp+std::sin(a)*ry);} addLoop(pts); };

    for (const auto& cmd : *d.graphics) {
        switch (cmd.op) {
            case fvm::GraphicsCmd::Op::BeginFill: closeSubpath(); curFillPaths.clear(); fillOn=true; setColor(fillColor,cmd.color); fillAlpha=(float)(cmd.color>>24)/255.0f; break;
            case fvm::GraphicsCmd::Op::EndFill: flushFill(); break;
            case fvm::GraphicsCmd::Op::LineStyle: strokeW=(cmd.a==cmd.a && cmd.a>0.0)?toTw(cmd.a):0.0f; setColor(strokeColor,cmd.color); strokeAlpha=(float)(cmd.color>>24)/255.0f; break;
            case fvm::GraphicsCmd::Op::MoveTo: closeSubpath(); curSub.pts.emplace_back(toTw(cmd.x),toTw(cmd.y)); break;
            case fvm::GraphicsCmd::Op::LineTo: lineToPt(toTw(cmd.x),toTw(cmd.y)); break;
            case fvm::GraphicsCmd::Op::CurveTo: { float x0=0,y0=0; if(!curSub.pts.empty()){x0=curSub.pts.back().first;y0=curSub.pts.back().second;} for(int i=1;i<=12;++i){float t=(float)i/12,u=1-t; lineToPt(u*u*x0+2*u*t*toTw(cmd.cx)+t*t*toTw(cmd.x), u*u*y0+2*u*t*toTw(cmd.cy)+t*t*toTw(cmd.y));} break; }
            case fvm::GraphicsCmd::Op::Rect: { closeSubpath(); float x=toTw(cmd.x),y=toTw(cmd.y),x1=toTw(cmd.x+cmd.w),y1=toTw(cmd.y+cmd.h); addLoop({{x,y},{x1,y},{x1,y1},{x,y1}}); break; }
            case fvm::GraphicsCmd::Op::RoundRect: { closeSubpath(); float x=toTw(cmd.x),y=toTw(cmd.y),x1=toTw(cmd.x+cmd.w),y1=toTw(cmd.y+cmd.h); float r=toTw(cmd.r),rx=std::min(r,(x1-x)*0.5f),ry=std::min(r,(y1-y)*0.5f); if(rx<=0||ry<=0){addLoop({{x,y},{x1,y},{x1,y1},{x,y1}});break;} std::vector<std::pair<float,float>> pts; auto arc=[&](float acx,float acy,float a0,float a1){for(int i=0;i<=8;++i){float a=a0+(a1-a0)*i/8; pts.emplace_back(acx+std::cos(a)*rx,acy+std::sin(a)*ry);}}; arc(x1-rx,y+ry,-1.57079632679f,0); arc(x1-rx,y1-ry,0,1.57079632679f); arc(x+rx,y1-ry,1.57079632679f,3.14159265359f); arc(x+rx,y+ry,3.14159265359f,4.71238898038f); addLoop(pts); break; }
            case fvm::GraphicsCmd::Op::Circle: closeSubpath(); ellipseLoop(toTw(cmd.x),toTw(cmd.y),toTw(cmd.r),toTw(cmd.r)); break;
            case fvm::GraphicsCmd::Op::Ellipse: closeSubpath(); ellipseLoop(toTw(cmd.x+cmd.w*0.5),toTw(cmd.y+cmd.h*0.5),toTw(cmd.w*0.5),toTw(cmd.h*0.5)); break;
        }
    }
    flushFill();
}

static void renderPlainDynamicTextToSink(IDisplayListSink& sink, const fvm::DisplayObject& d,
                                         const Matrix& world, const Movie& movie, float alpha) {
    const FontGlyphs* fg = nullptr;
    if (!d.textFont.empty())
        for (const auto& kv : movie.characters)
            if (kv.second && kv.second->font && kv.second->font->name == d.textFont) { fg = kv.second->font.get(); break; }
    if (!fg) fg = editTextFont(d, movie);
    FontGlyphs deviceFont; if (!fg) { deviceFont.name = d.textFont.empty() ? editTextFontClass(d, movie) : d.textFont; fg = &deviceFont; }
    const float fontHeight = static_cast<float>(d.textSize) * 20.0f;
    if (fontHeight <= 0.0f || d.textData.empty()) return;
    const TextMetrics tm = textMetrics(*fg, fontHeight);
    Color col((std::uint8_t)((d.textColor>>16)&0xFF),(std::uint8_t)((d.textColor>>8)&0xFF),(std::uint8_t)(d.textColor&0xFF),(std::uint8_t)((d.textColor>>24)&0xFF));
    ColorTransform noCx;
    // 与软件光栅路径一致：先切行测量，再按 align 在文本域宽度内定位整行。
    struct SChar { std::uint32_t code; const Shape* gs; float adv; };
    std::vector<std::vector<SChar>> lines(1);
    {
        std::uint32_t prev = 0;
        for (std::uint32_t ch : utf8Codes(d.textData)) {
            if (ch == (std::uint32_t)'\r') continue;
            if (ch == (std::uint32_t)'\n') { lines.emplace_back(); prev = 0; continue; }
            int gi = -1; const Shape* gs = nullptr;
            auto it = fg->codeToGlyph.find((int)ch);
            if (it != fg->codeToGlyph.end() && it->second >= 0 && it->second < (int)fg->shapes.size()) { gi = it->second; gs = fg->shapes[(size_t)gi].get(); }
            if (gs && ch >= 0x2E80u) gs = nullptr;   // CJK 缺失字形：回退设备字体
            const float adv = glyphAdvanceTwips(*fg, gi, gs, 0.0f, tm) + kerningUnits(*fg, prev, ch) * tm.scale;
            lines.back().push_back({ ch, gs, adv });
            prev = ch;
        }
    }
    float blockW = 0.0f;
    for (const auto& ln : lines) { float w = 0.0f; for (const auto& c : ln) w += c.adv; blockW = std::max(blockW, w); }
    float fieldW = static_cast<float>(d.textFieldW) * 20.0f;
    if (fieldW <= 0.0f) fieldW = blockW;
    const float marginL = static_cast<float>(d.textLeftMargin) * 20.0f;
    const float marginR = static_cast<float>(d.textRightMargin) * 20.0f;
    float availW = fieldW - marginL - marginR;
    if (availW < 0.0f) availW = 0.0f;
    const int align = d.textAlign;
    float penY = 0.0f;
    for (const auto& ln : lines) {
        float lineW = 0.0f;
        for (const auto& c : ln) lineW += c.adv;
        float penX = marginL;
        if (align == 1) penX += availW - lineW;
        else if (align == 2) penX += (availW - lineW) * 0.5f;
        for (const auto& c : ln) {
            const float gsScale = c.gs ? tm.scale : tm.deviceScale;
            if (c.gs) {
                Matrix ms; ms.sx = gsScale; ms.sy = gsScale;
                Matrix mt; mt.tx = penX; mt.ty = penY + tm.ascent;
                Matrix gm = world.post(ms).post(mt);
                snapTextGlyph(*fg, gm);   // 运行时 TextField 同样按字体对齐区做 grid-fit
                sink.drawGlyph(*c.gs, gm, col, noCx, BlendMode::Normal, alpha);
            }
            penX += c.adv;
        }
        penY += tm.lineH;
    }
}

// htmlText 的 run 绘制：每个 run 自带字体/字号/颜色/粗斜体/下划线，按行排版。
// 行内若 run.align 要求居中/右对齐，则以本块最宽行为基准对齐（没有字段宽度可用）。
static void renderDynamicTextToSink(IDisplayListSink& sink, const fvm::DisplayObject& d,
                                    const Matrix& world, const Movie& movie, float alpha) {
    if (d.textRuns.empty()) {
        renderPlainDynamicTextToSink(sink, d, world, movie, alpha);
        return;
    }
    struct Cell {
        std::uint32_t code = 0;
        const FontGlyphs* fg = nullptr;
        const Shape* shape = nullptr;
        float adv = 0.0f;
        TextMetrics tm;
        std::uint32_t color = 0;
        bool bold = false, italic = false, underline = false;
        int align = 0;
    };
    std::map<std::string, FontGlyphs> deviceFonts;
    auto findFont = [&](const std::string& face) -> const FontGlyphs* {
        if (!face.empty()) {
            const FontGlyphs* best = nullptr;
            for (const auto& kv : movie.characters) {
                if (!kv.second || !kv.second->font) continue;
                const std::string& n = kv.second->font->name;
                if (n == face) return kv.second->font.get();
                if (best == nullptr && n.find(face) != std::string::npos) best = kv.second->font.get();
            }
            if (best) return best;
        }
        FontGlyphs& df = deviceFonts[face];
        df.name = face;
        return &df;
    };
    std::vector<std::vector<Cell>> lines(1);
    for (const auto& run : d.textRuns) {
        const std::string face = run.font.empty() ? d.textFont : run.font;
        const int px = run.size > 0 ? run.size : d.textSize;
        if (px <= 0 || run.text.empty()) continue;
        const FontGlyphs* fg = findFont(face);
        const TextMetrics tm = textMetrics(*fg, static_cast<float>(px) * 20.0f);
        const std::uint32_t col = run.hasColor ? run.color : d.textColor;
        std::uint32_t prev = 0;
        for (std::uint32_t ch : utf8Codes(run.text)) {
            if (ch == '\r') continue;
            if (ch == '\n') { lines.emplace_back(); prev = 0; continue; }
            int gi = -1;
            const Shape* gs = nullptr;
            auto it = fg->codeToGlyph.find(static_cast<int>(ch));
            if (it != fg->codeToGlyph.end() && it->second >= 0 &&
                it->second < static_cast<int>(fg->shapes.size())) {
                gi = it->second;
                gs = fg->shapes[static_cast<std::size_t>(gi)].get();
            }
            float deviceAdv = 0.0f;
#ifdef _WIN32
            if (!gs) deviceAdv = deviceGlyph(fg->name, ch, run.italic, run.bold).advanceEm;
#endif
            Cell c;
            c.code = ch; c.fg = fg; c.shape = gs;
            c.adv = glyphAdvanceTwips(*fg, gi, gs, deviceAdv, tm) +
                    kerningUnits(*fg, prev, ch) * tm.scale;
            c.tm = tm;
            c.color = col;
            c.bold = run.bold; c.italic = run.italic; c.underline = run.underline;
            c.align = run.align;
            lines.back().push_back(c);
            prev = ch;
        }
    }
    float blockW = 0.0f;
    for (const auto& ln : lines) {
        float w = 0.0f;
        for (const auto& c : ln) w += c.adv;
        blockW = std::max(blockW, w);
    }
    ColorTransform noCx;
    float lineTop = 0.0f;
    for (const auto& ln : lines) {
        if (ln.empty()) { lineTop += 20.0f; continue; }
        int align = 0;
        for (const auto& c : ln) if (c.align >= 0) { align = c.align; break; }
        float lineW = 0.0f, ascent = 0.0f, lineH = 0.0f;
        for (const auto& c : ln) {
            lineW += c.adv;
            ascent = std::max(ascent, c.tm.ascent);
            lineH = std::max(lineH, c.tm.lineH);
        }
        float penX = align == 1 ? blockW - lineW : (align == 2 ? (blockW - lineW) * 0.5f : 0.0f);
        for (const auto& c : ln) {
            const Color col(static_cast<std::uint8_t>((c.color >> 16) & 0xFF),
                            static_cast<std::uint8_t>((c.color >> 8) & 0xFF),
                            static_cast<std::uint8_t>(c.color & 0xFF),
                            static_cast<std::uint8_t>((c.color >> 24) & 0xFF));
            const float gsScale = c.shape ? c.tm.scale : c.tm.deviceScale;
            const float ty = lineTop + ascent;
            if (c.shape) {
                Matrix ms; ms.sx = gsScale; ms.sy = gsScale;
                Matrix mt; mt.tx = penX; mt.ty = ty;
                Matrix gm = world.post(ms).post(mt);
                snapTextGlyph(*c.fg, gm);   // 运行时 TextField 同样按字体对齐区做 grid-fit
                sink.drawGlyph(*c.shape, gm, col, noCx, BlendMode::Normal, alpha);
            }
            if (c.underline) {
                Shape sh; sh.usesWinding = true;
                FillStyle fs; fs.kind = FillKind::Solid; fs.color = col;
                sh.fillStyles.push_back(fs);
                Contour ct;
                const float uy = ty + 2.0f;
                ct.xs = { penX, penX + c.adv, penX + c.adv, penX };
                ct.ys = { uy, uy, uy + 20.0f, uy + 20.0f };
                sh.fillPaths.push_back({ ct });
                sink.drawTransientFill(sh, 0, world, noCx, BlendMode::Normal, alpha);
            }
            penX += c.adv;
        }
        lineTop += lineH;
    }
}

static void renderRuntimeObjectImplToSink(IDisplayListSink& sink,
    const std::shared_ptr<fvm::DisplayObject>& d,
    const Matrix& parent, const Movie& movie,
    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
    int frameIndex, float alpha, const ColorTransform& inheritedCx,
    bool skipChildren) {
    if (!d || !d->visible) return;
    if (d->clipDepth > 0) return;
    if (isAlphaMaskShape(*d, movie)) return;
    if (std::getenv("SWF_NODE_DBG"))
        std::fprintf(stderr, "[gnode] cid=%u kind=%d clip=%u filt=%zu mask=%d txt=%d kids=%zu depth=%d name=%s vis=%d\n",
                     (unsigned)d->characterId, (int)d->kind, (unsigned)d->clipDepth,
                     d->filters ? d->filters->size() : 0, (int)(bool)d->mask,
                     (int)d->hasText, d->children.size(), d->depth, d->name.c_str(),
                     (int)d->visible);
    Matrix world = parent.post(displayLocalMatrix(*d));
    float a = alpha * (float)d->alpha;
    ColorTransform ownCx; ownCx.hasMult=true; ownCx.hasAdd=true;
    ownCx.mr=(float)d->cxMr; ownCx.mg=(float)d->cxMg; ownCx.mb=(float)d->cxMb; ownCx.ma=1.0f;
    ownCx.ar=(float)d->cxAr; ownCx.ag=(float)d->cxAg; ownCx.ab=(float)d->cxAb; ownCx.aa=0.0f;
    const ColorTransform cx = inheritedCx.post(ownCx);
    // 运行时 BitmapData（AS3 动态位图）：自身像素即内容，
    // 不再按 characterId 取帧。
    if (d->bdPixels && d->bdW > 0 && d->bdH > 0 && !d->bdPixels->empty()) {
        sink.drawRuntimeBitmap(d->bdPixels->data(), d->bdW, d->bdH, d->bdScale,
                               world, cx, d->blend, a);
    }
    bool staticTextReplaced = false;
    if (d->characterId && !d->timelineBuilt) {
        auto it = movie.characters.find(d->characterId);
        if (it != movie.characters.end() && it->second) {
            DisplayItem di;
            di.depth = (std::uint16_t)(d->depth < 0 ? 0xFFFF : d->depth);
            di.characterId = d->characterId; di.character = it->second;
            di.buttonState = d->buttonState; di.ratio = d->ratio;
            di.matrix = Matrix{}; di.cxform = cx;
            if (d->hasTextOverride) { di.textOverride = d->textOverride; di.hasTextOverride = true; }
            else if (d->hasText && !d->textData.empty() && it->second->kind == Character::Kind::EditText) {
                di.textOverride = d->textData; di.hasTextOverride = true;
                if (d->textFormatSet) {
                    di.hasTextFormat = true; di.tfColor = d->textColor;
                    di.tfSize = d->textSize; di.tfAlign = d->textAlign;
                }
                staticTextReplaced = true;
            }
            int fIdx = (d->kind == fvm::ObjKind::MovieClip && d->currentFrame > 0) ? d->currentFrame : frameIndex;
            bool prevRtClock = s_rtClockMode; s_rtClockMode = true;
            renderItemIntoSink(sink, di, world, dict, fIdx, a, d->blend, ColorTransform{});
            s_rtClockMode = prevRtClock;
        }
    }
    if (d->graphics && !d->graphics->empty()) renderGraphicsToSink(sink, *d, world, a, d->blend);
    if (d->hasText && !d->textData.empty() && !staticTextReplaced) renderDynamicTextToSink(sink, *d, world, movie, a);
    if (!skipChildren) renderRuntimeChildrenToSink(sink, d->children, world, movie, dict, frameIndex, a, cx);
}

static void renderRuntimeObjectToSink(IDisplayListSink& sink,
    const std::shared_ptr<fvm::DisplayObject>& d,
    const Matrix& parent, const Movie& movie,
    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
    int frameIndex, float alpha, const ColorTransform& inheritedCx,
    bool skipChildren) {
    if (!d) return;
    if (g_maskExcluded.count(d.get())) return;
    // clipDepth>0 的对象是遮罩宿主：自身不绘制（其几何只作为裁剪形状），
    // 由 renderRuntimeChildrenToSink 的 clipDepth 分支单独处理。
    if (d->clipDepth > 0) return;
    if (d->mask) {
        if (std::getenv("SWF_NODE_DBG"))
            std::fprintf(stderr, "[gmask] host cid=%u mask cid=%u (mask branch)\n",
                         (unsigned)d->characterId, (unsigned)d->mask->characterId);
        std::vector<std::pair<const Shape*, Matrix>> rawMasks;
        std::vector<std::shared_ptr<Shape>> ownedMasks;
        // 运行时遮罩：按 DisplayObject 树递归收集当前帧的遮罩几何，
        // 覆盖库元件首帧之外的嵌套精灵/子节点，避免遮罩在动画中退化。
        collectRuntimeMaskShapes(*d->mask, movie, Matrix{}, rawMasks, ownedMasks);
        if (std::getenv("SWF_MASK_DBG"))
            std::fprintf(stderr, "[as3mask] obj=%s cid=%u mask=%s cid=%u shapes=%zu\n",
                         d->name.c_str(), (unsigned)d->characterId,
                         d->mask->name.c_str(), (unsigned)d->mask->characterId, rawMasks.size());
        if (!rawMasks.empty()) {
            Matrix wm = parent.post(displayLocalMatrix(*d->mask));
            std::vector<MaskShape> masks; masks.reserve(rawMasks.size());
            for (const auto& mk : rawMasks) masks.push_back({mk.first, wm.post(mk.second)});
            if (d->filters && !d->filters->empty()) sink.beginFilteredLayer(*d->filters);
            sink.pushMask(masks);
            renderRuntimeObjectImplToSink(sink,d,parent,movie,dict,frameIndex,alpha,inheritedCx,skipChildren);
            sink.popMask();
            if (d->filters && !d->filters->empty()) sink.endFilteredLayer();
            return;
        }
        if (std::getenv("SWF_NODE_DBG"))
            std::fprintf(stderr, "[gmask] host cid=%u mask cid=%u: no mask shapes (mask not applied)\n",
                         (unsigned)d->characterId, (unsigned)d->mask->characterId);
    }
    if (d->filters && !d->filters->empty()) { sink.beginFilteredLayer(*d->filters); renderRuntimeObjectImplToSink(sink,d,parent,movie,dict,frameIndex,alpha,inheritedCx,skipChildren); sink.endFilteredLayer(); return; }
    renderRuntimeObjectImplToSink(sink,d,parent,movie,dict,frameIndex,alpha,inheritedCx,skipChildren);
}

static void renderRuntimeChildrenToSink(IDisplayListSink& sink,
    const std::vector<std::shared_ptr<fvm::DisplayObject>>& children,
    const Matrix& parent, const Movie& movie,
    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
    int frameIndex, float alpha, const ColorTransform& cx) {
    const int n = (int)children.size();
    int i = 0;
    while (i < n) {
        const auto& c = children[(size_t)i];
        if (c && c->clipDepth > 0) {
            int j = i + 1;
            while (j < n && children[(size_t)j] && children[(size_t)j]->depth >= 0 && children[(size_t)j]->depth <= c->clipDepth) ++j;
            std::vector<std::pair<const Shape*, Matrix>> rawMasks; std::vector<std::shared_ptr<Shape>> ownedMasks;
            collectRuntimeMaskShapes(*c, movie, Matrix{}, rawMasks, ownedMasks);
            renderRuntimeObjectToSink(sink, c, parent, movie, dict, frameIndex, alpha, cx);
            if (!rawMasks.empty() && j > i + 1) {
                Matrix wm = parent.post(displayLocalMatrix(*c));
                std::vector<MaskShape> masks; masks.reserve(rawMasks.size());
                for (const auto& mk : rawMasks) masks.push_back({mk.first, wm.post(mk.second)});
                if (std::getenv("SWF_MASK_DBG")) {
                    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                    for (const auto& mk : masks)
                        for (const auto& group : mk.shape->fillPaths)
                            for (const auto& ct : group)
                                for (int k = 0; k < static_cast<int>(ct.xs.size()); ++k) {
                                    float X, Y; mk.matrix.apply(ct.xs[k], ct.ys[k], X, Y);
                                    x0 = std::min(x0, X); y0 = std::min(y0, Y);
                                    x1 = std::max(x1, X); y1 = std::max(y1, Y);
                                }
                    std::fprintf(stderr, "[rtmask] clipDepth=%u shapes=%zu children=%d bbox=(%.1f,%.1f)-(%.1f,%.1f)\n",
                                 (unsigned)c->clipDepth, masks.size(), j - i - 1, x0, y0, x1, y1);
                }
                sink.pushMask(masks);
                for (int q = i + 1; q < j; ++q) renderRuntimeObjectToSink(sink, children[(size_t)q], parent, movie, dict, frameIndex, alpha, cx);
                sink.popMask();
            } else {
                for (int q = i + 1; q < j; ++q) renderRuntimeObjectToSink(sink, children[(size_t)q], parent, movie, dict, frameIndex, alpha, cx);
            }
            i = j;
        } else {
            renderRuntimeObjectToSink(sink, c, parent, movie, dict, frameIndex, alpha, cx);
            ++i;
        }
    }
}

static void renderRuntimeStageToSinkImpl(IDisplayListSink& sink, const Movie& movie,
                                         const Matrix& root, int frameIndex) {
    buildMaskExclusions(movie.runtimeStage);
    if (std::getenv("SWF_NODE_DBG"))
        std::fprintf(stderr, "[gmask] excluded=%zu\n", g_maskExcluded.size());
    renderRuntimeChildrenToSink(sink, movie.runtimeStage, root, movie, movie.characters, frameIndex, 1.0f, ColorTransform{});
    g_maskExcluded.clear();
}

}  // namespace

void layoutEditText(const EditText& et, const Matrix& world,
                    const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                    std::vector<EditTextGlyph>& out) {
    layoutEditTextCore(et, world, dict, out);
}

bool deviceGlyphOutline(const FontGlyphs& font, std::uint32_t code, Shape& out) {
#ifdef _WIN32
    const DeviceGlyph& dg = deviceGlyph(font.name, code, font.italic, font.bold);
    if (!dg.found || dg.contours.empty()) return false;
    FillStyle fs;
    fs.kind = FillKind::Solid;
    fs.color = Color(255, 255, 255, 255);
    out.fillStyles.push_back(fs);
    out.fillPaths.push_back(dg.contours);
    out.usesWinding = true;
    return true;
#else
    (void)font; (void)code; (void)out;
    return false;
#endif
}

// 用任意 sink 渲染一组显示列表（GPU 后端复用同一条遍历）。
void renderDisplayList(IDisplayListSink& sink, const std::vector<DisplayItem>& items,
                       const Matrix& root,
                       const std::map<std::uint16_t, std::shared_ptr<Character>>& dict,
                       int frameIndex, float alpha, const ColorTransform& inheritedCx) {
    renderItemsWithSink(sink, items, root, dict, frameIndex, alpha, inheritedCx);
}

void renderRuntimeStageToSink(IDisplayListSink& sink, const Movie& movie,
                              const Matrix& root, int frameIndex) {
    renderRuntimeStageToSinkImpl(sink, movie, root, frameIndex);
}

std::uint64_t sceneFingerprint(const Movie& movie, const std::vector<DisplayItem>& legacyItems,
                               int frameIndex, int targetW, int targetH) {
    if (g_fpdbg.on) g_fpdbg.cur.clear();
    std::uint64_t h = kFNV64;
    sfp(h, static_cast<std::uint64_t>(movie.backgroundColor.r) << 24 |
          static_cast<std::uint64_t>(movie.backgroundColor.g) << 16 |
          static_cast<std::uint64_t>(movie.backgroundColor.b) << 8 |
          movie.backgroundColor.a);
    sfdbl(h, static_cast<double>(movie.frameSize.x0)); sfdbl(h, static_cast<double>(movie.frameSize.y0));
    sfdbl(h, static_cast<double>(movie.frameSize.x1)); sfdbl(h, static_cast<double>(movie.frameSize.y1));
    sfp32(h, static_cast<std::uint32_t>(targetW));
    sfp32(h, static_cast<std::uint32_t>(targetH));

    bool consumed = false;
    if (movie.runtimeStage.empty()) {
        // AVM1 遗留路径：renderItemsWithClip(items, ...)。Sprite 的
        // idx = frameIndex - birthFrame / childFrame = frameIndex 与 Video 的
        // upper_bound(frameIndex + 1) 恒消费根帧号。
        // runtimeStage 非空时 items 被渲染器整体忽略（renderFrameWithItems
        // L3811 门控），但 Player 每 tick 仍会重建它——此时不得参与指纹，
        // 否则指纹每帧必变、跳过率归零。
        if (!legacyItems.empty()) {
            consumed = true;
            sfp32(h, static_cast<std::uint32_t>(legacyItems.size()));
            for (const auto& it : legacyItems) sfpLegacyItem(h, it);
        }
    } else {
        sfp32(h, static_cast<std::uint32_t>(movie.runtimeStage.size()));
        for (const auto& r : movie.runtimeStage) sfpRuntimeNode(h, r, consumed);
    }
    sfp32(h, static_cast<std::uint32_t>(consumed));
    if (consumed) sfp32(h, static_cast<unsigned>(frameIndex));
    if (g_fpdbg.on) {
        ++g_fpdbg.n;
        int added = 0, gone = 0, changed = 0;
        for (const auto& kv : g_fpdbg.cur) {
            auto it = g_fpdbg.prev.find(kv.first);
            if (it == g_fpdbg.prev.end()) ++added;
            else if (it->second.fp != kv.second.fp) ++changed;
        }
        for (const auto& kv : g_fpdbg.prev)
            if (!g_fpdbg.cur.count(kv.first)) ++gone;
        const bool identical = (g_fpdbg.n > 1) && added == 0 && gone == 0 && changed == 0;
        g_fpdbg.stable = identical ? g_fpdbg.stable + 1 : 0;
        if (g_fpdbg.n == 2)
            std::fprintf(stderr, "[fpdbg] init nodes=%zu consumed=%d\n",
                         g_fpdbg.cur.size(), (int)consumed);
        const bool hSame = g_fpdbg.haveH && h == g_fpdbg.lastH;
        if (!hSame) ++g_fpdbg.hChanged;
        g_fpdbg.lastH = h; g_fpdbg.haveH = true;
        if (g_fpdbg.n % 24 == 0) {
            std::fprintf(stderr,
                         "[fpdbg] t=%d nodes=%zu hSame=%d added=%d gone=%d changed=%d consumed=%d hchanged=%lld\n",
                         g_fpdbg.n, g_fpdbg.cur.size(), (int)hSame, added, gone, changed,
                         (int)consumed, g_fpdbg.hChanged);
            int shown = 0;
            for (const auto& kv : g_fpdbg.cur) {
                if (shown >= 12) break;
                auto it = g_fpdbg.prev.find(kv.first);
                if (it == g_fpdbg.prev.end()) {
                    std::fprintf(stderr, "  +new ptr=%p cid=%u kind=%d cf=%d built=%d\n",
                                 (const void*)kv.first, (unsigned)kv.second.cid, kv.second.kind,
                                 kv.second.curFrame, (int)kv.second.built);
                    ++shown;
                } else if (it->second.fp != kv.second.fp) {
                    std::fprintf(stderr, "  ~chg ptr=%p cid=%u kind=%d cf=%d->%d built=%d->%d\n",
                                 (const void*)kv.first, (unsigned)kv.second.cid, kv.second.kind,
                                 it->second.curFrame, kv.second.curFrame, (int)it->second.built,
                                 (int)kv.second.built);
                    ++shown;
                }
            }
            for (const auto& kv : g_fpdbg.prev) {
                if (shown >= 12) break;
                if (!g_fpdbg.cur.count(kv.first)) {
                    std::fprintf(stderr, "  -gone ptr=%p cid=%u\n", (const void*)kv.first,
                                 (unsigned)kv.second.cid);
                    ++shown;
                }
            }
        }
        g_fpdbg.prev.swap(g_fpdbg.cur);
    }
    return h;
}

// 渲染单个 AVM2 运行时显示对象（含其子树）到 RGBA 缓冲。公开入口（测试/内嵌使用）：
// Graphics 命令回放、运行时文本与子树递归均在匿名命名空间的 renderDisplayObject 中完成。
void renderRuntimeObject(const std::shared_ptr<fvm::DisplayObject>& d, const Matrix& parent,
                         const Movie& movie, std::uint8_t* buf, int W, int H,
                         int frameIndex, float alpha) {
    std::vector<std::shared_ptr<fvm::DisplayObject>> roots;
    if (d) roots.push_back(d);
    buildMaskExclusions(roots);   // 单对象子树入口：内部若有 d->mask 引用，遮罩对象自身仍应排除
    renderDisplayObject(d, parent, movie, buf, W, H, frameIndex, alpha);
}

// 计算输出画布与根变换。targetW/H > 0 时按设备尺寸重新光栅化：根变换在
// twips->px 的 1/20 之上再乘显示缩放，所有矢量边缘/字形轮廓都按新分辨率扫描填充，
// 而不是先画小图再拉伸位图（后者放大必然像素化）。
Matrix stageRootMatrix(const Movie& movie, int& W, int& H, int targetW, int targetH) {
    const int stageW = static_cast<int>((movie.frameSize.x1 - movie.frameSize.x0) / 20.0f);
    const int stageH = static_cast<int>((movie.frameSize.y1 - movie.frameSize.y0) / 20.0f);
    const int baseW = stageW > 0 ? stageW : 1;
    const int baseH = stageH > 0 ? stageH : 1;
    W = targetW > 0 ? targetW : baseW;
    H = targetH > 0 ? targetH : baseH;
    const float sx = static_cast<float>(W) / static_cast<float>(baseW);
    const float sy = static_cast<float>(H) / static_cast<float>(baseH);
    Matrix root;
    root.sx = sx / 20.0f; root.sy = sy / 20.0f;
    root.tx = -movie.frameSize.x0 / 20.0f * sx;
    root.ty = -movie.frameSize.y0 / 20.0f * sy;
    return root;
}

static void setupSurface(const Movie& movie, int targetW, int targetH,
                         int& W, int& H, Matrix& root, std::size_t& npix) {
    root = stageRootMatrix(movie, W, H, targetW, targetH);
    npix = static_cast<std::size_t>(W) * H;
}

bool renderMovieToBuffer(const Movie& movie, int frameIndex,
                          std::vector<std::uint8_t>& out, int& W, int& H,
                          int targetW, int targetH) {
    if (frameIndex < 0 || frameIndex >= static_cast<int>(movie.frames.size())) return false;
    const Frame& frame = movie.frames[frameIndex];

    std::size_t npix = 0;
    Matrix root;
    setupSurface(movie, targetW, targetH, W, H, root, npix);
    // resize 而非 assign：紧随其后的背景填充会覆盖每个像素，省掉一次整幅清零。
    out.resize(npix * 4);

    // 背景
    Color bg = movie.backgroundColor;
    for (int i = 0; i < static_cast<int>(npix); ++i) {
        out[i * 4 + 0] = bg.r; out[i * 4 + 1] = bg.g; out[i * 4 + 2] = bg.b; out[i * 4 + 3] = bg.a;
    }

    // 按深度顺序绘制（含 clipDepth 裁剪组处理，与精灵内部通用）
    if (!movie.runtimeStage.empty()) {
        // AVM2 运行时树即最终显示列表（时间轴帧内容已实例化为子对象），
        // 不再叠加静态帧，否则会重复绘制且与 gotoAndStop 后的当前帧不一致。
    } else {
        renderItemsWithClip(frame.items, root, movie.characters, out.data(), W, H, frameIndex, npix, 1.0f);
    }

    // 叠加 AVM2 运行时（ActionScript 构建）的显示列表
    if (!movie.runtimeStage.empty()) {
        buildMaskExclusions(movie.runtimeStage);   // AS3 遮罩对象：自身不绘制
        Matrix rootM;                     // 角色局部 twips -> 设备像素
        rootM.sx = root.sx; rootM.sy = root.sy;
        rootM.tx = root.tx; rootM.ty = root.ty;
        renderRuntimeChildren(movie.runtimeStage, rootM, movie, out.data(), W, H,
                              frameIndex, 1.0f, ColorTransform{});
    }
    return true;
}

bool renderMovieToPNG(const Movie& movie, int frameIndex, const char* path) {
    std::vector<std::uint8_t> buf;
    int W = 0, H = 0;
    if (!renderMovieToBuffer(movie, frameIndex, buf, W, H)) return false;
    return stbi_write_png(path, W, H, 4, buf.data(), W * 4) != 0;
}

bool renderFrameWithItems(const Movie& movie, const std::vector<DisplayItem>& items,
                          int frameIndex,
                          std::vector<std::uint8_t>& out, int& W, int& H,
                          int targetW, int targetH) {
    ++g_dbgRenderCall;
    if (*objprof::enabled()) objprof::g_frames += 1;
    std::size_t npix = 0;
    Matrix root;
    setupSurface(movie, targetW, targetH, W, H, root, npix);
    // resize 而非 assign：紧随其后的背景填充会覆盖每个像素，省掉一次整幅清零。
    out.resize(npix * 4);
    Color bg = movie.backgroundColor;
    for (int i = 0; i < static_cast<int>(npix); ++i) {
        out[i * 4 + 0] = bg.r; out[i * 4 + 1] = bg.g; out[i * 4 + 2] = bg.b; out[i * 4 + 3] = bg.a;
    }
    // 与 renderMovieToBuffer 对齐：AVM2 运行时树即最终显示列表（时间轴帧内容
    // 已实例化为子对象），叠加静态帧会重复绘制、双重 alpha 混合且与 gotoAndStop
    // 后的当前帧不一致，同时使每帧渲染耗时翻倍。
    if (movie.runtimeStage.empty())
        renderItemsWithClip(items, root, movie.characters, out.data(), W, H, frameIndex, npix, 1.0f);
    if (!movie.runtimeStage.empty()) {
        Matrix rootM; rootM.sx = root.sx; rootM.sy = root.sy;
        rootM.tx = root.tx; rootM.ty = root.ty;
        if (std::getenv("SWF_RENDER_DBG")) {
            if (g_dbgRenderCall == 30 || g_dbgRenderCall == 180 ||
                (std::getenv("SWF_RTREE_EVERY") &&
                 g_dbgRenderCall % std::atoi(std::getenv("SWF_RTREE_EVERY")) == 0)) {
                int n386 = 0, n378 = 0, n370 = 0, n372 = 0, nodes = 0, negDepth = 0;
                int nFilt = 0, nMask = 0, nBlend = 0;
                std::map<int, int> hist;
                std::function<void(const fvm::DisplayObject&, int)> scan =
                    [&](const fvm::DisplayObject& o, int lv) {
                        ++nodes;
                        if (o.depth < 0) ++negDepth;
                        if (o.characterId >= 360) ++hist[o.characterId];
                        if (o.characterId == 386) ++n386;
                        if (o.characterId == 378) ++n378;
                        if (o.characterId == 370) ++n370;
                        if (o.characterId == 372) ++n372;
                        if (o.filters && !o.filters->empty()) ++nFilt;
                        if (o.mask) ++nMask;
                        if (o.blend != BlendMode::Normal) ++nBlend;
                        if (lv > 9) return;
                        for (const auto& c : o.children) if (c) scan(*c, lv + 1);
                    };
                for (const auto& r : movie.runtimeStage) if (r) scan(*r, 0);
                std::fprintf(stderr, "[rtree] call=%d roots=%zu nodes=%d negDepth=%d filt=%d mask=%d blend=%d c386=%d c378=%d c370=%d c372=%d\n",
                             g_dbgRenderCall, movie.runtimeStage.size(), nodes, negDepth, nFilt, nMask, nBlend, n386, n378, n370, n372);
                for (const auto& kv : hist)
                    std::fprintf(stderr, "[hist] cid=%d n=%d\n", kv.first, kv.second);
                // SWF_TREE_FULL：逐节点结构明细（graphics 命令数/文本长/子数/帧/缩放），
                // 用于两版本同帧结构 diff，定位"画面相同但渲染成本不同"的节点。
                if (std::getenv("SWF_TREE_FULL")) {
                    std::function<void(const fvm::DisplayObject&, int)> scan2 =
                        [&](const fvm::DisplayObject& o, int lv) {
                            std::size_t gcmd = (o.graphics && !o.graphics->empty())
                                                   ? o.graphics->size() : 0;
                            std::fprintf(stderr,
                                         "[tnode] call=%d lv=%d cid=%u name=%s kids=%zu gcmd=%zu "
                                         "txt=%zu frame=%d sx=%.4f sy=%.4f x=%.3f y=%.3f a=%.4f "
                                         "clip=%u built=%d kind=%d blend=%d vis=%d hasFull=%d "
                                         "rot=%.4f fa=%.7f fb=%.7f fc=%.7f fd=%.7f "
                                         "mr=%.7f mg=%.7f mb=%.7f ar=%.7f ag=%.7f ab=%.7f\n",
                                         g_dbgRenderCall, lv, static_cast<unsigned>(o.characterId),
                                         o.name.c_str(), o.children.size(), gcmd,
                                         o.textData.size(), o.currentFrame, o.scaleX, o.scaleY,
                                         o.x, o.y, (double)o.alpha, o.clipDepth,
                                         (int)o.timelineBuilt, (int)o.kind, (int)o.blend,
                                         (int)o.visible, (int)o.hasFull,
                                         o.rotation, o.fullA, o.fullB, o.fullC, o.fullD,
                                         (double)o.cxMr, (double)o.cxMg, (double)o.cxMb,
                                         (double)o.cxAr, (double)o.cxAg, (double)o.cxAb);
                            for (const auto& c : o.children) if (c) scan2(*c, lv + 1);
                        };
                    for (const auto& r : movie.runtimeStage) if (r) scan2(*r, 0);
                }
            }
        }
        renderRuntimeChildren(movie.runtimeStage, rootM, movie, out.data(), W, H,
                              frameIndex, 1.0f, ColorTransform{});
    }
    if (*objprof::enabled()) objprof::maybeFlushSection(g_dbgRenderCall, 14);
    return true;
}

// ---------- 命中测试 ----------
// 射线法（even-odd）：点是否在单条轮廓内（twips 局部坐标）。
static bool pointInContour(const Contour& c, double lx, double ly) {
    std::size_t n = c.xs.size();
    if (n < 3) {
        // 退化为线段：距离阈值 3px（60 twips）
        for (std::size_t i = 1; i < n; ++i) {
            double ax = c.xs[i - 1], ay = c.ys[i - 1], bx = c.xs[i], by = c.ys[i];
            double dx = bx - ax, dy = by - ay;
            double len2 = dx * dx + dy * dy;
            double t = len2 > 0 ? ((lx - ax) * dx + (ly - ay) * dy) / len2 : 0.0;
            t = t < 0 ? 0 : (t > 1 ? 1 : t);
            double px = ax + t * dx - lx, py = ay + t * dy - ly;
            if (px * px + py * py <= 60.0 * 60.0) return true;
        }
        return false;
    }
    bool inside = false;
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        double xi = c.xs[i], yi = c.ys[i], xj = c.xs[j], yj = c.ys[j];
        if (((yi > ly) != (yj > ly)) &&
            (lx < (xj - xi) * (ly - yi) / (yj - yi + 1e-12) + xi))
            inside = !inside;
    }
    return inside;
}

// 点击形状（局部 twips 坐标）：任一填充路径命中即可。
static bool hitShape(const Shape& sh, double lx, double ly) {
    for (const auto& group : sh.fillPaths)
        for (const auto& c : group)
            if (pointInContour(c, lx, ly)) return true;
    // 描边形状（无填充）：粗略用描边路径线段距离
    if (sh.fillPaths.empty()) {
        for (const auto& group : sh.strokePaths)
            for (const auto& c : group)
                if (pointInContour(c, lx, ly)) return true;
    }
    return false;
}

// 计算显示项 it 相对父变换 parent 的世界变换（与 hitItem 内部规则一致）。
static Matrix itemWorld(const Matrix& parent, const DisplayItem& it) {
    if (it.hasRt) {
        double rad = it.rtRotation * 3.141592653589793 / 180.0;
        double ca = std::cos(rad), sa = std::sin(rad);
        Matrix rt;
        rt.sx  = static_cast<float>(it.rtScaleX * ca);
        rt.r0  = static_cast<float>(-it.rtScaleX * sa);
        rt.r1  = static_cast<float>(it.rtScaleY * sa);
        rt.sy  = static_cast<float>(it.rtScaleY * ca);
        rt.tx  = static_cast<float>(it.rtX * 20.0);
        rt.ty  = static_cast<float>(it.rtY * 20.0);
        return parent.post(rt);
    }
    return parent.post(it.matrix);
}

// 单个显示项命中测试（root 为根变换；x,y 为设备像素）。
static bool hitItem(const Movie& movie, const DisplayItem& it,
                    const Matrix& root, double x, double y, int frameIndex, int depthGuard) {
    if (!it.character || depthGuard > 16) return false;
    if (it.hasRt && !it.rtVisible) return false;
    Matrix world;
    if (it.hasRt) {
        double rad = it.rtRotation * 3.141592653589793 / 180.0;
        double ca = std::cos(rad), sa = std::sin(rad);
        Matrix rt;
        rt.sx  = static_cast<float>(it.rtScaleX * ca);
        rt.r0  = static_cast<float>(-it.rtScaleX * sa);
        rt.r1  = static_cast<float>(it.rtScaleY * sa);
        rt.sy  = static_cast<float>(it.rtScaleY * ca);
        rt.tx  = static_cast<float>(it.rtX * 20.0);
        rt.ty  = static_cast<float>(it.rtY * 20.0);
        world = root.post(rt);
    } else {
        world = root.post(it.matrix);
    }
    Matrix inv;
    if (!world.invert(inv)) return false;
    float lxf, lyf;
    inv.apply(static_cast<float>(x), static_cast<float>(y), lxf, lyf);
    double lx = lxf, ly = lyf;   // 局部 twips

    const auto& ch = *it.character;
    switch (ch.kind) {
        case Character::Kind::Shape:
            return ch.shape && hitShape(*ch.shape, lx, ly);
        case Character::Kind::Morph:
            return ch.morph && ch.morph->start && hitShape(*ch.morph->start, lx, ly);
        case Character::Kind::Bitmap:
            return ch.bitmap && lx >= 0 && ly >= 0 &&
                   lx <= ch.bitmap->width * 20.0 && ly <= ch.bitmap->height * 20.0;
        case Character::Kind::Video:
            return ch.video && lx >= 0 && ly >= 0 &&
                   lx <= ch.video->width * 20.0 && ly <= ch.video->height * 20.0;
        case Character::Kind::EditText:
            return ch.editText && lx >= ch.editText->bounds.x0 && ly >= ch.editText->bounds.y0 &&
                   lx <= ch.editText->bounds.x1 && ly <= ch.editText->bounds.y1;
        case Character::Kind::Button: {
            if (!ch.button) return false;
            // 优先 Hit 态形状；无则用 Up 态
            const auto& bucket = !ch.button->hit.empty() ? ch.button->hit : ch.button->up;
            for (const auto& sub : bucket)
                if (hitItem(movie, sub, world, x, y, frameIndex, depthGuard + 1)) return true;
            return false;
        }
        case Character::Kind::Sprite: {
            if (!it.children.empty()) {   // 运行态子树（含嵌套精灵）
                for (const auto& sub : it.children)
                    if (hitItem(movie, sub, world, x, y, frameIndex, depthGuard + 1)) return true;
                return false;
            }
            const auto& sf = ch.spriteFrames;
            if (sf.empty()) return false;
            int idx;
            if (it.rtFrame >= 0) {
                idx = it.rtFrame % static_cast<int>(sf.size());
            } else {
                idx = (frameIndex - it.birthFrame) % static_cast<int>(sf.size());
                if (idx < 0) idx = 0;
            }
            for (const auto& sub : sf[static_cast<std::size_t>(idx)].items)
                if (hitItem(movie, sub, world, x, y, frameIndex, depthGuard + 1)) return true;
            return false;
        }
        default:
            return false;
    }
}

int hitTestItems(const Movie& movie, const std::vector<DisplayItem>& items,
                 double x, double y, int frameIndex) {
    Matrix root;
    root.sx = 1.0f / 20.0f; root.sy = 1.0f / 20.0f;
    root.tx = -movie.frameSize.x0 / 20.0f;
    root.ty = -movie.frameSize.y0 / 20.0f;
    // 从最高 depth（列表末尾）向低层扫描，返回最上层命中。
    // 注意：直接放在时间轴上的 Shape/Morph/Bitmap/Video 是"惰性"图形，Flash 不让
    // 它们拦截鼠标，否则覆盖整屏的背景形状会永远压住下方的按钮（swf.swf 主菜单的
    // "开始"按钮就是这样被 depth=187 的整屏形状挡住，导致点击无效）。
    // 只有 Button / MovieClip(Sprite) / EditText 参与鼠标命中。
    for (int i = static_cast<int>(items.size()) - 1; i >= 0; --i) {
        const auto& it = items[static_cast<std::size_t>(i)];
        if (it.clipDepth > 0) continue;   // 遮罩本身不接受点击
        if (!it.character) continue;
        const auto k = it.character->kind;
        if (k != Character::Kind::Button && k != Character::Kind::Sprite &&
            k != Character::Kind::EditText) continue;
        if (hitItem(movie, it, root, x, y, frameIndex, 0))
            return i;
    }
    return -1;
}

// 递归命中搜索：在 items 中（高 depth 优先）找到最上层可交互项，并把自顶向下的链条写入 chain。
static bool hitSearch(const Movie& movie, const std::vector<DisplayItem>& items,
                      const Matrix& parent, double x, double y, int frameIndex,
                      std::vector<const DisplayItem*>& chain, int guard) {
    if (guard > 16) return false;
    for (int i = static_cast<int>(items.size()) - 1; i >= 0; --i) {
        const auto& it = items[static_cast<std::size_t>(i)];
        if (it.clipDepth > 0 || !it.character) continue;
        const auto k = it.character->kind;
        if (k != Character::Kind::Button && k != Character::Kind::Sprite &&
            k != Character::Kind::EditText) continue;
        if (!hitItem(movie, it, parent, x, y, frameIndex, 0)) continue;
        chain.push_back(&it);
        if (k == Character::Kind::Button || k == Character::Kind::EditText) return true;
        // Sprite：深入其内部寻找更高层的可交互项（嵌套 Button 就挂在这里）。
        Matrix world = itemWorld(parent, it);
        const std::vector<DisplayItem>* kids = nullptr;
        if (!it.children.empty()) {
            kids = &it.children;
        } else {
            const auto& sf = it.character->spriteFrames;
            int n = static_cast<int>(sf.size());
            if (n > 0) {
                int idx;
                if (it.rtFrame >= 0) idx = it.rtFrame % n;
                else { idx = (frameIndex - it.birthFrame) % n; if (idx < 0) idx = 0; }
                kids = &sf[static_cast<std::size_t>(idx)].items;
            }
        }
        if (kids && hitSearch(movie, *kids, world, x, y, frameIndex, chain, guard + 1))
            return true;
        return true;   // 精灵本身命中，但其内部没有更上层的可交互项
    }
    return false;
}

bool hitTestItemsDeep(const Movie& movie, const std::vector<DisplayItem>& items,
                      double x, double y, int frameIndex,
                      std::vector<const DisplayItem*>& chain) {
    chain.clear();
    Matrix root;
    root.sx = 1.0f / 20.0f; root.sy = 1.0f / 20.0f;
    root.tx = -movie.frameSize.x0 / 20.0f;
    root.ty = -movie.frameSize.y0 / 20.0f;
    return hitSearch(movie, items, root, x, y, frameIndex, chain, 0);
}

// ---------- AVM2 运行时显示树命中测试 ----------
// 与 renderDisplayObject 完全一致的局部变换（父级 twips -> 设备像素）。
static Matrix runtimeLocalMatrix(const fvm::DisplayObject& d) {
    Matrix Lt;
    if (d.hasFull) {
        Lt.sx = static_cast<float>(d.fullA);
        Lt.r0 = static_cast<float>(d.fullB);
        Lt.r1 = static_cast<float>(d.fullC);
        Lt.sy = static_cast<float>(d.fullD);
    } else {
        double rad = d.rotation * 3.141592653589793 / 180.0;
        double ca = std::cos(rad), sa = std::sin(rad);
        Lt.sx = static_cast<float>(d.scaleX * ca);
        Lt.r0 = static_cast<float>(-d.scaleX * sa);
        Lt.r1 = static_cast<float>(d.scaleY * sa);
        Lt.sy = static_cast<float>(d.scaleY * ca);
    }
    Lt.tx = static_cast<float>(d.x * 20.0);
    Lt.ty = static_cast<float>(d.y * 20.0);
    return Lt;
}

// 对象自身几何是否命中（不递归 children）。world：对象局部 twips -> 设备像素。
static bool runtimeSelfHit(const Movie& movie, const fvm::DisplayObject& d,
                           const Matrix& world, double x, double y) {
    if (!d.characterId) return false;
    auto it = movie.characters.find(d.characterId);
    if (it == movie.characters.end() || !it->second) return false;
    const Character& ch = *it->second;
    Matrix inv;
    if (!world.invert(inv)) return false;
    float lxf = 0, lyf = 0;
    inv.apply(static_cast<float>(x), static_cast<float>(y), lxf, lyf);
    double lx = lxf, ly = lyf;   // 对象局部 twips
    switch (ch.kind) {
        case Character::Kind::Shape:
            return ch.shape && hitShape(*ch.shape, lx, ly);
        case Character::Kind::Morph:
            return ch.morph && ch.morph->start && hitShape(*ch.morph->start, lx, ly);
        case Character::Kind::Bitmap:
            return ch.bitmap && lx >= 0 && ly >= 0 &&
                   lx <= ch.bitmap->width * 20.0 && ly <= ch.bitmap->height * 20.0;
        case Character::Kind::Video:
            return ch.video && lx >= 0 && ly >= 0 &&
                   lx <= ch.video->width * 20.0 && ly <= ch.video->height * 20.0;
        case Character::Kind::EditText:
            return ch.editText && lx >= ch.editText->bounds.x0 && ly >= ch.editText->bounds.y0 &&
                   lx <= ch.editText->bounds.x1 && ly <= ch.editText->bounds.y1;
        case Character::Kind::Button: {
            if (!ch.button) return false;
            const auto& bucket = !ch.button->hit.empty() ? ch.button->hit : ch.button->up;
            for (const auto& sub : bucket)
                if (hitItem(movie, sub, world, x, y, 0, 0)) return true;
            return false;
        }
        case Character::Kind::Sprite: {
            // 时间轴已重建为运行时子对象时由 children 递归负责；否则退回静态帧
            if (d.timelineBuilt) return false;
            const auto& sf = ch.spriteFrames;
            if (sf.empty()) return false;
            int idx = d.currentFrame;
            if (idx < 0 || idx >= static_cast<int>(sf.size())) idx = 0;
            for (const auto& sub : sf[static_cast<std::size_t>(idx)].items)
                if (hitItem(movie, sub, world, x, y, 0, 0)) return true;
            return false;
        }
        default:
            return false;
    }
}

// 是否为可交互对象（InteractiveObject）。Shape/Bitmap/Video/静态文本不能成为鼠标事件目标，
// 也不拦截命中（鼠标会继续落到其下层的兄弟对象上）。
static bool runtimeInteractive(const Movie& movie, const fvm::DisplayObject& d) {
    if (!d.characterId) return true;   // 根时间轴（Stage/MainTimeline）
    auto it = movie.characters.find(d.characterId);
    if (it != movie.characters.end() && it->second) {
        switch (it->second->kind) {
            case Character::Kind::Sprite:
            case Character::Kind::Button:
            case Character::Kind::EditText:
                return true;
            case Character::Kind::Shape:
            case Character::Kind::Bitmap:
            case Character::Kind::Video:
            case Character::Kind::Morph:
            case Character::Kind::Text:
            case Character::Kind::Font:
                return false;
        }
    }
    switch (d.kind) {
        case fvm::ObjKind::Sprite:
        case fvm::ObjKind::MovieClip:
        case fvm::ObjKind::Stage:
        case fvm::ObjKind::TextField:
        case fvm::ObjKind::Loader:
        case fvm::ObjKind::InteractiveObject:
        case fvm::ObjKind::DisplayObjectContainer:
            return true;
        default:
            return false;
    }
}

// 对象自身或其后代几何是否覆盖该点（不考虑可交互性，world 为 d 局部 twips -> 设备像素）。
// Flash 语义：alpha 为 0 的对象仍然参与命中（只有 visible=false 才不参与）。
static bool runtimeGeometryHit(const Movie& movie, const std::shared_ptr<fvm::DisplayObject>& d,
                               const Matrix& world, double x, double y, int guard) {
    if (!d || !d->visible || guard > 32) return false;
    if (g_maskExcluded.count(d.get())) return false;   // 遮罩对象不构成父级可点区域
    if (runtimeSelfHit(movie, *d, world, x, y)) return true;
    for (int i = static_cast<int>(d->children.size()) - 1; i >= 0; --i) {
        const auto& c = d->children[static_cast<std::size_t>(i)];
        if (!c) continue;
        Matrix cw = world.post(runtimeLocalMatrix(*c));
        if (runtimeGeometryHit(movie, c, cw, x, y, guard + 1)) return true;
    }
    return false;
}

// 递归查找鼠标事件目标：后加入的显示对象在上层，因此 children 逆序扫描。
// 只有可交互对象能成为目标；其命中区域包含全部（含非交互）子对象的几何。
static bool runtimeHitObject(const Movie& movie,
                             const std::shared_ptr<fvm::DisplayObject>& d,
                             const Matrix& parent, double x, double y,
                             std::vector<std::shared_ptr<fvm::DisplayObject>>& chain,
                             int guard) {
    if (!d || !d->visible || guard > 32) return false;
    // AS3 运行时遮罩对象：Flash 里不显示也不接收鼠标事件
    if (g_maskExcluded.count(d.get())) return false;
    Matrix world = parent.post(runtimeLocalMatrix(*d));
    // mouseChildren=false：不再把子对象作为独立目标（父对象整体作为一个目标）
    if (d->mouseChildren) {
        for (int i = static_cast<int>(d->children.size()) - 1; i >= 0; --i) {
            if (runtimeHitObject(movie, d->children[static_cast<std::size_t>(i)], world, x, y, chain, guard + 1)) {
                chain.insert(chain.begin(), d);
                return true;
            }
        }
    }
    // mouseEnabled=false：自身不接收鼠标事件（命中穿透到下层）
    if (d->mouseEnabled && runtimeInteractive(movie, *d) && runtimeGeometryHit(movie, d, world, x, y, guard)) {
        chain.push_back(d);
        return true;
    }
    return false;
}

bool hitTestRuntimeStage(const Movie& movie,
                         const std::vector<std::shared_ptr<fvm::DisplayObject>>& roots,
                         double x, double y,
                         std::vector<std::shared_ptr<fvm::DisplayObject>>* chain) {
    if (chain) chain->clear();
    buildMaskExclusions(roots);   // 遮罩对象不参与命中
    Matrix root;
    root.sx = 1.0f / 20.0f; root.sy = 1.0f / 20.0f;
    root.tx = -movie.frameSize.x0 / 20.0f;
    root.ty = -movie.frameSize.y0 / 20.0f;
    std::vector<std::shared_ptr<fvm::DisplayObject>> tmp;
    for (int i = static_cast<int>(roots.size()) - 1; i >= 0; --i) {
        if (runtimeHitObject(movie, roots[static_cast<std::size_t>(i)], root, x, y, tmp, 0)) {
            if (chain) *chain = std::move(tmp);
            return true;
        }
        tmp.clear();
    }
    return false;
}

// 运行时对象的完整世界变换：对象局部 twips -> 舞台像素（与鼠标命中测试一致）。
static Matrix runtimeWorldMatrix(const std::shared_ptr<fvm::DisplayObject>& d, const Movie& movie) {
    std::vector<const fvm::DisplayObject*> chain;
    for (auto c = d; c; c = c->parent) chain.push_back(c.get());
    Matrix world;
    world.sx = 1.0f / 20.0f; world.sy = 1.0f / 20.0f;
    world.tx = -movie.frameSize.x0 / 20.0f;
    world.ty = -movie.frameSize.y0 / 20.0f;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        world = world.post(runtimeLocalMatrix(**it));
    return world;
}

// 对象（含后代）的几何包围盒，设备像素；用于 hitTestPoint(shapeFlag=false)。
static void runtimeBoundsAccum(const Movie& movie, const std::shared_ptr<fvm::DisplayObject>& d,
                               const Matrix& world, bool& any,
                               float& x0, float& y0, float& x1, float& y1) {
    auto expand = [&](const RectB& b) {
        const float xs[4] = {static_cast<float>(b.x0), static_cast<float>(b.x1),
                             static_cast<float>(b.x1), static_cast<float>(b.x0)};
        const float ys[4] = {static_cast<float>(b.y0), static_cast<float>(b.y0),
                             static_cast<float>(b.y1), static_cast<float>(b.y1)};
        for (int i = 0; i < 4; ++i) {
            float px = 0, py = 0;
            world.apply(xs[i], ys[i], px, py);
            if (!any) { x0 = x1 = px; y0 = y1 = py; any = true; }
            else {
                if (px < x0) x0 = px; if (px > x1) x1 = px;
                if (py < y0) y0 = py; if (py > y1) y1 = py;
            }
        }
    };
    if (d && d->characterId) {
        auto it = movie.characters.find(d->characterId);
        if (it != movie.characters.end() && it->second) {
            const Character& ch = *it->second;
            if (ch.kind == Character::Kind::Shape && ch.shape) {
                expand(ch.shape->bounds);
            } else if (ch.kind == Character::Kind::Bitmap && ch.bitmap) {
                RectB b; b.x1 = static_cast<int>(ch.bitmap->width * 20);
                b.y1 = static_cast<int>(ch.bitmap->height * 20);
                expand(b);
            } else if (ch.kind == Character::Kind::EditText && ch.editText) {
                expand(ch.editText->bounds);
            }
        }
    }
    if (d) {
        for (auto& c : d->children) {
            if (!c) continue;
            runtimeBoundsAccum(movie, c, world.post(runtimeLocalMatrix(*c)), any, x0, y0, x1, y1);
        }
    }
}

bool hitTestRuntimeObject(const Movie& movie, const std::shared_ptr<fvm::DisplayObject>& d,
                          double x, double y, bool shapeFlag) {
    if (!d) return false;
    Matrix world = runtimeWorldMatrix(d, movie);
    if (shapeFlag) return runtimeGeometryHit(movie, d, world, x, y, 0);
    bool any = false;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    runtimeBoundsAccum(movie, d, world, any, x0, y0, x1, y1);
    if (!any) return false;
    return x >= x0 && x <= x1 && y >= y0 && y <= y1;
}

}  // namespace swf
