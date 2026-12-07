// ImportAssets 跨 SWF 装载 + DefineFontAlignZones/CSMTextSettings 栅格化测试
// （CTest: swfparser_import_hints）。
// 1) 两个合成 SWF：外部片用 ExportAssets 导出 "EXT"，主片用 ImportAssets 把
//    导出名映射到自己的 cid，验证 AssetLoader 能把角色挂进来（无 loader 时不挂）。
// 2) 手工构造 Movie（字体 + DefineText），验证 grid-fit 与 thickness 实际改变
//    渲染像素，而不是只解析入库。
#include "swf/Decoder.hpp"
#include "swf/Fvm.hpp"
#include "swf/Render.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

static int g_fail = 0;
static void check(bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++g_fail;
}

// ---- SWF 字节流构造（FWS，未压缩）----
static void u16le(std::vector<std::uint8_t>& b, int v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}
static void writeTag(std::vector<std::uint8_t>& out, int code, const std::vector<std::uint8_t>& data) {
    const std::size_t len = data.size();
    std::uint16_t h = static_cast<std::uint16_t>((code << 6) | (len < 63 ? (len & 0x3F) : 0x3F));
    out.push_back(static_cast<std::uint8_t>(h & 0xFF));
    out.push_back(static_cast<std::uint8_t>((h >> 8) & 0xFF));
    if (len >= 63)
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<std::uint8_t>((static_cast<std::uint32_t>(len) >> (8 * i)) & 0xFF));
    out.insert(out.end(), data.begin(), data.end());
}
static std::vector<std::uint8_t> wrapSwf(std::vector<std::uint8_t> body) {
    std::vector<std::uint8_t> swf;
    swf.push_back('F'); swf.push_back('W'); swf.push_back('S'); swf.push_back(10);
    const std::uint32_t total = 8 + static_cast<std::uint32_t>(body.size());
    for (int i = 0; i < 4; ++i)
        swf.push_back(static_cast<std::uint8_t>((total >> (8 * i)) & 0xFF));
    swf.insert(swf.end(), body.begin(), body.end());
    return swf;
}
// 空舞台头：RECT 全 0 + frameRate 24 + frameCount 1
static std::vector<std::uint8_t> emptyHeader() {
    return {0x00, 0x00, 0x18, 0x01, 0x00};
}

// DefineEditText(id, text)：用作"外部影片导出的角色"，结构简单、无需字形几何。
static std::vector<std::uint8_t> defineEditText(int id, const std::string& text) {
    std::vector<std::uint8_t> d;
    u16le(d, id);
    d.push_back(0x00);                              // TextBounds：0 位宽 -> 全 0
    d.push_back(0x85);                              // HasText | HasTextColor | HasFont
    d.push_back(0x00);
    u16le(d, 1);                                    // FontId
    u16le(d, 240);                                  // FontHeight
    d.push_back(0x00); d.push_back(0x00); d.push_back(0x00); d.push_back(0xFF);  // 黑
    d.push_back(0x00);                              // VariableName ""
    for (char c : text) d.push_back(static_cast<std::uint8_t>(c));
    d.push_back(0x00);
    return d;
}

