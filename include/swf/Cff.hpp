// CFF（Compact Font Format）轮廓解析：DefineFont4(91) 的内嵌字体数据。
// 只做 SWF 需要的部分：Top DICT / Private DICT / CharStrings INDEX /
// Type2 charstring 解释器 -> 字形轮廓（三次贝塞尔拍平为折线）。
// 不处理 CID-keyed 字体（FDArray/FDSelect）与复杂 hinting——这些字形在 SWF 里
// 只用于显示，轮廓本身与 hint 无关。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace swf {

struct Shape;

namespace cff {

struct Font {
    std::vector<std::shared_ptr<Shape>> glyphs;   // 按 CharStrings 索引
    float unitsPerEm = 1000.0f;                   // 1 / FontMatrix[0]
};

// 解析一段 CFF 表（DefineFont4 的 FontData）。失败时 err 给出原因，out 不保证可用。
bool parse(const std::uint8_t* data, std::size_t size, Font& out, std::string& err);

}  // namespace cff
}  // namespace swf
