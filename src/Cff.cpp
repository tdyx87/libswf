// CFF / Type2 charstring 解析（DefineFont4）。
// 只解析显示所需的部分：INDEX 结构、Top/Private DICT、CharStrings、
// Type2 轮廓算子（直线 + 三次贝塞尔，贝塞尔按平坦度细分）。
#include "swf/Cff.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "swf/Decoder.hpp"

namespace swf {
namespace cff {
namespace {

struct CffIndex {
    std::vector<std::uint32_t> offs;   // count + 1 个 1 基偏移
    std::size_t dataStart = 0;
    std::size_t end = 0;
    bool ok = false;
    std::size_t count() const { return offs.empty() ? 0 : offs.size() - 1; }
    std::size_t start(std::size_t i) const { return dataStart + offs[i] - 1; }
    std::size_t length(std::size_t i) const { return offs[i + 1] - offs[i]; }
};

bool readIndex(const std::uint8_t* d, std::size_t n, std::size_t pos, CffIndex& ix) {
    if (pos + 2 > n) return false;
    const std::uint16_t count = static_cast<std::uint16_t>((d[pos] << 8) | d[pos + 1]);
    pos += 2;
    if (count == 0) {
        ix.offs.assign(1, 1);
        ix.dataStart = ix.end = pos;
        ix.ok = true;
        return true;
    }
    if (pos >= n) return false;
    const int offSize = d[pos++];
    if (offSize < 1 || offSize > 4) return false;
    if (pos + (static_cast<std::size_t>(count) + 1) * static_cast<std::size_t>(offSize) > n)
        return false;
    ix.offs.clear();
    std::uint32_t prev = 0;
    for (std::uint32_t i = 0; i <= count; ++i) {
        std::uint32_t v = 0;
        for (int k = 0; k < offSize; ++k) v = (v << 8) | d[pos++];
        if (i == 0 && v != 1) return false;      // 1 基偏移，首项必须为 1
        if (v < prev) return false;
        prev = v;
        ix.offs.push_back(v);
    }
    ix.dataStart = pos;
    ix.end = pos + prev - 1;
    if (ix.end > n) return false;
    ix.ok = true;
    return true;
}

// DICT 解析：只保留操作符及其操作数（数值为 double）。
struct DictEntry {
    int op = 0;                     // 0..21；12 xx 记为 1200+xx
    std::vector<double> args;
};

bool parseDict(const std::uint8_t* d, std::size_t start, std::size_t end,
               std::vector<DictEntry>& out) {
    std::vector<double> st;
    std::size_t p = start;
    while (p < end) {
        const std::uint8_t b = d[p];
        if (b <= 21) {
            ++p;
            int op = b;
            if (op == 12) {
                if (p >= end) return false;
                op = 1200 + d[p++];
            }
            out.push_back({op, st});
            st.clear();
        } else if (b == 28) {
            if (p + 3 > end) return false;
            const std::int16_t v = static_cast<std::int16_t>((d[p + 1] << 8) | d[p + 2]);
            st.push_back(v);
            p += 3;
        } else if (b == 29) {
            if (p + 5 > end) return false;
            const std::int32_t v = static_cast<std::int32_t>(
                (static_cast<std::uint32_t>(d[p + 1]) << 24) |
                (static_cast<std::uint32_t>(d[p + 2]) << 16) |
                (static_cast<std::uint32_t>(d[p + 3]) << 8) |
                static_cast<std::uint32_t>(d[p + 4]));
            st.push_back(v);
            p += 5;
        } else if (b == 30) {
            // 实数：BCD 风格 nibble 串，0xC 结束；E 表示指数，A 小数点，B 负号
            ++p;
            std::string s;
            bool done = false;
            while (p < end && !done) {
                const std::uint8_t byte = d[p++];
                for (int half = 0; half < 2 && !done; ++half) {
                    const int nib = half ? (byte & 0x0F) : (byte >> 4);
                    if (nib <= 9) s.push_back(static_cast<char>('0' + nib));
                    else if (nib == 0xA) s.push_back('.');
                    else if (nib == 0xB) s.push_back('-');
                    else if (nib == 0xC) done = true;
                    else if (nib == 0xE) s.push_back('-');   // 保留位按负号处理
                    else if (nib == 0xF) done = true;
                }
            }
            st.push_back(s.empty() ? 0.0 : std::strtod(s.c_str(), nullptr));
        } else if (b >= 32 && b <= 246) {
            st.push_back(static_cast<int>(b) - 139);
            ++p;
        } else if (b >= 247 && b <= 250) {
            if (p + 2 > end) return false;
            st.push_back((static_cast<int>(b) - 247) * 256 + d[p + 1] + 108);
            p += 2;
        } else if (b >= 251 && b <= 254) {
            if (p + 2 > end) return false;
            st.push_back(-(static_cast<int>(b) - 251) * 256 - d[p + 1] - 108);
            p += 2;
        } else {
            ++p;   // 保留/无效字节
        }
    }
    return true;
}

struct Pt {
    float x = 0, y = 0;
};
using Contour = std::vector<Pt>;

struct Type2 {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    CffIndex gsubrs;
    CffIndex lsubrs;
    std::vector<Contour> contours;