// ---- ImportAssets 端到端 ----
static void testImportAssets() {
    // 外部影片：DefineEditText(7, "Hi") + ExportAssets("EXT" -> 7)
    std::vector<std::uint8_t> extBody = emptyHeader();
    writeTag(extBody, 37, defineEditText(7, "Hi"));
    {
        std::vector<std::uint8_t> ea;
        u16le(ea, 1);          // count
        u16le(ea, 7);          // tag
        const char* nm = "EXT";
        ea.push_back(static_cast<std::uint8_t>(nm[0]));
        ea.push_back(static_cast<std::uint8_t>(nm[1]));
        ea.push_back(static_cast<std::uint8_t>(nm[2]));
        ea.push_back(0x00);    // STRING 结尾
        writeTag(extBody, 56, ea);
    }
    writeTag(extBody, 1, {});
    writeTag(extBody, 0, {});
    const std::vector<std::uint8_t> extSwf = wrapSwf(extBody);

    // 主影片：ImportAssets("ext.swf", cid 50 -> "EXT")
    std::vector<std::uint8_t> body = emptyHeader();
    {
        std::vector<std::uint8_t> ia;
        const char* url = "ext.swf";
        for (const char* p = url; *p; ++p) ia.push_back(static_cast<std::uint8_t>(*p));
        ia.push_back(0x00);
        u16le(ia, 1);          // 资产数
        u16le(ia, 50);         // 主片使用的 cid
        const char* nm = "EXT";
        ia.push_back(static_cast<std::uint8_t>(nm[0]));
        ia.push_back(static_cast<std::uint8_t>(nm[1]));
        ia.push_back(static_cast<std::uint8_t>(nm[2]));
        ia.push_back(0x00);
        writeTag(body, 57, ia);
    }
    writeTag(body, 1, {});
    writeTag(body, 0, {});
    const std::vector<std::uint8_t> mainSwf = wrapSwf(body);

    // 有 loader：角色挂到 cid 50
    {
        swf::Movie movie;
        std::string err;
        swf::DecodeOptions opt;
        int calls = 0;
        opt.loadAsset = [&](const std::string& u, std::vector<std::uint8_t>& out) {
            ++calls;
            if (u != "ext.swf") return false;
            out = extSwf;
            return true;
        };
        const bool ok = swf::decodeMovie(mainSwf.data(), mainSwf.size(), movie, err, opt);
        check(ok, "main SWF decodes with ImportAssets");
        check(calls == 1, "asset loader called once for ImportAssets url");
        auto it = movie.characters.find(50);
        check(it != movie.characters.end() && it->second &&
              it->second->kind == swf::Character::Kind::EditText && it->second->editText &&
              it->second->editText->text == "Hi",
              "imported character mounted at importing cid 50");
    }
    // 无 loader：不伪造角色，解码仍然成功
    {
        swf::Movie movie;
        std::string err;
        const bool ok = swf::decodeMovie(mainSwf.data(), mainSwf.size(), movie, err);
        check(ok, "main SWF decodes without an asset loader");
        check(movie.characters.find(50) == movie.characters.end(),
              "imported cid stays absent without a loader");
    }
    // 外部片自身也能独立解码（导出名表可用）
    {
        swf::Movie movie;
        std::string err;
        const bool ok = swf::decodeMovie(extSwf.data(), extSwf.size(), movie, err);
        check(ok && movie.symbolClasses.count("EXT") && movie.symbolClasses["EXT"] == 7,
              "external ExportAssets name maps to its cid");
    }
}

// ---- 文本 hint 的渲染效果 ----
static std::shared_ptr<swf::Shape> squareGlyph(float x0, float y0, float x1, float y1) {
    auto s = std::make_shared<swf::Shape>();
    swf::FillStyle fs;
    fs.kind = swf::FillKind::Solid;
    fs.color = swf::Color(0, 0, 0, 255);
    s->fillStyles.push_back(fs);
    swf::Contour c;
    c.xs = {x0, x1, x1, x0};
    c.ys = {y0, y0, y1, y1};
    s->fillPaths.push_back({c});
    s->fillEdges.push_back({});
    s->bounds.x0 = static_cast<std::int32_t>(x0);
    s->bounds.y0 = static_cast<std::int32_t>(y0);
    s->bounds.x1 = static_cast<std::int32_t>(x1);
    s->bounds.y1 = static_cast<std::int32_t>(y1);
    return s;
}

