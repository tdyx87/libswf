// M5 完整性测试（CTest: swfparser_tag_abc）
// 1) tag 侧：FileAttributes / ScriptLimits / DefineButton + DefineButtonCxform /
//    ImportAssets / SetTabIndex / DefineScalingGrid / DefineBinaryData /
//    DefineFont4 / EnableTelemetry 的解析结果，且 unparsedTags 为空。
// 2) ABC 侧：metadata、trait 属性与 metadata 索引、参数名、异常表、trailingBytes。
#include "swf/Abc.hpp"
#include "swf/Decoder.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_fail = 0;
static void check(bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++g_fail;
}

struct BitWriter {
    std::vector<std::uint8_t> bytes;
    int bitBuf = 0, bitCnt = 0;
    void writeUB(std::uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i) {
            bitBuf = (bitBuf << 1) | static_cast<int>((v >> i) & 1u);
            if (++bitCnt == 8) { bytes.push_back(static_cast<std::uint8_t>(bitBuf)); bitBuf = 0; bitCnt = 0; }
        }
    }
    void align() { if (bitCnt > 0) { bitBuf <<= (8 - bitCnt); bytes.push_back(static_cast<std::uint8_t>(bitBuf)); bitBuf = 0; bitCnt = 0; } }
    void u8(std::uint8_t v) { align(); bytes.push_back(v); }
    void u16(std::uint16_t v) { align(); bytes.push_back(v & 0xFF); bytes.push_back((v >> 8) & 0xFF); }
    void rect(int x0, int y0, int x1, int y1) {
        int m = std::max(std::max(std::abs(x0), std::abs(x1)), std::max(std::abs(y0), std::abs(y1)));
        int nbits = 1; while ((1 << (nbits - 1)) - 1 < m && nbits < 30) ++nbits;
        writeUB(static_cast<std::uint32_t>(nbits), 5);
        writeUB(static_cast<std::uint32_t>(x0), nbits);
        writeUB(static_cast<std::uint32_t>(x1), nbits);
        writeUB(static_cast<std::uint32_t>(y0), nbits);
        writeUB(static_cast<std::uint32_t>(y1), nbits);
        align();
    }
};

static void writeTag(std::vector<std::uint8_t>& out, int code, const std::vector<std::uint8_t>& data) {
    std::size_t len = data.size();
    std::uint16_t h;
    if (len < 63) h = static_cast<std::uint16_t>((code << 6) | (len & 0x3F));
    else h = static_cast<std::uint16_t>((code << 6) | 0x3F);
    out.push_back(h & 0xFF); out.push_back((h >> 8) & 0xFF);
    if (len >= 63) for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((len >> (8 * i)) & 0xFF));
    for (auto b : data) out.push_back(b);
}

static void str(std::vector<std::uint8_t>& out, const char* s) {
    for (const char* p = s; *p; ++p) out.push_back(static_cast<std::uint8_t>(*p));
    out.push_back(0);
}

