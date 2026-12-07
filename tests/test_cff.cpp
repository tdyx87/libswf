// CFF / Type2 charstring 解析测试（CTest: swfparser_cff）。
// 手工构造一段最小 CFF：1 个字形，charstring 画 100x100 的方框。
#include "swf/Cff.hpp"
#include "swf/Decoder.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static int g_fail = 0;
static void check(bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++g_fail;
}

static void u8(std::vector<std::uint8_t>& b, int v) { b.push_back(static_cast<std::uint8_t>(v)); }
static void u16(std::vector<std::uint8_t>& b, int v) { u8(b, v >> 8); u8(b, v & 0xFF); }

int main() {
    // ---- 构造 CFF ----
    std::vector<std::uint8_t> cff;
    u8(cff, 1); u8(cff, 0); u8(cff, 4); u8(cff, 4);          // header：1.0，hdrSize=4，offSize=4

    // Name INDEX（1 项 "A"）
    u16(cff, 1); u8(cff, 1); u8(cff, 1); u8(cff, 2); u8(cff, 'A');

    // Top DICT INDEX：CharStrings 偏移（2 字节 int，占位后回填）
    const std::size_t topDictOffPos = cff.size() + 4 + 1;    // count(2)+offSize(1)+offsets(2) 之后
    u16(cff, 1); u8(cff, 1); u8(cff, 1); u8(cff, 7);
    u8(cff, 29); u8(cff, 0); u8(cff, 0); u8(cff, 0); u8(cff, 0); u8(cff, 17);

    // String INDEX / Global Subr INDEX（空）
    u16(cff, 0);
    u16(cff, 0);

    // CharStrings INDEX（1 个字形）
    std::vector<std::uint8_t> cs;
    u8(cs, 139); u8(cs, 139); u8(cs, 21);                    // 0 0 rmoveto
    u8(cs, 239); u8(cs, 139); u8(cs, 5);                     // 100 0 rlineto
    u8(cs, 139); u8(cs, 239); u8(cs, 5);                     // 0 100 rlineto
    u8(cs, 39);  u8(cs, 139); u8(cs, 5);                     // -100 0 rlineto
    u8(cs, 139); u8(cs, 39);  u8(cs, 5);                     // 0 -100 rlineto
    u8(cs, 14);                                              // endchar
    const std::size_t charStringsAt = cff.size();
    u16(cff, 1); u8(cff, 1); u8(cff, 1); u8(cff, static_cast<int>(1 + cs.size()));
    for (auto b : cs) cff.push_back(b);

    // 回填 CharStrings 偏移（Top DICT 数值为 29 + int32）
    const std::size_t v = charStringsAt;
    cff[topDictOffPos + 1] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    cff[topDictOffPos + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    cff[topDictOffPos + 3] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    cff[topDictOffPos + 4] = static_cast<std::uint8_t>(v & 0xFF);

    swf::cff::Font font;
    std::string err;
    const bool ok = swf::cff::parse(cff.data(), cff.size(), font, err);
    check(ok, "parse minimal CFF");
    if (!ok) {
        std::printf("  err=%s\n", err.c_str());
    } else {
        check(font.glyphs.size() == 1, "one glyph");
        check(std::fabs(font.unitsPerEm - 1000.0f) < 0.5f, "unitsPerEm defaults to 1000");
        if (!font.glyphs.empty() && font.glyphs[0]) {
            const auto& sh = *font.glyphs[0];
            check(sh.fillPaths.size() == 1 && sh.fillPaths[0].size() == 1,
                  "one filled contour");
            if (!sh.fillPaths.empty() && !sh.fillPaths[0].empty()) {
                const auto& ct = sh.fillPaths[0][0];
                check(ct.xs.size() == 5, "contour closed with 5 points");
                check(sh.bounds.x0 == 0 && sh.bounds.y0 == 0 &&
                      sh.bounds.x1 == 100 && sh.bounds.y1 == 100, "bounds 0,0..100,100");
                check(!sh.fillEdges.empty() && !sh.fillEdges[0].empty(), "fill edges built");
            }
        }
    }

    // 截断数据必须失败而不是越界
    swf::cff::Font bad;
    check(!swf::cff::parse(cff.data(), 20, bad, err), "truncated CFF rejected");

    // ---- 端到端：DefineFont4(91) -> FontGlyphs.shapes ----
    {
        std::vector<std::uint8_t> body;
        body.push_back(0x00);                    // RECT：全 0（0 位宽）
        body.push_back(0x00); body.push_back(0x18);   // frameRate 24
        body.push_back(0x01); body.push_back(0x00);   // frameCount 1

        std::vector<std::uint8_t> fd = {1, 0, 0x01};  // FontID=1, HasFontData
        fd.push_back('F'); fd.push_back('4'); fd.push_back(0);
        for (auto b : cff) fd.push_back(b);
        // tag 91（长头）
        const std::size_t len = fd.size();
        body.push_back(static_cast<std::uint8_t>(((91 << 6) | 0x3F) & 0xFF));
        body.push_back(static_cast<std::uint8_t>((((91 << 6) | 0x3F) >> 8) & 0xFF));
        for (int i = 0; i < 4; ++i) body.push_back(static_cast<std::uint8_t>((len >> (8 * i)) & 0xFF));
        for (auto b : fd) body.push_back(b);
        body.push_back(0x00); body.push_back(0x00);   // End

        std::vector<std::uint8_t> swf;
        swf.push_back('F'); swf.push_back('W'); swf.push_back('S'); swf.push_back(10);
        const std::uint32_t total = 8 + static_cast<std::uint32_t>(body.size());
        for (int i = 0; i < 4; ++i) swf.push_back(static_cast<std::uint8_t>((total >> (8 * i)) & 0xFF));
        for (auto b : body) swf.push_back(b);

        swf::Movie movie; std::string derr;
        check(swf::decodeMovie(swf.data(), swf.size(), movie, derr) &&
              movie.characters.count(1) && movie.characters[1]->font &&
              movie.characters[1]->font->hasCff &&
              movie.characters[1]->font->shapes.size() == 1 &&
              movie.characters[1]->font->shapes[0] &&
              !movie.characters[1]->font->shapes[0]->fillPaths.empty(),
              "DefineFont4 wiring: CFF outlines become FontGlyphs.shapes");
    }

    std::printf("\nCFF parse test: %s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