// 单字形 DefineText 影片；ty 为显示项的设备平移（像素，带小数）。
static swf::Movie makeTextMovie(float ty) {
    swf::Movie movie;
    movie.frameSize = {0, 0, 2000, 1000};   // 100x50 px
    movie.frameRate = 24.0f;
    movie.frameCount = 1;
    movie.backgroundColor = swf::Color(255, 255, 255);

    auto font = std::make_shared<swf::FontGlyphs>();
    font->unitsPerEm = 1024;
    font->shapes.push_back(squareGlyph(0, -800, 1024, 0));   // 基线在 y=0，字形向上
    font->advances.push_back(1024);
    auto fontChar = std::make_shared<swf::Character>();
    fontChar->kind = swf::Character::Kind::Font;
    fontChar->font = font;
    movie.characters[1] = fontChar;

    auto td = std::make_shared<swf::TextDef>();
    swf::TextGlyph tg;
    tg.fontId = 1;
    tg.glyphIndex = 0;
    tg.advance = 1024;
    tg.fontHeight = 400;                 // 20px
    tg.color = swf::Color(0, 0, 0, 255);
    td->glyphs.push_back(tg);
    auto textChar = std::make_shared<swf::Character>();
    textChar->kind = swf::Character::Kind::Text;
    textChar->text = td;
    movie.characters[2] = textChar;

    swf::DisplayItem item;
    item.depth = 1;
    item.characterId = 2;
    item.character = textChar;
    item.matrix.tx = 123.0f;
    item.matrix.ty = ty;
    swf::Frame f;
    f.items.push_back(item);
    movie.frames.push_back(f);
    return movie;
}

static int inkPixels(const std::vector<std::uint8_t>& rgba) {
    int n = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4)
        if (rgba[i] < 200) ++n;
    return n;
}

static void testTextHints() {
    std::vector<std::uint8_t> base;
    int W = 0, H = 0;
    swf::Movie movie = makeTextMovie(130.35f);
    check(swf::renderMovieToBuffer(movie, 0, base, W, H), "render text movie");
    const int baseInk = inkPixels(base);
    check(baseInk > 0, "unhinted text produces ink");

    auto& font = *movie.characters[1]->font;

    // grid-fit：原点吸附整像素后像素结果必须变化
    font.gridFit = true;
    font.gridFitMode = 1;
    std::vector<std::uint8_t> snapped;
    int W2 = 0, H2 = 0;
    check(swf::renderMovieToBuffer(movie, 0, snapped, W2, H2), "render grid-fit text");
    check(W == W2 && H == H2 && snapped != base, "GridFit=Pixel changes rasterized pixels");

    // 对齐区：zone.align 把基线贴到像素行，也能改变结果
    font.hasAlignZone = true;
    font.zoneAlign = 0.37f;
    font.zoneRange = 0.5f;
    std::vector<std::uint8_t> zoned;
    int W3 = 0, H3 = 0;
    check(swf::renderMovieToBuffer(movie, 0, zoned, W3, H3), "render align-zone text");
    check(zoned != snapped, "align zone shifts the glyph to the pixel row");

    // thickness：覆盖率膨胀让笔画更粗（墨迹像素变多）
    font.gridFit = false;
    font.gridFitMode = 0;
    font.hasAlignZone = false;
    std::vector<std::uint8_t> thin;
    int W4 = 0, H4 = 0;
    check(swf::renderMovieToBuffer(movie, 0, thin, W4, H4), "render normal thickness");
    font.csmThickness = 1.0f;          // em 比例 -> 约 1px 膨胀
    std::vector<std::uint8_t> thick;
    int W5 = 0, H5 = 0;
    check(swf::renderMovieToBuffer(movie, 0, thick, W5, H5), "render thick text");
    check(inkPixels(thick) > inkPixels(thin), "positive CSM thickness thickens strokes");
    font.csmThickness = -1.0f;         // 腐蚀让笔画变细
    std::vector<std::uint8_t> eroded;
    int W6 = 0, H6 = 0;
    check(swf::renderMovieToBuffer(movie, 0, eroded, W6, H6), "render thin text");
    check(inkPixels(eroded) < inkPixels(thin), "negative CSM thickness thins strokes");

    // sharpness：覆盖率 gamma，同样应改变边缘像素
    font.csmThickness = 0.0f;
    font.csmSharpness = 1.0f;
    std::vector<std::uint8_t> sharp;
    int W7 = 0, H7 = 0;
    check(swf::renderMovieToBuffer(movie, 0, sharp, W7, H7), "render sharp text");
    check(sharp != thin, "CSM sharpness changes anti-aliased edges");
}