// ---- ABC 构造 ----
struct AbcWriter {
    std::vector<std::uint8_t> b;
    void u8(std::uint32_t v) { b.push_back(static_cast<std::uint8_t>(v)); }
    void u16(std::uint32_t v) { u8(v & 0xFF); u8((v >> 8) & 0xFF); }
    void u30(std::uint32_t v) {
        do {
            std::uint8_t byte = static_cast<std::uint8_t>(v & 0x7F);
            v >>= 7;
            if (v) byte |= 0x80;
            b.push_back(byte);
        } while (v);
    }
    void cstr(const char* s) {
        std::size_t n = std::strlen(s);
        u30(static_cast<std::uint32_t>(n));
        for (std::size_t i = 0; i < n; ++i) b.push_back(static_cast<std::uint8_t>(s[i]));
    }
};

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    // ---------------- tag 侧 ----------------
    std::vector<std::uint8_t> body;
    { BitWriter hdr; hdr.rect(0, 0, 550, 400); for (auto x : hdr.bytes) body.push_back(x); }
    body.push_back(0x00); body.push_back(0x18);   // frameRate 24
    body.push_back(0x01); body.push_back(0x00);   // frameCount 1

    {   // FileAttributes(69)
        std::vector<std::uint8_t> d = {0x0D, 0x00, 0x00, 0x00};
        writeTag(body, 69, d);
    }
    {   // ScriptLimits(65)：depth=100 timeout=30
        std::vector<std::uint8_t> d = {100, 0, 30, 0};
        writeTag(body, 65, d);
    }
    {   // ImportAssets(57)：url "x.swf" + 1 项 (42, "Asset")
        std::vector<std::uint8_t> d;
        str(d, "x.swf");
        d.push_back(1); d.push_back(0);
        d.push_back(42); d.push_back(0);
        str(d, "Asset");
        writeTag(body, 57, d);
    }
    {   // DefineButton(7)：一条 Up 记录（cid=1, depth=1, 单位矩阵/恒等 CXFORM）+ 无动作
        std::vector<std::uint8_t> d;
        d.push_back(1); d.push_back(0);              // ButtonId = 1
        d.push_back(0x01);                           // state = Up
        d.push_back(1); d.push_back(0);              // cid = 1
        d.push_back(1); d.push_back(0);              // depth = 1
        d.push_back(0x00);                           // MATRIX：无缩放/旋转/平移
        d.push_back(0x00);                           // CXFORMWITHALPHA：恒等
        d.push_back(0x00);                           // ButtonRecordEnd
        d.push_back(0x00); d.push_back(0x00);        // ActionRecordSize = 0（结束）
        writeTag(body, 7, d);
    }
    {   // DefineButtonCxform(23)：mult = -0.5（0x80/256），覆盖上面那条记录
        std::vector<std::uint8_t> d;
        d.push_back(1); d.push_back(0);              // ButtonId
        BitWriter cb;                                // CXFORMWITHALPHA 是位打包的
        cb.writeUB(0, 1); cb.writeUB(1, 1); cb.writeUB(8, 4);   // HasAdd=0 HasMult=1 Nbits=8
        for (int k = 0; k < 4; ++k) cb.writeUB(0x80, 8);        // -128/256 = -0.5
        cb.align();
        for (auto x : cb.bytes) d.push_back(x);
        writeTag(body, 23, d);
    }
    {   // DefineBinaryData(87)：id=9, "AB"
        std::vector<std::uint8_t> d = {9, 0, 0, 0, 0, 0, 'A', 'B'};
        writeTag(body, 87, d);
    }
    {   // DefineFont4(91)：id=10, HasFontData|Bold, 名字 "F4", CFF 数据 1,2,3
        std::vector<std::uint8_t> d = {10, 0, 0x05};
        str(d, "F4");
        d.push_back(1); d.push_back(2); d.push_back(3);
        writeTag(body, 91, d);
    }
    {   // DefineScalingGrid(78)：id=1, rect(0,0,100,200)
        std::vector<std::uint8_t> d = {1, 0};
        BitWriter bw; bw.rect(0, 0, 100, 200);
        for (auto x : bw.bytes) d.push_back(x);
        writeTag(body, 78, d);
    }
    {   // PlaceObject2 放置按钮于 depth=5
        std::vector<std::uint8_t> d = {0x02, 5, 0, 1, 0};
        writeTag(body, 26, d);
    }
    {   // SetTabIndex(66)：depth=5, tab=7
        std::vector<std::uint8_t> d = {5, 0, 7, 0};
        writeTag(body, 66, d);
    }
    {   // EnableTelemetry(93)：Reserved + 32 字节
        std::vector<std::uint8_t> d = {0, 0};
        for (int k = 0; k < 32; ++k) d.push_back(static_cast<std::uint8_t>(k));
        writeTag(body, 93, d);
    }
    {   // SymbolClass(76)：把二进制资产 9 导出为类名 "Asset"
        std::vector<std::uint8_t> d = {1, 0, 9, 0};
        str(d, "Asset");
        writeTag(body, 76, d);
    }
    writeTag(body, 1, {});    // ShowFrame
    writeTag(body, 0, {});    // End

    std::vector<std::uint8_t> swf;
    swf.push_back('F'); swf.push_back('W'); swf.push_back('S'); swf.push_back(10);
    std::uint32_t total = 8 + static_cast<std::uint32_t>(body.size());
    for (int i = 0; i < 4; ++i) swf.push_back(static_cast<std::uint8_t>((total >> (8 * i)) & 0xFF));
    for (auto b : body) swf.push_back(b);

    swf::Movie movie; std::string err;
    check(swf::decodeMovie(swf.data(), swf.size(), movie, err), "decodeMovie succeeds");
    check(movie.unparsedTags.empty(), "no unparsed tags");
    check(movie.fileAttributes == 0x0Du, "FileAttributes == 0x0D");
    check(movie.maxRecursionDepth == 100 && movie.scriptTimeout == 30, "ScriptLimits 100/30");
    check(movie.imports.size() == 1 && movie.imports[0].url == "x.swf" &&
          movie.imports[0].assets.size() == 1 &&
          movie.imports[0].assets.begin()->first == 42 &&
          movie.imports[0].assets.begin()->second == "Asset",
          "ImportAssets url/assets");

    auto bit = movie.characters.find(1);
    check(bit != movie.characters.end() && bit->second->kind == swf::Character::Kind::Button &&
          bit->second->button && bit->second->button->up.size() == 1 &&
          bit->second->button->records.size() == 1,
          "DefineButton decodes one Up record");
    if (bit != movie.characters.end() && bit->second->button) {
        const auto& cx = bit->second->button->up[0].cxform;
        check(cx.hasMult && cx.mr < -0.49f && cx.mr > -0.51f, "DefineButtonCxform applied (-0.5)");
    }
    auto dit = movie.characters.find(9);
    check(dit != movie.characters.end() && dit->second->kind == swf::Character::Kind::Binary &&
          dit->second->binary && dit->second->binary->size() == 2 &&
          (*dit->second->binary)[0] == 'A' && (*dit->second->binary)[1] == 'B',
          "DefineBinaryData payload");
    auto fit = movie.characters.find(10);
    check(fit != movie.characters.end() && fit->second->kind == swf::Character::Kind::Font &&
          fit->second->font && fit->second->font->name == "F4" &&
          fit->second->font->hasCff && fit->second->font->cff.size() == 3 &&
          fit->second->font->bold && !fit->second->font->italic,
          "DefineFont4 name/flags/CFF");
    auto git = movie.scalingGrids.find(1);
    check(git != movie.scalingGrids.end() && git->second.x1 == 100 && git->second.y1 == 200,
          "DefineScalingGrid rect");
    check(movie.telemetryHash.size() == 32, "EnableTelemetry hash");
    check(!movie.frames.empty() && movie.frames[0].items.size() == 1 &&
          movie.frames[0].items[0].depth == 5 && movie.frames[0].items[0].tabIndex == 7,
          "SetTabIndex applied to placed object");

    // ---- DefineBinaryData 导出类 -> AS3 ByteArray ----
    {
        static swf::abc::AbcFile emptyAbc;
        swf::fvm::Vm vm(emptyAbc, movie);
        vm.run();
        auto clsObj = vm.newObject(swf::fvm::ObjKind::Class, "Asset");
        auto inst = vm.constructObject(swf::fvm::Value::object(clsObj), {});
        check(inst.kind == swf::fvm::VKind::Object && inst.obj && inst.obj->bytes &&
              inst.obj->bytes->size() == 2 &&
              (*inst.obj->bytes)[0] == 'A' && (*inst.obj->bytes)[1] == 'B',
              "DefineBinaryData class instantiates as ByteArray with payload");
    }

    // ---------------- ABC 侧 ----------------
    AbcWriter w;
    w.u16(16); w.u16(46);                 // minor / major
    w.u30(0); w.u30(0); w.u30(0);         // ints / uints / doubles：空池
    w.u30(4); w.cstr("C"); w.cstr("f"); w.cstr("ex");
    w.u30(2); w.u8(0x16); w.u30(0);       // namespaces：索引 1 = package ""
    w.u30(0);                             // ns sets
    w.u30(2); w.u8(0x07); w.u30(1); w.u30(2);   // multinames[1] = QName(ns1, "f")
    // methods：0 = 无参；1 = 1 参 + HAS_PARAM_NAMES（参数名索引 1 = "C"）
    w.u30(2);
    w.u30(0); w.u30(0); w.u30(0); w.u8(0x00);
    w.u30(1); w.u30(0); w.u30(0); w.u30(3); w.u8(0x80); w.u30(1);
    // metadata：1 条，name="C"，一对 ("f","ex")
    w.u30(1); w.u30(1); w.u30(1); w.u30(2); w.u30(3);
    w.u30(0); w.u30(0);         // instances / scripts（class_info 数量隐含）
    // method_body：method 1，1 字节 returnvoid，1 条异常，1 条带 metadata 的 trait
    w.u30(1);
    w.u30(1); w.u30(1); w.u30(1); w.u30(0); w.u30(0);
    w.u30(1); w.u8(0x47);
    w.u30(1);
    w.u30(0); w.u30(1); w.u30(0); w.u30(0); w.u30(0);
    w.u30(1);
    w.u30(1); w.u8(0x41);                 // name="C"，Method | Metadata
    w.u30(0); w.u30(0);                   // disp_id / method
    w.u30(1); w.u30(1);                   // metadata count / index

    swf::abc::AbcFile af; std::string aerr;
    bool aok = swf::abc::parseAbc(w.b.data(), w.b.size(), af, aerr);
    check(aok, "parseAbc succeeds");
    if (aok) {
        check(af.major == 46 && af.minor == 16, "abc version 46.16");
        check(af.trailingBytes == 0, "abc consumes whole buffer");
        check(af.metadata.size() == 1 && af.metadata[0].name == 1 &&
              af.metadata[0].items.size() == 1 &&
              af.metadata[0].items[0].first == 2 && af.metadata[0].items[0].second == 3,
              "metadata name/items");
        check(af.methods.size() == 2 && af.methods[1].paramNames.size() == 1 &&
              af.methods[1].paramNames[0] == "C", "method param names");
        check(af.methodBodies.size() == 1 &&
              af.methodBodies[0].exceptions.size() == 1 &&
              af.methodBodies[0].exceptions[0].to == 1 &&
              af.methodBodies[0].exceptionHandlers.size() == 5,
              "exception handler structured + flat view");
        check(af.methodBodies[0].traits.size() == 1 &&
              af.methodBodies[0].traits[0].attr == 0x40 &&
              af.methodBodies[0].traits[0].metadata.size() == 1 &&
              af.methodBodies[0].traits[0].metadata[0] == 1,
              "trait attribute + metadata index");
        check(af.methods[1].bodyIndex == 0, "method -> body link");
    } else {
        std::printf("  err=%s\n", aerr.c_str());
    }

    std::printf("\nM5 tag+ABC completeness: %s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