    // 当前路径状态
    std::vector<Pt> cur;
    double x = 0, y = 0;
    int nStems = 0;
    int depth = 0;
    std::vector<double> st;

    static int bias(std::size_t n) {
        return n < 1240 ? 107 : (n < 33900 ? 1131 : 32768);
    }

    void flush() {
        if (cur.size() >= 2) contours.push_back(cur);
        cur.clear();
    }
    void moveTo(double nx, double ny) {
        flush();
        cur.push_back({static_cast<float>(nx), static_cast<float>(ny)});
        x = nx;
        y = ny;
    }
    void lineTo(double nx, double ny) {
        if (cur.empty()) cur.push_back({static_cast<float>(x), static_cast<float>(y)});
        cur.push_back({static_cast<float>(nx), static_cast<float>(ny)});
        x = nx;
        y = ny;
    }
    // 三次贝塞尔：按控制点到弦的偏移递归细分（最大偏差约 0.5 字形单位）
    void curveTo(double x1, double y1, double x2, double y2, double x3, double y3) {
        subdivide(x, y, x1, y1, x2, y2, x3, y3, 0);
    }
    void subdivide(double x0, double y0, double x1, double y1,
                   double x2, double y2, double x3, double y3, int d) {
        const double dx = x3 - x0, dy = y3 - y0;
        const double d1 = std::fabs((x1 - x0) * dy - (y1 - y0) * dx);
        const double d2 = std::fabs((x2 - x0) * dy - (y2 - y0) * dx);
        const double len2 = dx * dx + dy * dy;
        if (d >= 10 || (d1 + d2) * (d1 + d2) <= 0.25 * len2) {
            lineTo(x3, y3);
            return;
        }
        const double ax = (x0 + x1) / 2, ay = (y0 + y1) / 2;
        const double bx = (x1 + x2) / 2, by = (y1 + y2) / 2;
        const double cx = (x2 + x3) / 2, cy = (y2 + y3) / 2;
        const double abx = (ax + bx) / 2, aby = (ay + by) / 2;
        const double bcx = (bx + cx) / 2, bcy = (by + cy) / 2;
        const double mx = (abx + bcx) / 2, my = (aby + bcy) / 2;
        subdivide(x0, y0, ax, ay, abx, aby, mx, my, d + 1);
        subdivide(mx, my, bcx, bcy, cx, cy, x3, y3, d + 1);
    }