// AVM2 运行时 TextField（AS3 设置 .text）走的是 renderDynamicText 这套排版，
// 与 tag 级 DefineText 不同；这里验证同一字体上的对齐区同样把字形吸到像素行。
static void testRuntimeTextFieldHints() {
    swf::Movie movie;
    movie.frameSize = {0, 0, 4000, 2000};   // 200x100 px
    auto font = std::make_shared<swf::FontGlyphs>();
    font->name = "ZoneFont";
    font->unitsPerEm = 1024;
    font->shapes.push_back(squareGlyph(0, -800, 1024, 0));
    font->advances.push_back(1024);
    font->codeToGlyph[65] = 0;             // 'A' -> 字形 0
    auto fontChar = std::make_shared<swf::Character>();
    fontChar->kind = swf::Character::Kind::Font;
    fontChar->font = font;
    movie.characters[1] = fontChar;

    auto d = std::make_shared<swf::fvm::DisplayObject>();
    d->kind = swf::fvm::ObjKind::TextField;
    d->hasText = true;
    d->textData = "A";
    d->textFont = "ZoneFont";
    d->textSize = 20;
    d->x = 5.35;                            // 非整数设备位置的笔位
    d->y = 5.5;                             // 基线落在像素内 ~.6 处，对齐区吸附会改变取整后的行

    const int W = 200, H = 100;
    swf::Matrix parent; parent.sx = parent.sy = 1.0f / 20.0f;   // twips -> px
    auto render = [&](std::vector<std::uint8_t>& out) {
        out.assign(static_cast<std::size_t>(W) * H * 4, 255);
        swf::renderRuntimeObject(d, parent, movie, out.data(), W, H, 0);
    };

    std::vector<std::uint8_t> base;
    render(base);
    check(inkPixels(base) > 0, "runtime TextField renders glyph ink");

    font->gridFit = true;
    font->gridFitMode = 1;
    std::vector<std::uint8_t> fit;
    render(fit);
    check(fit != base, "runtime TextField GridFit=Pixel snaps the glyph origin");

    font->hasAlignZone = true;
    font->zoneAlign = 0.37f;
    font->zoneRange = 0.5f;
    std::vector<std::uint8_t> zoned;
    render(zoned);
    check(zoned != fit, "runtime TextField align zone shifts the glyph to the pixel row");

    // CSMTextSettings 的 Thickness/Sharpness：运行时软件光栅路径同样做覆盖率整形。
    font->gridFit = false;
    font->gridFitMode = 0;
    font->hasAlignZone = false;
    std::vector<std::uint8_t> thin;
    render(thin);
    font->csmThickness = 1.0f;          // em 比例 -> 约 1px 膨胀
    std::vector<std::uint8_t> thick;
    render(thick);
    check(inkPixels(thick) > inkPixels(thin),
          "runtime TextField positive CSM thickness thickens strokes");
    font->csmThickness = -1.0f;         // 腐蚀让笔画变细
    std::vector<std::uint8_t> eroded;
    render(eroded);
    check(inkPixels(eroded) < inkPixels(thin),
          "runtime TextField negative CSM thickness thins strokes");
    font->csmThickness = 0.0f;
    font->csmSharpness = 1.0f;
    std::vector<std::uint8_t> sharp;
    render(sharp);
    check(sharp != thin, "runtime TextField CSM sharpness changes anti-aliased edges");
}

int main() {
    testImportAssets();
    testTextHints();
    testRuntimeTextFieldHints();
    std::printf("\nImportAssets / text hint test: %s (%d failures)\n",
                g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