    void run(const std::uint8_t* code, std::size_t len, int level) {
        if (!code || level > 12) return;
        std::size_t p = 0;
        auto num = [&](double& v) -> bool {
            if (p >= len) return false;
            const std::uint8_t b = code[p];
            if (b >= 32 && b <= 246) { v = static_cast<int>(b) - 139; ++p; return true; }
            if (b >= 247 && b <= 250) {
                if (p + 1 >= len) return false;
                v = (static_cast<int>(b) - 247) * 256 + code[p + 1] + 108;
                p += 2;
                return true;
            }
            if (b >= 251 && b <= 254) {
                if (p + 1 >= len) return false;
                v = -(static_cast<int>(b) - 251) * 256 - code[p + 1] - 108;
                p += 2;
                return true;
            }
            if (b == 28) {
                if (p + 2 >= len) return false;
                v = static_cast<std::int16_t>((code[p + 1] << 8) | code[p + 2]);
                p += 3;
                return true;
            }
            if (b == 255) {
                if (p + 4 >= len) return false;
                const std::int32_t fx = static_cast<std::int32_t>(
                    (static_cast<std::uint32_t>(code[p + 1]) << 24) |
                    (static_cast<std::uint32_t>(code[p + 2]) << 16) |
                    (static_cast<std::uint32_t>(code[p + 3]) << 8) |
                    static_cast<std::uint32_t>(code[p + 4]));
                v = fx / 65536.0;
                p += 5;
                return true;
            }
            return false;
        };

        while (p < len) {
            const std::uint8_t b = code[p];
            if (!(b >= 32) && b != 28) {
                // 操作符
                ++p;
                switch (b) {
                    case 1: case 3: case 18: case 23:   // hstem / vstem / hstemhm / vstemhm
                        nStems += static_cast<int>(st.size() / 2);
                        st.clear();
                        break;
                    case 19: case 20: {                 // hintmask / cntrmask
                        nStems += static_cast<int>(st.size() / 2);
                        st.clear();
                        const std::size_t bytes = (static_cast<std::size_t>(nStems) + 7) / 8;
                        p += std::min(bytes, len - p);
                        break;
                    }
                    case 21: {                          // rmoveto
                        if (st.size() < 2) { st.clear(); break; }
                        moveTo(x + st[st.size() - 2], y + st[st.size() - 1]);
                        st.clear();
                        break;
                    }
                    case 22: {                          // hmoveto
                        if (st.empty()) break;
                        moveTo(x + st.back(), y);
                        st.clear();
                        break;
                    }
                    case 4: {                           // vmoveto
                        if (st.empty()) break;
                        moveTo(x, y + st.back());
                        st.clear();
                        break;
                    }
                    case 5: {                           // rlineto
                        for (std::size_t i = 0; i + 1 < st.size(); i += 2)
                            lineTo(x + st[i], y + st[i + 1]);
                        st.clear();
                        break;
                    }
                    case 6: case 7: {                   // hlineto / vlineto（交替）
                        bool horiz = (b == 6);
                        for (double v : st) {
                            if (horiz) lineTo(x + v, y);
                            else lineTo(x, y + v);
                            horiz = !horiz;
                        }
                        st.clear();
                        break;
                    }
                    case 8: {                           // rrcurveto
                        for (std::size_t i = 0; i + 5 < st.size(); i += 6) {
                            const double x1 = x + st[i], y1 = y + st[i + 1];
                            const double x2 = x1 + st[i + 2], y2 = y1 + st[i + 3];
                            const double x3 = x2 + st[i + 4], y3 = y2 + st[i + 5];
                            curveTo(x1, y1, x2, y2, x3, y3);
                        }
                        st.clear();
                        break;
                    }
                    case 24: {                          // rcurveline
                        std::size_t i = 0;
                        while (i + 5 < st.size()) {
                            const double x1 = x + st[i], y1 = y + st[i + 1];
                            const double x2 = x1 + st[i + 2], y2 = y1 + st[i + 3];
                            const double x3 = x2 + st[i + 4], y3 = y2 + st[i + 5];
                            curveTo(x1, y1, x2, y2, x3, y3);
                            i += 6;
                        }
                        if (i + 1 < st.size()) lineTo(x + st[i], y + st[i + 1]);
                        st.clear();
                        break;
                    }
                    case 25: {                          // rlinecurve
                        std::size_t i = 0;
                        while (i + 5 < st.size() && st.size() - i > 6) {
                            lineTo(x + st[i], y + st[i + 1]);
                            i += 2;
                        }
                        if (i + 5 < st.size()) {
                            const double x1 = x + st[i], y1 = y + st[i + 1];
                            const double x2 = x1 + st[i + 2], y2 = y1 + st[i + 3];
                            const double x3 = x2 + st[i + 4], y3 = y2 + st[i + 5];
                            curveTo(x1, y1, x2, y2, x3, y3);
                        }
                        st.clear();
                        break;
                    }
                    case 26: {                          // vvcurveto
                        std::size_t i = 0;
                        double dx1 = 0;
                        if (st.size() % 4 == 1) { dx1 = st[0]; i = 1; }
                        for (; i + 3 < st.size(); i += 4) {
                            const double x1 = x + dx1, y1 = y + st[i];
                            const double x2 = x1 + st[i + 1], y2 = y1 + st[i + 2];
                            const double x3 = x2, y3 = y2 + st[i + 3];
                            curveTo(x1, y1, x2, y2, x3, y3);
                            dx1 = 0;
                        }
                        st.clear();
                        break;
                    }
                    case 27: {                          // hhcurveto
                        std::size_t i = 0;
                        double dy1 = 0;
                        if (st.size() % 4 == 1) { dy1 = st[0]; i = 1; }
                        for (; i + 3 < st.size(); i += 4) {
                            const double x1 = x + st[i], y1 = y + dy1;
                            const double x2 = x1 + st[i + 1], y2 = y1 + st[i + 2];
                            const double x3 = x2 + st[i + 3], y3 = y2;
                            curveTo(x1, y1, x2, y2, x3, y3);
                            dy1 = 0;
                        }
                        st.clear();
                        break;
                    }
                    case 30: case 31: {                 // vhcurveto / hvcurveto
                        const bool startHoriz = (b == 31);
                        std::size_t i = 0;
                        bool horiz = startHoriz;
                        while (i + 3 < st.size()) {
                            const bool last = (st.size() - i == 5);
                            const double extra = last ? st[i + 4] : 0.0;
                            if (horiz) {
                                const double x1 = x + st[i], y1 = y;
                                const double x2 = x1 + st[i + 1], y2 = y1 + st[i + 2];
                                const double x3 = x2 + st[i + 3], y3 = last ? y2 + extra : y2;
                                curveTo(x1, y1, x2, y2, x3, y3);
                            } else {
                                const double x1 = x, y1 = y + st[i];
                                const double x2 = x1 + st[i + 1], y2 = y1 + st[i + 2];
                                const double x3 = last ? x2 + extra : x2, y3 = y2 + st[i + 3];
                                curveTo(x1, y1, x2, y2, x3, y3);
                            }
                            horiz = !horiz;
                            i += 4;
                            if (last) break;
                        }
                        st.clear();
                        break;
                    }
                    case 10: case 29: {                 // callsubr / callgsubr
                        if (st.empty()) break;
                        const double v = st.back();
                        st.pop_back();
                        const CffIndex& ix = (b == 10) ? lsubrs : gsubrs;
                        const long idx = static_cast<long>(v) + bias(ix.count());
                        if (ix.ok && idx >= 0 && static_cast<std::size_t>(idx) < ix.count()) {
                            const std::size_t s = ix.start(static_cast<std::size_t>(idx));
                            run(data + s, ix.length(static_cast<std::size_t>(idx)), level + 1);
                        }
                        break;
                    }
                    case 11:                            // return
                        return;
                    case 14:                            // endchar
                        st.clear();
                        flush();
                        return;
                    case 12: {                          // escape：flex 系列等
                        if (p >= len) return;
                        const std::uint8_t e = code[p++];
                        if (e == 34 && st.size() >= 7) {          // hflex
                            const double dx1 = st[0], dx2 = st[1], dy2 = st[2], dx3 = st[3];
                            const double dx4 = st[4], dx5 = st[5], dx6 = st[6];
                            const double y0 = y;
                            curveTo(x + dx1, y0, x + dx1 + dx2, y0 + dy2, x + dx1 + dx2 + dx3, y0 + dy2);
                            curveTo(x + dx1 + dx2 + dx3 + dx4, y0 + dy2, x + dx1 + dx2 + dx3 + dx4 + dx5, y0,
                                    x + dx1 + dx2 + dx3 + dx4 + dx5 + dx6, y0);
                        } else if (e == 35 && st.size() >= 13) {  // flex
                            std::size_t i = 0;
                            for (int seg = 0; seg < 2; ++seg) {
                                const double x1 = x + st[i], y1 = y + st[i + 1];
                                const double x2 = x1 + st[i + 2], y2 = y1 + st[i + 3];
                                const double x3 = x2 + st[i + 4], y3 = y2 + st[i + 5];
                                curveTo(x1, y1, x2, y2, x3, y3);
                                i += 6;
                            }
                        } else if (e == 36 && st.size() >= 9) {   // hflex1
                            const double dx1 = st[0], dy1 = st[1], dx2 = st[2], dy2 = st[3];
                            const double dx3 = st[4], dy3 = st[5], dx4 = st[6], dx5 = st[7], dx6 = st[8];
                            const double y0 = y;
                            curveTo(x + dx1, y0 + dy1, x + dx1 + dx2, y0 + dy1 + dy2,
                                    x + dx1 + dx2 + dx3, y0 + dy1 + dy2 + dy3);
                            curveTo(x + dx1 + dx2 + dx3 + dx4, y0 + dy1 + dy2 + dy3,
                                    x + dx1 + dx2 + dx3 + dx4 + dx5, y0 + dy2 + dy3,
                                    x + dx1 + dx2 + dx3 + dx4 + dx5 + dx6, y0);
                        } else if (e == 37 && st.size() >= 11) {  // flex1
                            double sx = 0, sy = 0;
                            for (int k = 0; k < 10; k += 2) { sx += st[k]; sy += st[k + 1]; }
                            const bool horiz = std::fabs(sx) > std::fabs(sy);
                            std::size_t i = 0;
                            for (int seg = 0; seg < 2; ++seg) {
                                const double x1 = x + st[i], y1 = y + st[i + 1];
                                const double x2 = x1 + st[i + 2], y2 = y1 + st[i + 3];
                                const double x3 = (i + 4 < 10) ? x2 + st[i + 4] : x2;
                                const double y3 = (i + 4 < 10) ? y2 + st[i + 5]
                                                              : y2 + (horiz ? 0 : st[10]);
                                curveTo(x1, y1, x2, y2, x3, y3);
                                i += 6;
                            }
                            if (horiz)           // 最后一笔的水平余量
                                lineTo(x + st[10], y);
                        } else if (e == 3 && st.size() >= 2) {     // and
                            const double a = st.back(); st.pop_back();
                            st.back() = (st.back() != 0 && a != 0) ? 1 : 0;
                        } else if (e == 4 && st.size() >= 2) {     // or
                            const double a = st.back(); st.pop_back();
                            st.back() = (st.back() != 0 || a != 0) ? 1 : 0;
                        } else if (e == 5 && !st.empty()) {        // not
                            st.back() = (st.back() == 0) ? 1 : 0;
                        } else if (e == 9 && !st.empty()) {        // abs
                            st.back() = std::fabs(st.back());
                        } else if (e == 10 && st.size() >= 2) {    // add
                            const double a = st.back(); st.pop_back();
                            st.back() += a;
                        } else if (e == 11 && st.size() >= 2) {    // sub
                            const double a = st.back(); st.pop_back();
                            st.back() -= a;
                        } else if (e == 12 && st.size() >= 2) {    // div
                            const double a = st.back(); st.pop_back();
                            st.back() = a != 0 ? st.back() / a : 0;
                        } else if (e == 14 && !st.empty()) {       // neg
                            st.back() = -st.back();
                        } else if (e == 24 && st.size() >= 2) {    // mul
                            const double a = st.back(); st.pop_back();
                            st.back() *= a;
                        } else if (e == 26 && !st.empty()) {       // sqrt
                            st.back() = st.back() >= 0 ? std::sqrt(st.back()) : 0;
                        } else if (e == 18 && !st.empty()) {       // drop
                            st.pop_back();
                        } else if (e == 27 && !st.empty()) {       // dup
                            st.push_back(st.back());
                        } else if (e == 28 && st.size() >= 2) {    // exch
                            std::swap(st[st.size() - 1], st[st.size() - 2]);
                        } else {
                            st.clear();   // 其余（put/get/ifelse/random 等）不支持
                        }
                        break;
                    }
                    default:
                        st.clear();
                        break;
                }
                continue;
            }
            double v = 0;
            if (!num(v)) break;
            st.push_back(v);
        }
    }
};

std::shared_ptr<Shape> buildShape(const std::vector<Contour>& contours) {
    auto shape = std::make_shared<Shape>();
    shape->fillStyles.resize(1);
    shape->fillStyles[0].kind = FillKind::Solid;
    shape->fillStyles[0].color = Color(0, 0, 0, 255);
    shape->fillPaths.resize(1);
    shape->fillEdges.resize(1);
    bool first = true;
    for (const auto& c : contours) {
        if (c.size() < 2) continue;
        swf::Contour ct;
        ct.xs.reserve(c.size());
        ct.ys.reserve(c.size());
        for (const auto& p : c) {
            ct.xs.push_back(p.x);
            ct.ys.push_back(p.y);
            if (first) {
                shape->bounds.x0 = static_cast<std::int32_t>(p.x);
                shape->bounds.x1 = static_cast<std::int32_t>(p.x);
                shape->bounds.y0 = static_cast<std::int32_t>(p.y);
                shape->bounds.y1 = static_cast<std::int32_t>(p.y);
                first = false;
            } else {
                shape->bounds.x0 = std::min<std::int32_t>(shape->bounds.x0, static_cast<std::int32_t>(p.x));
                shape->bounds.x1 = std::max<std::int32_t>(shape->bounds.x1, static_cast<std::int32_t>(p.x));
                shape->bounds.y0 = std::min<std::int32_t>(shape->bounds.y0, static_cast<std::int32_t>(p.y));
                shape->bounds.y1 = std::max<std::int32_t>(shape->bounds.y1, static_cast<std::int32_t>(p.y));
            }
        }
        // 轮廓点已含回到起点的收尾线段；填充端按多边形自动闭合，
        // 不再追加重复点，避免零长度边。
        shape->fillPaths[0].push_back(std::move(ct));
        for (std::size_t i = 0; i + 1 < c.size(); ++i)
            shape->fillEdges[0].push_back({c[i].x, c[i].y, c[i + 1].x, c[i + 1].y, 1});
        shape->fillEdges[0].push_back({c.back().x, c.back().y, c.front().x, c.front().y, 1});
    }
    return shape;
}

}  // namespace

bool parse(const std::uint8_t* data, std::size_t size, Font& out, std::string& err) {
    out = Font{};
    if (!data || size < 4) { err = "cff: short header"; return false; }
    const std::uint8_t hdrSize = data[2];
    if (hdrSize < 4 || hdrSize > size) { err = "cff: bad header size"; return false; }

    std::size_t pos = hdrSize;
    CffIndex names, topDicts, strings, gsubrs;
    if (!readIndex(data, size, pos, names)) { err = "cff: Name INDEX"; return false; }
    pos = names.end;
    if (!readIndex(data, size, pos, topDicts)) { err = "cff: Top DICT INDEX"; return false; }
    pos = topDicts.end;
    if (!readIndex(data, size, pos, strings)) { err = "cff: String INDEX"; return false; }
    pos = strings.end;
    if (!readIndex(data, size, pos, gsubrs)) { err = "cff: Global Subr INDEX"; return false; }
    if (topDicts.count() < 1) { err = "cff: empty Top DICT"; return false; }

    std::vector<DictEntry> top;
    if (!parseDict(data, topDicts.start(0), topDicts.start(0) + topDicts.length(0), top)) {
        err = "cff: Top DICT";
        return false;
    }

    long charStrings = -1;
    long privateSize = 0, privateOff = 0;
    double fm0 = 0.001;
    double nominalWidth = 0, defaultWidth = 0;
    CffIndex lsubrs;
    bool havePrivate = false;
    for (const auto& e : top) {
        if (e.op == 17 && !e.args.empty()) charStrings = static_cast<long>(e.args.back());
        else if (e.op == 18 && e.args.size() >= 2) {
            privateSize = static_cast<long>(e.args[0]);
            privateOff = static_cast<long>(e.args[1]);
            havePrivate = true;
        } else if (e.op == 1207 && !e.args.empty()) {   // FontMatrix[0]
            fm0 = e.args[0];
        }
    }
    if (charStrings < 0 || static_cast<std::size_t>(charStrings) >= size) {
        err = "cff: missing CharStrings";
        return false;
    }

    CffIndex charStringsIx;
    if (!readIndex(data, size, static_cast<std::size_t>(charStrings), charStringsIx)) {
        err = "cff: CharStrings INDEX";
        return false;
    }

    if (havePrivate && privateOff > 0 &&
        static_cast<std::size_t>(privateOff + privateSize) <= size) {
        std::vector<DictEntry> priv;
        if (parseDict(data, static_cast<std::size_t>(privateOff),
                      static_cast<std::size_t>(privateOff + privateSize), priv)) {
            long subrsOff = -1;
            for (const auto& e : priv) {
                if (e.op == 19 && !e.args.empty()) subrsOff = static_cast<long>(e.args.back());
                else if (e.op == 20 && !e.args.empty()) defaultWidth = e.args.back();
                else if (e.op == 21 && !e.args.empty()) nominalWidth = e.args.back();
            }
            if (subrsOff > 0)
                readIndex(data, size, static_cast<std::size_t>(privateOff + subrsOff), lsubrs);
        }
    }
    (void)nominalWidth;
    (void)defaultWidth;

    if (fm0 > 1e-9) out.unitsPerEm = static_cast<float>(1.0 / fm0);
    if (!(out.unitsPerEm > 1.0f) || out.unitsPerEm > 100000.0f) out.unitsPerEm = 1000.0f;

    out.glyphs.reserve(charStringsIx.count());
    for (std::size_t i = 0; i < charStringsIx.count(); ++i) {
        Type2 t;
        t.data = data;
        t.size = size;
        t.gsubrs = gsubrs;
        t.lsubrs = lsubrs;
        const std::size_t s = charStringsIx.start(i);
        t.run(data + s, charStringsIx.length(i), 0);
        t.flush();
        out.glyphs.push_back(buildShape(t.contours));
    }
    return true;
}

}  // namespace cff
}  // namespace swf
