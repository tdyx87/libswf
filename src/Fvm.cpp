// AVM2 字节码解释器 + Flash 显示对象模型实现。
#include "swf/Fvm.hpp"

#include "swf/Avm2Opcodes.hpp"   // opcode 编号 / 操作数 / 栈效应单一事实来源

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <regex>
#include <set>

#include "swf/Decoder.hpp"   // Movie 完整定义
#include "swf/Render.hpp"    // hitTestRuntimeStage（运行时显示树命中测试）

#include <unordered_map>
#include <unordered_set>
#include <functional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace swf {
namespace fvm {

// 宿主系统语言标签（BCP-47，如 zh-CN / en-US）。这是 flash.system.Capabilities.language
// 的真实语义：本地化 SWF 用它挑选内置文案（swf3 等游戏缺这个类时只能回落 English US）。
static std::string hostLanguageTag() {
#ifdef _WIN32
    wchar_t buf[LOCALE_NAME_MAX_LENGTH] = {};
    if (GetUserDefaultLocaleName(buf, LOCALE_NAME_MAX_LENGTH) > 0) {
        std::string tag;
        for (const wchar_t* p = buf; *p; ++p)
            if (*p > 0 && *p < 128) tag.push_back(static_cast<char>(*p));
        if (!tag.empty()) return tag;
    }
    return "en-US";
#else
    const char* lang = std::getenv("LANG");
    if (lang && *lang) {
        std::string tag(lang);
        if (auto dot = tag.find('.'); dot != std::string::npos) tag.resize(dot);
        if (auto us = tag.find('_'); us != std::string::npos) tag[us] = '-';
        return tag;
    }
    return "en-US";
#endif
}

// 前置声明（定义见文件后部“鼠标输入”一节）：舞台像素 -> 对象局部像素坐标。
static bool displayLocalPoint(const std::shared_ptr<DisplayObject>& d, const Movie& movie,
                              double sx, double sy, double& lx, double& ly);
// 前置声明（同上）：对象局部 twips -> 舞台设备像素的完整世界矩阵。
static Matrix displayWorldMatrix(const std::shared_ptr<DisplayObject>& d, const Movie& movie);

// 是否为 SWF 按钮角色（DefineButton2）：按钮没有时间轴，交互态由鼠标命中链维护后交给渲染器。
static bool isButtonDisplay(const Movie& movie, const std::shared_ptr<DisplayObject>& d) {
    if (!d || !d->characterId) return false;
    auto it = movie.characters.find(d->characterId);
    return it != movie.characters.end() && it->second &&
           it->second->kind == Character::Kind::Button;
}

// anc 是否为 d 自身或其祖先（用于判断按下目标是否仍在该按钮内）。
static bool containsDisplay(const std::shared_ptr<DisplayObject>& anc,
                            const std::shared_ptr<DisplayObject>& d) {
    for (auto c = d; c; c = c->parent)
        if (c == anc) return true;
    return false;
}

namespace {

class Inst {
public:
    Inst(const std::vector<uint8_t>& code) : c_(code) {}
    bool atEnd() const { return p_ >= c_.size(); }
    size_t pos() const { return p_; }
    void seek(size_t p) { p_ = p; }
    uint8_t u8() { return (p_ < c_.size()) ? c_[p_++] : 0; }
    uint16_t u16() { uint16_t a = u8(); return static_cast<uint16_t>(a | (u8() << 8)); }
    int16_t s16() { return static_cast<int16_t>(u16()); }
    uint32_t u30() {
        uint32_t r = 0;
        for (int i = 0; i < 5; ++i) {
            uint8_t b = u8();
            if (i == 4) { r |= static_cast<uint32_t>(b & 0x0F) << 28; break; }
            r |= static_cast<uint32_t>(b & 0x7F) << (7 * i);
            if (!(b & 0x80)) break;
        }
        return r;
    }
    int32_t s24() {
        uint32_t a = u8(), b = u8(), c = u8();
        uint32_t v = a | (b << 8) | (c << 16);
        if (v & 0x800000u) v |= 0xFF000000u;
        return static_cast<int32_t>(v);
    }
private:
    const std::vector<uint8_t>& c_;
    size_t p_ = 0;
};

}  // namespace

// ---------- M6: AVM2 opcode Command 化 ----------
// 执行上下文：承载 exec 局部状态，供 opcode handler 操作（仿 M5 的 Frame）。
// AS3 throw 用 C++ 异常在递归的 exec() 之间传播，直到某一层找到匹配的
// exception_info（catch 块）；最外层仍未捕获时按 Flash 记录并中止该脚本。
struct AsThrow {
    Value value;
};
static bool exceptionTypeMatches(const Value& ex, const std::string& want);

struct ExecCtx {
    std::vector<Value>& stack;
    std::vector<Value>& locals;
    std::vector<std::shared_ptr<Object>>& scope;
    Inst& in;
    const abc::MethodBody& body;
    std::shared_ptr<Object> thisObj;
    Vm& vm;
    size_t codeSize = 0;
    size_t opPc = 0;   // 当前指令的起始地址（lookupswitch 的偏移以它为基准）
    bool done = false;
    Value returnValue;
    void push(const Value& v) { stack.push_back(v); }
    Value pop() { if (stack.empty()) return Value::undefined(); Value v = stack.back(); stack.pop_back(); return v; }
    void jump(int32_t off) {
        size_t t = static_cast<size_t>(static_cast<int64_t>(in.pos()) + off);
        if (t <= codeSize) in.seek(t);
    }
    // 按 exception_info 的 [from,to,target,excType,varName] 查找处理器。
    // excType=0 为 catch-all；否则按类型名（含短名与继承链）匹配。
    int findHandler(size_t pc, const Value& ex) const {
        const auto& eh = body.exceptionHandlers;
        for (size_t k = 0; k + 4 < eh.size(); k += 5) {
            if (pc < eh[k] || pc >= eh[k + 1]) continue;
            const uint32_t typeIdx = eh[k + 3];
            if (typeIdx == 0) return static_cast<int>(k);
            const std::string want = vm.multinameName(typeIdx);
            if (want.empty() || exceptionTypeMatches(ex, want))
                return static_cast<int>(k);
        }
        return -1;
    }
};
using FvmOp = std::function<void(ExecCtx&)>;
class FvmOpRegistry {
    std::unordered_map<int, FvmOp> m_;
public:
    void add(int op, FvmOp h) { m_[op] = std::move(h); }
    FvmOp* find(int op) { auto it = m_.find(op); return it == m_.end() ? nullptr : &it->second; }
    bool has(int op) const { return m_.find(op) != m_.end(); }
    std::vector<int> codes() const {
        std::vector<int> out;
        out.reserve(m_.size());
        for (const auto& kv : m_) out.push_back(kv.first);
        std::sort(out.begin(), out.end());
        return out;
    }
};
inline FvmOpRegistry& fvmOps() { static FvmOpRegistry r; return r; }
static std::vector<std::string> enumerableKeys(const std::shared_ptr<Object>& o);  // 前向声明（定义见文件后部）
static bool looseEquals(const Value& a, const Value& b);
static bool strictEquals(const Value& a, const Value& b);
static bool valueIsType(const Value& v, const std::shared_ptr<Object>& t);
static bool declaresProperty(const std::shared_ptr<Object>& o, const std::string& name);
static std::shared_ptr<Object> staticVarWriteTarget(const std::shared_ptr<Object>& o, const std::string& name);
static bool g_traceOpsActive = false;   // SWF_AS_OPS 命中时的 opcode 轨迹开关（callstatic 处理器在文件前部需要）
static uint32_t g_dbgCurMi = 0;         // SWF_BM_DBG 调试：当前正在执行的 methodIndex
// SWF_ADD_CALLER 用的 AS3 调用栈（exec 入口压栈、RAII 出栈），只存 methodIndex；
// 必须声明在文件前部：addEventListener 原生回调（48xx 行）也要读它。
static std::vector<uint32_t> g_callStack_;
// 运行时 multiname：RTQName 只压 ns，RTQNameL/MultinameL 压 name(+ns)。
static int mnRuntimeStackPops(const abc::AbcFile& abc, uint32_t index);
static bool mnHasRuntimeNameValue(const abc::AbcFile& abc, uint32_t index);
static std::shared_ptr<Object> findTypeObject(Vm& vm, const std::string& name);
static std::string xmlEscapeString(const std::string& s, bool attribute);
static Value dmRead(Vm& vm, std::uint32_t addr, int kind);   // domainMemory 小端读
static void dmWrite(Vm& vm, std::uint32_t addr, int kind, double val);
// E4X：递归收集指定名字的后代节点（getdescendants / XML.descendants 共用）。
static void xmlCollectDescendants(const std::shared_ptr<Object>& node,
                                  const std::string& want,
                                  std::vector<Value>& out, int depth);

// 从栈上弹出运行时 name/ns，返回最终属性名。
// 调用点必须在「参数已弹出、receiver 尚未弹出」的位置。
static std::string takeRuntimeName(ExecCtx& c, uint32_t mn) {
    const auto& A = c.vm.abcFile();
    std::string name = c.vm.multinameName(mn);
    const int pops = mnRuntimeStackPops(A, mn);
    const bool nameOnStack = mnHasRuntimeNameValue(A, mn);
    for (int k = 0; k < pops; ++k) {
        Value v = c.pop();
        if (k == 0 && nameOnStack) {
            // 对象键（Dictionary/动态下标，键为对象）必须用对象身份，不能用
            // toString()：所有实例的默认 toString 都是 "[object <类名>]"，多个键
            // 会折叠成同一个字符串。GreenSock 的 masterList 以补间实例为键，键折叠
            // 后只保留最后一个补间，正在执行的补间（如移出服装的缩小补间）在下一个
            // 补间创建时被丢弃、无人再推进 —— 慢移每件动画正常（1s 弹性补间先跑完），
            // 快速移出则服装停在放大状态（用户报告的"鼠标快速移出都变大了"）。
            if (v.kind == VKind::Object && v.obj)
                name = "o" + std::to_string(reinterpret_cast<uintptr_t>(v.obj.get()));
            else
                name = v.toString();
        }
    }
    // E4X 属性访问：`xml.@name` 的 multiname 是 QNameA/RTQNameA/MultinameA 等
    // 带 A（attribute）后缀的种类，但名字串本身不含 '@'。这里补回前缀，
    // 让 getProperty/setProperty 能区分「同名子元素」与「属性」。
    const abc::Multiname* m = A.mn(mn);
    if (m) {
        using K = abc::Multiname::Kind;
        if (m->kind == K::QNameA || m->kind == K::RTQNameA ||
            m->kind == K::RTQNameLA || m->kind == K::MultinameA ||
            m->kind == K::MultinameLA)
            name.insert(name.begin(), '@');
    }
    return name;
}

inline void registerFvmOps() {
    // 第一批：纯栈 / 常量 push（无副作用，低风险验证基础设施）
    fvmOps().add(0x02, [](ExecCtx&) {});                                              // nop
    fvmOps().add(0x09, [](ExecCtx&) {});                                              // label
    fvmOps().add(0x20, [](ExecCtx& c) { c.stack.push_back(Value::nullv()); });         // push null
    fvmOps().add(0x21, [](ExecCtx& c) { c.stack.push_back(Value::undefined()); });     // push undefined
    fvmOps().add(0x26, [](ExecCtx& c) { c.stack.push_back(Value::boolean(true)); });    // push true
    fvmOps().add(0x27, [](ExecCtx& c) { c.stack.push_back(Value::boolean(false)); });   // push false
    fvmOps().add(0x28, [](ExecCtx& c) { c.stack.push_back(Value::num(NAN)); });         // push nan
    fvmOps().add(0x29, [](ExecCtx& c) { if (!c.stack.empty()) c.stack.pop_back(); });   // pop
    fvmOps().add(0x2a, [](ExecCtx& c) { if (!c.stack.empty()) c.stack.push_back(c.stack.back()); }); // dup
    fvmOps().add(0x24, [](ExecCtx& c) { c.stack.push_back(Value::intg((int8_t)c.in.u8())); }); // push byte

    // ---- 第二批：作用域/枚举/属性/调用（不涉及控制流跳转）----
    fvmOps().add(0x1c, [](ExecCtx& c) {  // pushwith
        Value v = c.pop(); if (v.kind == VKind::Object && v.obj) c.scope.push_back(v.obj); });
    fvmOps().add(0x04, [](ExecCtx& c) {  // getsuper: obj,[ns],[name] -> value（从声明类的父类开始）
        uint32_t mn = c.in.u30();
        std::string name = takeRuntimeName(c, mn);
        Value obj = c.pop();
        if (obj.kind != VKind::Object || !obj.obj) { c.push(Value::undefined()); return; }
        c.push(c.vm.getSuperProperty(obj.obj, name, c.body.methodIndex)); });
    fvmOps().add(0x05, [](ExecCtx& c) {  // setsuper: obj,[ns],[name],value -> (空)
        uint32_t mn = c.in.u30();
        Value val = c.pop();
        std::string name = takeRuntimeName(c, mn);
        Value obj = c.pop();
        if (obj.kind == VKind::Object && obj.obj)
            c.vm.setSuperProperty(obj.obj, name, val, c.body.methodIndex); });
    fvmOps().add(0x59, [](ExecCtx& c) {  // getdescendants: obj,[ns],[name] -> XMLList
        uint32_t mn = c.in.u30();
        const std::string want = takeRuntimeName(c, mn);
        Value obj = c.pop();
        auto list = c.vm.newObject(ObjKind::Array, "XMLList");
        std::vector<Value> found;
        if (obj.kind == VKind::Object && obj.obj)
            xmlCollectDescendants(obj.obj, want, found, 0);
        for (std::size_t k = 0; k < found.size(); ++k)
            list->props[std::to_string(k)] = found[k];
        list->props["$length"] = Value::intg(static_cast<int32_t>(found.size()));
        c.push(Value::object(list)); });
    fvmOps().add(0x6a, [](ExecCtx& c) {  // deleteproperty: obj,[ns],[name] -> bool
        uint32_t mn = c.in.u30();
        std::string name = takeRuntimeName(c, mn);
        Value obj = c.pop();
        if (obj.kind == VKind::Object && obj.obj) { obj.obj->props.erase(name); c.push(Value::boolean(true)); }
        else c.push(Value::boolean(false)); });
    fvmOps().add(0x57, [](ExecCtx& c) {  // newactivation
        auto o = c.vm.newObject(ObjKind::Generic, "Activation");
        for (const auto& t : c.body.traits) {
            if (t.kind != 0x00 && t.kind != 0x06) continue;
            std::string nm = c.vm.multinameName(t.name); if (nm.empty()) continue;
            o->slots[nm] = Value::undefined();
            o->props["$slot_" + std::to_string(t.slotId)] = Value::str(nm);
        }
        c.push(Value::object(o)); });
    fvmOps().add(0x5a, [](ExecCtx& c) {  // newcatch
        uint32_t idx = c.in.u30(); auto o = c.vm.newObject(ObjKind::Generic, "Catch");
        o->props["$catchIdx"] = Value::uintv(idx); c.push(Value::object(o)); });
    fvmOps().add(0x45, [](ExecCtx& c) {  // callsuper
        uint32_t mn = c.in.u30(); uint32_t argc = c.in.u30();
        std::vector<Value> cargs(argc); for (uint32_t k = 0; k < argc; ++k) cargs[argc - 1 - k] = c.pop();
        std::string mname = takeRuntimeName(c, mn);
        Value recv = c.pop();
        if (recv.kind == VKind::Object && recv.obj)
            c.push(c.vm.callSuperMethod(recv.obj, mname, cargs, c.body.methodIndex));
        else c.push(Value::undefined()); });
    fvmOps().add(0x4e, [](ExecCtx& c) {  // callsupervoid
        uint32_t mn = c.in.u30(); uint32_t argc = c.in.u30();
        std::vector<Value> cargs(argc); for (uint32_t k = 0; k < argc; ++k) cargs[argc - 1 - k] = c.pop();
        std::string mname = takeRuntimeName(c, mn);
        Value recv = c.pop();
        if (recv.kind != VKind::Object || !recv.obj) return;  // void 调用：不压栈
        // AVM2 语义：super.f() 从【声明当前方法体的类】的父类开始静态分派，
        // 跳过本类覆盖实现；不能退回普通 callMethod（会再次命中本类而自递归）。
        c.vm.callSuperMethod(recv.obj, mname, cargs, c.body.methodIndex); });
    fvmOps().add(0x4c, [](ExecCtx& c) {  // callproplex
        uint32_t mn = c.in.u30(); uint32_t argc = c.in.u30();
        std::vector<Value> cargs(argc); for (uint32_t k = 0; k < argc; ++k) cargs[argc - 1 - k] = c.pop();
        std::string mname = takeRuntimeName(c, mn);
        Value objv = c.pop();
        if (objv.kind == VKind::Object && objv.obj) c.push(c.vm.callMethod(objv.obj, mname, cargs));
        else c.push(Value::undefined()); });
    fvmOps().add(0x32, [](ExecCtx& c) {  // hasnext2
        uint32_t objReg = c.in.u30(); uint32_t idxReg = c.in.u30();
        Value objv = (objReg < c.locals.size()) ? c.locals[objReg] : Value::undefined();
        int idx = (idxReg < c.locals.size()) ? c.locals[idxReg].toInt() : 0;
        auto keys = enumerableKeys(objv.kind == VKind::Object ? objv.obj : nullptr);
        if (idx >= 0 && idx < static_cast<int>(keys.size())) {
            if (idxReg < c.locals.size()) c.locals[idxReg] = Value::intg(idx + 1);
            c.push(Value::boolean(true));
        } else {
            if (idxReg < c.locals.size()) c.locals[idxReg] = Value::intg(0);
            c.push(Value::boolean(false));
        } });
    fvmOps().add(0x1e, [](ExecCtx& c) {  // nextname
        Value idxv = c.pop(); Value objv = c.pop();
        auto keys = enumerableKeys(objv.kind == VKind::Object ? objv.obj : nullptr);
        int i = idxv.toInt() - 1;
        c.push((i >= 0 && i < static_cast<int>(keys.size())) ? Value::str(keys[i]) : Value::undefined()); });
    fvmOps().add(0x23, [](ExecCtx& c) {  // nextvalue
        Value idxv = c.pop(); Value objv = c.pop();
        auto keys = enumerableKeys(objv.kind == VKind::Object ? objv.obj : nullptr);
        int i = idxv.toInt() - 1;
        if (i >= 0 && i < static_cast<int>(keys.size()) && objv.kind == VKind::Object && objv.obj)
            c.push(c.vm.getProperty(objv.obj, keys[i]));
        else c.push(Value::undefined()); });

    // ---- 第三批（A）：栈/swap/局部变量/作用域（仅依赖 stack/locals/scope）----
    fvmOps().add(0x2b, [](ExecCtx& c) {  // swap
        if (c.stack.size() >= 2) { Value a = c.pop(), b = c.pop(); c.push(a); c.push(b); } });
    fvmOps().add(0x62, [](ExecCtx& c) {  // getlocal
        uint32_t i2 = c.in.u30(); c.push(i2 < c.locals.size() ? c.locals[i2] : Value::undefined()); });
    fvmOps().add(0x63, [](ExecCtx& c) {  // setlocal
        uint32_t i2 = c.in.u30(); Value v = c.pop(); if (i2 < c.locals.size()) c.locals[i2] = v; });
    fvmOps().add(0xd0, [](ExecCtx& c) { c.push(c.locals.size() > 0 ? c.locals[0] : Value::undefined()); });
    fvmOps().add(0xd1, [](ExecCtx& c) { c.push(c.locals.size() > 1 ? c.locals[1] : Value::undefined()); });
    fvmOps().add(0xd2, [](ExecCtx& c) { c.push(c.locals.size() > 2 ? c.locals[2] : Value::undefined()); });
    fvmOps().add(0xd3, [](ExecCtx& c) { c.push(c.locals.size() > 3 ? c.locals[3] : Value::undefined()); });
    fvmOps().add(0xd4, [](ExecCtx& c) { Value v = c.pop(); if (!c.locals.empty()) c.locals[0] = v; });
    fvmOps().add(0xd5, [](ExecCtx& c) { Value v = c.pop(); if (c.locals.size() > 1) c.locals[1] = v; });
    fvmOps().add(0xd6, [](ExecCtx& c) { Value v = c.pop(); if (c.locals.size() > 2) c.locals[2] = v; });
    fvmOps().add(0xd7, [](ExecCtx& c) { Value v = c.pop(); if (c.locals.size() > 3) c.locals[3] = v; });
    fvmOps().add(0x30, [](ExecCtx& c) {  // pushscope
        Value v = c.pop(); if (v.kind == VKind::Object && v.obj) c.scope.push_back(v.obj); });
    fvmOps().add(0x1d, [](ExecCtx& c) { if (!c.scope.empty()) c.scope.pop_back(); });  // popscope

    // ---- 第三批（B）：常量 push（含 abc 常量池）----
    // pushshort：u30 编码的值按 s16 解释（Ruffle: read_u30() as i16）。
    fvmOps().add(0x25, [](ExecCtx& c) { c.push(Value::intg(static_cast<int16_t>(c.in.u30()))); });
    fvmOps().add(0x2c, [](ExecCtx& c) { uint32_t si2 = c.in.u30(); c.push(Value::str(c.vm.abcFile().str(si2))); });
    fvmOps().add(0x2d, [](ExecCtx& c) { uint32_t i2 = c.in.u30(); const auto& A = c.vm.abcFile(); c.push(Value::intg(i2 < A.ints.size() ? A.ints[i2] : 0)); });
    fvmOps().add(0x2e, [](ExecCtx& c) { uint32_t i2 = c.in.u30(); const auto& A = c.vm.abcFile(); c.push(Value::uintv(i2 < A.uints.size() ? A.uints[i2] : 0)); });
    fvmOps().add(0x2f, [](ExecCtx& c) { uint32_t i2 = c.in.u30(); const auto& A = c.vm.abcFile(); c.push(Value::num(i2 < A.doubles.size() ? A.doubles[i2] : 0.0)); });

    // ---- 第四批（A）：算术 / 位运算 / 比较 ----
    fvmOps().add(0xa0, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); if(a2.kind==VKind::String||b2.kind==VKind::String) c.push(Value::str(a2.toString()+b2.toString())); else c.push(Value::num(a2.toNumber()+b2.toNumber())); });
    fvmOps().add(0xa1, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::num(a2.toNumber()-b2.toNumber())); });
    fvmOps().add(0xa2, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::num(a2.toNumber()*b2.toNumber())); });
    fvmOps().add(0xa3, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); double d2=b2.toNumber(); c.push(Value::num(d2==0.0?NAN:a2.toNumber()/d2)); });
    fvmOps().add(0xa4, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); double d2=b2.toNumber(); c.push(Value::num(d2==0.0?NAN:std::fmod(a2.toNumber(),d2))); });
    fvmOps().add(0xa5, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::intg(a2.toInt()<<(b2.toInt()&31))); });
    fvmOps().add(0xa6, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::intg(a2.toInt()>>(b2.toInt()&31))); });
    fvmOps().add(0xa7, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::uintv(static_cast<uint32_t>(a2.toUInt()>>(b2.toUInt()&31)))); });
    fvmOps().add(0xa8, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::intg(a2.toInt()&b2.toInt())); });
    fvmOps().add(0xa9, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::intg(a2.toInt()|b2.toInt())); });
    fvmOps().add(0xaa, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::intg(a2.toInt()^b2.toInt())); });
    fvmOps().add(0xab, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::boolean(looseEquals(a2,b2))); });
    fvmOps().add(0xac, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::boolean(strictEquals(a2,b2))); });
    fvmOps().add(0xad, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::boolean(a2.toNumber()<b2.toNumber())); });
    fvmOps().add(0xae, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::boolean(a2.toNumber()<=b2.toNumber())); });
    fvmOps().add(0xaf, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::boolean(a2.toNumber()>b2.toNumber())); });
    fvmOps().add(0xb0, [](ExecCtx& c) { Value b2=c.pop(),a2=c.pop(); c.push(Value::boolean(a2.toNumber()>=b2.toNumber())); });

    // ---- 第五批（B）：属性 get/set + 一元/转换 ----
    fvmOps().add(0x66, [](ExecCtx& c) {  // getproperty: obj,[ns],[name] -> value
        uint32_t mn = c.in.u30();
        std::string name = takeRuntimeName(c, mn);
        Value obj = c.pop();
        Value r;
                if(obj.kind==VKind::Object&&obj.obj) r = c.vm.getProperty(obj.obj, name);
        else if(obj.kind==VKind::String) r = c.vm.getProperty(c.vm.boxString(obj), name);
        else r = Value::undefined();
        // [dease]：TweenLite 构造器把 this.ease 设为 defaultEase（vars.ease 缺失时）。
        if (std::getenv("SWF_AS_DEBUG") && name == "defaultEase" && obj.kind == VKind::Object &&
            obj.obj && obj.obj->className.find("Tween") != std::string::npos) {
            static int ec5 = 0;
            if (ec5++ < 8) {
                std::string info;
                if (r.kind == VKind::Object && r.obj) {
                    info = "kind=" + std::to_string((int)r.obj->kind) + " cls='" + r.obj->className + "'";
                    for (const char* k : {"$method", "$native", "$this"}) {
                        auto it = r.obj->props.find(k);
                        if (it != r.obj->props.end())
                            info += std::string(" ") + k + "=" + (it->second.obj ? ("obj:" + it->second.obj->className) : it->second.toString());
                    }
                    if (r.obj->cls) info += " cls链='" + r.obj->cls->name + "'";
                } else {
                    info = r.toString();
                }
                std::fprintf(stderr, "[dease] receiver=%s defaultEase={%s}\n",
                             obj.obj->className.c_str(), info.c_str());
            }
        }
        // [elastic]：定位 gs.Elastic.easeOut 静态成员的解析结果（换装缓动缺失）。
        if (std::getenv("SWF_AS_DEBUG") && name == "easeOut") {
            static int ec = 0;
            if (ec++ < 20) {
                const char* rc = (obj.kind == VKind::Object && obj.obj) ? obj.obj->className.c_str() : "?";
                int rk = (obj.kind == VKind::Object && obj.obj) ? (int)obj.obj->kind : -1;
                size_t rp = (obj.kind == VKind::Object && obj.obj) ? obj.obj->props.size() : 0;
                std::fprintf(stderr, "[elastic] receiver=%s kind=%d props=%zu r='%s'",
                             rc, rk, rp, r.toString().c_str());
                // 返回的函数身份：$method(mi) 与 $this（绑定的接收者）
                if (r.kind == VKind::Object && r.obj) {
                    auto mm = r.obj->props.find("$method");
                    auto tt = r.obj->props.find("$this");
                    if (mm != r.obj->props.end()) std::fprintf(stderr, " $method=%u", mm->second.u);
                    if (tt != r.obj->props.end() && tt->second.obj)
                        std::fprintf(stderr, " $this=%s", tt->second.obj->className.c_str());
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (std::getenv("SWF_AS_DEBUG") && obj.kind == VKind::Object && obj.obj &&
            obj.obj->kind == ObjKind::Array && !name.empty() &&
            name.find_first_not_of("0123456789") == std::string::npos) {
            static int cc = 0;
            if (cc < 20) { ++cc; std::fprintf(stderr, "[arrget] name='%s' r='%s'\n",
                                             name.c_str(), r.toString().c_str()); }
        }
        // SWF_AS_DYNGET=<子串>：按属性名跟踪动态 getproperty（含解析结果与具名子实例清单）。
        if (const char* dg = std::getenv("SWF_AS_DYNGET")) {
            if (name.find(dg) != std::string::npos) {
                static int dc = 0;
                if (dc++ < 400) {
                    std::string kids;
                    if (obj.kind == VKind::Object && obj.obj && obj.obj->display)
                        for (const auto& ch : obj.obj->display->children)
                            if (ch) kids += ch->name + "(cid" + std::to_string(ch->characterId) + ") ";
                    std::fprintf(stderr, "[dynget] self=%s disp=%d want='%s' r='%s' props=%d kids=[%s]\n",
                                 (obj.kind == VKind::Object && obj.obj) ? obj.obj->className.c_str() : "-",
                                 (obj.kind == VKind::Object && obj.obj && obj.obj->display) ? 1 : 0,
                                 name.c_str(), r.toString().c_str(),
                                 (obj.kind == VKind::Object && obj.obj) ? (int)obj.obj->props.count(name) : -1,
                                 kids.c_str());
                }
            }
        }
        // [active-r]：定位 GS 构造器中 this.active 的读取值与对象身份（换装无动画根因）。
        if (std::getenv("SWF_AS_DEBUG") && name == "active" &&
            obj.kind == VKind::Object && obj.obj && obj.obj->className.find("Tween") != std::string::npos) {
            static int ac = 0;
            if (ac++ < 80) {
                std::string stored = "<absent>";
                auto it = obj.obj->props.find("active");
                if (it != obj.obj->props.end()) stored = it->second.toString();
                std::fprintf(stderr, "[active-r] obj=%p cls=%s mi=%u pc=%zu stored='%s' got='%s'\n",
                             (void*)obj.obj.get(), obj.obj->className.c_str(),
                             c.body.methodIndex, c.in.pos(),
                             stored.c_str(), r.toString().c_str());
            }
        }
        c.push(r); });
    fvmOps().add(0x61, [](ExecCtx& c) {  // setproperty: obj,[ns],[name],value -> (空)
        uint32_t mn = c.in.u30();
        Value val = c.pop();
        std::string name = takeRuntimeName(c, mn);
        Value obj = c.pop();
        // SWF_STATIC_DBG：追踪静态变量（如 gs.TweenLite 的 timingSprite / _timer）
        // 写入时绑定到了哪个对象。这些变量只在 classObj.props 上"声明"（staticMembers），
        // 但 findproperty 兜底/误绑会把值写到 globals 或临时对象上，读取时
        // getlex 命中声明者却取不到值 -> undefined，ticker 注册被静默丢弃。
        if (std::getenv("SWF_STATIC_DBG") &&
            (name == "timingSprite" || name == "_timer" || name == "instance")) {
            if (obj.kind == VKind::Object && obj.obj)
                std::fprintf(stderr, "[static-write] %s -> kind=%d cls='%s' obj=%p 值kind=%d 值=%s\n",
                             name.c_str(), (int)obj.obj->kind, obj.obj->className.c_str(),
                             static_cast<void*>(obj.obj.get()), (int)val.kind, val.toString().c_str());
            else
                std::fprintf(stderr, "[static-write] %s -> 接收者非对象 kind=%d\n", name.c_str(), (int)obj.kind);
        }
        if (obj.kind == VKind::Object && obj.obj) c.vm.setProperty(obj.obj, name, val);
        // [active-w2]：setproperty 分支的 active 写入
        if (std::getenv("SWF_AS_DEBUG") && name == "active" &&
            obj.kind == VKind::Object && obj.obj && obj.obj->className.find("Tween") != std::string::npos) {
            static int aws = 0;
            if (aws++ < 80)
                std::fprintf(stderr, "[active-w2] obj=%p cls=%s val='%s'\n",
                             (void*)obj.obj.get(), obj.obj->className.c_str(), val.toString().c_str());
        }
        if (std::getenv("SWF_DIC_DBG") && obj.kind == VKind::Object && obj.obj &&
            obj.obj->className.find("Dictionary") != std::string::npos)
            std::fprintf(stderr, "[dic-set] key='%s' 值kind=%d 值=%s 当前条目=%zu\n",
                         name.c_str(), (int)val.kind, val.toString().c_str(),
                         obj.obj->props.size()); });
    fvmOps().add(0x68, [](ExecCtx& c) {  // initproperty: obj,[ns],[name],value -> (空)
        uint32_t mn = c.in.u30();
        Value val = c.pop();
        std::string nm = takeRuntimeName(c, mn);
        Value obj = c.pop();
        if (obj.kind == VKind::Object && obj.obj) {
            // AVM2 的 initproperty 在写入前同样要走属性机制（Ruffle 也实现为
            // set_property）：类里声明了 setter 时，构造器/初始化代码里的
            // `this.text = originalText` 会被编译成 initproperty，若直接写
            // props 则 setter 永不执行。spill.localisation.LocalizedTextField
            // 正是靠 set text 把 "{key}" 占位符替换成本地化文案，绕过 setter
            // 会让标题页按钮永远停在默认的 _text="default"。
            c.vm.setProperty(obj.obj, nm, val);
        }
        // [active-w]：定位 GS 构造器中 this.active 的写入值与对象身份。
        if (std::getenv("SWF_AS_DEBUG") && nm == "active" &&
            obj.kind == VKind::Object && obj.obj && obj.obj->className.find("Tween") != std::string::npos) {
            static int aw = 0;
            if (aw++ < 80)
                std::fprintf(stderr, "[active-w] obj=%p cls=%s mi=%u pc=%zu val='%s'\n",
                             (void*)obj.obj.get(), obj.obj->className.c_str(),
                             c.body.methodIndex, c.in.pos(), val.toString().c_str());
        } });
    fvmOps().add(0x6c, [](ExecCtx& c) {  // getslot
        uint32_t slot = c.in.u30(); Value obj = c.pop();
        if (obj.kind == VKind::Object && obj.obj) {
            auto nm = obj.obj->props.find("$slot_" + std::to_string(slot));
            if (nm != obj.obj->props.end()) {
                const std::string sname = nm->second.toString();
                auto sp = obj.obj->slots.find(sname);
                if (sp != obj.obj->slots.end()) c.push(sp->second);
                else { auto pp = obj.obj->props.find(sname); c.push(pp != obj.obj->props.end() ? pp->second : Value::undefined()); }
            } else {
                auto p = obj.obj->props.find("$" + std::to_string(slot));
                c.push(p != obj.obj->props.end() ? p->second : Value::undefined());
            }
        } else c.push(Value::undefined()); });
    fvmOps().add(0x6d, [](ExecCtx& c) {  // setslot
        uint32_t slot = c.in.u30(); Value val = c.pop(); Value obj = c.pop();
        if (obj.kind == VKind::Object && obj.obj) {
            obj.obj->props["$" + std::to_string(slot)] = val;
            auto nm = obj.obj->props.find("$slot_" + std::to_string(slot));
            if (nm != obj.obj->props.end()) obj.obj->slots[nm->second.toString()] = val;
        } });
    fvmOps().add(0x90, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::num(-a2.toNumber())); });
    fvmOps().add(0x91, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::num(a2.toNumber()+1)); });
    fvmOps().add(0x93, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::num(a2.toNumber()-1)); });
    fvmOps().add(0x96, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::boolean(!a2.toBool())); });
    fvmOps().add(0x97, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::intg(~a2.toInt())); });
    fvmOps().add(0x73, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::intg(a2.toInt())); });
    fvmOps().add(0x74, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::uintv(a2.toUInt())); });
    fvmOps().add(0x75, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::num(a2.toNumber())); });
    fvmOps().add(0x76, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::boolean(a2.toBool())); });
    fvmOps().add(0x70, [](ExecCtx& c) { Value a2=c.pop(); c.push(Value::str(a2.toString())); });
    fvmOps().add(0x82, [](ExecCtx&) {});  // coerce_a (no-op)

    // ---- 第五批（C）：对象创建 / scope·global ----
    fvmOps().add(0x53, [](ExecCtx& c) {  // applytype
        uint32_t n = c.in.u30(); for (uint32_t k = 0; k <= n; ++k) c.pop();
        auto o = c.vm.newObject(ObjKind::Class, "Vector");
        auto arr = c.vm.globalsObj()->props.find("Array");
        if (arr != c.vm.globalsObj()->props.end() && arr->second.kind == VKind::Object && arr->second.obj) {
            o->classDef = arr->second.obj->classDef; o->cls = arr->second.obj->cls;
        }
        c.push(Value::object(o)); });
    fvmOps().add(0x55, [](ExecCtx& c) {  // newobject
        uint32_t n = c.in.u30(); auto o = c.vm.newObject(ObjKind::Generic, "Object");
        auto oc = c.vm.globalsObj()->props.find("Object");
        if (oc != c.vm.globalsObj()->props.end() && oc->second.kind == VKind::Object && oc->second.obj) o->cls = oc->second.obj->classDef;
        for (uint32_t k = 0; k < n; ++k) { Value v = c.pop(); Value key = c.pop(); o->props[key.toString()] = v; }
        c.push(Value::object(o)); });
    fvmOps().add(0x56, [](ExecCtx& c) {  // newarray
        uint32_t n = c.in.u30(); auto o = c.vm.newObject(ObjKind::Array, "Array");
        auto ac = c.vm.globalsObj()->props.find("Array");
        if (ac != c.vm.globalsObj()->props.end() && ac->second.kind == VKind::Object && ac->second.obj) o->cls = ac->second.obj->classDef;
        for (uint32_t k = 0; k < n; ++k) { Value v = c.pop(); o->props[std::to_string(n - 1 - k)] = v; }
        o->props["$length"] = Value::intg(static_cast<int32_t>(n)); c.push(Value::object(o)); });
    fvmOps().add(0x40, [](ExecCtx& c) {  // newfunction
        uint32_t mi = c.in.u30(); auto o = c.vm.newObject(ObjKind::Function, "Function");
        o->props["$method"] = Value::uintv(mi); o->scope = c.scope; c.push(Value::object(o)); });
    fvmOps().add(0x49, [](ExecCtx& c) {  // constructsuper：沿父类链执行超类实例构造
        uint32_t n = c.in.u30();
        std::vector<Value> cargs(n);
        for (uint32_t k = 0; k < n; ++k) cargs[n - 1 - k] = c.pop();
        Value recv = c.pop();
        auto obj = (recv.kind == VKind::Object && recv.obj) ? recv.obj : c.thisObj;
        if (!obj || !obj->cls) return;
        // 从【声明本构造器的类】的父类取超类，而不是接收者自身类：
        // 父类构造器内部再次 constructsuper 时必须继续上溯，否则会自我递归。
        auto sup = c.vm.superStartFor(obj, c.body.methodIndex);
        if (!sup) return;
        // 原生基类（Sprite/MovieClip/EventDispatcher/Event...）走其 ctor，
        // 否则按 ABC instance_info.iinit 执行超类字节码构造。
        if (sup->ctor) { sup->ctor(obj, cargs); return; }
        const auto& abc = c.vm.abcFile();
        if (sup->instanceIndex < 0 ||
            sup->instanceIndex >= static_cast<int>(abc.instances.size())) return;
        uint32_t init = abc.instances[sup->instanceIndex].iinit;
        if (init >= abc.methods.size()) return;
        int bi = abc.methods[init].bodyIndex;
        if (std::getenv("SWF_DIC_DBG") && sup->name.find("Tween") != std::string::npos)
            std::fprintf(stderr, "[super] %s -> %s iinit mi=%u bi=%d args=%zu\n",
                         obj->className.c_str(), sup->name.c_str(), init, bi, cargs.size());
        if (bi >= 0 && bi < static_cast<int>(abc.methodBodies.size()))
            c.vm.exec(abc.methodBodies[bi], cargs, obj);
    });
    fvmOps().add(0x64, [](ExecCtx& c) { c.push(Value::object(c.vm.globalsObj())); });  // getglobalscope
    fvmOps().add(0x65, [](ExecCtx& c) { uint32_t idx = c.in.u8(); c.push(idx < c.scope.size() ? Value::object(c.scope[idx]) : Value::undefined()); });  // getscopeobject

    // ---- 第六批：控制流（if/jump/return/throw/lookupswitch）----
    fvmOps().add(0x0C, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(!(a.toNumber()<b.toNumber())) c.jump(o); });   // ifnlt
    fvmOps().add(0x0D, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(!(a.toNumber()<=b.toNumber())) c.jump(o); });  // ifnle
    fvmOps().add(0x0E, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(!(a.toNumber()>b.toNumber())) c.jump(o); });   // ifngt
    fvmOps().add(0x0F, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(!(a.toNumber()>=b.toNumber())) c.jump(o); });  // ifnge
    fvmOps().add(0x10, [](ExecCtx& c) { int32_t o=c.in.s24(); c.jump(o); });                                          // jump
    fvmOps().add(0x11, [](ExecCtx& c) { int32_t o=c.in.s24(); if(c.pop().toBool()) c.jump(o); });                      // iftrue
    fvmOps().add(0x12, [](ExecCtx& c) { int32_t o=c.in.s24(); if(!c.pop().toBool()) c.jump(o); });                     // iffalse
    fvmOps().add(0x13, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop();
        if(looseEquals(a,b)) c.jump(o); });       // ifeq
    fvmOps().add(0x14, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop();
        if (std::getenv("SWF_AS_DEBUG") &&
            (a.toString().find("startFrame") != std::string::npos ||
             b.toString().find("startFrame") != std::string::npos)) {
            std::string as = a.toString(), bs = b.toString();
            std::fprintf(stderr, "[eq] ak=%d bk=%d a='%s' b='%s' eq=%d\n",
                         (int)a.kind, (int)b.kind, as.c_str(), bs.c_str(),
                         (int)looseEquals(a, b));
        }
        if(!looseEquals(a,b)) c.jump(o); });      // ifne
    fvmOps().add(0x15, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(a.toNumber()<b.toNumber()) c.jump(o); });  // iflt
    fvmOps().add(0x16, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(a.toNumber()<=b.toNumber()) c.jump(o); }); // ifle
    fvmOps().add(0x17, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(a.toNumber()>b.toNumber()) c.jump(o); });  // ifgt
    fvmOps().add(0x18, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(a.toNumber()>=b.toNumber()) c.jump(o); }); // ifge
    fvmOps().add(0x19, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(strictEquals(a,b)) c.jump(o); });     // ifstricteq
    fvmOps().add(0x1a, [](ExecCtx& c) { int32_t o=c.in.s24(); Value b=c.pop(),a=c.pop(); if(!strictEquals(a,b)) c.jump(o); });    // ifstrictne
    fvmOps().add(0x47, [](ExecCtx& c) { c.done=true; c.returnValue=Value::undefined(); });                            // returnvoid
    fvmOps().add(0x48, [](ExecCtx& c) { c.done=true; c.returnValue=c.pop(); });                                       // returnvalue
    // throw：交由 exec() 的 try/catch 处理，可跨方法向调用栈传播。
    fvmOps().add(0x03, [](ExecCtx& c) { throw AsThrow{c.pop()}; });
    fvmOps().add(0x1b, [](ExecCtx& c) {   // lookupswitch
        int32_t defOff = c.in.s24();
        uint32_t caseCount = c.in.u30();
        std::vector<int32_t> caseOffs(caseCount + 1);
        for (uint32_t k = 0; k <= caseCount; ++k) caseOffs[k] = c.in.s24();
        int32_t n = c.pop().toInt();
        int32_t chosen = defOff;
        if (n >= 0 && n <= static_cast<int32_t>(caseCount)) chosen = caseOffs[n];
        // AVM2 的 lookupswitch 偏移相对【指令起始地址】，而非操作数末尾；
        // 用 c.jump() 会多偏一条 switch 指令的长度，落进指令中间的字节。
        const int64_t t = static_cast<int64_t>(c.opPc) + chosen;
        if (t >= 0 && t <= static_cast<int64_t>(c.codeSize)) c.in.seek(static_cast<size_t>(t)); });

    // ---- 第七批：调用 / 构造 / 类 / 属性查找 ----
    fvmOps().add(0x43, [](ExecCtx& c) {   // callmethod
        uint32_t mi=c.in.u30(), argc=c.in.u30();
        std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        Value recv=c.pop(); const auto& A=c.vm.abcFile();
        if(mi<A.methods.size()){
            int bi=A.methods[mi].bodyIndex;
            if(bi>=0&&bi<static_cast<int>(A.methodBodies.size()))
                c.push(c.vm.exec(A.methodBodies[bi],cargs,recv.kind==VKind::Object?recv.obj:nullptr));
            else c.push(Value::undefined());
        } else c.push(Value::undefined()); });
    fvmOps().add(0x44, [](ExecCtx& c) {   // callstatic
        uint32_t mi=c.in.u30(), argc=c.in.u30();
        std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        const auto& A=c.vm.abcFile();
        if(mi<A.methods.size()){
            // SWF_AS_OPS：callstatic 直接 exec 不走 invokeValue，是 trace 盲点
            // （TweenMax.to 这类静态方法调用全靠它观察）。
            bool tracedHere = false;
            if (const char* flt = std::getenv("SWF_AS_OPS"))
                if (A.methods[mi].name.find(flt) != std::string::npos)
                    g_traceOpsActive = true, tracedHere = true;
            int bi=A.methods[mi].bodyIndex;
            if(bi>=0&&bi<static_cast<int>(A.methodBodies.size()))
                c.push(c.vm.exec(A.methodBodies[bi],cargs,nullptr));
            else c.push(Value::undefined());
            if(tracedHere) g_traceOpsActive = false;
        } else c.push(Value::undefined()); });
    fvmOps().add(0x42, [](ExecCtx& c) {   // construct
        uint32_t argc=c.in.u30(); std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        Value cls=c.pop(); c.push(c.vm.constructObject(cls,cargs)); });
    fvmOps().add(0x4a, [](ExecCtx& c) {   // constructprop
        uint32_t mn=c.in.u30(), argc=c.in.u30();
        std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        std::string cname=takeRuntimeName(c, mn);
        Value base=c.pop();
        Value cls=(base.kind==VKind::Object&&base.obj)?c.vm.getProperty(base.obj,cname):Value::undefined();
        c.push(c.vm.constructObject(cls,cargs)); });
    fvmOps().add(0x46, [](ExecCtx& c) {   // callproperty
        uint32_t mn=c.in.u30(), argc=c.in.u30();
        std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        std::string mname=takeRuntimeName(c, mn);
        Value objv=c.pop();
        if (std::getenv("SWF_AS_DEBUG") && mname == "ease" && objv.kind == VKind::Object &&
            objv.obj && objv.obj->className.find("Tween") != std::string::npos) {
            static int ec2 = 0;
            if (ec2++ < 12) {
                std::string argsDump;
                for (const auto& a : cargs) argsDump += a.toString() + ",";
                // ease 属性对象的身份：kind + className + 函数性质（$method/$native）
                auto ep = objv.obj->props.find("ease");
                std::string easeInfo = "<无 ease 属性>";
                if (ep != objv.obj->props.end() && ep->second.kind == VKind::Object && ep->second.obj) {
                    const auto& eo = *ep->second.obj;
                    easeInfo = "kind=" + std::to_string((int)eo.kind) + " cls='" + eo.className + "'";
                    auto at2 = [&eo](const char* k) -> const Value* {
                        auto it = eo.props.find(k);
                        return (it != eo.props.end()) ? &it->second : nullptr;
                    };
                    if (const Value* mv = at2("$method")) easeInfo += " $method=" + std::to_string(mv->u);
                    if (const Value* nv = at2("$native")) easeInfo += " $native='" + nv->toString() + "'";
                    if (const Value* tv = at2("$this"))
                        easeInfo += " $this.cls='" + (tv->obj ? tv->obj->className : std::string("?")) + "'";
                    if (eo.cls) easeInfo += " cls链='" + eo.cls->name + "'";
                }
                std::fprintf(stderr, "[ease-call] tween=%s argc=%zu args=[%s] ease={%s}\n",
                             objv.obj->className.c_str(), cargs.size(), argsDump.c_str(), easeInfo.c_str());
            }
        }
        if(objv.kind==VKind::Object&&objv.obj){
            Value r=c.vm.callMethod(objv.obj,mname,cargs);
            if (std::getenv("SWF_AS_DEBUG") && mname == "ease" && objv.obj->className.find("Tween") != std::string::npos) {
                static int ec3 = 0;
                if (ec3++ < 12) std::fprintf(stderr, "[ease-call-ret] %s\n", r.toString().c_str());
            }
            // stage.addChild(x)：真正挂到舞台上的对象才是舞台根。此前只要接收者
            // 自身没有 parent 就把它当成根塞进 stage，导致大量"创建了但从未加入
            // 显示列表"的孤立剪辑（组件、语言下拉框、门户皮肤）被当成舞台根渲染，
            // 叠在画面上层（swf3 的 DEFAULT 输入框、swf4 的标题闪隐、swf5 的水印）。
            if(mname=="addChild"&&objv.obj->kind==ObjKind::Stage&&!cargs.empty()&&
               cargs[0].kind==VKind::Object&&cargs[0].obj&&cargs[0].obj->display){
                auto d=cargs[0].obj->display;
                bool dup=false;
                for(auto& s:c.vm.stage) if(s.get()==d.get()){dup=true;break;}
                if(!dup) c.vm.stage.push_back(d);
            }
            c.push(r);
        } else if(objv.kind==VKind::String) c.push(c.vm.callMethod(c.vm.boxString(objv),mname,cargs));
        else c.push(Value::undefined()); });
    fvmOps().add(0x4f, [](ExecCtx& c) {   // callpropvoid
        uint32_t mn=c.in.u30(), argc=c.in.u30();
        std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        std::string mname=takeRuntimeName(c, mn);
        Value objv=c.pop();
        if (std::getenv("SWF_DIC_DBG") && mname == "render") {
            std::string extra = "-";
            if (objv.kind == VKind::Object && objv.obj) {
                auto tp = objv.obj->props.find("tweens");
                if (tp != objv.obj->props.end() && tp->second.kind == VKind::Object && tp->second.obj) {
                    auto ln = tp->second.obj->props.find("$length");
                    extra = "tweens.len=" + std::to_string(ln != tp->second.obj->props.end() ? ln->second.toInt() : -1) +
                            " props=" + std::to_string(objv.obj->props.size());
                } else {
                    extra = "no-tweens-prop props=" + std::to_string(objv.obj->props.size()) +
                            " cls=" + (objv.obj->cls ? objv.obj->cls->name : "?");
                }
                // 首次 render 时 dump 实例全部 props 名与关键值，定位构造器执行到哪一步
                static thread_local bool s_dumped = false;
                if (!s_dumped) { s_dumped = true;
                    std::fprintf(stderr, "[render-dump] 实例=%p cls=%s props:\n",
                                 (void*)objv.obj.get(),
                                 objv.obj->cls ? objv.obj->cls->name.c_str() : "?");
                    for (const auto& kv : objv.obj->props)
                        std::fprintf(stderr, "    %s = %s\n", kv.first.c_str(), kv.second.toString().c_str());
                }
            }
            std::fprintf(stderr, "[render] self=%s argc=%zu arg0=%s %s\n",
                         (objv.kind==VKind::Object&&objv.obj)?objv.obj->className.c_str():"?",
                         cargs.size(),
                         (cargs.size() > 0) ? cargs[0].toString().c_str() : "-",
                         extra.c_str());
            // 首次 render：逐个 dump tweens[] 条目的 start/change/name，
            // 区分"change 被算成 0"（initTweenVals 读错）与"ratio 恒 0"（render 时间线错）。
            static thread_local bool s_tweensDumped = false;
            if (!s_tweensDumped && objv.kind == VKind::Object && objv.obj) {
                auto tp = objv.obj->props.find("tweens");
                if (tp != objv.obj->props.end() && tp->second.kind == VKind::Object &&
                    tp->second.obj && tp->second.obj->kind == ObjKind::Array) {
                    auto ln = tp->second.obj->props.find("$length");
                    int n = (ln != tp->second.obj->props.end()) ? ln->second.toInt() : 0;
                    s_tweensDumped = true;
                    std::fprintf(stderr, "[tweens-dump] n=%d\n", n);
                    for (int i = 0; i < n && i < 8; ++i) {
                        auto ep = tp->second.obj->props.find(std::to_string(i));
                        if (ep == tp->second.obj->props.end() || ep->second.kind != VKind::Object || !ep->second.obj) {
                            std::fprintf(stderr, "  [%d] <缺失>\n", i);
                            continue;
                        }
                        const auto& info = *ep->second.obj;
                        auto at = [&info](const char* k) -> std::string {
                            auto it = info.props.find(k);
                            if (it == info.props.end()) return "<无>";
                            if (it->second.kind == VKind::Object && it->second.obj) {
                                std::string s = it->second.obj->className;
                                if (it->second.obj->display) s += "(" + it->second.obj->display->name + ")";
                                return s;
                            }
                            return it->second.toString();
                        };
                        std::fprintf(stderr, "  [%d] name=%s target=%s start=%s change=%s isPlugin=%s round=%s\n",
                                     i, at("name").c_str(), at("target").c_str(), at("start").c_str(),
                                     at("change").c_str(), at("isPlugin").c_str(), at("round").c_str());
                    }
                    // 同时 dump 实例的 startTime/duration/currentTime 与 vars.ease
                    auto at2 = [&objv](const char* k) -> std::string {
                        auto it = objv.obj->props.find(k);
                        if (it == objv.obj->props.end()) return "<无>";
                        if (it->second.kind == VKind::Object && it->second.obj)
                            return it->second.obj->className;
                        return it->second.toString();
                    };
                    std::fprintf(stderr, "[tweens-dump] startTime=%s duration=%s currentTime=%s ease=%s\n",
                                 at2("startTime").c_str(), at2("duration").c_str(),
                                 at2("currentTime").c_str(), at2("ease").c_str());
                }
            }
        }
        if(objv.kind==VKind::Object&&objv.obj){
            c.vm.callMethod(objv.obj,mname,cargs);
            if(mname=="addChild"&&objv.obj->kind==ObjKind::Stage&&!cargs.empty()&&
               cargs[0].kind==VKind::Object&&cargs[0].obj&&cargs[0].obj->display){
                auto d=cargs[0].obj->display;
                bool dup=false;
                for(auto& s:c.vm.stage) if(s.get()==d.get()){dup=true;break;}
                if(!dup) c.vm.stage.push_back(d);
            }
        } else if(objv.kind==VKind::String) c.vm.callMethod(c.vm.boxString(objv),mname,cargs);
        else if(std::getenv("SWF_AS_DEBUG"))
            // 接收者为 null/undefined 时调用被静默丢弃。这类吞掉极难从表现反推：
            // 例如 gs.TweenMax 把 ticker 挂在静态 timingSprite 上，若该静态变量在
            // 初始化方法里写好、在另一方法里读回时丢失，timingSprite.addEventListener
            // 就会这样消失 —— 补间被创建却永不推进（换装悬停无动画即此）。
            std::fprintf(stderr, "[callvoid-null] .%s argc=%zu 接收者=%s mi=%u pc=%zu\n",
                         mname.c_str(), cargs.size(),
                         objv.kind==VKind::Null ? "null" : "undefined", c.body.methodIndex, c.opPc);
         });
    fvmOps().add(0x41, [](ExecCtx& c) {   // call
        uint32_t argc=c.in.u30(); std::vector<Value> cargs(argc);
        for(uint32_t k=0;k<argc;++k) cargs[argc-1-k]=c.pop();
        Value thisv=c.pop(); Value fn=c.pop();
        c.push(c.vm.invokeValue(fn,cargs,thisv.kind==VKind::Object?thisv.obj:nullptr)); });
    fvmOps().add(0x58, [](ExecCtx& c) {   // newclass
        uint32_t ci=c.in.u30(); Value baseCls=c.pop();
        auto o=c.vm.newObject(ObjKind::Class,"Class");
        o->instanceIndex=static_cast<int>(ci);
        const auto& A=c.vm.abcFile();
        std::string cname=(ci<A.instances.size())?c.vm.qualifiedName(A.instances[ci].name):std::string();
        o->className=cname;
        if(ci<A.instances.size()){
            auto cd=c.vm.buildClass(static_cast<int>(ci));
            if(!cd->superClass&&baseCls.kind==VKind::Object&&baseCls.obj&&baseCls.obj->classDef)
                cd->superClass=baseCls.obj->classDef;
            o->classDef=cd; cd->classObject=o;
        }
        Value v=Value::object(o);
        if(!cname.empty()){
            c.vm.globalsObj()->props[cname]=v;
            size_t p=cname.rfind('.');
            if(p!=std::string::npos) c.vm.globalsObj()->props[cname.substr(p+1)]=v;
        }
        c.push(v); });
    { auto findProp=[](ExecCtx& c){
        uint32_t mn=c.in.u30(); std::string name=takeRuntimeName(c, mn);
        Value found=Value::nullv();
        for(auto it=c.scope.rbegin();it!=c.scope.rend();++it)
            if(declaresProperty(*it,name)){found=Value::object(*it);break;}
        if(found.isNull()) found=Value::object(c.vm.globalsObj());
        // 静态变量赋值目标重定位（见 staticVarWriteTarget 注释）。
        if(found.kind==VKind::Object&&found.obj) found=Value::object(staticVarWriteTarget(found.obj,name));
        // SWF_SCOPE_DBG：只打印关键静态变量（gs.TweenLite 的 timingSprite/_timer、
        // 单例 instance 等），否则重度 AS3 场景日志会爆。
        if(std::getenv("SWF_SCOPE_DBG") &&
           (name=="timingSprite"||name=="_timer"||name=="updateAll"||name=="masterList"||name=="instance"||name=="currentTarget"||name=="m_initScaleX"||name=="TweenMax"||name=="_tlInitted")){
            std::fprintf(stderr,"[findprop] %s 绑定=%p 链(%zu):",
                         name.c_str(),(void*)(found.obj?found.obj.get():nullptr),c.scope.size());
            for(auto it=c.scope.rbegin();it!=c.scope.rend();++it){
                std::string cn=it->get()->className;
                std::fprintf(stderr," %p[k%d]%s%s",
                             (void*)it->get(),(int)it->get()->kind,cn.c_str(),
                             declaresProperty(*it,name)?"*":"");
            }
            std::fprintf(stderr,"\n");
        }
        c.push(found); };
      fvmOps().add(0x5d,findProp); fvmOps().add(0x5e,findProp); }
    fvmOps().add(0x5f, [](ExecCtx& c) {   // finddef
        uint32_t mn=c.in.u30(); std::string name=takeRuntimeName(c, mn);
        auto& props=c.vm.globalsObj()->props;
        auto p=props.find(name);
        if(p==props.end()){ size_t dot=name.rfind('.'); if(dot!=std::string::npos) p=props.find(name.substr(dot+1)); }
        c.push(p==props.end()?Value::undefined():p->second); });
    fvmOps().add(0x60, [](ExecCtx& c) {   // getlex
        uint32_t mn=c.in.u30(); std::string name=takeRuntimeName(c, mn);
        Value found=Value::undefined();
        std::shared_ptr<Object> hitObj;
        for(auto it=c.scope.rbegin();it!=c.scope.rend();++it)
            if(declaresProperty(*it,name)){hitObj=*it;found=c.vm.getProperty(*it,name);break;}
        if(found.isUndefined()) found=c.vm.getProperty(c.vm.globalsObj(),name);
        // 部分编译器（本样本即是）把实例成员和不带 this 的显示属性（parent/root/
        // stage/loaderInfo 及类的 public 字段）编成 getlex。AVM2 方法的作用域
        // 里含有 this，因此这里在作用域/全局都落空时回退到 thisObj 的属性。
        if(found.isUndefined() && c.thisObj) {
            Value tv = c.vm.getProperty(c.thisObj, name);
            if(!tv.isUndefined()) found = tv;
        }
        // 时间轴自动命名的子实例（__idNN_）在符号构造器里可能尚未被放置：
        // Flash 的编译剪辑把组件参数初始化代码（__setProp___idNN__）直接放在
        // 构造器里，它写入 __idNN_.text 等属性。本引擎构造时间轴子实例时先执行
        // 构造器、再建首帧显示列表，访问因此落空。首次找不到时先把当前帧的
        // 放置列表建起来再重试（只针对 __idNN_ 这种时间轴自动名，避免在普通
        // getlex 路径上提前构建显示树）。
        if (found.isUndefined() && c.thisObj && c.thisObj->display &&
            !c.thisObj->display->timelineBuilt && name.rfind("__id", 0) == 0) {
            c.vm.ensureFirstFrameBuilt(c.thisObj->display);
            Value tv = c.vm.getProperty(c.thisObj, name);
            if (!tv.isUndefined()) found = tv;
        }

        // 同名变量在作用域链里可能有多个持有者，findproperty 与 getlex 各取各的就会
        // 出现"写得进、读不出"（gs.TweenMax 的 timingSprite 正因此丢失，ticker 永不
        // 注册，换装悬停无动画）。SWF_SCOPE_DBG 下打印命中对象与链上全部候选
        // （只针对关键名字，否则重度 AS3 场景日志会爆）。
        if(std::getenv("SWF_SCOPE_DBG") &&
           (name=="timingSprite"||name=="_timer"||name=="updateAll"||name=="masterList"||name=="instance"||name=="currentTarget"||name=="m_initScaleX"||name=="TweenMax"||name=="_tlInitted")){
            int hitKind = hitObj ? (int)hitObj->kind : -1;
            std::fprintf(stderr,"[getlex] %s hit=%p kind=%d val=%s 链(%zu):",
                         name.c_str(),(void*)hitObj.get(),hitKind,
                         found.toString().c_str(),c.scope.size());
            for(auto it=c.scope.rbegin();it!=c.scope.rend();++it){
                std::string cn=it->get()->className;
                std::fprintf(stderr," %p[k%d]%s%s",
                             (void*)it->get(),(int)it->get()->kind,cn.c_str(),
                             declaresProperty(*it,name)?"*":"");
            }
            std::fprintf(stderr,"\n");
        }
        c.push(found); });

    // ---- 第八批：类型 / 转换 / 局部整数运算 / no-op ----
    fvmOps().add(0x86, [](ExecCtx& c) {   // astype: value -> value / null
        uint32_t mn=c.in.u30();
        std::string tn=takeRuntimeName(c, mn);
        auto type=findTypeObject(c.vm, tn);
        Value v=c.pop();
        c.push(valueIsType(v,type)?v:Value::nullv()); });
    fvmOps().add(0x87, [](ExecCtx& c) {   // astypelate: value,type -> value / null
        Value t=c.pop(); Value v=c.pop();
        c.push(valueIsType(v,t.kind==VKind::Object?t.obj:nullptr)?v:Value::nullv()); });
    fvmOps().add(0xb2, [](ExecCtx& c) {   // istype
        uint32_t mn=c.in.u30(); std::string name=takeRuntimeName(c, mn);
        Value v=c.pop();
        c.push(Value::boolean(valueIsType(v,findTypeObject(c.vm,name)))); });
    fvmOps().add(0xb3, [](ExecCtx& c) {   // istypelate
        Value t=c.pop(); Value v=c.pop();
        std::shared_ptr<Object> to = (t.kind==VKind::Object)?t.obj:nullptr;
        bool r = valueIsType(v, to);
        if (std::getenv("SWF_AS_DEBUG")) {
            static int c=0;
            if (c<30) { ++c; std::string tn = to?to->className:std::string("(null)");
                std::fprintf(stderr, "[istl] vk=%d tcn='%s' r=%d\n", (int)v.kind, tn.c_str(), (int)r); }
        }
        c.push(Value::boolean(r)); });
    fvmOps().add(0xb1, [](ExecCtx& c) {   // instanceof：沿类/原型链判定
        Value t=c.pop(); Value v=c.pop();
        c.push(Value::boolean(valueIsType(v,t.kind==VKind::Object?t.obj:nullptr))); });
    fvmOps().add(0xb4, [](ExecCtx& c) {   // in: name,obj -> bool
        Value obj=c.pop(); Value name=c.pop();
        bool has=(obj.kind==VKind::Object&&obj.obj)&&declaresProperty(obj.obj,name.toString());
        c.push(Value::boolean(has)); });
    fvmOps().add(0x95, [](ExecCtx& c) {   // typeof
        Value v=c.pop();
        // 函数对象在本引擎是 VKind::Object + ObjKind::Function，必须先于 Object
        // 判定返回 "function"。否则 gs.TweenLite 构造器的
        // `if (typeof(vars.ease) == "function")` 永远失败，ease 回退成 defaultEase
        // （本 SWF 里是静态 2x−x² 的 Quad 函数），换装悬停弹不出 Elastic 缓动。
        if (v.kind == VKind::Object && v.obj && v.obj->kind == ObjKind::Function)
            { c.push(Value::str("function")); return; }
        switch(v.kind){
            case VKind::Undefined: c.push(Value::str("undefined")); break;
            case VKind::Null: c.push(Value::str("object")); break;
            case VKind::Bool: c.push(Value::str("boolean")); break;
            case VKind::Int: case VKind::UInt: case VKind::Number: c.push(Value::str("number")); break;
            case VKind::String: c.push(Value::str("string")); break;
            default: c.push(Value::str("object")); break;
        } });
    fvmOps().add(0x92, [](ExecCtx& c) { uint32_t i=c.in.u30(); if(i<c.locals.size()) c.locals[i]=Value::num(c.locals[i].toNumber()+1); });   // inclocal
    fvmOps().add(0x94, [](ExecCtx& c) { uint32_t i=c.in.u30(); if(i<c.locals.size()) c.locals[i]=Value::num(c.locals[i].toNumber()-1); });   // declocal
    fvmOps().add(0xc0, [](ExecCtx& c) { Value a=c.pop(); c.push(Value::intg(a.toInt()+1)); });   // increment_i
    fvmOps().add(0xc1, [](ExecCtx& c) { Value a=c.pop(); c.push(Value::intg(a.toInt()-1)); });   // decrement_i
    fvmOps().add(0xc2, [](ExecCtx& c) { uint32_t i=c.in.u30(); if(i<c.locals.size()) c.locals[i]=Value::intg(c.locals[i].toInt()+1); });
    fvmOps().add(0xc3, [](ExecCtx& c) { uint32_t i=c.in.u30(); if(i<c.locals.size()) c.locals[i]=Value::intg(c.locals[i].toInt()-1); });
    fvmOps().add(0xc4, [](ExecCtx& c) { Value a=c.pop(); c.push(Value::intg(-a.toInt())); });   // negate_i
    fvmOps().add(0xc5, [](ExecCtx& c) { Value b=c.pop(); Value a=c.pop(); c.push(Value::intg(a.toInt()+b.toInt())); });  // add_i
    fvmOps().add(0xc6, [](ExecCtx& c) { Value b=c.pop(); Value a=c.pop(); c.push(Value::intg(a.toInt()-b.toInt())); });  // subtract_i
    fvmOps().add(0xc7, [](ExecCtx& c) { Value b=c.pop(); Value a=c.pop(); c.push(Value::intg(a.toInt()*b.toInt())); });  // multiply_i
    fvmOps().add(0x71, [](ExecCtx& c) { Value v=c.pop(); c.push(Value::str(xmlEscapeString(v.toString(),false))); });  // esc_xelem
    fvmOps().add(0x72, [](ExecCtx& c) { Value v=c.pop(); c.push(Value::str(xmlEscapeString(v.toString(),true))); });   // esc_xattr
    fvmOps().add(0x80, [](ExecCtx& c) {   // coerce：按目标类型做基元转换，未知类型保持原值
        uint32_t mn=c.in.u30(); std::string tn=takeRuntimeName(c, mn);
        std::size_t dot=tn.rfind('.');
        std::string sn=(dot==std::string::npos)?tn:tn.substr(dot+1);
        Value v=c.pop();
        if(sn=="Boolean") c.push(Value::boolean(v.toBool()));
        else if(sn=="int") c.push(Value::intg(v.toInt()));
        else if(sn=="uint") c.push(Value::uintv(v.toUInt()));
        else if(sn=="Number") c.push(Value::num(v.toNumber()));
        else if(sn=="String") c.push(v.isNullOrUndef()?Value::nullv():Value::str(v.toString()));
        else if(sn=="Object"&&v.isNullOrUndef()) c.push(Value::nullv());
        else c.push(v); });
    fvmOps().add(0x81, [](ExecCtx& c) { Value v=c.pop(); c.push(Value::boolean(v.toBool())); });       // coerce_b
    fvmOps().add(0x83, [](ExecCtx& c) { Value v=c.pop(); c.push(Value::intg(v.toInt())); });          // coerce_i
    fvmOps().add(0x84, [](ExecCtx& c) { Value v=c.pop(); c.push(Value::num(v.toNumber())); });        // coerce_d
    fvmOps().add(0x88, [](ExecCtx& c) { Value v=c.pop(); c.push(Value::uintv(v.toUInt())); });        // coerce_u
    fvmOps().add(0x89, [](ExecCtx& c) { Value v=c.pop(); c.push(v.isNullOrUndef()?Value::nullv():v); });  // coerce_o
    fvmOps().add(0x85, [](ExecCtx& c) { Value v=c.pop(); c.push(v.isNullOrUndef()?Value::nullv():Value::str(v.toString())); });  // coerce_s
    fvmOps().add(0x78, [](ExecCtx&) {});   // checkfilter: value -> value，保持栈顶
    fvmOps().add(0x01, [](ExecCtx&) {});   // bkpt
    fvmOps().add(0x06, [](ExecCtx& c) { c.in.u30(); });   // dxns
    fvmOps().add(0x07, [](ExecCtx& c) { c.pop(); });      // dxnslate: uriValue -> (空)
    fvmOps().add(0x08, [](ExecCtx& c) { c.in.u30(); });   // kill

    // ---- domainMemory（Alchemy / FP11+）：按 applicationDomain.domainMemory
    // 绑定的 ByteArray 做真实小端读写；未绑定时返回 0 / 丢弃写入。----
    for (int dmOp = 0x35; dmOp <= 0x39; ++dmOp)
        fvmOps().add(dmOp, [kind = dmOp - 0x35](ExecCtx& c) {
            const std::uint32_t addr = static_cast<std::uint32_t>(c.pop().toNumber());
            c.push(dmRead(c.vm, addr, kind));
        });
    for (int dmOp = 0x3A; dmOp <= 0x3E; ++dmOp)
        fvmOps().add(dmOp, [kind = dmOp - 0x3A](ExecCtx& c) {
            const std::uint32_t addr = static_cast<std::uint32_t>(c.pop().toNumber());
            const double val = c.pop().toNumber();
            dmWrite(c.vm, addr, kind, val);
        });

    // ---- 补齐：Flash IDE 编译产物常带的调试 opcode ----
    // 这些指令带操作数，若未注册而被"安全跳过"，操作数会被当成下一条指令，
    // 导致栈失衡、后续字节码全部错位（脚本看起来"执行了"但结果全错）。
    fvmOps().add(0xEF, [](ExecCtx& c) {   // debug: u8 type, u30 index, u8 reg, u30 extra
        c.in.u8(); c.in.u30(); c.in.u8(); c.in.u30(); });
    fvmOps().add(0xF0, [](ExecCtx& c) { c.in.u30(); });   // debugline
    fvmOps().add(0xF1, [](ExecCtx& c) { c.in.u30(); });   // debugfile
    fvmOps().add(0xF2, [](ExecCtx& c) { c.in.u30(); });   // bkptline
    fvmOps().add(0xF3, [](ExecCtx&) {});                   // timestamp

    // ---- 补齐：栈 / 作用域 / 全局槽 / 符号扩展 ----
    fvmOps().add(0x1F, [](ExecCtx& c) {   // hasnext: obj, index -> bool
        Value idx = c.pop(); Value obj = c.pop();
        bool more = false;
        if (obj.kind == VKind::Object && obj.obj)
            more = idx.toInt() < static_cast<int>(enumerableKeys(obj.obj).size());
        c.push(Value::boolean(more)); });
    fvmOps().add(0x31, [](ExecCtx& c) {   // pushnamespace: u30
        uint32_t i = c.in.u30();
        auto ns = c.vm.newObject(ObjKind::Generic, "Namespace");
        ns->props["$nsIndex"] = Value::uintv(i);
        c.push(Value::object(ns)); });
    fvmOps().add(0x6E, [](ExecCtx& c) {   // getglobalslot: u30
        uint32_t i = c.in.u30();
        auto& g = c.vm.globalsObj()->props;
        auto it = g.find("$globalslot_" + std::to_string(i));
        c.push(it == g.end() ? Value::undefined() : it->second); });
    fvmOps().add(0x6F, [](ExecCtx& c) {   // setglobalslot: u30
        uint32_t i = c.in.u30();
        c.vm.globalsObj()->props["$globalslot_" + std::to_string(i)] = c.pop(); });
    fvmOps().add(0x77, [](ExecCtx& c) {   // convert_o：不改变栈深
        if (c.stack.empty()) c.push(Value::undefined());
        else if (c.stack.back().isNullOrUndef()) c.stack.back() = Value::nullv(); });
    fvmOps().add(0x50, [](ExecCtx& c) {   // sxi1
        Value v = c.pop(); c.push(Value::intg((v.toInt() & 1) ? -1 : 0)); });
    fvmOps().add(0x51, [](ExecCtx& c) {   // sxi8
        Value v = c.pop(); c.push(Value::intg(static_cast<int8_t>(v.toInt()))); });
    fvmOps().add(0x52, [](ExecCtx& c) {   // sxi16
        Value v = c.pop(); c.push(Value::intg(static_cast<int16_t>(v.toInt()))); });
    fvmOps().add(0x67, [](ExecCtx& c) {   // getouterscope: u30
        uint32_t i = c.in.u30();
        c.push(i < c.scope.size() ? Value::object(c.scope[i]) : Value::undefined()); });
}

// ---------- Value ----------
std::string Value::toString() const {
    switch (kind) {
        case VKind::String: return s;
        case VKind::Int:  return std::to_string(i);
        case VKind::UInt: return std::to_string(u);
        case VKind::Number: {
            double dv = d;
            if (dv == std::floor(dv) && std::fabs(dv) < 1e15) return std::to_string(static_cast<int64_t>(dv));
            return std::to_string(dv);
        }
        case VKind::Bool: return b ? "true" : "false";
        case VKind::Null: return "null";
        case VKind::Undefined: return "undefined";
        case VKind::Object: {
            if (!obj) return "null";
            auto p = obj->props.find("text");
            if (p != obj->props.end()) return p->second.toString();
            // E4X：XML/XMLList 对象的字符串化结果是其 XML 文本，而不是 [object XML]。
            auto x = obj->props.find("$xmlRaw");
            if (x != obj->props.end()) return x->second.toString();
            return "[object " + (obj->className.empty() ? std::string("Object") : obj->className) + "]";
        }
        default: return "undefined";
    }
}

// 统计解释器未实现的 opcode。run() 只在初始化末尾汇总一次，而 tick() 期间
// 执行的帧脚本/定时器回调同样可能遇到未知指令，因此每帧结束也要汇总。
static std::map<int, long> g_unknownOps;
// SWF_AS_OPS 命中的帧脚本在执行期间打开 opcode 轨迹（跨递归 exec 生效）。
// 注意：定义已提前到文件前部的 fvmOps() 注册区之前（callstatic 处理器需要）。
static void reportFvmUnknownOps(const char* phase) {
    if (!std::getenv("SWF_AS_DEBUG") || g_unknownOps.empty()) return;
    for (const auto& kv : g_unknownOps)
        std::fprintf(stderr, "[as] %s unimplemented op=0x%02X count=%ld\n",
                     phase, kv.first, kv.second);
    g_unknownOps.clear();
}

// 事件监听键：Event 对象取其 type（AS3 中 new Event(Event.ENTER_FRAME)），否则用字符串化结果。
static std::string listenerKey(const Value& v) {
    if (v.kind == VKind::Object && v.obj) {
        auto p = v.obj->props.find("type");
        if (p != v.obj->props.end()) return p->second.toString();
    }
    return v.toString();
}

// ---- AS3 全局函数的数值 / URI 辅助（不能用 toNumber() 代替 Number(v)）----
// Value::toNumber() 遇到不可解析字符串会返回 0，而 AS3 的 Number("abc") 是 NaN，
// 直接复用会让 isNaN("abc") / parseInt("12px") / Number(undefined) 全部算错。
static double asNumber(const Value& v) {
    switch (v.kind) {
        case VKind::Undefined: return NAN;
        case VKind::Null:      return 0.0;
        case VKind::Bool:      return v.toBool() ? 1.0 : 0.0;
        case VKind::Int:
        case VKind::UInt:
        case VKind::Number:    return v.toNumber();
        case VKind::Object:    return NAN;
        case VKind::String:    break;
    }
    std::string s = v.toString();
    const std::size_t p = s.find_first_not_of(" \t\r\n\f\v");
    if (p == std::string::npos) return 0.0;
    s = s.substr(p);
    const std::size_t e = s.find_last_not_of(" \t\r\n\f\v");
    if (e != std::string::npos) s = s.substr(0, e + 1);
    if (s.empty()) return 0.0;
    if (s == "Infinity" || s == "+Infinity") return INFINITY;
    if (s == "-Infinity") return -INFINITY;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        char* end = nullptr;
        const long long n = std::strtoll(s.c_str() + 2, &end, 16);
        return (end == s.c_str() + 2) ? NAN : static_cast<double>(n);
    }
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    return (end == s.c_str() || *end != '\0') ? NAN : d;
}

static int digitVal(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'Z') return ch - 'A' + 10;
    return -1;
}

// parseInt(str, radix)：支持 0x 前缀、radix 2..36、尾部非数字字符、失败返回 NaN。
static double asParseInt(const std::string& raw, int radix) {
    const std::size_t p = raw.find_first_not_of(" \t\r\n\f\v");
    if (p == std::string::npos) return NAN;
    std::string s = raw.substr(p);
    bool neg = false;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) { neg = (s[0] == '-'); s.erase(0, 1); }
    int base = radix;
    if (base == 0) {
        if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s = s.substr(2); }
        else base = 10;
    } else if (base == 16 && s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s = s.substr(2);
    }
    if (base < 2 || base > 36) return NAN;
    double acc = 0;
    bool any = false;
    for (char ch : s) {
        const int d = digitVal(ch);
        if (d < 0 || d >= base) break;
        acc = acc * base + d;
        any = true;
    }
    if (!any) return NAN;
    return neg ? -acc : acc;
}

// parseFloat(str)：解析数字前缀，Infinity/±Infinity，失败返回 NaN。
static double asParseFloat(const std::string& raw) {
    const std::size_t p = raw.find_first_not_of(" \t\r\n\f\v");
    if (p == std::string::npos) return NAN;
    const std::string s = raw.substr(p);
    if (s.compare(0, 8, "Infinity") == 0 || s.compare(0, 9, "+Infinity") == 0) return INFINITY;
    if (s.compare(0, 9, "-Infinity") == 0) return -INFINITY;
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    return (end == s.c_str()) ? NAN : d;
}

// AS3 int/uint 是 32 位回绕转换，NaN/Infinity -> 0，向零截断。
static int32_t asIntCast(double d) {
    if (!std::isfinite(d)) return 0;
    d = std::trunc(d);
    const double k2 = 4294967296.0;
    d = std::fmod(d, k2);
    if (d < 0) d += k2;
    return static_cast<int32_t>(static_cast<uint32_t>(d));
}

static std::string uriEncode(const std::string& s, bool component) {
    static const char HEX[] = "0123456789ABCDEF";
    auto alnum = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    std::string out;
    for (unsigned char ch : s) {
        bool safe = alnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~' ||
                    ch == '*' || ch == '\'' || ch == '(' || ch == ')' || ch == '!';
        if (!component)
            safe = safe || ch == '#' || ch == '$' || ch == '&' || ch == '+' || ch == ',' ||
                   ch == '/' || ch == ':' || ch == ';' || ch == '=' || ch == '?' || ch == '@';
        if (safe) out += static_cast<char>(ch);
        else { out += '%'; out += HEX[ch >> 4]; out += HEX[ch & 15]; }
    }
    return out;
}

static int hexVal(char c) {
    const int d = digitVal(c);
    return d < 0 || d >= 16 ? -1 : d;
}

static std::string uriDecode(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hexVal(s[i + 1]) >= 0 && hexVal(s[i + 2]) >= 0) {
            out += static_cast<char>((hexVal(s[i + 1]) << 4) | hexVal(s[i + 2]));
            i += 2;
        } else if (s[i] == '%' && i + 5 < s.size() && (s[i + 1] == 'u' || s[i + 1] == 'U') &&
                   hexVal(s[i + 2]) >= 0 && hexVal(s[i + 3]) >= 0 &&
                   hexVal(s[i + 4]) >= 0 && hexVal(s[i + 5]) >= 0) {
            const int cp = (hexVal(s[i + 2]) << 12) | (hexVal(s[i + 3]) << 8) |
                           (hexVal(s[i + 4]) << 4) | hexVal(s[i + 5]);
            if (cp < 128) out += static_cast<char>(cp); else out += s.substr(i, 6);
            i += 5;
        } else {
            out += s[i];
        }
    }
    return out;
}

// ---- JSON.parse / JSON.stringify ----
static void appendUtf8(std::string& out, unsigned cp) {
    if (cp <= 0x7F) out += static_cast<char>(cp);
    else if (cp <= 0x7FF) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

static std::string jsonQuote(const std::string& s) {
    std::string out = "\"";
    char buf[16];
    for (unsigned char ch : s) {
        switch (ch) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (ch < 0x20) { std::snprintf(buf, sizeof(buf), "\\u%04X", ch); out += buf; }
                else out += static_cast<char>(ch);
        }
    }
    out += '"';
    return out;
}

static void jsonSkipWs(const std::string& s, std::size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
}

static bool jsonParseString(const std::string& s, std::size_t& p, std::string& out) {
    if (p >= s.size() || s[p] != '"') return false;
    ++p;
    out.clear();
    while (p < s.size()) {
        const char ch = s[p++];
        if (ch == '"') return true;
        if (ch == '\\') {
            if (p >= s.size()) return false;
            const char e = s[p++];
            switch (e) {
                case '"':  out += '"';  break;
                case '\\': out += '\\'; break;
                case '/':  out += '/';  break;
                case 'b':  out += '\b'; break;
                case 'f':  out += '\f'; break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                case 't':  out += '\t'; break;
                case 'u': {
                    if (p + 4 > s.size()) return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        const int h = hexVal(s[p + static_cast<std::size_t>(k)]);
                        if (h < 0) return false;
                        cp = (cp << 4) | static_cast<unsigned>(h);
                    }
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 <= s.size() &&
                        s[p] == '\\' && s[p + 1] == 'u') {
                        unsigned lo = 0;
                        bool good = true;
                        for (int k = 0; k < 4; ++k) {
                            const int h = hexVal(s[p + 2 + static_cast<std::size_t>(k)]);
                            if (h < 0) { good = false; break; }
                            lo = (lo << 4) | static_cast<unsigned>(h);
                        }
                        if (good && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                            p += 6;
                        }
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        } else if (static_cast<unsigned char>(ch) < 0x20) {
            return false;
        } else {
            out += ch;
        }
    }
    return false;
}

static bool jsonParseValue(Vm& vm, const std::string& s, std::size_t& p,
                           Value& out, int depth) {
    if (depth > 32) return false;
    jsonSkipWs(s, p);
    if (p >= s.size()) return false;
    const char ch = s[p];
    if (ch == '"') {
        std::string t;
        if (!jsonParseString(s, p, t)) return false;
        out = Value::str(t);
        return true;
    }
    if (ch == '{' || ch == '[') {
        const bool isArray = (ch == '[');
        ++p;
        auto o = vm.newObject(isArray ? ObjKind::Array : ObjKind::Generic,
                              isArray ? "Array" : "Object");
        jsonSkipWs(s, p);
        const char close = isArray ? ']' : '}';
        int n = 0;
        if (p < s.size() && s[p] == close) ++p;
        else {
            for (;;) {
                jsonSkipWs(s, p);
                std::string key;
                if (!isArray) {
                    if (!jsonParseString(s, p, key)) return false;
                    jsonSkipWs(s, p);
                    if (p >= s.size() || s[p] != ':') return false;
                    ++p;
                }
                Value v;
                if (!jsonParseValue(vm, s, p, v, depth + 1)) return false;
                o->props[isArray ? std::to_string(n++) : key] = v;
                jsonSkipWs(s, p);
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == close) { ++p; break; }
                return false;
            }
        }
        if (isArray) o->props["$length"] = Value::intg(n);
        out = Value::object(o);
        return true;
    }
    if (s.compare(p, 4, "true") == 0) { p += 4; out = Value::boolean(true); return true; }
    if (s.compare(p, 5, "false") == 0) { p += 5; out = Value::boolean(false); return true; }
    if (s.compare(p, 4, "null") == 0) { p += 4; out = Value::nullv(); return true; }
    char* end = nullptr;
    const double d = std::strtod(s.c_str() + p, &end);
    if (end == s.c_str() + p) return false;
    p = static_cast<std::size_t>(end - s.c_str());
    out = Value::num(d);
    return true;
}

// JSON.parse(text, reviver)：对每个 (key, value) 后序调用 AS3 函数值；返回
// undefined 的键按 AS3 语义删除。仅遍历公开属性，跳过 $ 开头的内部字段。
static bool jsonIsCallable(const Value& v) {
    return v.kind == VKind::Object && v.obj &&
           (v.obj->kind == ObjKind::Function || v.obj->props.count("$method") ||
            v.obj->props.count("$native"));
}
static Value jsonRevive(Vm& vm, const Value& reviver, const std::string& key,
                        const Value& v, int depth) {
    if (depth > 32) return v;
    Value cur = v;
    if (cur.kind == VKind::Object && cur.obj) {
        std::vector<std::string> keys;
        for (const auto& kv : cur.obj->props)
            if (!kv.first.empty() && kv.first[0] != '$') keys.push_back(kv.first);
        for (const auto& k : keys) {
            auto it = cur.obj->props.find(k);
            if (it == cur.obj->props.end()) continue;
            const Value r = jsonRevive(vm, reviver, k, it->second, depth + 1);
            if (r.isUndefined()) cur.obj->props.erase(k);
            else it->second = r;
        }
    }
    return vm.invokeValue(reviver, {Value::str(key), cur}, vm.globalsObj());
}

static std::string jsonNumber(double d) {
    if (!std::isfinite(d)) return "null";
    char buf[64];
    if (d == std::floor(d) && std::fabs(d) < 1e21) std::snprintf(buf, sizeof(buf), "%.0f", d);
    else std::snprintf(buf, sizeof(buf), "%.17g", d);
    return buf;
}

// 返回空串表示该值应被跳过（undefined / 循环过深）。
static std::string jsonStringify(const Value& v, int depth) {
    if (depth > 32) return std::string();
    switch (v.kind) {
        case VKind::Undefined: return std::string();
        case VKind::Null:      return "null";
        case VKind::Bool:      return v.b ? "true" : "false";
        case VKind::Int:       return jsonNumber(static_cast<double>(v.i));
        case VKind::UInt:      return jsonNumber(static_cast<double>(v.u));
        case VKind::Number:    return jsonNumber(v.d);
        case VKind::String:    return jsonQuote(v.s);
        case VKind::Object:    break;
    }
    if (!v.obj) return "null";
    if (v.obj->kind == ObjKind::Array) {
        int n = 0;
        auto lp = v.obj->props.find("$length");
        if (lp != v.obj->props.end()) n = lp->second.toInt();
        std::string out = "[";
        for (int i = 0; i < n && i < 100000; ++i) {
            if (i) out += ',';
            const auto it = v.obj->props.find(std::to_string(i));
            const std::string e = it == v.obj->props.end()
                ? jsonStringify(Value::undefined(), depth + 1)
                : jsonStringify(it->second, depth + 1);
            out += e.empty() ? "null" : e;
        }
        out += ']';
        return out;
    }
    std::string out = "{";
    bool first = true;
    for (const auto& kv : v.obj->props) {
        if (!kv.first.empty() && kv.first[0] == '$') continue;   // 内部字段不序列化
        const std::string e = jsonStringify(kv.second, depth + 1);
        if (e.empty()) continue;
        if (!first) out += ',';
        first = false;
        out += jsonQuote(kv.first) + ":" + e;
    }
    out += '}';
    return out;
}

// Date 本地/UTC 分解（Windows 用 *_s，其他平台用 *_r）。
static std::tm dateTm(double ms, bool local) {
    const std::time_t t = static_cast<std::time_t>(ms / 1000.0);
    std::tm out{};
#if defined(_WIN32)
    if (local) localtime_s(&out, &t); else gmtime_s(&out, &t);
#else
    if (local) localtime_r(&t, &out); else gmtime_r(&t, &out);
#endif
    return out;
}

static double dateTimeOf(const std::shared_ptr<Object>& self) {
    if (!self) return 0.0;
    const auto p = self->props.find("$time");
    return p == self->props.end() ? 0.0 : p->second.toNumber();
}

// ---- ByteArray 辅助 ----
static std::vector<std::uint8_t>& baBytes(const std::shared_ptr<Object>& self) {
    static std::vector<std::uint8_t> empty;
    if (!self) return empty;
    if (!self->bytes) self->bytes = std::make_shared<std::vector<std::uint8_t>>();
    return *self->bytes;
}
static std::size_t baPos(const std::shared_ptr<Object>& self) {
    if (!self) return 0;
    const auto p = self->props.find("position");
    return p == self->props.end() ? 0 : static_cast<std::size_t>(std::max(0, p->second.toInt()));
}
static void baSetPos(const std::shared_ptr<Object>& self, std::size_t v) {
    if (self) self->props["position"] = Value::intg(static_cast<std::int32_t>(v));
}
static Value baReadInt(const std::shared_ptr<Object>& self, int n, bool sign) {
    auto& b = baBytes(self);
    const std::size_t p = baPos(self);
    if (n <= 0 || n > 8 || p + static_cast<std::size_t>(n) > b.size()) return Value::undefined();
    std::uint64_t v = 0;
    for (int k = 0; k < n; ++k)
        v |= static_cast<std::uint64_t>(b[p + static_cast<std::size_t>(k)]) << (8 * k);
    baSetPos(self, p + static_cast<std::size_t>(n));
    if (sign) {
        if (n < 8) {
            const std::uint64_t bits = static_cast<std::uint64_t>(n) * 8;
            const std::uint64_t signBit = 1ULL << (bits - 1);
            if (v & signBit) v |= ~((1ULL << bits) - 1);
        }
        return Value::intg(static_cast<std::int32_t>(static_cast<std::int64_t>(v)));
    }
    return Value::uintv(static_cast<std::uint32_t>(v));
}
static void baWriteInt(const std::shared_ptr<Object>& self, int n, double val) {
    if (n <= 0 || n > 8) return;
    auto& b = baBytes(self);
    std::size_t p = baPos(self);
    if (!std::isfinite(val)) val = 0.0;
    const std::uint64_t v = static_cast<std::uint64_t>(static_cast<std::int64_t>(val));
    if (p + static_cast<std::size_t>(n) > b.size()) b.resize(p + static_cast<std::size_t>(n), 0);
    for (int k = 0; k < n; ++k)
        b[p + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>((v >> (8 * k)) & 0xFF);
    baSetPos(self, p + static_cast<std::size_t>(n));
}
static Value baReadFloat(const std::shared_ptr<Object>& self, bool dbl) {
    auto& b = baBytes(self);
    const std::size_t p = baPos(self);
    const std::size_t n = dbl ? 8 : 4;
    if (p + n > b.size()) return Value::undefined();
    if (dbl) { double v; std::memcpy(&v, b.data() + p, 8); baSetPos(self, p + n); return Value::num(v); }
    float v; std::memcpy(&v, b.data() + p, 4); baSetPos(self, p + n);
    return Value::num(static_cast<double>(v));
}
static void baWriteFloat(const std::shared_ptr<Object>& self, bool dbl, double val) {
    auto& b = baBytes(self);
    std::size_t p = baPos(self);
    const std::size_t n = dbl ? 8 : 4;
    if (p + n > b.size()) b.resize(p + n, 0);
    if (dbl) std::memcpy(b.data() + p, &val, 8);
    else { float f = static_cast<float>(val); std::memcpy(b.data() + p, &f, 4); }
    baSetPos(self, p + n);
}

// ---- 轻量 XML / E4X DOM ----
struct XmlNode {
    std::string name;
    std::string text;
    std::map<std::string, std::string> attrs;
    std::vector<XmlNode> children;
};

static void xmlSkipWs(const std::string& s, std::size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
}
static std::string xmlUnescape(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const std::size_t e = s.find(';', i);
        if (e == std::string::npos || e - i > 12) { out += s[i]; continue; }
        const std::string ent = s.substr(i + 1, e - i - 1);
        if (ent == "amp") out += '&'; else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>'; else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            const int base = (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) ? 16 : 10;
            const char* digits = ent.c_str() + (base == 16 ? 2 : 1);
            const unsigned cp = static_cast<unsigned>(std::strtoul(digits, nullptr, base));
            if (cp < 128) out += static_cast<char>(cp); else out += '?';
        } else out += s.substr(i, e - i + 1);
        i = e;
    }
    return out;
}

// ---- htmlText / StyleSheet ----
// TextField.htmlText 支持有限的 HTML 子集：<font color/size/face>、<b>/<i>/<u>、
// <br>、<p align>、<span class/style> 与实体。这里把 HTML 解析成带样式的 TextRun
// 序列，渲染端按 run 取字体/字号/颜色绘制；同时产出纯文本供 measuredWidth 等使用。
struct HtmlRunStyle {
    std::string font;
    int size = 0;
    bool hasSize = false;
    std::uint32_t color = 0;
    bool hasColor = false;
    bool bold = false, italic = false, underline = false;
    int align = -1;
};

static std::string htmlTrim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    std::string out = s.substr(b, e - b);
    if (out.size() >= 2 && (out.front() == '"' || out.front() == '\'') && out.back() == out.front())
        out = out.substr(1, out.size() - 2);
    return out;
}

static std::string htmlLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool htmlParseColor(const std::string& raw, std::uint32_t& out) {
    std::string v = htmlTrim(raw);
    if (v.empty()) return false;
    if (v[0] == '#') {
        const std::string h = v.substr(1);
        if (h.size() == 3) {
            out = 0xFF000000u |
                  (static_cast<std::uint32_t>(std::stoul(std::string(2, h[0]), nullptr, 16)) << 16) |
                  (static_cast<std::uint32_t>(std::stoul(std::string(2, h[1]), nullptr, 16)) << 8) |
                  static_cast<std::uint32_t>(std::stoul(std::string(2, h[2]), nullptr, 16));
            return true;
        }
        if (h.size() == 6 || h.size() == 8) {
            const std::uint32_t rgb = static_cast<std::uint32_t>(std::stoul(h.substr(0, 6), nullptr, 16));
            out = 0xFF000000u | rgb;
            return true;
        }
        return false;
    }
    if (htmlLower(v).rfind("rgb(", 0) == 0) {
        const std::size_t close = v.find(')');
        std::string body = v.substr(4, close == std::string::npos ? std::string::npos : close - 4);
        int r = 0, g = 0, b = 0;
        if (std::sscanf(body.c_str(), "%d,%d,%d", &r, &g, &b) != 3) return false;
        out = 0xFF000000u | (static_cast<std::uint32_t>(r & 0xFF) << 16) |
              (static_cast<std::uint32_t>(g & 0xFF) << 8) | static_cast<std::uint32_t>(b & 0xFF);
        return true;
    }
    char* end = nullptr;
    const unsigned long n = std::strtoul(v.c_str(), &end, 10);
    if (end && *end == 0) { out = 0xFF000000u | static_cast<std::uint32_t>(n); return true; }
    return false;
}

static int htmlParsePx(const std::string& raw) {
    std::string v = htmlTrim(raw);
    char* end = nullptr;
    const double n = std::strtod(v.c_str(), &end);
    if (end == v.c_str()) return 0;
    if (v.find("pt", static_cast<std::size_t>(end - v.c_str())) != std::string::npos)
        return static_cast<int>(n * 4.0 / 3.0 + 0.5);
    return static_cast<int>(n + 0.5);
}

static void htmlApplyDecl(HtmlRunStyle& st, const std::string& keyRaw, const std::string& valRaw) {
    const std::string key = htmlLower(htmlTrim(keyRaw));
    const std::string val = htmlTrim(valRaw);
    if (key.empty() || val.empty()) return;
    if (key == "color") {
        std::uint32_t c = 0;
        if (htmlParseColor(val, c)) { st.color = c; st.hasColor = true; }
    } else if (key == "fontsize") {
        const int px = htmlParsePx(val);
        if (px > 0) { st.size = px; st.hasSize = true; }
    } else if (key == "fontfamily") {
        st.font = htmlTrim(val);
    } else if (key == "fontweight") {
        st.bold = htmlLower(val) == "bold" || std::atoi(val.c_str()) >= 600;
    } else if (key == "fontstyle") {
        st.italic = htmlLower(val) == "italic" || htmlLower(val) == "oblique";
    } else if (key == "textdecoration") {
        st.underline = htmlLower(val).find("underline") != std::string::npos;
    } else if (key == "textalign") {
        const std::string a = htmlLower(val);
        st.align = a == "right" ? 1 : (a == "center" ? 2 : (a == "left" ? 0 : st.align));
    }
}

// CSS 声明串：`a: b; c: d`（也接受 style="..." 的内联形式）。
static void htmlApplyCssDecls(HtmlRunStyle& st, const std::string& decls) {
    std::size_t p = 0;
    while (p < decls.size()) {
        std::size_t semi = decls.find(';', p);
        const std::string one = decls.substr(p, semi == std::string::npos ? std::string::npos : semi - p);
        const std::size_t colon = one.find(':');
        if (colon != std::string::npos)
            htmlApplyDecl(st, one.substr(0, colon), one.substr(colon + 1));
        if (semi == std::string::npos) break;
        p = semi + 1;
    }
}

static void htmlApplyStyleObject(HtmlRunStyle& st, const std::shared_ptr<Object>& style) {
    if (!style) return;
    auto get = [&](const char* k) -> std::string {
        auto it = style->props.find(k);
        return it == style->props.end() ? std::string() : it->second.toString();
    };
    if (!get("color").empty()) htmlApplyDecl(st, "color", get("color"));
    if (!get("fontSize").empty()) htmlApplyDecl(st, "fontSize", get("fontSize"));
    if (!get("fontFamily").empty()) htmlApplyDecl(st, "fontFamily", get("fontFamily"));
    if (!get("fontWeight").empty()) htmlApplyDecl(st, "fontWeight", get("fontWeight"));
    if (!get("fontStyle").empty()) htmlApplyDecl(st, "fontStyle", get("fontStyle"));
    if (!get("textDecoration").empty()) htmlApplyDecl(st, "textDecoration", get("textDecoration"));
    if (!get("textAlign").empty()) htmlApplyDecl(st, "textAlign", get("textAlign"));
}

// 按 CSS 选择器优先级应用：* < tag < .class < tag.class。
static void htmlApplySheet(HtmlRunStyle& st, const std::shared_ptr<Object>& sheet,
                           const std::string& tag, const std::string& cls) {
    if (!sheet) return;
    auto it = sheet->props.find("$css");
    if (it == sheet->props.end() || it->second.kind != VKind::Object || !it->second.obj) return;
    const auto& css = it->second.obj->props;
    auto apply = [&](const std::string& sel) {
        auto s = css.find(sel);
        if (s != css.end() && s->second.kind == VKind::Object) htmlApplyStyleObject(st, s->second.obj);
    };
    apply("*");
    if (!tag.empty()) apply(tag);
    // class 属性可含多个以空格分隔的名字
    std::size_t p = 0;
    while (p < cls.size()) {
        std::size_t sp = cls.find_first_of(" \t", p);
        const std::string one = cls.substr(p, sp == std::string::npos ? std::string::npos : sp - p);
        if (!one.empty()) apply("." + one);
        if (sp == std::string::npos) break;
        p = sp + 1;
    }
    if (!tag.empty() && !cls.empty()) {
        std::size_t sp = cls.find_first_of(" \t");
        apply(tag + "." + cls.substr(0, sp));
    }
}

static void htmlAppendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// HTML 实体：命名实体 + 十进制/十六进制数字实体（输出 UTF-8）。
static std::string htmlDecodeEntities(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const std::size_t e = s.find(';', i);
        if (e == std::string::npos || e - i > 12) { out += s[i]; continue; }
        const std::string ent = s.substr(i + 1, e - i - 1);
        if (ent == "amp") out += '&';
        else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (ent == "nbsp") out += ' ';
        else if (!ent.empty() && ent[0] == '#') {
            const bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
            const unsigned cp = static_cast<unsigned>(std::strtoul(ent.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10));
            if (cp) htmlAppendUtf8(out, cp);
        } else out += s.substr(i, e - i + 1);
        i = e;
    }
    return out;
}

static bool htmlStyleEqual(const HtmlRunStyle& a, const TextRun& r) {
    return r.font == a.font && r.size == a.size &&
           r.hasColor == a.hasColor && (!a.hasColor || r.color == a.color) &&
           r.bold == a.bold && r.italic == a.italic && r.underline == a.underline &&
           r.align == a.align;
}

static void htmlParseRuns(const std::string& html, const std::shared_ptr<Object>& sheet,
                          int defSize, std::uint32_t defColor, const std::string& defFont,
                          std::vector<TextRun>& out, std::string& plain) {
    out.clear();
    plain.clear();
    HtmlRunStyle base;
    base.font = defFont;
    base.size = defSize > 0 ? defSize : 12;
    base.hasSize = true;
    base.color = defColor;
    base.hasColor = true;
    std::vector<HtmlRunStyle> stack;
    stack.push_back(base);
    auto addText = [&](const std::string& raw) {
        if (raw.empty()) return;
        const std::string text = htmlDecodeEntities(raw);
        if (text.empty()) return;
        plain += text;
        const HtmlRunStyle& st = stack.back();
        if (!out.empty() && htmlStyleEqual(st, out.back())) {
            out.back().text += text;
            return;
        }
        TextRun r;
        r.text = text;
        r.font = st.font;
        r.size = st.size;
        r.color = st.color;
        r.hasColor = st.hasColor;
        r.bold = st.bold; r.italic = st.italic; r.underline = st.underline;
        r.align = st.align;
        out.push_back(std::move(r));
    };
    // 解析一个标签的属性串（值可带引号）。
    auto parseAttrs = [](const std::string& body) {
        std::map<std::string, std::string> attrs;
        std::size_t p = 0;
        while (p < body.size()) {
            while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
            const std::size_t ks = p;
            while (p < body.size() && !std::isspace(static_cast<unsigned char>(body[p])) &&
                   body[p] != '=') ++p;
            const std::string key = htmlLower(body.substr(ks, p - ks));
            while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
            std::string val;
            if (p < body.size() && body[p] == '=') {
                ++p;
                while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
                if (p < body.size() && (body[p] == '"' || body[p] == '\'')) {
                    const char q = body[p++];
                    const std::size_t vs = p;
                    while (p < body.size() && body[p] != q) ++p;
                    val = body.substr(vs, p - vs);
                    if (p < body.size()) ++p;
                } else {
                    const std::size_t vs = p;
                    while (p < body.size() && !std::isspace(static_cast<unsigned char>(body[p]))) ++p;
                    val = body.substr(vs, p - vs);
                }
            }
            if (!key.empty()) attrs[key] = val;
        }
        return attrs;
    };
    std::size_t i = 0;
    while (i < html.size()) {
        if (html[i] != '<') {
            const std::size_t lt = html.find('<', i);
            addText(html.substr(i, lt == std::string::npos ? std::string::npos : lt - i));
            if (lt == std::string::npos) break;
            i = lt;
            continue;
        }
        if (html.compare(i, 4, "<!--") == 0) {
            const std::size_t e = html.find("-->", i + 4);
            i = e == std::string::npos ? html.size() : e + 3;
            continue;
        }
        const std::size_t gt = html.find('>', i + 1);
        if (gt == std::string::npos) { addText(html.substr(i)); break; }
        std::string body = html.substr(i + 1, gt - i - 1);
        i = gt + 1;
        bool closing = false;
        if (!body.empty() && body[0] == '/') { closing = true; body.erase(body.begin()); }
        if (!body.empty() && body.back() == '/') body.pop_back();
        std::size_t sp = 0;
        while (sp < body.size() && !std::isspace(static_cast<unsigned char>(body[sp]))) ++sp;
        const std::string tag = htmlLower(body.substr(0, sp));
        if (tag.empty()) continue;
        const std::string attrBody = sp < body.size() ? body.substr(sp) : std::string();
        if (tag == "br") { addText("\n"); continue; }
        if (closing) {
            if (tag == "p") addText("\n");
            if (stack.size() > 1) stack.pop_back();
            continue;
        }
        HtmlRunStyle next = stack.back();
        const auto attrs = parseAttrs(attrBody);
        bool push = false;
        if (tag == "p") {
            if (!plain.empty() && plain.back() != '\n') addText("\n");
            push = true;
            auto al = attrs.find("align");
            if (al != attrs.end()) {
                const std::string a = htmlLower(htmlTrim(al->second));
                next.align = a == "right" ? 1 : (a == "center" ? 2 : 0);
            }
        } else if (tag == "font") {
            push = true;
            auto c = attrs.find("color");
            if (c != attrs.end()) { std::uint32_t v = 0; if (htmlParseColor(c->second, v)) { next.color = v; next.hasColor = true; } }
            auto s = attrs.find("size");
            if (s != attrs.end()) {
                // HTML size=1..7 是相对档位；数字大于 7 时按像素处理。
                const int n = htmlParsePx(s->second);
                if (n > 7) { next.size = n; next.hasSize = true; }
                else if (n > 0) { next.size = 9 + n * 2; next.hasSize = true; }
            }
            auto f = attrs.find("face");
            if (f != attrs.end() && !f->second.empty()) next.font = htmlTrim(f->second);
        } else if (tag == "b" || tag == "strong") {
            push = true; next.bold = true;
        } else if (tag == "i" || tag == "em") {
            push = true; next.italic = true;
        } else if (tag == "u") {
            push = true; next.underline = true;
        } else if (tag == "span" || tag == "a" || tag == "div" || tag == "li") {
            push = true;
            auto cl = attrs.find("class");
            const std::string cls = cl == attrs.end() ? std::string() : htmlTrim(cl->second);
            htmlApplySheet(next, sheet, tag, cls);
            auto st = attrs.find("style");
            if (st != attrs.end()) htmlApplyCssDecls(next, st->second);
        }
        if (push) stack.push_back(next);
    }
}
static bool parseXmlElement(const std::string& s, std::size_t& p, XmlNode& out, int depth) {
    if (depth > 32) return false;
    xmlSkipWs(s, p);
    if (p >= s.size() || s[p] != '<') return false;
    if (s.compare(p, 4, "<!--") == 0) { const auto e = s.find("-->", p + 4); p = e == std::string::npos ? s.size() : e + 3; xmlSkipWs(s, p); }
    if (s.compare(p, 2, "<?") == 0) { const auto e = s.find("?>", p + 2); p = e == std::string::npos ? s.size() : e + 2; xmlSkipWs(s, p); }
    if (s.compare(p, 9, "<![CDATA[") == 0) {
        const auto e = s.find("]]>", p + 9);
        out.text += s.substr(p + 9, e == std::string::npos ? std::string::npos : e - p - 9);
        p = e == std::string::npos ? s.size() : e + 3;
        return true;
    }
    if (p >= s.size() || s[p] != '<' || p + 1 >= s.size() || s[p + 1] == '/') return false;
    ++p;
    const std::size_t nameStart = p;
    while (p < s.size() && s[p] != '>' && s[p] != ' ' && s[p] != '\t' &&
           s[p] != '\r' && s[p] != '\n' && s[p] != '/') ++p;
    out.name = s.substr(nameStart, p - nameStart);
    for (;;) {
        xmlSkipWs(s, p);
        if (p >= s.size()) return false;
        if (s[p] == '>') { ++p; break; }
        if (s[p] == '/' && p + 1 < s.size() && s[p + 1] == '>') { p += 2; return true; }
        const std::size_t an = p;
        while (p < s.size() && s[p] != '=' && s[p] != ' ' && s[p] != '>' &&
               s[p] != '\t' && s[p] != '\n' && s[p] != '\r') ++p;
        const std::string aname = s.substr(an, p - an);
        xmlSkipWs(s, p);
        if (p < s.size() && s[p] == '=') {
            ++p; xmlSkipWs(s, p);
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                const char q = s[p++];
                const std::size_t vs = p;
                while (p < s.size() && s[p] != q) ++p;
                out.attrs[aname] = xmlUnescape(s.substr(vs, p - vs));
                if (p < s.size()) ++p;
            }
        } else if (!aname.empty()) out.attrs[aname] = "";
    }
    for (;;) {
        if (p >= s.size()) break;
        if (s[p] == '<') {
            if (s.compare(p, 2, "</") == 0) {
                const auto e = s.find('>', p + 2);
                p = e == std::string::npos ? s.size() : e + 1;
                break;
            }
            if (s.compare(p, 9, "<![CDATA[") == 0) {
                const auto e = s.find("]]>", p + 9);
                out.text += s.substr(p + 9, e == std::string::npos ? std::string::npos : e - p - 9);
                p = e == std::string::npos ? s.size() : e + 3;
                continue;
            }
            if (s.compare(p, 4, "<!--") == 0) {
                const auto e = s.find("-->", p + 4);
                p = e == std::string::npos ? s.size() : e + 3;
                continue;
            }
            XmlNode child;
            if (!parseXmlElement(s, p, child, depth + 1)) { ++p; continue; }
            out.children.push_back(std::move(child));
        } else {
            const auto e = s.find('<', p);
            out.text += xmlUnescape(s.substr(p, e == std::string::npos ? std::string::npos : e - p));
            p = e == std::string::npos ? s.size() : e;
        }
    }
    return true;
}

// 把 DOM 节点转成运行时 XML 对象（不新增头文件结构，全部落在 Object::props）。
static Value xmlNodeToValue(Vm& vm, const XmlNode& n);
static Value xmlParseToValue(Vm& vm, const std::string& text) {
    std::size_t p = 0;
    XmlNode root;
    if (!parseXmlElement(text, p, root, 0)) {
        auto o = vm.newObject(ObjKind::XML, "XML");
        o->props["$xmlName"] = Value::str("");
        o->props["$xmlText"] = Value::str(text);
        return Value::object(o);
    }
    return xmlNodeToValue(vm, root);
}
static std::string xmlNodeSerialize(const XmlNode& n);

static Value xmlNodeToValue(Vm& vm, const XmlNode& n) {
    auto o = vm.newObject(ObjKind::XML, "XML");
    o->props["$xmlName"] = Value::str(n.name);
    o->props["$xmlText"] = Value::str(n.text);
    o->props["$xmlRaw"] = Value::str(xmlNodeSerialize(n));
    auto at = vm.newObject(ObjKind::Generic, "Object");
    for (const auto& kv : n.attrs) at->props[kv.first] = Value::str(kv.second);
    o->props["$xmlAttrs"] = Value::object(at);
    auto ch = vm.newObject(ObjKind::Array, "XMLList");
    for (std::size_t i = 0; i < n.children.size(); ++i)
        ch->props[std::to_string(i)] = xmlNodeToValue(vm, n.children[i]);
    ch->props["$length"] = Value::intg(static_cast<std::int32_t>(n.children.size()));
    o->props["$xmlChildren"] = Value::object(ch);
    return Value::object(o);
}
static std::string xmlNodeSerialize(const XmlNode& n) {
    std::string out = "<" + n.name;
    for (const auto& kv : n.attrs) out += " " + kv.first + "=\"" + kv.second + "\"";
    if (n.children.empty() && n.text.empty()) return out + "/>";
    out += ">" + n.text;
    for (const auto& c : n.children) out += xmlNodeSerialize(c);
    return out + "</" + n.name + ">";
}
static const Value* xmlChildValues(const std::shared_ptr<Object>& o, int& count) {
    count = 0;
    if (!o) return nullptr;
    const auto it = o->props.find("$xmlChildren");
    if (it == o->props.end() || it->second.kind != VKind::Object || !it->second.obj) return nullptr;
    const auto lp = it->second.obj->props.find("$length");
    count = lp == it->second.obj->props.end() ? 0 : lp->second.toInt();
    return &it->second;
}

static void xmlCollectDescendants(const std::shared_ptr<Object>& node,
                                  const std::string& want,
                                  std::vector<Value>& out, int depth) {
    if (!node || depth > 16 || out.size() > 4096) return;
    int n = 0;
    const Value* ch = xmlChildValues(node, n);
    if (!ch || !ch->obj) return;
    for (int i = 0; i < n; ++i) {
        auto it = ch->obj->props.find(std::to_string(i));
        if (it == ch->obj->props.end() || it->second.kind != VKind::Object || !it->second.obj) continue;
        const Value& child = it->second;
        auto nm = child.obj->props.find("$xmlName");
        const std::string cname = nm == child.obj->props.end() ? std::string() : nm->second.toString();
        if (want.empty() || want == "*" || cname == want) out.push_back(child);
        xmlCollectDescendants(child.obj, want, out, depth + 1);
    }
}

// 公历日期 -> 1970-01-01 的天数（Howard Hinnant days_from_civil）。允许
// 月份/日期溢出（setMonth(13)、setDate(0) 等 AS3 语义要求自动归一化）。
static std::int64_t daysFromCivil(int y, int m, int d) {
    const int q = (m >= 1) ? (m - 1) / 12 : -((12 - m) / 12);
    std::int64_t yy = static_cast<std::int64_t>(y) + q;
    const int mm = m - q * 12;
    yy -= (mm <= 2) ? 1 : 0;
    const std::int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
    const std::int64_t yoe = yy - era * 400;                       // [0, 399]
    const std::int64_t doy = (153 * (mm + (mm > 2 ? -3 : 9)) + 2) / 5 +
                             static_cast<std::int64_t>(d) - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// 把分解后的日历字段重新组装成毫秒时间戳。UTC 分支用纯算术实现，
// 不依赖 timegm / _mkgmtime（不同 MinGW/MSVC 版本提供的名字不一致）。
static double dateAssemble(const std::tm& src, bool local, double millis) {
    if (local) {
        std::tm t = src;
        t.tm_isdst = -1;
        const std::time_t tt = std::mktime(&t);
        if (tt == static_cast<std::time_t>(-1))
            return std::numeric_limits<double>::quiet_NaN();
        return static_cast<double>(tt) * 1000.0 + millis;
    }
    const std::int64_t secs =
        daysFromCivil(src.tm_year + 1900, src.tm_mon + 1, src.tm_mday) * 86400 +
        static_cast<std::int64_t>(src.tm_hour) * 3600 +
        static_cast<std::int64_t>(src.tm_min) * 60 + src.tm_sec;
    return static_cast<double>(secs) * 1000.0 + millis;
}

// which: 0=完整本地串 1=UTC 串 2=ISO 3=本地日期 4=本地时间 5/6=UTC 日期/时间
static std::string dateFormat(double ms, int which) {
    static const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const bool utc = (which == 1 || which == 2 || which == 5 || which == 6);
    const std::tm t = dateTm(ms, !utc);
    const int wd = ((t.tm_wday % 7) + 7) % 7;
    const int mo = ((t.tm_mon % 12) + 12) % 12;
    const int frac = static_cast<int>(std::fmod(std::fmod(ms, 1000.0) + 1000.0, 1000.0));
    char buf[160];
    switch (which) {
        case 2:
            std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                          t.tm_year + 1900, mo + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, frac);
            break;
        case 1:
            std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                          kDays[wd], t.tm_mday, kMonths[mo], t.tm_year + 1900,
                          t.tm_hour, t.tm_min, t.tm_sec);
            break;
        case 3: case 5:
            std::snprintf(buf, sizeof(buf), "%s %s %02d %04d",
                          kDays[wd], kMonths[mo], t.tm_mday, t.tm_year + 1900);
            break;
        case 4: case 6:
            std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d GMT", t.tm_hour, t.tm_min, t.tm_sec);
            break;
        default:
            std::snprintf(buf, sizeof(buf), "%s %s %02d %04d %02d:%02d:%02d GMT",
                          kDays[wd], kMonths[mo], t.tm_mday, t.tm_year + 1900,
                          t.tm_hour, t.tm_min, t.tm_sec);
            break;
    }
    return buf;
}

static int dateField(const std::tm& t, int which) {
    switch (which) {
        case 0: return t.tm_year + 1900;
        case 1: return t.tm_mon;
        case 2: return t.tm_mday;
        case 3: return t.tm_wday;
        case 4: return t.tm_hour;
        case 5: return t.tm_min;
        case 6: return t.tm_sec;
        default: return 0;
    }
}

// ---- applicationDomain.domainMemory（Alchemy 指令 li*/lf*/si*/sf*）----
static bool dmInRange(const std::shared_ptr<std::vector<std::uint8_t>>& d,
                      std::uint32_t addr, int n) {
    return d && n > 0 && n <= 8 && static_cast<std::size_t>(addr) + n <= d->size();
}

// kind: 0=li8 1=li16 2=li32 3=lf32 4=lf64
static Value dmRead(Vm& vm, std::uint32_t addr, int kind) {
    static const int widths[] = {1, 2, 4, 4, 8};
    if (kind < 0 || kind > 4) return Value::num(0);
    auto d = vm.domainMemoryData();
    if (!dmInRange(d, addr, widths[kind])) return Value::num(0);
    const std::uint8_t* p = d->data() + addr;
    switch (kind) {
        case 0: return Value::intg(static_cast<std::int8_t>(p[0]));
        case 1: {
            std::uint16_t v; std::memcpy(&v, p, 2);
            return Value::intg(static_cast<std::int16_t>(v));
        }
        case 2: {
            std::uint32_t v; std::memcpy(&v, p, 4);
            return Value::intg(static_cast<std::int32_t>(v));
        }
        case 3: {
            float v; std::memcpy(&v, p, 4);
            return Value::num(static_cast<double>(v));
        }
        default: {
            double v; std::memcpy(&v, p, 8);
            return Value::num(v);
        }
    }
}

static void dmWrite(Vm& vm, std::uint32_t addr, int kind, double val) {
    static const int widths[] = {1, 2, 4, 4, 8};
    if (kind < 0 || kind > 4) return;
    auto d = vm.domainMemoryData();
    if (!dmInRange(d, addr, widths[kind])) return;
    std::uint8_t* p = d->data() + addr;
    switch (kind) {
        case 0: { std::uint8_t v = static_cast<std::uint8_t>(static_cast<std::int32_t>(val)); std::memcpy(p, &v, 1); break; }
        case 1: { std::uint16_t v = static_cast<std::uint16_t>(static_cast<std::int32_t>(val)); std::memcpy(p, &v, 2); break; }
        case 2: { std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(val)); std::memcpy(p, &v, 4); break; }
        case 3: { float v = static_cast<float>(val); std::memcpy(p, &v, 4); break; }
        default: { std::memcpy(p, &val, 8); break; }
    }
}

// 事件对象统一的内部字段（Event/TimerEvent/MouseEvent 等构造共用）。
static void initEventProps(const std::shared_ptr<Object>& self,
                           const Value& type, bool bubbles, bool cancelable) {
    if (!self) return;
    self->props["type"] = type;
    self->props["bubbles"] = Value::boolean(bubbles);
    self->props["cancelable"] = Value::boolean(cancelable);
    self->props["target"] = Value::nullv();
    self->props["currentTarget"] = Value::nullv();
    self->props["eventPhase"] = Value::intg(2);
    self->props["$defaultPrevented"] = Value::boolean(false);
    self->props["$stop"] = Value::boolean(false);
    self->props["$stopImmediate"] = Value::boolean(false);
}

// AS3 addChild/addChildAt 会先把 child 从原父容器摘除（跨容器移动），
// 且不允许同一 child 在 children 里出现两次导致重复绘制。
static void detachFromParent(const std::shared_ptr<DisplayObject>& child) {
    if (!child) return;
    if (auto p = child->parent) {
        auto& ch = p->children;
        ch.erase(std::remove_if(ch.begin(), ch.end(),
                                [&](const std::shared_ptr<DisplayObject>& c) {
                                    return c.get() == child.get();
                                }),
                 ch.end());
    }
    child->parent.reset();
}

// 两个监听器值是否指向同一函数（方法每次属性访问都会生成新函数对象）。
static bool sameListener(const Value& x, const Value& y) {
    if (x.kind != VKind::Object || !x.obj || y.kind != VKind::Object || !y.obj) return false;
    if (x.obj == y.obj) return true;
    const auto xm = x.obj->props.find("$method");
    const auto ym = y.obj->props.find("$method");
    if (xm != x.obj->props.end() || ym != y.obj->props.end()) {
        if (xm == x.obj->props.end() || ym == y.obj->props.end() ||
            xm->second.u != ym->second.u) return false;
    } else {
        const auto xn = x.obj->props.find("$native");
        const auto yn = y.obj->props.find("$native");
        if (xn == x.obj->props.end() || yn == y.obj->props.end() ||
            xn->second.toString() != yn->second.toString()) return false;
    }
    const auto xt = x.obj->props.find("$this");
    const auto yt = y.obj->props.find("$this");
    return xt != x.obj->props.end() && yt != y.obj->props.end() &&
           xt->second.kind == VKind::Object && yt->second.kind == VKind::Object &&
           xt->second.obj == yt->second.obj;
}

// 监听器优先级表与 listeners[key] 一一对应，存在 listeners["$prio:"+key]。
static std::vector<std::size_t> listenerOrder(const std::shared_ptr<Object>& self,
                                              const std::string& key, std::size_t n) {
    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i) order[i] = i;
    const auto pit = self->listeners.find("$prio:" + key);
    if (pit == self->listeners.end() || pit->second.size() != n) return order;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return pit->second[a].toInt() > pit->second[b].toInt();
    });
    return order;
}

// 可枚举属性名（for each / for in）。数组按数字索引顺序，跳过内部 $ 标记。
static std::vector<std::string> enumerableKeys(const std::shared_ptr<Object>& o) {
    std::vector<std::string> keys;
    if (!o) return keys;
    if (o->kind == ObjKind::Array) {
        int n = 0;
        auto len = o->props.find("$length");
        if (len != o->props.end()) n = len->second.toInt();
        for (int i = 0; i < n; ++i) {
            std::string k = std::to_string(i);
            if (o->props.count(k)) keys.push_back(k);
        }
        return keys;
    }
    for (const auto& kv : o->props)
        if (kv.first.empty() || kv.first[0] != '$') keys.push_back(kv.first);
    for (const auto& kv : o->slots) keys.push_back(kv.first);
    // SWF_DIC_DBG：Dictionary 的 for-in 迭代入口。GS 的 masterList 以对象（补间实例）
    // 为键；若键被字符串化后丢失或碰撞，这里返回的 keys 为空/重复，updateAll 就会
    // 静默地遍历零个补间（换装悬停补间不推进即此路径）。
    if (std::getenv("SWF_DIC_DBG") && o->className.find("Dictionary") != std::string::npos) {
        static thread_local int s_dicIter = 0;
        if (s_dicIter++ % 10 == 0) {
            std::fprintf(stderr, "[dic-iter] %p keys(%zu):", (void*)o.get(), keys.size());
            for (const auto& k : keys) std::fprintf(stderr, " '%s'", k.c_str());
            std::fprintf(stderr, "\n");
        }
    }
    return keys;
}

// 运行时名字 multiname（RTQName/MultinameL 等）：名字（或命名空间）由操作数栈提供。
// 运行时 multiname 需要从栈上弹出的额外值数量。
// RTQName/RTQNameA：只有 ns；RTQNameL/RTQNameLA：name + ns；MultinameL/LA：name。
static int mnRuntimeStackPops(const abc::AbcFile& abc, uint32_t index) {
    const abc::Multiname* m = abc.mn(index);
    if (!m) return 0;
    using K = abc::Multiname::Kind;
    switch (m->kind) {
        case K::RTQName:
        case K::RTQNameA:
        case K::MultinameL:
        case K::MultinameLA: return 1;
        case K::RTQNameL:
        case K::RTQNameLA:   return 2;
        default: return 0;
    }
}

static bool mnHasRuntimeNameValue(const abc::AbcFile& abc, uint32_t index) {
    const abc::Multiname* m = abc.mn(index);
    if (!m) return false;
    using K = abc::Multiname::Kind;
    return m->kind == K::RTQNameL || m->kind == K::RTQNameLA ||
           m->kind == K::MultinameL || m->kind == K::MultinameLA;
}

// 按全名 / 短名找全局类对象（coerce / astype / istype / instanceof 共用）。
static std::shared_ptr<Object> findTypeObject(Vm& vm, const std::string& name) {
    if (name.empty()) return nullptr;
    auto& props = vm.globalsObj()->props;
    auto p = props.find(name);
    if (p == props.end()) {
        const std::size_t dot = name.rfind('.');
        if (dot != std::string::npos) p = props.find(name.substr(dot + 1));
    }
    if (p != props.end() && p->second.kind == VKind::Object && p->second.obj)
        return p->second.obj;
    return nullptr;
}

// catch(TypeError e) 之类的类型匹配：按全名/短名检查异常对象类名与继承链。
static bool exceptionTypeMatches(const Value& ex, const std::string& want) {
    const std::size_t dot = want.rfind('.');
    const std::string shortWant = dot == std::string::npos ? want : want.substr(dot + 1);
    auto matches = [&](const std::string& n) {
        if (n == want) return true;
        const std::size_t d = n.rfind('.');
        return (d == std::string::npos ? n : n.substr(d + 1)) == shortWant;
    };
    if (shortWant == "*" || shortWant == "Object" || shortWant == "Error") return true;
    if (ex.kind == VKind::Object && ex.obj) {
        for (auto cd = ex.obj->cls; cd; cd = cd->superClass)
            if (matches(cd->name)) return true;
        return matches(ex.obj->className);
    }
    return false;
}

static std::string xmlEscapeString(const std::string& s, bool attribute) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        switch (ch) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  if (attribute) out += "&quot;"; else out += ch; break;
            case '\'': if (attribute) out += "&apos;"; else out += ch; break;
            default:   out += ch;
        }
    }
    return out;
}

// AS3 宽松相等（== / !=）：null 与 undefined 互相相等；数字与字符串按值转换比较。
static bool looseEquals(const Value& a, const Value& b) {
    if (a.isNullOrUndef() || b.isNullOrUndef())
        return a.isNullOrUndef() && b.isNullOrUndef();
    if (a.kind == VKind::Object || b.kind == VKind::Object) {
        if (a.kind == VKind::Object && b.kind == VKind::Object) return a.obj == b.obj;
        return a.toString() == b.toString();
    }
    if (a.kind == VKind::Bool && b.kind == VKind::Bool) return a.b == b.b;
    if (a.kind == VKind::String && b.kind == VKind::String) return a.s == b.s;
    return a.toNumber() == b.toNumber();
}

// AS3 严格相等（=== / !==）：类型（含 null 与 undefined 的区别）必须一致。
static bool strictEquals(const Value& a, const Value& b) {
    if (a.kind == VKind::Null || a.kind == VKind::Undefined ||
        b.kind == VKind::Null || b.kind == VKind::Undefined)
        return a.kind == b.kind;
    if (a.kind == VKind::Object || b.kind == VKind::Object)
        return a.kind == b.kind && a.obj == b.obj;
    if (a.kind != b.kind) {
        bool numA = a.kind == VKind::Int || a.kind == VKind::UInt || a.kind == VKind::Number;
        bool numB = b.kind == VKind::Int || b.kind == VKind::UInt || b.kind == VKind::Number;
        if (numA && numB) return a.toNumber() == b.toNumber();
        return false;
    }
    switch (a.kind) {
        case VKind::Bool:   return a.b == b.b;
        case VKind::Int:    return a.i == b.i;
        case VKind::UInt:   return a.u == b.u;
        case VKind::Number: return a.d == b.d;
        case VKind::String: return a.s == b.s;
        default:            return true;
    }
}

// AS3 `value is Type`（以及 `as Type` 的判定基础）：基础类型按值种类，对象按类继承链。
static bool valueIsType(const Value& v, const std::shared_ptr<Object>& t) {
    if (!t) return false;
    const std::string& tn = t->className;
    size_t dot = tn.rfind('.');
    std::string sn = (dot == std::string::npos) ? tn : tn.substr(dot + 1);
    if (sn == "int") return v.kind == VKind::Int;
    if (sn == "uint") return v.kind == VKind::UInt;
    if (sn == "Number") return v.kind == VKind::Number || v.kind == VKind::Int || v.kind == VKind::UInt;
    if (sn == "Boolean") return v.kind == VKind::Bool;
    if (sn == "String") return v.kind == VKind::String;
    if (v.kind != VKind::Object || !v.obj) return false;
    if (sn == "Object") return true;
    // 类对象（ObjKind::Class）是 Class 的实例：`getDefinition(name) as Class`
    // 必须返回该对象，否则 new cls() 变成 new null()。swf2 的 MusicController.play
    // 正是走这条路径创建 BgMusic/DianJi，as Class 失败导致整个游戏没有任何声音。
    if (sn == "Class") return v.obj->kind == ObjKind::Class;
    if (sn == "Function") return v.obj->kind == ObjKind::Function;
    if (sn == "Array") return v.obj->kind == ObjKind::Array;
    auto shortName = [](const std::string& n) {
        std::size_t p = n.find_last_of(".:");
        return p == std::string::npos ? n : n.substr(p + 1);
    };
    auto matches = [&](const std::shared_ptr<ClassDef>& c) {
        if (!c) return false;
        if (t->classDef && c == t->classDef) return true;
        if (c->name == tn || shortName(c->name) == sn) return true;
        // AS3 接口：GameMain implements IStepFactory，接口不在 superClass 链上，
        // 但 `value as IStepFactory` 必须返回该实例（否则关卡工厂为 null）。
        for (const auto& in : c->interfaceNames)
            if (in == tn || shortName(in) == sn) return true;
        return false;
    };
    for (auto c = v.obj->cls; c; c = c->superClass)
        if (matches(c)) return true;
    for (auto c = v.obj->classDef; c; c = c->superClass)
        if (matches(c)) return true;
    // getChildByName / 时间轴具名子实例生成的包装对象只有 display、没有类链，
    // 但 Flash 里仍是 MovieClip 继承链上的显示对象。缺这一步时
    // `getChildByName("btnPlay") as InteractiveObject` 会得到 null，
    // endScript 里注册 CLICK 监听的两个分支被整段跳过（标题屏 PLAY 无响应）。
    const ObjKind k = v.obj->kind;
    const bool displayLike = v.obj->display || k == ObjKind::MovieClip || k == ObjKind::Sprite ||
        k == ObjKind::InteractiveObject || k == ObjKind::DisplayObjectContainer ||
        k == ObjKind::DisplayObject || k == ObjKind::TextField || k == ObjKind::Bitmap ||
        k == ObjKind::Shape || k == ObjKind::Stage || k == ObjKind::Loader;
    // VM 里 getChildByName / 时间轴子实例的包装对象没有细分 SimpleButton 子类型，
    // 这些对象本身就是按钮角色，as SimpleButton 应与 as InteractiveObject 一样放行。
    if (displayLike &&
        (sn == "EventDispatcher" || sn == "DisplayObject" || sn == "InteractiveObject" ||
         sn == "DisplayObjectContainer" || sn == "Sprite" || sn == "MovieClip" ||
         sn == "SimpleButton"))
        return true;
    return false;
}

// 对象是否声明了某属性（动态属性 / slot / 类实例成员 / 类静态成员）。
// findproperty/findpropstrict 需要按 trait 声明判断作用域对象，不能只看动态属性，
// 否则静态字段初始化会被错写到全局域。
// DisplayObject 的内建可写属性（本 VM 在 Vm::setProperty 里按显示对象语义处理，
// 不是 ABC trait，也不在原生类成员表里）。AS3 里它们确实属于实例：方法体里不带
// this 的 `filters = [...]` 经 findproperty 应绑定到作用域上的那个显示对象；漏掉
// 这一步会兜底到全局对象，滤镜永远到不了显示列表。
static bool isDisplayBuiltinProperty(const std::string& name) {
    static const char* kProps[] = {
        "filters", "blendMode", "mask", "cacheAsBitmap", "mouseEnabled", "mouseChildren",
        "visible", "alpha", "x", "y", "scaleX", "scaleY", "rotation", "name",
        "width", "height", "text", "htmlText", "textColor", "defaultTextFormat",
    };
    for (const char* p : kProps) if (name == p) return true;
    return false;
}

static bool declaresProperty(const std::shared_ptr<Object>& o, const std::string& name) {
    if (!o) return false;
    if (o->display && isDisplayBuiltinProperty(name)) return true;
    if (o->props.count(name) || o->slots.count(name)) return true;
    for (auto c = o->cls; c; c = c->superClass)
        for (const auto& m : c->instanceMembers) if (m.name == name) return true;
    if (o->classDef) {
        for (const auto& m : o->classDef->instanceMembers) if (m.name == name) return true;
        for (const auto& m : o->classDef->staticMembers) if (m.name == name) return true;
        for (auto c = o->classDef->superClass; c; c = c->superClass) {
            for (const auto& m : c->instanceMembers) if (m.name == name) return true;
            // 继承的静态成员：父类声明的静态变量对子类（类对象或实例）可见。
            // gs.TweenMax extends TweenLite，timingSprite/_timer 声明在父类上；
            // 漏掉这一步时，子类方法体里 getlex timingSprite 会落空回退 globals
            // 读到 undefined，timingSprite.addEventListener(...) 被 callpropvoid
            // 静默丢弃，GreenSock ticker 永不注册（换装悬停无动画）。
            for (const auto& m : c->staticMembers) if (m.name == name) return true;
        }
    }
    // 实例对象同样能看到自己类（及父类）的静态成员。
    for (auto c = o->cls; c; c = c->superClass)
        for (const auto& m : c->staticMembers) if (m.name == name) return true;
    return false;
}

// findproperty/findpropstrict 的"赋值目标"静态变量重定位。
// 方法体作用域链顶是实例（构造器开头的 getlocal0;pushscope 把 this 推上栈），
// 而 declaresProperty 让实例"可见"其类静态，于是无静态前缀的静态变量赋值
// （如 GreenSock 实例构造器里的 `_tlInitted = true`）会被 findproperty 绑到
// 实例而非声明类的类对象——值写进 instance.props，永远到不了 classObject.props
// （静态 var 的运行时存储）。其后果：每次 new 都读不到该静态，重跑类静态初始化
// （plugin.activate + timingSprite.addEventListener(ENTER_FRAME, updateAll) +
// _timer.start()），而每次重跑产生的 updateAll 是全新函数对象、sameListener 判
// 为不同 → 共享 timingSprite 上每 hover 永久 +1 个 enterFrame 监听 → 换装逐次
// 变慢。读路径 getlex→getProperty 已正确落回 classObject，只有写目标错了。
// 修正：命中对象是实例、且名字仅作为静态变量（Slot/Const）存在于类链（而非实例
// 自身已持有的动态属性/slot/实例成员）时，把绑定改到声明该静态的类对象。
static std::shared_ptr<Object> staticVarWriteTarget(const std::shared_ptr<Object>& o,
                                                    const std::string& name) {
    if (!o || o->kind == ObjKind::Class) return o;      // 类对象本身即静态存储，不动
    if (o->props.count(name) || o->slots.count(name)) return o;   // 实例已持有该属性
    for (auto c = o->cls; c; c = c->superClass)          // 实例成员（方法/getter/实例 slot）
        for (const auto& m : c->instanceMembers) if (m.name == name) return o;
    for (auto c = o->cls; c; c = c->superClass)          // 静态变量 → 声明类类对象
        for (const auto& m : c->staticMembers)
            if (m.name == name)
                return (c->classObject) ? c->classObject : o;
    return o;                                            // 纯动态属性，保持实例
}

// ---------- Vm ----------
Vm::Vm(const abc::AbcFile& abc, Movie& movie) : abc_(abc), movie_(movie) {}

std::shared_ptr<Object> Vm::newObject(ObjKind kind, const std::string& cls) {
    auto o = std::make_shared<Object>();
    o->kind = kind;
    o->className = cls;
    // LoaderInfo 实例必须挂在原生 LoaderInfo 类链上（继承 EventDispatcher），
    // 否则 addEventListener/dispatchEvent 找不到，preloader 收不到 progress/complete。
    if (cls == "LoaderInfo") {
        auto p = globals_->props.find("LoaderInfo");
        if (p != globals_->props.end() && p->second.kind == VKind::Object && p->second.obj)
            o->cls = p->second.obj->classDef;
    }
    if (kind == ObjKind::DisplayObject || kind == ObjKind::DisplayObjectContainer ||
        kind == ObjKind::InteractiveObject || kind == ObjKind::Sprite || kind == ObjKind::MovieClip ||
        kind == ObjKind::Stage || kind == ObjKind::TextField || kind == ObjKind::Bitmap ||
        kind == ObjKind::Shape || kind == ObjKind::Loader) {
        // 时间轴实例化 SymbolClass 类时预先准备好的显示对象（含 characterId），
        // 这样构造函数一进来就能看到自己的时间轴子实例。
        auto d = pendingDisplay_ ? pendingDisplay_ : std::make_shared<DisplayObject>();
        pendingDisplay_.reset();
        d->kind = kind;
        d->owner = o;
        o->display = d;
    }
    objects_.push_back(o);
    return o;
}

// AS3 类实例的显示类型：沿父类链寻找原生显示基类（AS3 类本身都是 Generic）。
static ObjKind displayKindOfClass(const std::shared_ptr<ClassDef>& cd) {
    for (auto c = cd; c; c = c->superClass) {
        const std::string& n = c->name;
        if (n == "MovieClip" || n == "flash.display.MovieClip") return ObjKind::MovieClip;
        if (n == "Sprite" || n == "flash.display.Sprite") return ObjKind::Sprite;
        if (n == "TextField" || n == "flash.text.TextField") return ObjKind::TextField;
        if (n == "Bitmap" || n == "flash.display.Bitmap") return ObjKind::Bitmap;
        if (n == "Shape" || n == "flash.display.Shape") return ObjKind::Shape;
        if (n == "Loader" || n == "flash.display.Loader") return ObjKind::Loader;
        if (n == "Stage" || n == "flash.display.Stage") return ObjKind::Stage;
    }
    return ObjKind::Generic;
}

// 按类对象创建实例并执行构造函数（construct / constructprop 共用）。
Value Vm::constructObject(const Value& cls, const std::vector<Value>& cargs) {
    ObjKind ok = ObjKind::Generic;
    std::string cname;
    auto cd = std::shared_ptr<ClassDef>();
    bool hasDef = false;
    if (cls.kind == VKind::Object && cls.obj) {
        auto* c0 = cls.obj.get();
        cname = c0->className;
        if (c0->classDef) {
            // 原生类
            cd = c0->classDef;
            hasDef = true;
            if (cname == "Array" || cname == "flash.utils.Array" || cname == "Vector") ok = ObjKind::Array;
            else if (cname == "String") ok = ObjKind::String;
            else if (cname == "Sprite" || cname == "flash.display.Sprite") ok = ObjKind::Sprite;
            else if (cname == "MovieClip" || cname == "flash.display.MovieClip") ok = ObjKind::MovieClip;
            else if (cname == "TextField") ok = ObjKind::TextField;
            else if (cname == "BitmapData") ok = ObjKind::BitmapData;
            else if (cname == "Bitmap") ok = ObjKind::Bitmap;
            else if (cname == "Timer") ok = ObjKind::Timer;
            // AS3 类：按继承链判断是否为显示对象（否则 MovieClip 子类拿不到 timeline，
            // 嵌套动画与 addFrameScript 都不会推进）
            else if (c0->instanceIndex >= 0) ok = displayKindOfClass(cd);
        } else if (c0->instanceIndex >= 0 && c0->instanceIndex < static_cast<int>(abc_.instances.size())) {
            cd = buildClass(c0->instanceIndex);
            ok = displayKindOfClass(cd);
        }
    }
    auto inst = newObject(ok, cname);
    inst->cls = cd;
    // SymbolClass 关联的精灵类：脚本 `new dayMc()` 得到的实例同样带
    // 符号的 characterId，才能建出该符号的时间轴内容（否则
    // day.txt 之类子实例永远是 undefined）。
    if (inst->display && inst->display->characterId == 0 && !cname.empty()) {
        for (const auto& kv : classByCid_) {
            const std::string& cn = kv.second;
            const bool same = cn == cname ||
                              (cn.size() > cname.size() && cn.compare(cn.size() - cname.size(), cname.size(), cname) == 0 &&
                               cn[cn.size() - cname.size() - 1] == '.');
            if (same) { inst->display->characterId = kv.first; break; }
        }
    }
    // 实例 slot 与按名属性统一存储：编译期 this.field 用 setslot(按 id)，跨类访问用
    // getproperty(按名)。构造时建立 slotId→名字 映射并初始化 slots[name]，
    // 使两种读写路径落在同一存储上（否则如 gameProgressBar 写入后按名读恒为 undefined）。
    if (cd) {
        for (auto c = cd; c; c = c->superClass)
            for (const auto& m : c->instanceMembers) {
                if ((m.kind != Member::Slot && m.kind != Member::Const) || m.slotId < 0) continue;
                std::string key = "$slot_" + std::to_string(m.slotId);
                if (!inst->props.count(key)) inst->props[key] = Value::str(m.name);
                if (!inst->slots.count(m.name)) inst->slots[m.name] = m.defaultValue;
            }
    }
    if (cd && hasDef) ensureClassInit(cd, cls.obj);   // 惰性静态初始化（依赖类此时均已定义）
    if (cd && cd->ctor) cd->ctor(inst, cargs);   // 原生类构造（Event/MouseEvent...）
    if (ok == ObjKind::Array) {
        // new Array(...) 的 Flash 语义：单参数且为数字表示长度，否则按元素列表填充。
        // 原实现忽略构造参数，new Array(name, frame) 会得到空数组，导致换装关 SHOW 后
        // Show[name] 解析不到目标影片剪辑、gotoAndStop 永不执行（衣服持续循环）。
        bool singleLen = cargs.size() == 1 &&
                         (cargs[0].kind == VKind::Number || cargs[0].kind == VKind::Int ||
                          cargs[0].kind == VKind::UInt);
        if (singleLen) {
            inst->props["$length"] = Value::intg(cargs[0].toInt());
        } else {
            for (size_t k = 0; k < cargs.size(); ++k) inst->props[std::to_string(k)] = cargs[k];
            inst->props["$length"] = Value::intg(static_cast<int32_t>(cargs.size()));
        }
    }
    // SymbolClass 关联
    auto sc = movie_.symbolClasses.find(cname);
    if (sc == movie_.symbolClasses.end()) {
        size_t p = cname.rfind('.');
        if (p != std::string::npos) sc = movie_.symbolClasses.find(cname.substr(p + 1));
    }
    if (sc != movie_.symbolClasses.end()) {
        if (inst->display) inst->display->characterId = sc->second;
        // 嵌入式声音类（BgMusic / DianJi / Do ...）：实例没有 display，角色 id 就是
        // DefineSound，直接记到实例上，Sound.play 时不必再靠类名字符串反查。
        else if (movie_.sounds.find(sc->second) != movie_.sounds.end())
            inst->props["$soundId"] = Value::intg(sc->second);
        // DefineBinaryData 导出的类（`[Embed]`/SymbolClass 资产）：实例本身就是
        // 一个 ByteArray，内容为该角色的二进制负载。此前 `new AssetClass()`
        // 得到空 ByteArray，读取资源恒为 0 字节。
        else {
            auto bit = movie_.characters.find(sc->second);
            if (bit != movie_.characters.end() && bit->second &&
                bit->second->kind == Character::Kind::Binary && bit->second->binary)
                inst->bytes = std::make_shared<std::vector<std::uint8_t>>(*bit->second->binary);
        }
    }
    // 执行实例构造函数
    if (cls.kind == VKind::Object && cls.obj && cls.obj->instanceIndex >= 0 &&
        cls.obj->instanceIndex < static_cast<int>(abc_.instances.size())) {
        uint32_t init = abc_.instances[cls.obj->instanceIndex].iinit;
        if (init < abc_.methods.size()) {
            int bi = abc_.methods[init].bodyIndex;
            if (std::getenv("SWF_DIC_DBG") &&
                (cname == "gs.TweenMax" || cname == "TweenMax" || cname == "gs.TweenLite" || cname == "TweenLite"))
                std::fprintf(stderr, "[ctor] %s iinit mi=%u bi=%d cargs=%zu\n",
                             cname.c_str(), init, bi, cargs.size());
            if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                exec(abc_.methodBodies[bi], cargs, inst);
        }
    }
    return Value::object(inst);
}

std::string Vm::multinameName(uint32_t index) const {
    const abc::Multiname* m = abc_.mn(index);
    return m ? abc_.str(m->name) : std::string();
}

std::string Vm::qualifiedName(uint32_t index) const {
    const abc::Multiname* m = abc_.mn(index);
    if (!m) return "";
    std::string nm = abc_.str(m->name);
    std::string ns;
    if (m->ns < abc_.namespaces.size()) ns = abc_.str(abc_.namespaces[m->ns].name);
    return ns.empty() ? nm : (ns + "." + nm);
}

// Slot/Const trait 的默认值：vindex 指向对应常量池，vkind 指定池种类。
// vkind 使用 ABC 常量池的类型标记：0x03=Int、0x04=UInt、0x06=Double、0x01=UTF8。
static Value traitDefaultValue(const abc::AbcFile& abc, const abc::Traits& t) {
    if (t.functionName == 0) return Value::undefined();   // 无默认值
    switch (t.vkind) {
        case 0x03: if (t.functionName < abc.ints.size()) return Value::intg(abc.ints[t.functionName]); break;
        case 0x04: if (t.functionName < abc.uints.size()) return Value::uintv(abc.uints[t.functionName]); break;
        case 0x06: if (t.functionName < abc.doubles.size()) return Value::num(abc.doubles[t.functionName]); break;
        case 0x01: if (t.functionName < abc.strings.size()) return Value::str(abc.strings[t.functionName]); break;
        // 布尔/null/undefined 字面量默认值（如 `private var m_isRunning:Boolean = true`）。
        // 之前一律落成 undefined：游戏里音乐开关字段初值 true 丢失，MusicButton 判定
        // isRunning 为假 → 按钮停在"关闭"帧，且 setter 按 falsy 分支把音量设成 0。
        case 0x0A: return Value::boolean(false);
        case 0x0B: return Value::boolean(true);
        case 0x0C: return Value::nullv();
        case 0x0D: return Value::undefined();
        default: break;
    }
    return Value::undefined();
}

// ---- 类构建 ----
void Vm::collectTraits(const std::vector<abc::Traits>& src, std::vector<Member>& out, bool isStatic) {
    for (const auto& t : src) {
        Member m;
        m.isStatic = isStatic;
        m.name = multinameName(t.name);
        m.slotId = static_cast<int>(t.slotId);
        m.methodIndex = t.functionName;
        m.defaultValue = traitDefaultValue(abc_, t);
        switch (t.kind) {
            case 0x00: m.kind = Member::Slot;  break;                 // Slot
            case 0x06: m.kind = Member::Const; break;                 // Const
            case 0x01: m.kind = Member::Method; break;                // Method
            case 0x02: m.kind = Member::Getter; break;                // Getter
            case 0x03: m.kind = Member::Setter; break;                // Setter
            case 0x04: m.kind = Member::ClassMember; break;           // Class
            case 0x05: m.kind = Member::Method; break;                // Function
            default:   m.kind = Member::Slot;  break;
        }
        out.push_back(m);
    }
}

std::shared_ptr<ClassDef> Vm::buildClass(int instanceIndex) {
    auto it = classCache_.find(instanceIndex);
    if (it != classCache_.end()) return it->second;

    auto cd = std::make_shared<ClassDef>();
    cd->instanceIndex = instanceIndex;
    classCache_[instanceIndex] = cd;   // 先放入，避免递归构造死循环

    if (instanceIndex < 0 || instanceIndex >= static_cast<int>(abc_.instances.size())) return cd;
    const auto& inst = abc_.instances[instanceIndex];
    cd->name = qualifiedName(inst.name);
    cd->superInstanceIndex = static_cast<int>(inst.superClass);
    for (uint32_t iface : inst.interfaces) {
        std::string nm = qualifiedName(iface);
        if (!nm.empty()) cd->interfaceNames.push_back(nm);
    }

    // 父类
    if (inst.superClass > 0 && inst.superClass < abc_.multinames.size()) {
        // 通过 multiname 名找到对应 instance
        std::string supName = qualifiedName(inst.superClass);
        for (std::size_t k = 0; k < abc_.instances.size(); ++k) {
            if (qualifiedName(abc_.instances[k].name) == supName && static_cast<int>(k) != instanceIndex) {
                cd->superClass = buildClass(static_cast<int>(k));
                break;
            }
        }
        // 父类不在 ABC 中时（Sprite / MovieClip / EventDispatcher 等原生类），
        // 链接到原生 ClassDef。否则 getProperty/callMethod 的父类链在原生基类处中断，
        // addChild / addEventListener / gotoAndPlay 等继承成员全部找不到（游戏逻辑无法执行）。
        // ABC 里父类名是限定名（flash.display.MovieClip），而原生类以短名注册，
        // 限定名查不到时必须按短名回退——否则继承链断在第一个用户类上，
        // 原生 getter（如 loaderInfo）对全部 fla 子类不可见。
        if (!cd->superClass) {
            auto np = globals_->props.find(supName);
            if (np == globals_->props.end() || np->second.kind != VKind::Object || !np->second.obj) {
                size_t dot = supName.rfind('.');
                if (dot != std::string::npos)
                    np = globals_->props.find(supName.substr(dot + 1));
            }
            if (np != globals_->props.end() && np->second.kind == VKind::Object && np->second.obj &&
                np->second.obj->classDef) {
                cd->superClass = np->second.obj->classDef;
            }
        }
    }

    collectTraits(inst.traits, cd->instanceMembers, false);
    if (instanceIndex < static_cast<int>(abc_.classes.size())) {
        collectTraits(abc_.classes[instanceIndex].traits, cd->staticMembers, true);
        cd->cinitMethod = abc_.classes[instanceIndex].cinit;
    }
    const char* clsFilter = std::getenv("SWF_AS_CLASS");
    if ((std::getenv("SWF_AS_DEBUG") &&
        (cd->name.find("FrameUtils") != std::string::npos || cd->name.find("MusicController") != std::string::npos ||
         cd->name.find("HandlerAction") != std::string::npos || cd->name.find("EventListener") != std::string::npos ||
         cd->name.find("MouseManager") != std::string::npos || cd->name.find("GameMainController") != std::string::npos ||
         cd->name.find("preloading") != std::string::npos || cd->name.find("Service") != std::string::npos ||
         cd->name == "com.wisp.webgame.API" || cd->name == "GameMain")) ||
        (clsFilter && cd->name.find(clsFilter) != std::string::npos)) {
        std::fprintf(stderr, "[as] class %s static=%zu idx=%d super=%d superName=%s co=%p cd=%p\n",
                     cd->name.c_str(), cd->staticMembers.size(), instanceIndex, cd->superInstanceIndex,
                     cd->superClass ? cd->superClass->name.c_str() : "-",
                     (void*)cd->classObject.get(), (void*)cd.get());
        for (const auto& m : cd->staticMembers)
            std::fprintf(stderr, "   static %s kind=%d mi=%u body=%d mname=%s\n", m.name.c_str(), m.kind, m.methodIndex,
                         (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].bodyIndex : -1,
                         (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].name.c_str() : "?");
        for (const auto& m : cd->instanceMembers)
            std::fprintf(stderr, "   inst %s kind=%d mi=%u mname=%s\n", m.name.c_str(), m.kind, m.methodIndex,
                         (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].name.c_str() : "?");
    }
    return cd;
}

// ---- 类静态初始化 ----
void Vm::ensureClassInit(std::shared_ptr<ClassDef> cd, std::shared_ptr<Object> classObj) {
    if (!cd || cd->cinitDone) return;
    cd->cinitDone = true;                       // 先标记，避免递归
    if (!classObj) classObj = cd->classObject;
    if (cd->superClass) ensureClassInit(cd->superClass, cd->superClass->classObject);
    if (cd->cinitMethod < abc_.methods.size()) {
        int bi = abc_.methods[cd->cinitMethod].bodyIndex;
        if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
            exec(abc_.methodBodies[bi], {}, classObj);
    }
    if (std::getenv("SWF_BM_DBG") && cd->name.find("MapData") != std::string::npos) {
        std::fprintf(stderr, "[bm] cinit %s done co=%p props=%zu staticslot=%d\n",
                     cd->name.c_str(), (void*)classObj.get(),
                     classObj ? classObj->props.size() : 0,
                     classObj ? (int)classObj->props.count("BigMap_static") : -1);
        if (classObj) for (const char* k : {"boxW", "boxH", "bigMap_width", "bigMap_height",
                                            "view_totalW", "view_totalH", "centerX", "centerY"}) {
            auto it2 = classObj->props.find(k);
            std::fprintf(stderr, "[bm]   %s=%s\n", k, it2 == classObj->props.end() ? "<none>" : it2->second.toString().c_str());
        }
    }
}

// ---- 属性访问（含类成员链与 getter/setter）----
Value Vm::getProperty(std::shared_ptr<Object> obj, const std::string& name) {
    return getPropertyImpl(obj, name);
}
Value Vm::getPropertyImpl(std::shared_ptr<Object> obj, const std::string& name) {
    if (!obj) return Value::undefined();
    if (std::getenv("SWF_BM_DBG") && name.find("BigMap") != std::string::npos) {
        std::fprintf(stderr, "[bm] get %s on %s kind=%d has=%d\n", name.c_str(), obj->className.c_str(),
                     (int)obj->kind, (int)obj->props.count(name));
        for (auto c = obj->classDef; c; c = c->superClass) {
            bool hasStatic = false;
            for (const auto& m : c->staticMembers) if (m.name == name) hasStatic = true;
            std::fprintf(stderr, "[bm]   chain %s hasStatic=%d co=%d\n", c->name.c_str(),
                         (int)hasStatic, (int)(bool)c->classObject);
        }
    }
    // 类对象首次使用时才执行静态初始化（保证依赖的其他类已定义）
    if (obj->kind == ObjKind::Class && obj->classDef) ensureClassInit(obj->classDef, obj);
    // 1) 动态属性
    auto dp = obj->props.find(name);
    if (dp != obj->props.end()) {
        if (std::getenv("SWF_AS_DEBUG") && name == "name" && obj->props.count("frame")) {
            static int c = 0;
            if (c < 20) { ++c; std::fprintf(stderr, "[lbl-name] v=%s\n", dp->second.toString().c_str()); }
        }
        return dp->second;
    }
    // 2) slot
    auto sp = obj->slots.find(name);
    if (sp != obj->slots.end()) {
        // Flash 为文档类的每个时间轴实例自动生成同名实例 slot（如 pp1/pp2/pp3），
        // 由播放器在实例化时自动绑定。本引擎未预绑定：slot 值为 undefined 且显示树
        // 中存在同名具名子实例时，跳过 slot 交给下面 2.5 的具名子实例解析。
        bool bindChild = false;
        if (sp->second.isUndefined() && obj->display) {
            // Flash 中时间轴具名子实例在构造函数运行前就已存在；本引擎若尚未建帧，
            // 这里先补建首帧，再判断是否有同名子实例。否则类里声明了同名 slot
            // （如日历 SimpleCanlendar.dateMc/monMc）时，slot 的 undefined 会让
            // 访问提前返回，永远拿不到时间轴子实例。
            if (obj->display->characterId != 0 && !obj->display->timelineBuilt)
                ensureFirstFrameBuilt(obj->display);
            for (auto& c : obj->display->children)
                if (c && c->name == name) { bindChild = true; break; }
        }
        if (!bindChild) return sp->second;
    }
    // 2.1) 时间轴实例名：由 applyTimelineFrame 写入 display->name，未同步到动态属性，
    //      而 AS3 代码常用 clip.name（如 int(name.charAt(2))）区分同名元件实例。
    if (obj->display && name == "name") return Value::str(obj->display->name);
    // 2.5) 时间轴具名子实例（AS3 中 clip.instanceName 即属性访问）。
    //      统一走 objectForDisplay：它会把新建的包装回写 d->owner，保证同一显示对象
    //      只有一个 AS3 实例。否则帧脚本对 clip["gensui"] 注册的监听会在事件派发时
    //      落到另一个包装对象上而丢失（道具拖拽链失效）。
    if (obj->display) {
        // 具名子实例按需补建首帧：构造函数在 Flash 里能直接拿到 this.xxx，
        // 本引擎若尚未建帧就会得到 undefined（日历 dateMc、答题卡的 leftBt 监听器）。
        if (obj->display->characterId != 0 && !obj->display->timelineBuilt)
            ensureFirstFrameBuilt(obj->display);
        for (auto& c : obj->display->children) {
            if (!c || c->name != name) continue;
            return Value::object(objectForDisplay(c));
        }
    }
    // 2.55) E4X：`xml.@attr` 取节点属性（takeRuntimeName 已为属性 multiname 补 '@'）。
    if (!name.empty() && name[0] == '@' && obj->props.count("$xmlAttrs")) {
        const std::string an = name.substr(1);
        auto at = obj->props.find("$xmlAttrs");
        if (at == obj->props.end() || at->second.kind != VKind::Object || !at->second.obj)
            return Value::undefined();
        auto av = at->second.obj->props.find(an);
        return av == at->second.obj->props.end() ? Value::undefined() : av->second;
    }
    // 2.6) E4X：XML 对象上未显式定义的点号属性解析为同名子元素；
    // 单个命中返回 XML 节点本身，多个命中返回 XMLList。
    if (obj->props.count("$xmlChildren") && !name.empty() && name[0] != '@' && name != "*") {
        int n = 0;
        const Value* ch = xmlChildValues(obj, n);
        if (ch && ch->obj) {
            std::vector<Value> hits;
            for (int i = 0; i < n; ++i) {
                auto it = ch->obj->props.find(std::to_string(i));
                if (it == ch->obj->props.end() || !it->second.obj) continue;
                auto nm = it->second.obj->props.find("$xmlName");
                if (nm != it->second.obj->props.end() && nm->second.toString() == name)
                    hits.push_back(it->second);
            }
            if (hits.size() == 1) return hits[0];
            if (hits.size() > 1) {
                auto l = newObject(ObjKind::Array, "XMLList");
                for (std::size_t k = 0; k < hits.size(); ++k) l->props[std::to_string(k)] = hits[k];
                l->props["$length"] = Value::intg(static_cast<int32_t>(hits.size()));
                return Value::object(l);
            }
        }
    }
    // 3) 类成员链（实例成员 -> 静态成员 -> 父类）
    // 类对象本身（gs.easing.Elastic、gs.TweenMax 等）只有 classDef、cls 为空：
    // 它的静态成员（如 Elastic.easeOut 的 getRatio 函数值）必须从 classDef 自身
    // 开始查，否则 Elastic.easeOut 解析成 undefined，TweenMax.to 的 ease 变量丢失，
    // 缓动退化为线性（换装悬停"弹不起来"）。
    const std::shared_ptr<ClassDef> chainHead =
        obj->cls ? obj->cls : (obj->kind == ObjKind::Class ? obj->classDef : nullptr);
    if (std::getenv("SWF_AS_DEBUG") && name == "easeOut" && chainHead &&
        (obj->kind == ObjKind::Class || (obj->cls && obj->cls->name.find("easing") != std::string::npos))) {
        static int ec4 = 0;
        if (ec4++ < 4) {
            FILE* out = stderr;
            if (const char* cf = std::getenv("SWF_EASEOUT_FILE")) out = std::fopen(cf, "a");
            std::fprintf(out, "[easeOut-chain] head=%s members:\n", chainHead->name.c_str());
            for (auto cc = chainHead; cc; cc = cc->superClass) {
                std::fprintf(out, "  --- class %s (cinit=%u cinitDone=%d)\n", cc->name.c_str(),
                             cc->cinitMethod, (int)cc->cinitDone);
                for (const auto& m : cc->staticMembers)
                    std::fprintf(out, "    static %s kind=%d mi=%u defval=%s\n", m.name.c_str(),
                                 (int)m.kind, m.methodIndex, m.defaultValue.toString().c_str());
                for (const auto& m : cc->instanceMembers)
                    if (m.kind == Member::Method || m.kind == Member::Getter)
                        std::fprintf(out, "    inst %s kind=%d mi=%u\n", m.name.c_str(),
                                     (int)m.kind, m.methodIndex);
            }
            if (out != stderr) std::fclose(out);
        }
    }
    for (auto c = chainHead; c; c = c->superClass) {
        for (const auto& m : c->instanceMembers) {
            if (m.name != name) continue;
            if (m.kind == Member::Getter) {
                if (m.native) return m.native(obj, {});
                // ABC getter：执行 getter 方法体并返回其结果
                if (m.methodIndex < abc_.methods.size()) {
                    int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size())) {
                        Value r = exec(abc_.methodBodies[bi], {}, obj);
                        if (std::getenv("SWF_AS_DEBUG"))
                            std::fprintf(stderr, "[as] GET %s mi=%u body=%d -> %s\n", name.c_str(),
                                         m.methodIndex, bi, r.toString().c_str());
                        return r;
                    }
                } else if (std::getenv("SWF_AS_DEBUG")) {
                    std::fprintf(stderr, "[as] GET %s mi=%u OUT-OF-RANGE methods=%zu\n",
                                 name.c_str(), m.methodIndex, abc_.methods.size());
                }
                return Value::undefined();
            }
            if (m.kind == Member::Method) {
                auto fn = newObject(ObjKind::Function, name);
                if (m.native) fn->props["$native"] = Value::str(name);   // 原生方法（含继承）
                else fn->props["$method"] = Value::uintv(m.methodIndex);
                fn->props["$this"] = Value::object(obj);
                // AVM2：实例方法的 scope 向量同样含声明类静态作用域（方法体可 getlex
                // 类静态）。与静态分支同理，把声明类类对象作为捕获作用域最外层。
                if (c->classObject) fn->scope.push_back(c->classObject);
                return Value::object(fn);
            }
            if (m.kind == Member::Slot || m.kind == Member::Const) return m.defaultValue;
            if (m.defaultValue.kind != VKind::Undefined) return m.defaultValue;
        }
        for (const auto& m : c->staticMembers) {
            if (m.name != name) continue;
            // 静态 var 的运行时存储：值存在声明类的规范类对象（ClassDef::classObject）
            // 的 props 里，而不是 trait 默认值上。cinit 里 `timingSprite = new Sprite()`
            // 经 findproperty+setproperty 写进类对象 props；之后从子类实例（this=
            // new TweenMax()，cls 链含 TweenLite）getlex timingSprite 时，必须回到
            // 声明类的类对象取当前值——只返回 trait 的 defaultValue（静态 var 的
            // undefined）会丢值，Ticker 注册整段落空（换装悬停无动画）。
            if (m.kind == Member::Slot || m.kind == Member::Const) {
                if (c->classObject) {
                    auto it = c->classObject->props.find(name);
                    if (it != c->classObject->props.end()) return it->second;
                }
                return m.defaultValue;
            }
            if (m.kind == Member::Getter) {
                if (m.native) return m.native(obj, {});
                if (m.methodIndex < abc_.methods.size()) {
                    int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                        return exec(abc_.methodBodies[bi], {}, obj);
                }
                return Value::undefined();
            }
            if (m.kind == Member::Method && m.native) {
                auto fn = newObject(ObjKind::Function, name);
                fn->props["$native"] = Value::str(name);
                fn->props["$this"] = Value::object(obj);
                return Value::object(fn);
            }
            if (m.defaultValue.kind != VKind::Undefined) return m.defaultValue;   // 静态常量
            if (m.kind == Member::Method) {
                auto fn = newObject(ObjKind::Function, name);
                fn->props["$method"] = Value::uintv(m.methodIndex);
                fn->props["$this"] = Value::object(obj);
                // AVM2：类方法（含静态）的 method_info.scope 向量包含声明类的静态作用域，
                // 方法体 getlex 类静态（如 gs.easing.Elastic._2PI）走它，与 this 指向谁
                // 无关（callproperty 调 this.ease(t) 时 this=补间实例，不是类对象）。
                // 本引擎不解析 scope 向量，把声明类类对象作为捕获作用域最外层，由
                // Vm::exec 放进作用域链尾（activation 之后、globals 之前）。缺了它
                // _2PI 解析成 undefined → Elastic 正弦项恒 0 → ease 恒返回 1（换装
                // 悬停曲线瞬间到位、无弹性振荡）。
                if (c->classObject) fn->scope.push_back(c->classObject);
                return Value::object(fn);
            }
        }
    }
    // 4) 原生类（显示对象等的原生成员）
    if (obj->classDef) {
        for (const auto& m : obj->classDef->instanceMembers)
            if (m.name == name && m.native) {
                if (m.kind == Member::Getter) return m.native(obj, {});
                auto fn = newObject(ObjKind::Function, name);
                fn->props["$native"] = Value::str(name);
                fn->props["$this"] = Value::object(obj);
                return Value::object(fn);
            }
        for (const auto& m : obj->classDef->staticMembers)
            if (m.name == name) {
                if (m.kind == Member::Getter && m.native) return m.native(obj, {});
                if (m.kind == Member::Method && m.native) {
                    auto fn = newObject(ObjKind::Function, name);
                    fn->props["$native"] = Value::str(name);
                    fn->props["$this"] = Value::object(obj);
                    return Value::object(fn);
                }
                if (m.defaultValue.kind != VKind::Undefined) return m.defaultValue;
            }
    }
    return Value::undefined();
}

// 找出当前方法体声明的类（按 methodIndex 在实例成员链上匹配），返回其父类。
std::shared_ptr<ClassDef> Vm::superStartFor(const std::shared_ptr<Object>& obj,
                                            uint32_t methodIndex) const {
    if (!obj) return nullptr;
    // 构造器（iinit）不是 instance trait，需按 instance_info.iinit 反查声明类；
    // 否则 constructsuper 在父类构造器里再次使用接收者类，形成无限自递归
    // （ADVERTISING -> textShow -> textShow ...）。
    if (methodIndex < abc_.methods.size()) {
        for (std::size_t i = 0; i < abc_.instances.size(); ++i) {
            if (abc_.instances[i].iinit != methodIndex) continue;
            auto it = classCache_.find(static_cast<int>(i));
            std::shared_ptr<ClassDef> cd = it != classCache_.end() ? it->second
                                                                  : const_cast<Vm*>(this)->buildClass(static_cast<int>(i));
            return cd ? cd->superClass : nullptr;
        }
    }
    for (auto c = obj->cls; c; c = c->superClass) {
        for (const auto& m : c->instanceMembers) {
            if (m.methodIndex != methodIndex) continue;
            if (m.kind == Member::Method || m.kind == Member::Getter || m.kind == Member::Setter)
                return c->superClass;
        }
    }
    return obj->cls ? obj->cls->superClass : nullptr;
}

Value Vm::getSuperProperty(const std::shared_ptr<Object>& obj, const std::string& name,
                           uint32_t methodIndex) {
    if (!obj) return Value::undefined();
    for (auto c = superStartFor(obj, methodIndex); c; c = c->superClass) {
        for (const auto& m : c->instanceMembers) {
            if (m.name != name) continue;
            if (m.kind == Member::Getter) {
                if (m.native) return m.native(obj, {});
                if (m.methodIndex < abc_.methods.size()) {
                    const int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                        return exec(abc_.methodBodies[bi], {}, obj);
                }
                return Value::undefined();
            }
            if (m.kind == Member::Method) {
                auto fn = newObject(ObjKind::Function, name);
                if (m.native) fn->props["$native"] = Value::str(name);
                else fn->props["$method"] = Value::uintv(m.methodIndex);
                fn->props["$this"] = Value::object(obj);
                if (c->classObject) fn->scope.push_back(c->classObject);
                return Value::object(fn);
            }
            if (m.kind == Member::Slot || m.kind == Member::Const) {
                auto sp = obj->slots.find(name);
                if (sp != obj->slots.end()) return sp->second;
                auto pp = obj->props.find(name);
                if (pp != obj->props.end()) return pp->second;
                return m.defaultValue;
            }
            if (m.defaultValue.kind != VKind::Undefined) return m.defaultValue;
        }
        for (const auto& m : c->staticMembers) {
            if (m.name != name) continue;
            if (m.kind == Member::Getter) {
                if (m.native) return m.native(obj, {});
                if (m.methodIndex < abc_.methods.size()) {
                    const int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                        return exec(abc_.methodBodies[bi], {}, obj);
                }
            }
            if (m.kind == Member::Method && m.native) {
                auto fn = newObject(ObjKind::Function, name);
                fn->props["$native"] = Value::str(name);
                fn->props["$this"] = Value::object(obj);
                return Value::object(fn);
            }
        }
    }
    // 基类内置显示属性（原生类未在 cls 链上时兜底）。
    if (obj->display) {
        if (name == "x") return Value::num(obj->display->x);
        if (name == "y") return Value::num(obj->display->y);
        if (name == "scaleX") return Value::num(obj->display->scaleX);
        if (name == "scaleY") return Value::num(obj->display->scaleY);
        if (name == "rotation") return Value::num(obj->display->rotation);
        if (name == "alpha") return Value::num(obj->display->alpha);
        if (name == "visible") return Value::boolean(obj->display->visible);
    }
    return Value::undefined();
}

void Vm::setSuperProperty(const std::shared_ptr<Object>& obj, const std::string& name,
                          const Value& v, uint32_t methodIndex) {
    if (!obj) return;
    for (auto c = superStartFor(obj, methodIndex); c; c = c->superClass) {
        for (const auto& m : c->instanceMembers) {
            if (m.name != name || m.kind != Member::Setter) continue;
            if (m.native) { m.native(obj, {v}); return; }
            if (m.methodIndex < abc_.methods.size()) {
                const int bi = abc_.methods[m.methodIndex].bodyIndex;
                if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                    exec(abc_.methodBodies[bi], {v}, obj);
            }
            return;
        }
        for (const auto& m : c->instanceMembers) {
            if (m.name != name) continue;
            if (m.kind == Member::Slot || m.kind == Member::Const) {
                obj->slots[name] = v;
                return;
            }
        }
    }
    if (obj->display) {
        if (name == "x") { obj->display->x = v.toNumber(); return; }
        if (name == "y") { obj->display->y = v.toNumber(); return; }
        if (name == "scaleX") { obj->display->scaleX = v.toNumber(); obj->display->hasFull = false; return; }
        if (name == "scaleY") { obj->display->scaleY = v.toNumber(); obj->display->hasFull = false; return; }
        if (name == "rotation") { obj->display->rotation = v.toNumber(); obj->display->hasFull = false; return; }
        if (name == "alpha") { obj->display->alpha = v.toNumber(); return; }
        if (name == "visible") { obj->display->visible = v.toBool(); return; }
    }
}

Value Vm::callSuperMethod(const std::shared_ptr<Object>& obj, const std::string& name,
                          const std::vector<Value>& args, uint32_t methodIndex) {
    if (!obj) return Value::undefined();
    for (auto c = superStartFor(obj, methodIndex); c; c = c->superClass) {
        for (const auto& m : c->instanceMembers) {
            if (m.name != name) continue;
            if (m.kind != Member::Method && m.kind != Member::Getter) continue;
            if (m.native) return m.native(obj, args);
            if (m.methodIndex < abc_.methods.size()) {
                const int bi = abc_.methods[m.methodIndex].bodyIndex;
                if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                    return exec(abc_.methodBodies[bi], args, obj);
            }
            return Value::undefined();
        }
    }
    return Value::undefined();
}

// 把 AS3 flash.text.TextFormat 上的格式应用到运行时 TextField 的排版状态。
// TextFormat 是动态对象：属性可能来自构造函数实参（见 TextFormat 的 ctor），
// 也可能逐个赋值；Flash 语义是只覆盖格式对象中非 null 的字段，其余保持原值。
static void applyTextFormatToDisplay(DisplayObject& d, const std::shared_ptr<Object>& fmt) {
    if (!fmt) return;
    d.textFormatSet = true;
    auto get = [&fmt](const char* k) -> const Value* {
        auto it = fmt->props.find(k);
        return (it == fmt->props.end() || it->second.isNullOrUndef()) ? nullptr : &it->second;
    };
    if (const Value* c = get("color"))
        d.textColor = 0xFF000000u | (static_cast<std::uint32_t>(c->toUInt()) & 0xFFFFFFu);
    if (const Value* s = get("size")) {
        const int sz = s->toInt();
        if (sz > 0) d.textSize = sz;
    }
    if (const Value* f = get("font")) {
        const std::string fn = f->toString();
        if (!fn.empty()) d.textFont = fn;
    }
    if (const Value* b = get("bold")) d.textBold = b->toBool();
    if (const Value* i = get("italic")) d.textItalic = i->toBool();
    if (const Value* a = get("align")) {
        const std::string s = a->toString();
        if (s == "right") d.textAlign = 1;
        else if (s == "center") d.textAlign = 2;
        else if (s == "justify") d.textAlign = 3;
        else if (s == "left") d.textAlign = 0;
    }
    if (const Value* m = get("leftMargin")) d.textLeftMargin = m->toNumber();
    if (const Value* m = get("rightMargin")) d.textRightMargin = m->toNumber();
}

void Vm::setProperty(std::shared_ptr<Object> obj, const std::string& name, const Value& v) {
    if (!obj) return;
    if (std::getenv("SWF_BM_DBG") && name.find("BigMap") != std::string::npos) {
        std::fprintf(stderr, "[bm] set %s=%s on %s kind=%d mi=%u mname=%s\n", name.c_str(), v.toString().c_str(),
                     obj->className.c_str(), (int)obj->kind, g_dbgCurMi,
                     (g_dbgCurMi < abc_.methods.size()) ? abc_.methods[g_dbgCurMi].name.c_str() : "?");
        for (auto c = obj->classDef; c; c = c->superClass)
            std::fprintf(stderr, "[bm]   setchain %s\n", c->name.c_str());
    }
    // applicationDomain.domainMemory = ByteArray：Alchemy 的 li*/si*/lf*/sf*
    // 直接读写这个 ByteArray 的字节缓冲，两者必须共享同一块存储。
    if (name == "domainMemory" && v.kind == VKind::Object && v.obj) {
        if (!v.obj->bytes) v.obj->bytes = std::make_shared<std::vector<std::uint8_t>>();
        domainMemoryData_ = v.obj->bytes;
    }
    // 类对象首次使用时执行静态初始化（与读取/调用一致；否则 cinit 会覆盖先写入的静态字段）
    if (obj->kind == ObjKind::Class && obj->classDef) ensureClassInit(obj->classDef, obj);
    // setter 优先
    for (auto c = obj->cls; c; c = c->superClass) {
        for (const auto& m : c->instanceMembers)
            if (m.name == name && m.kind == Member::Setter) {
                if (m.native) { m.native(obj, {v}); return; }
                if (m.methodIndex < abc_.methods.size()) {
                    int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                        exec(abc_.methodBodies[bi], {v}, obj);
                    return;
                }
            }
    }
    // 显示对象内建属性同步
    if (obj->display) {
        // 脚本写入几何属性：标记为由脚本接管，静止的时间轴放置记录不再每帧覆盖。
        if (name == "x" || name == "y" || name == "scaleX" || name == "scaleY" ||
            name == "rotation" || name == "alpha")
            obj->display->scriptTransform = true;
        if (name == "x") { obj->display->x = v.toNumber(); obj->props[name] = v; return; }
        if (name == "y") { obj->display->y = v.toNumber(); obj->props[name] = v; return; }
        if (name == "scaleX") {
            if (std::getenv("SWF_SCALE_DBG"))
                std::fprintf(stderr, "[scale] %s scaleX=%.4f\n", obj->display->name.c_str(), v.toNumber());
            obj->display->scaleX = v.toNumber(); obj->display->hasFull = false; obj->props[name] = v; return; }
        if (name == "scaleY") { obj->display->scaleY = v.toNumber(); obj->display->hasFull = false; obj->props[name] = v; return; }
        if (name == "rotation") { obj->display->rotation = v.toNumber(); obj->display->hasFull = false; obj->props[name] = v; return; }
        if (name == "alpha") {
            obj->display->alpha = v.toNumber(); obj->props[name] = v;
            if (std::getenv("SWF_AS_DEBUG") && obj->display->name == "hit")
                std::fprintf(stderr, "[as] hit.alpha = %.4f\n", v.toNumber());
            return;
        }
        if (name == "visible") { obj->display->visible = v.toBool(); obj->props[name] = v; return; }
        // AS3 运行时遮罩：s1.mask = s2（渲染端按"遮罩渲染结果 alpha>0 二值裁剪"应用；
        // 赋值即生效，null/undefined 清除）。
        if (name == "mask") {
            obj->display->mask = (v.kind == VKind::Object && v.obj && v.obj->display)
                                     ? v.obj->display : nullptr;
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] %s.mask = %s%s\n", obj->display->name.c_str(),
                             obj->display->mask ? obj->display->mask->name.c_str() : "(null)",
                             obj->display->mask ? "" : " [cleared]");
            obj->props[name] = v; return;
        }
        // cacheAsBitmap：软件光栅器不做位图缓存，登记语义供调试观察
        // AS3 运行时滤镜：displayObject.filters = [new GlowFilter(...), ...]。
        // 翻译成渲染器的 Filter 列表（空数组 = 清除滤镜）。
        // 单位注意：AS3 的 blurX/blurY/distance 用**像素**，而本引擎 Filter 的内部
        // 约定是 **twips**（渲染端按 blurX/20 还原像素，见 Render.cpp applyFilters）。
        // 漏乘 20 会让 GlowFilter(…,10,10) 退化成 0.5 像素 —— 光晕几乎不可见，
        // 正是"加了 filter 却看不到效果"的典型成因。
        if (name == "filters") {
            auto flt = std::make_shared<std::vector<Filter>>();
            if (v.kind == VKind::Object && v.obj) {
                int n = 0;
                auto lp = v.obj->props.find("$length");
                if (lp != v.obj->props.end()) n = lp->second.toInt();
                for (int i = 0; i < n; ++i) {
                    auto ep = v.obj->props.find(std::to_string(i));
                    if (ep == v.obj->props.end() || !ep->second.obj) continue;
                    const auto& fo = *ep->second.obj;
                    auto at = [&fo](const char* k, double def) {
                        auto it = fo.props.find(k);
                        return (it != fo.props.end() && !it->second.isNullOrUndef())
                            ? it->second.toNumber() : def;
                    };
                    const std::string cn = fo.className;
                    Filter f;
                    double defColor = 0xFF0000;
                    if (cn == "GlowFilter") {
                        f.kind = FilterKind::Glow;
                    } else if (cn == "BlurFilter") {
                        f.kind = FilterKind::Blur;
                    } else if (cn == "DropShadowFilter") {
                        f.kind = FilterKind::DropShadow;
                        defColor = 0.0;                 // AS3 默认投影色为黑
                    } else if (cn == "ColorMatrixFilter") {
                        f.kind = FilterKind::ColorMatrix;
                    } else {
                        continue;                        // 未知滤镜：跳过而不是猜成 Glow
                    }
                    const unsigned col = static_cast<unsigned>(at("color", defColor));
                    const double al = at("alpha", 1.0);
                    const int a8 = al <= 0.0 ? 0 : (al >= 1.0 ? 255
                                                   : static_cast<int>(al * 255.0 + 0.5));
                    f.color = Color(static_cast<std::uint8_t>((col >> 16) & 0xFF),
                                    static_cast<std::uint8_t>((col >> 8) & 0xFF),
                                    static_cast<std::uint8_t>(col & 0xFF),
                                    static_cast<std::uint8_t>(a8));
                    f.blurX = static_cast<float>(at("blurX", 4.0) * 20.0);
                    f.blurY = static_cast<float>(at("blurY", 4.0) * 20.0);
                    f.strength = static_cast<float>(at("strength", 1.0));
                    f.distance = static_cast<float>(at("distance", 0.0) * 20.0);
                    f.angle = static_cast<float>(at("angle", 45.0));
                    f.inner = at("inner", 0) != 0;
                    f.knockout = at("knockout", 0) != 0;
                    const double q = at("quality", 1.0);
                    f.passes = q < 1.0 ? 1 : (q > 15.0 ? 15 : static_cast<int>(q + 0.5));
                    if (f.kind == FilterKind::ColorMatrix) {
                        // matrix 是 4x5 行主序数组，缺省保持单位矩阵
                        auto mp = fo.props.find("matrix");
                        if (mp != fo.props.end() && mp->second.obj) {
                            int mn = 0;
                            auto mlp = mp->second.obj->props.find("$length");
                            if (mlp != mp->second.obj->props.end()) mn = mlp->second.toInt();
                            for (int k = 0; k < mn && k < 20; ++k) {
                                auto kv = mp->second.obj->props.find(std::to_string(k));
                                if (kv != mp->second.obj->props.end())
                                    f.colorMatrix[k] = static_cast<float>(kv->second.toNumber());
                            }
                        }
                    }
                    flt->push_back(f);
                }
            }
            obj->display->filters = flt->empty() ? nullptr : flt;
            obj->props[name] = v; return;
        }
        if (name == "cacheAsBitmap") { obj->display->cacheAsBitmap = v.toBool(); obj->props[name] = v; return; }
        if (name == "mouseEnabled") { obj->display->mouseEnabled = v.toBool(); obj->props[name] = v; return; }
        if (name == "mouseChildren") { obj->display->mouseChildren = v.toBool(); obj->props[name] = v; return; }
        if (name == "name") {
            obj->display->name = v.toString(); obj->props[name] = v;
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] set name='%s' on %s\n", v.toString().c_str(), obj->className.c_str());
            return;
        }
        // 运行时 TextField 文本属性
        if (name == "text" || name == "htmlText") {
            if (name == "htmlText") {
                obj->display->htmlSource = v.toString();
                std::shared_ptr<Object> sheet;
                auto sh = obj->props.find("styleSheet");
                if (sh != obj->props.end() && sh->second.kind == VKind::Object) sheet = sh->second.obj;
                std::string plain;
                htmlParseRuns(obj->display->htmlSource, sheet, obj->display->textSize,
                              obj->display->textColor, obj->display->textFont,
                              obj->display->textRuns, plain);
                obj->display->textData = plain;
            } else {
                obj->display->textRuns.clear();
                obj->display->htmlSource.clear();
                obj->display->textData = v.toString();
            }
            obj->display->hasText = true;
            obj->props[name] = v; return;
        }
        if (name == "styleSheet") {
            obj->props[name] = v;
            // StyleSheet 常在 htmlText 之后赋值：拿到表后按原始 HTML 重新解析。
            if (obj->display && !obj->display->htmlSource.empty()) {
                std::shared_ptr<Object> sheet = v.kind == VKind::Object ? v.obj : nullptr;
                std::string plain;
                htmlParseRuns(obj->display->htmlSource, sheet, obj->display->textSize,
                              obj->display->textColor, obj->display->textFont,
                              obj->display->textRuns, plain);
                obj->display->textData = plain;
            }
            return;
        }
        if (name == "textColor") {
            obj->display->textColor = static_cast<uint32_t>(v.toUInt());
            obj->props[name] = v; return;
        }
        if (name == "defaultTextFormat" || name == "setTextFormat") {
            if (v.kind == VKind::Object) applyTextFormatToDisplay(*obj->display, v.obj);
            obj->props[name] = v; return;
        }
        // TextField.width/height：文本域的排版宽度（Flash 里同时会改缩放，这里只
        // 记录域尺寸供对齐排版用；内容包围盒 getter 仍按 displayLocalBounds）。
        if (obj->display->kind == ObjKind::TextField && (name == "width" || name == "height")) {
            const double val = v.toNumber();
            if (name == "width") obj->display->textFieldW = val;
            else obj->display->textFieldH = val;
            obj->props[name] = v; return;
        }
        if (name == "blendMode" && obj->display) {
            BlendMode bm = BlendMode::Normal;
            if (v.kind == VKind::String) {
                std::string s = v.toString();
                if (s == "add") bm = BlendMode::Add;
                else if (s == "multiply")   bm = BlendMode::Multiply;
                else if (s == "screen")     bm = BlendMode::Screen;
                else if (s == "lighten")    bm = BlendMode::Lighten;
                else if (s == "darken")     bm = BlendMode::Darken;
                else if (s == "difference") bm = BlendMode::Difference;
                else if (s == "subtract")   bm = BlendMode::Subtract;
                else if (s == "invert")     bm = BlendMode::Invert;
                else if (s == "layer")      bm = BlendMode::Layer;
                else if (s == "alpha")      bm = BlendMode::Alpha;
                else if (s == "erase")      bm = BlendMode::Erase;
                else if (s == "overlay")    bm = BlendMode::Overlay;
                else if (s == "hardlight")  bm = BlendMode::HardLight;
                else bm = BlendMode::Normal;
            } else {
                int n = static_cast<int>(v.toUInt());
                if (n >= 0 && n <= 13) bm = static_cast<BlendMode>(n);
            }
            obj->display->blend = bm;
            obj->props[name] = v; return;
        }
    }
    // 数组下标写入 arr[i] = v：AS3 语义下 length = max(length, i+1)。
    // 缺这步会把元素写进 props 而 $length 保持 0，所有按 length 遍历的循环
    // （例如 GS TweenLite.render 的 for(i=tweens.length-1; i>=0; i--)）永远空转，
    // 表现为"tween 激活了但属性一个都没被写入"。
    if (obj->kind == ObjKind::Array && !name.empty() &&
        name.find_first_not_of("0123456789") == std::string::npos) {
        long idx = std::atol(name.c_str());
        if (idx >= 0) {
            long cur = obj->props.count("$length") ? obj->props["$length"].toInt() : 0;
            if (idx + 1 > cur) obj->props["$length"] = Value::intg(static_cast<int32_t>(idx + 1));
        }
    }
    // 声明为 slot 的成员：同步写入 slots[name]，保证 getslot(按 id) 读到最新值
    for (auto c = obj->cls; c; c = c->superClass) {
        bool found = false;
        for (const auto& m : c->instanceMembers)
            if (m.name == name && (m.kind == Member::Slot || m.kind == Member::Const)) {
                obj->slots[name] = v; found = true; break;
            }
        if (found) break;
    }
    // 静态 var 归属声明类：通过子类类对象写父类声明的静态字段时，值必须落到
    // 声明类的规范类对象上（与 getProperty 的取值路径一致）。否则
    // `Subclass.Stat = x` 会写进子类对象，`Base.Stat` 读回 undefined ——
    // swf3 游戏场景 `bigMap = Loading.BigMap_static` 因此得到 undefined，
    // 大地图从未挂进显示列表，游戏内只剩灰底与 HUD。
    if (obj->kind == ObjKind::Class && obj->classDef) {
        for (auto c = obj->classDef->superClass; c; c = c->superClass) {
            bool declared = false;
            for (const auto& m : c->staticMembers)
                if (m.name == name) { declared = true; break; }
            if (!declared) continue;
            if (c->classObject) { c->classObject->props[name] = v; return; }
            break;
        }
    }
    obj->props[name] = v;
}

// 调用 AS3 函数对象：闭包按捕获的作用域执行；原生绑定函数转调对应方法。
Value Vm::invokeValue(const Value& fn, const std::vector<Value>& args,
                      std::shared_ptr<Object> thisObj) {
    if (fn.kind != VKind::Object || !fn.obj) return Value::undefined();
    auto& f = fn.obj;
    auto ti = f->props.find("$this");
    if (ti != f->props.end() && ti->second.kind == VKind::Object && ti->second.obj)
        thisObj = ti->second.obj;
    auto mi = f->props.find("$method");
    if (mi != f->props.end()) {
        uint32_t idx = mi->second.u;
        if (std::getenv("SWF_AS_DEBUG"))
            std::fprintf(stderr, "[as] invokeValue method=%u body=%d class=%s scope=%zu\n", idx,
                         (idx < abc_.methods.size()) ? abc_.methods[idx].bodyIndex : -1,
                         f->className.c_str(), f->scope.size());
        // SWF_AS_OPS 在 invokeValue 层也匹配：闭包执行时 thisObj 会被 $this 覆盖，
        // 仅靠 exec/callMethod 的 thisObj 类名匹配会漏掉方法名为空、但闭包名为
        // onServiceReady 这类监听处理器；这里按闭包名+方法名双匹配并打开 traceOps。
        bool tracedHere = false;
        if (const char* flt = std::getenv("SWF_AS_OPS")) {
            bool m = f->className.find(flt) != std::string::npos;
            if (!m && idx < abc_.methods.size()) m = abc_.methods[idx].name.find(flt) != std::string::npos;
            if (m) { g_traceOpsActive = true; tracedHere = true; }
        }
        if (idx < abc_.methods.size()) {
            int bi = abc_.methods[idx].bodyIndex;
            if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size())) {
                Value r = exec(abc_.methodBodies[bi], args, thisObj, &f->scope);
                if (tracedHere) g_traceOpsActive = false;
                return r;
            }
        }
        if (tracedHere) g_traceOpsActive = false;
        return Value::undefined();
    }
    auto ni = f->props.find("$native");
    if (ni != f->props.end() && thisObj)
        return callMethod(thisObj, ni->second.toString(), args);
    return Value::undefined();
}

// 当前事件派发上下文（"enterFrame"/"mouseDown" 等）。监听器内部 exec 的顶层
// catch 就是未捕获异常的收口处，但那里已经看不到“是谁派发的”，用这个 thread_local
// 让 reportUncaught 能说出 via=xxx。
static thread_local const char* g_dispatchCtx_ = nullptr;

void Vm::reportUncaught(const Value& v, const char* ctx) {
    ++uncaughtCount_;
    std::string msg;
    if (v.kind == VKind::Object && v.obj) {
        auto ni = v.obj->props.find("name");
        auto mi = v.obj->props.find("message");
        if (ni != v.obj->props.end()) {
            const std::string n = ni->second.toString();
            if (!n.empty() && n != "null") msg = n + ": ";
        }
        if (mi != v.obj->props.end()) msg += mi->second.toString();
        if (msg.empty()) msg = v.obj->className;
    } else {
        msg = v.toString();
    }
    std::string stack;
    for (std::size_t i = 0; i < g_callStack_.size() && i < 8; ++i) {
        const std::uint32_t mi = g_callStack_[g_callStack_.size() - 1 - i];
        std::string name;
        if (mi < abc_.methods.size()) name = abc_.methods[mi].name;
        stack += stack.empty() ? "" : " <- ";
        stack += name.empty() ? ("mi=" + std::to_string(mi))
                              : (name + "(mi=" + std::to_string(mi) + ")");
    }
    const char* via = g_dispatchCtx_ ? g_dispatchCtx_ : (ctx ? ctx : "?");
    if (uncaughtSample_.empty())
        uncaughtSample_ = "msg=" + msg + " ctx=" + (ctx ? ctx : "?") +
                          " via=" + via + (stack.empty() ? std::string() : (" stack=" + stack));
    // 打印策略：调试开关打开时每条都打；否则前 5 条 + 每 100 条打一次，
    // 避免一个每帧都抛的坏回调把日志刷爆。
    const bool verbose = std::getenv("SWF_EXC_DBG") || std::getenv("SWF_AS_DEBUG") ||
                         std::getenv("SWF_AS_MISS");
    if (verbose || uncaughtCount_ <= 5 || (uncaughtCount_ % 100) == 0) {
        std::string line = "[as] uncaught #" + std::to_string(uncaughtCount_) + ": " + msg +
                           " ctx=" + (ctx ? ctx : "?") + " via=" + via;
        if (!stack.empty()) line += " stack=" + stack;
        std::fprintf(stderr, "%s\n", line.c_str());
    }
}

// Flash 语义：同一次事件派发里每个监听器是独立栈帧，一个监听器内部未捕获的异常
// 只中止它自己，必须继续调用后面的监听器（否则一个坏 handler 会让整个事件链失效）。
void Vm::invokeListener(const Value& fn, const std::vector<Value>& args,
                        std::shared_ptr<Object> thisObj, const char* ctx) {
    const char* prevCtx = g_dispatchCtx_;
    g_dispatchCtx_ = ctx;
    try {
        invokeValue(fn, args, thisObj);
    } catch (const AsThrow& t) {
        reportUncaught(t.value, ctx);
    }
    g_dispatchCtx_ = prevCtx;
}

std::shared_ptr<Object> Vm::boxString(const Value& v) {
    auto so = newObject(ObjKind::String, "String");
    so->props["$str"] = v;
    if (globals_) {
        auto gi = globals_->props.find("String");
        if (gi != globals_->props.end() && gi->second.kind == VKind::Object && gi->second.obj)
            so->cls = gi->second.obj->classDef;
    }
    return so;
}

Value Vm::callMethod(std::shared_ptr<Object> obj, const std::string& name, const std::vector<Value>& args) {
    if (!obj) return Value::undefined();
    if (obj->kind == ObjKind::Class && obj->classDef) ensureClassInit(obj->classDef, obj);
    if (std::getenv("SWF_AS_DEBUG") && name == "to") {
        // 换装悬停动画的最终落点：确认 TweenMax.to 到底调到了哪个实现
        // （原生 shim 会打 [tween]，真实 GS ABC to 则走 methodIndex 字节码）。
        bool nativeFound = false, abcFound = false; int toMi = -1, toBi = -1;
        if (obj->classDef) for (auto c = obj->classDef; c; c = c->superClass)
            for (const auto& m : c->staticMembers)
                if (m.name == "to" && m.kind == Member::Method) {
                    if (m.native) nativeFound = true;
                    else if (m.methodIndex < abc_.methods.size()) {
                        abcFound = true; toMi = (int)m.methodIndex;
                        toBi = abc_.methods[m.methodIndex].bodyIndex;
                    }
                }
        std::fprintf(stderr, "[to] recv=%p clsDef=%p 类=%s argc=%zu native=%d abc=%d mi=%d bi=%d\n",
                     (void*)obj.get(), (void*)(obj->classDef ? obj->classDef.get() : nullptr),
                     obj->className.c_str(), args.size(), (int)nativeFound, (int)abcFound, toMi, toBi);
        // 实参摘要：args[0]=目标对象，args[1]=duration，args[2]=vars
        for (size_t ai = 0; ai < args.size(); ++ai) {
            const Value& av = args[ai];
            std::string desc;
            if (av.kind == VKind::Object && av.obj)
                desc = std::string("obj=") + av.obj->className +
                       (av.obj->display ? (" disp=" + av.obj->display->name) : "") +
                       (av.obj->display ? (" cid=" + std::to_string(av.obj->display->characterId)) : "");
            else desc = av.toString();
            std::fprintf(stderr, "      arg[%zu] vk=%d %s\n", ai, (int)av.kind, desc.c_str());
            // vars 对象（arg[2]）：dump 全部键值，确认 newobject 是否正确写入键
            if (ai == 2 && av.kind == VKind::Object && av.obj) {
                std::fprintf(stderr, "      [vars] %p props(%zu):\n", (void*)av.obj.get(), av.obj->props.size());
                for (const auto& kv : av.obj->props)
                    std::fprintf(stderr, "        '%s' = vk%d %s\n", kv.first.c_str(), (int)kv.second.kind, kv.second.toString().c_str());
                for (const auto& kv : av.obj->slots)
                    std::fprintf(stderr, "        (slot) '%s' = vk%d %s\n", kv.first.c_str(), (int)kv.second.kind, kv.second.toString().c_str());
            }
        }
        // 诊断：遍历所有已创建对象，统计所有 gs.TweenMax/TweenLite 类对象与其 ClassDef，
        // 以及每个 ClassDef 的 classObject 回指，确认是否存在多个同名类对象/分叉 ClassDef。
        if (std::getenv("SWF_CLASS_DBG")) {
            for (const auto& o : objects_) {
                if (!o || o->className.find("Tween") == std::string::npos) continue;
                std::fprintf(stderr, "  [clsobj] %p kind=%d 类=%s clsDef=%p classObject=%p\n",
                             (void*)o.get(), (int)o->kind, o->className.c_str(),
                             (void*)(o->classDef ? o->classDef.get() : nullptr),
                             (void*)(o->classDef ? o->classDef->classObject.get() : nullptr));
            }
        }
    }
    if (std::getenv("SWF_AS_DEBUG")) {
        std::string cn = obj->className;
        if (obj->classDef) cn = obj->classDef->name;
        if (cn.find("FrameUtils") != std::string::npos) {
            std::string argstr;
            for (const auto& a : args) argstr += " " + a.toString();
            std::fprintf(stderr, "[fu] m=%s args=%s\n", name.c_str(), argstr.c_str());
            if (name == "getFrameIndexByLabel") {
                if (args.size() >= 2)
                    std::fprintf(stderr, "[fu-args] label kind=%d val='%s'\n",
                                 (int)args[1].kind, args[1].toString().c_str());
                for (size_t mi = 0; mi < abc_.methods.size(); ++mi) {
                    if (abc_.methods[mi].bodyIndex == 55 &&
                        abc_.methods[mi].bodyIndex >= 0 &&
                        static_cast<std::size_t>(abc_.methods[mi].bodyIndex) < abc_.methodBodies.size()) {
                        std::fprintf(stderr, "[fu-match] mi=%zu name='%s'\n", mi,
                                     abc_.methods[mi].name.c_str());
                        const auto& body = abc_.methodBodies[abc_.methods[mi].bodyIndex];
                        std::string out;
                        for (std::size_t pc = 0; pc < body.code.size();) {
                            avm2::Instruction ins = avm2::decode(body.code.data(), body.code.size(), pc);
                            if (ins.size == 0) break;
                            const char* nm = ins.info && ins.info->valid() ? ins.info->name : "db";
                            out += nm;
                            if (ins.info && ins.info->nameOperand != avm2::kNoOperand &&
                                ins.info->nameOperand < ins.operands.size()) {
                                uint32_t mn = static_cast<uint32_t>(ins.operands[ins.info->nameOperand]);
                                std::string lbl = (mn < abc_.multinames.size())
                                    ? abc_.str(abc_.multinames[mn].name) : "?";
                                out += " [" + lbl + "]";
                            }
                            if (ins.code == 0x2C && !ins.operands.empty()) {
                                uint32_t si = static_cast<uint32_t>(ins.operands[0]);
                                out += " '" + (si < abc_.strings.size() ? abc_.strings[si] : std::string("?")) + "'";
                            }
                            for (std::size_t k = 0; k < ins.operands.size(); ++k) {
                                uint32_t op = static_cast<uint32_t>(ins.operands[k]);
                                bool handled = false;
                                if (ins.info && ins.info->nameOperand != avm2::kNoOperand &&
                                    ins.info->nameOperand == static_cast<int>(k)) {
                                    std::string lbl = (op < abc_.multinames.size())
                                        ? abc_.str(abc_.multinames[op].name) : "?";
                                    out += " [" + lbl + "]"; handled = true;
                                } else if (ins.code == 0x2C && k == 0) {
                                    out += " '" + (op < abc_.strings.size() ? abc_.strings[op] : std::string("?")) + "'";
                                    handled = true;
                                }
                                if (!handled) out += " " + std::to_string(op);
                            }
                            out += "\n";
                            pc += ins.size;
                        }
                        std::fprintf(stderr, "[fu-asm]\n%s", out.c_str());
                    }
                }
            }
        }
    }
    if (std::getenv("SWF_AS_DEBUG") && (name == "add" || name == "send")) {
        std::fprintf(stderr, "[as] %s.%s args=", obj->className.c_str(), name.c_str());
        for (auto& a : args) std::fprintf(stderr, "[%s]", a.toString().c_str());
        auto md = obj->props.find("m_data");
        if (md != obj->props.end() && md->second.kind == VKind::Object && md->second.obj) {
            std::fprintf(stderr, " m_data(%s,props=%zu)", md->second.obj->className.c_str(),
                         md->second.obj->props.size());
            for (auto& kv : md->second.obj->props)
                std::fprintf(stderr, " {%s:%s}", kv.first.c_str(), kv.second.toString().c_str());
        }
        std::fprintf(stderr, "\n");
    }
    // Function.call / Function.apply
    if ((name == "call" || name == "apply") &&
        (obj->props.count("$method") || obj->props.count("$native"))) {
        std::shared_ptr<Object> th;
        std::vector<Value> a2;
        if (!args.empty() && args[0].kind == VKind::Object) th = args[0].obj;
        if (name == "call") {
            a2.assign(args.begin() + (args.empty() ? 0 : 1), args.end());
        } else if (args.size() > 1 && args[1].kind == VKind::Object && args[1].obj) {
            auto& arr = args[1].obj->props;
            int n = 0;
            auto len = arr.find("$length");
            if (len != arr.end()) n = len->second.toInt();
            for (int i = 0; i < n; ++i) {
                auto it = arr.find(std::to_string(i));
                if (it != arr.end()) a2.push_back(it->second);
            }
        }
        return invokeValue(Value::object(obj), a2, th);
    }
    // 0) 全局内建函数
    // 只对全局对象 / 无同名成员的普通作用域对象生效，避免劫持自定义类的同名方法。
    const bool globalCall = (obj == globals_) ||
        (obj->kind != ObjKind::Class && !obj->classDef &&
         !obj->props.count(name) && !obj->slots.count(name));
    if (globalCall && name == "trace") {
        for (size_t i = 0; i < args.size(); ++i) {
            if (i) std::printf(" ");
            std::printf("%s", args[i].toString().c_str());
        }
        std::printf("\n");
        return Value::undefined();
    }
    if (globalCall && (name == "setTimeout" || name == "setInterval")) {
        if (args.size() >= 2) {
            TimerTask t;
            t.id = nextTimerId_++;
            t.dueMs = timerNowMs_ + args[1].toNumber();
            t.intervalMs = (name == "setInterval") ? std::max(1.0, args[1].toNumber()) : 0.0;
            t.fn = args[0];
            t.args.assign(args.begin() + 2, args.end());
            timers_.push_back(t);
            return Value::intg(t.id);
        }
        return Value::intg(0);
    }
    if (globalCall && (name == "clearTimeout" || name == "clearInterval")) {
        const int id = args.empty() ? 0 : args[0].toInt();
        timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                                     [id](const TimerTask& t) { return t.id == id; }),
                      timers_.end());
        return Value::undefined();
    }
    // getTimer()：自影片开始以来的毫秒数（与 setTimeout 使用同一虚拟时钟，保证逐帧可复现）
    if (globalCall && name == "getTimer") return Value::intg(static_cast<int32_t>(timerNowMs_));
    if (globalCall && !args.empty()) {
        const Value& v = args[0];
        if (name == "parseInt") {
            const int radix = args.size() > 1 ? asIntCast(asNumber(args[1])) : 0;
            return Value::num(asParseInt(v.toString(), radix));
        }
        if (name == "parseFloat") return Value::num(asParseFloat(v.toString()));
        if (name == "int") return Value::intg(asIntCast(asNumber(v)));
        if (name == "uint") return Value::uintv(static_cast<uint32_t>(asIntCast(asNumber(v))));
        if (name == "Number") return Value::num(asNumber(v));
        if (name == "String") return Value::str(v.toString());
        if (name == "Boolean") return Value::boolean(v.toBool());
        if (name == "isNaN") return Value::boolean(std::isnan(asNumber(v)));
        if (name == "isFinite") return Value::boolean(std::isfinite(asNumber(v)));
        if (name == "encodeURI") return Value::str(uriEncode(v.toString(), false));
        if (name == "encodeURIComponent") return Value::str(uriEncode(v.toString(), true));
        if (name == "decodeURI" || name == "decodeURIComponent" ||
            name == "escape" || name == "unescape") {
            if (name == "escape") return Value::str(uriEncode(v.toString(), false));
            return Value::str(uriDecode(v.toString()));
        }
        if (name == "getQualifiedClassName") {
            if (v.kind == VKind::Object && v.obj) return Value::str(v.obj->className);
            switch (v.kind) {
                case VKind::Null: return Value::str("null");
                case VKind::Undefined: return Value::str("void");
                case VKind::Bool: return Value::str("Boolean");
                case VKind::Int: return Value::str("int");
                case VKind::UInt: return Value::str("uint");
                case VKind::Number: return Value::str("Number");
                case VKind::String: return Value::str("String");
                default: break;
            }
            return Value::str("Object");
        }
        if (name == "getQualifiedSuperclassName") {
            if (v.kind == VKind::Object && v.obj && v.obj->cls && v.obj->cls->superClass)
                return Value::str(v.obj->cls->superClass->name);
            return Value::nullv();
        }
        if (name == "describeType") {
            const std::string cn = (v.kind == VKind::Object && v.obj) ? v.obj->className : std::string("Object");
            std::string base = "Object";
            if (v.kind == VKind::Object && v.obj && v.obj->cls && v.obj->cls->superClass)
                base = v.obj->cls->superClass->name;
            // AS3 返回 flash.xml.XML 对象（而不是字符串）；Value::toString()
            // 会把 XML 对象序列化回 XML 文本，故旧代码按字符串使用仍然成立。
            return xmlParseToValue(*this,
                "<type name=\"" + xmlEscapeString(cn, true) + "\" base=\"" +
                xmlEscapeString(base, true) +
                "\" isDynamic=\"true\" isFinal=\"false\" isStatic=\"false\">"
                "<extendsClass type=\"" + xmlEscapeString(base, true) + "\"/>"
                "<extendsClass type=\"Object\"/></type>");
        }
    }
    // flash.utils.getDefinitionByName：Flash 动态创建库元件的标准路径，
    // new (getDefinitionByName("Xxx") as Class)() 依赖它返回可用的类对象。
    if (globalCall && name == "getDefinitionByName" && !args.empty()) {
        const std::string q = args[0].toString();
        auto it = globals_->props.find(q);
        if (it == globals_->props.end()) {
            const size_t p = q.rfind('.');
            if (p != std::string::npos) it = globals_->props.find(q.substr(p + 1));
        }
        if (it != globals_->props.end() && it->second.kind == VKind::Object &&
            it->second.obj && it->second.obj->kind == ObjKind::Class)
            return it->second;
        for (const auto& o : objects_) {
            if (!o || o->kind != ObjKind::Class) continue;
            const std::size_t tail = o->className.size() - q.size();
            if (o->className == q ||
                (o->className.size() > q.size() && o->className[tail - 1] == '.' &&
                 o->className.compare(tail, q.size(), q) == 0))
                return Value::object(o);
        }
        if (std::getenv("SWF_AS_MISS"))
            std::fprintf(stderr, "[miss] getDefinitionByName '%s'\n", q.c_str());
        return Value::undefined();
    }
    // flash.net.navigateToURL：无头环境没有外部导航；静默接受请求而不是留下
    // 未解析调用，后续脚本（例如关掉窗口前的数据保存）才能继续正常执行。
    if (globalCall && name == "navigateToURL") return Value::undefined();
    // 类对象作为可调用值：AS3 中 ClassName(value) 等价于类型转换（如 MovieClip(parent)、Class(o)）。
    if (obj->kind == ObjKind::Class && obj->classDef && args.size() == 1) {
        size_t dot = obj->classDef->name.rfind('.');
        std::string sn = (dot == std::string::npos) ? obj->classDef->name : obj->classDef->name.substr(dot + 1);
        if (name == obj->classDef->name || name == sn) {
            const Value& v = args[0];
            if (v.isNullOrUndef()) return Value::nullv();
            return v;
        }
    }
    // 1) 原生类方法
    if (obj->classDef) {
        for (const auto& m : obj->classDef->instanceMembers)
            if (m.name == name && m.native && m.kind == Member::Method)
                return m.native(obj, args);
        for (const auto& m : obj->classDef->staticMembers)
            if (m.name == name && m.native && m.kind == Member::Method)
                return m.native(obj, args);
    }
    // 1b) 类对象（ObjKind::Class）的静态成员方法（含父类），供 Foo.bar() 直接调用
    if (obj->classDef) {
        for (auto c = obj->classDef; c; c = c->superClass) {
            for (const auto& m : c->staticMembers) {
                if (m.name != name || m.kind != Member::Method) continue;
                if (std::getenv("SWF_AS_DEBUG") && name == "to") {
                    int mb = (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].bodyIndex : -999;
                    std::fprintf(stderr, "[to-resolve] 链=%s native=%d mi=%u bi=%d\n",
                                 c->name.c_str(), (m.native ? 1 : 0), m.methodIndex, mb);
                }
                if (std::getenv("SWF_AS_DEBUG") && (name == "frameHandler" || name == "getFrameIndexByLabel"))
                    std::fprintf(stderr, "[as] %s mi=%u body=%d\n", name.c_str(), m.methodIndex,
                                 (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].bodyIndex : -1);
                if (m.native) {
                    Value r = m.native(obj, args);
                    if (std::getenv("SWF_AS_DEBUG") && name == "getFrameIndexByLabel")
                        std::fprintf(stderr, "[fu-ret] %s\n", r.toString().c_str());
                    return r;
                }
                if (m.methodIndex < abc_.methods.size()) {
                    int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size())) {
                        Value r = exec(abc_.methodBodies[bi], args, obj);
                        if (std::getenv("SWF_AS_DEBUG") && name == "getFrameIndexByLabel") {
                            std::string tcn = "?"; int tcid = -1;
                            if (args.size() > 0 && args[0].obj) {
                                tcn = args[0].obj->className;
                                if (args[0].obj->display) tcid = args[0].obj->display->characterId;
                            }
                            std::fprintf(stderr, "[fu-ret] target=%s cid=%d ret=%s\n",
                                         tcn.c_str(), tcid, r.toString().c_str());
                        }
                        return r;
                    }
                }
            }
            for (const auto& m : c->instanceMembers) {
                if (m.name != name || m.kind != Member::Method) continue;
                if (m.native) return m.native(obj, args);
                if (m.methodIndex < abc_.methods.size()) {
                    int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size())) {
                        if (std::getenv("SWF_AS_DEBUG") && obj->className.find("Tween") != std::string::npos &&
                            (name == "activate" || name == "initTweenVals" || name == "render"))
                            std::fprintf(stderr, "[tween-meth] %s.%s 链=%s mi=%u bi=%d argc=%zu\n",
                                         obj->className.c_str(), name.c_str(), c->name.c_str(),
                                         m.methodIndex, bi, args.size());
                        return exec(abc_.methodBodies[bi], args, obj);
                    }
                }
            }
        }
    }
    // 2) 类成员方法（原生优先，其次字节码）——沿父类链，可命中原生基类成员
    for (auto c = obj->cls; c; c = c->superClass) {
        for (const auto& m : c->instanceMembers)
            if (m.name == name && (m.kind == Member::Method || m.kind == Member::Getter)) {
                if (std::getenv("SWF_AS_CALLS"))
                    std::fprintf(stderr, "[call] %s.%s mi=%u body=%d argc=%zu\n", obj->className.c_str(),
                                 name.c_str(), m.methodIndex,
                                 (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].bodyIndex : -1,
                                 args.size());
                if (std::getenv("SWF_AS_DEBUG") && obj->className.find("Tween") != std::string::npos &&
                    (name == "activate" || name == "initTweenVals" || name == "render"))
                    std::fprintf(stderr, "[tween-meth] %s.%s 链=%s mi=%u bi=%d argc=%zu\n",
                                 obj->className.c_str(), name.c_str(), obj->cls ? obj->cls->name.c_str() : "?",
                                 m.methodIndex,
                                 (m.methodIndex < abc_.methods.size()) ? abc_.methods[m.methodIndex].bodyIndex : -1,
                                 args.size());
                if (m.native) return m.native(obj, args);
                if (m.methodIndex < abc_.methods.size()) {
                    int bi = abc_.methods[m.methodIndex].bodyIndex;
                    if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                        return exec(abc_.methodBodies[bi], args, obj);
                }
            }
    }
    // 3) 动态属性中的可调用值
    auto dp = obj->props.find(name);
    if (dp != obj->props.end() && dp->second.kind == VKind::Object && dp->second.obj) {
        auto fn = dp->second.obj;
        // 属性值为类对象：ClassName(value) 等价于类型转换（MovieClip(parent) 等）
        if (fn->kind == ObjKind::Class && fn->classDef && args.size() == 1) {
            const Value& v = args[0];
            return v.isNullOrUndef() ? Value::nullv() : v;
        }
        auto mi = fn->props.find("$method");
        if (mi != fn->props.end()) {
            uint32_t midx = mi->second.u;
            if (midx < abc_.methods.size()) {
                int bi = abc_.methods[midx].bodyIndex;
                if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                    // 传入函数捕获的 scope（含声明类静态作用域），与 invokeValue 一致
                    return exec(abc_.methodBodies[bi], args, obj, &fn->scope);
            }
        }
        if (fn->props.count("$native")) return invokeValue(dp->second, args, obj);
    }
    // 4) 时间轴 / objectForDisplay 生成的包装对象、以及 AS3 子类实例通常没有原生
    // classDef。按 EventDispatcher / 显示对象继承链回退到原生类成员，保证
    // addEventListener / addChild / gotoAndStop 等可用（仅在上述查找全部落空后）。
    if (!obj->classDef) {
        static const char* kNativeDisplayClasses[] = {
            "XML", "XMLList", "ByteArray",
            "EventDispatcher", "DisplayObject", "Sprite", "MovieClip",
            "InteractiveObject", "TextField", "Stage", "ContextMenu",
            "Array", "String", "Object"};
        // 先按对象自身的类名找（XML 与 XMLList 同名方法语义不同，不能混用），
        // 找不到再按显示对象继承链依次回退。
        std::vector<std::string> candidates;
        if (!obj->className.empty()) candidates.push_back(obj->className);
        for (const char* cn : kNativeDisplayClasses) candidates.emplace_back(cn);
        for (const auto& cn : candidates) {
            const auto it = globals_->props.find(cn);
            if (it == globals_->props.end() || it->second.kind != VKind::Object ||
                !it->second.obj || !it->second.obj->classDef) continue;
            for (auto cd = it->second.obj->classDef; cd; cd = cd->superClass) {
                for (const auto& m : cd->instanceMembers) {
                    if (m.name == name && m.native && m.kind == Member::Method)
                        return m.native(obj, args);
                }
            }
        }
    }
    if (std::getenv("SWF_AS_MISS"))
        std::fprintf(stderr, "[miss] call %s.%s argc=%zu cls=%s\n",
                     obj->className.c_str(), name.c_str(), args.size(),
                     obj->cls ? obj->cls->name.c_str() : "-");
    if (std::getenv("SWF_AS_DEBUG") && name == "addChild")
        std::fprintf(stderr, "[as] addChild NOT-DISPATCHED recv=%s cls=%s classDef=%s\n",
                     obj->className.c_str(), obj->cls ? obj->cls->name.c_str() : "-",
                     obj->classDef ? obj->classDef->name.c_str() : "-");
    return Value::undefined();
}

// AVM2 的 RegExp 允许裸 { }（Spil 的本地化占位符正则就是 "{([^{}]*)}"），
// MSVC 的 std::regex(ECMAScript) 却把它们当成量词起始并抛 error_badrepeat，
// 整条 replace 直接退回原文 —— 标题按钮因此显示 "{START}" 而不是 "START"。
// 把不属于 {n}/{n,}/{n,m} 量词的 { } 转义，其余保持原样。
static std::string asRegexPatternCompat(const std::string& pat) {
    std::string out;
    out.reserve(pat.size() + 8);
    auto isDigit = [](char ch) { return ch >= '0' && ch <= '9'; };
    for (std::size_t i = 0; i < pat.size(); ++i) {
        const char ch = pat[i];
        if (ch == '\\' && i + 1 < pat.size()) { out += ch; out += pat[++i]; continue; }
        if (ch == '{') {
            std::size_t j = i + 1;
            std::size_t n1 = 0;
            while (j < pat.size() && isDigit(pat[j])) { ++j; ++n1; }
            bool quant = false;
            if (n1 > 0 && j < pat.size() && pat[j] == '}') { quant = true; ++j; }
            else if (n1 > 0 && j < pat.size() && pat[j] == ',') {
                ++j;
                while (j < pat.size() && isDigit(pat[j])) ++j;
                if (j < pat.size() && pat[j] == '}') { quant = true; ++j; }
            }
            if (quant) { out.append(pat, i, j - i); i = j - 1; }
            else out += "\\{";
            continue;
        }
        if (ch == '}') { out += "\\}"; continue; }
        out += ch;
    }
    return out;
}

// RegExp 的 test() 后端：AS3 的正则语法与 ECMAScript 基本一致，直接交给 std::regex。
// global 模式下按 lastIndex 继续搜索并在成功后推进（空匹配也至少推进一位）。
static bool asRegExpSearch(const std::shared_ptr<Object>& self, const std::string& input,
                           std::smatch& m) {
    if (!self) return false;
    auto pp = self->props.find("$pattern");
    const std::string pat = pp == self->props.end() ? std::string() : pp->second.toString();
    auto flag = [&self](const char* n) {
        auto it = self->props.find(n);
        return it != self->props.end() && it->second.toBool();
    };
    std::regex_constants::syntax_option_type opt = std::regex_constants::ECMAScript;
    if (flag("ignoreCase")) opt |= std::regex_constants::icase;
    // 说明：MSVC 的 std::regex_constants 没有 C++17 的 multiline 标志，
    // 多行模式暂不参与匹配（属性仍保留，供 AS 侧读取）。
    std::regex re;
    try { re = std::regex(asRegexPatternCompat(pat), opt); } catch (const std::regex_error&) { return false; }
    const bool global = flag("global");
    size_t start = 0;
    if (global) {
        auto li = self->props.find("lastIndex");
        if (li != self->props.end() && li->second.toInt() > 0)
            start = static_cast<size_t>(li->second.toInt());
        if (start > input.size()) { self->props["lastIndex"] = Value::intg(0); return false; }
    }
    const std::string tail = input.substr(start);
    if (!std::regex_search(tail, m, re)) {
        if (global) self->props["lastIndex"] = Value::intg(0);
        return false;
    }
    if (global) {
        const size_t adv = static_cast<size_t>(m.position(0)) +
                           std::max<size_t>(1, static_cast<size_t>(m.length(0)));
        self->props["lastIndex"] = Value::intg(static_cast<int64_t>(start + adv));
    }
    return true;
}

// ---- 原生 AS3 / Flash API 注册 ----
void Vm::registerNativeClasses() {
    auto mkClass = [&](const char* name, ObjKind k) -> std::shared_ptr<Object> {
        auto c = newObject(ObjKind::Class, name);
        auto cd = std::make_shared<ClassDef>();
        cd->name = name;
        c->classDef = cd;
        Value v = Value::object(c);
        globals_->props[name] = v;
        std::string qn = std::string("flash.display.") + name;
        globals_->props[qn] = v;
        return c;
    };

    // AS3 顶层类型 Class：`getDefinition(name) as Class` / `x is Class` 都靠它。
    // 缺这个全局类对象时 getlex "Class" 得到 undefined，as Class 一律变 null，
    // 动态 new 出来的声音类（swf2 的 BgMusic/DianJi）全部失效，整个游戏静音。
    mkClass("Class", ObjKind::Class);

    // ---- Object ----
    {
        auto c = mkClass("Object", ObjKind::Generic);
        Member m; m.kind = Member::Method; m.name = "toString";
        m.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::str("[object Object]");
            auto t = self->props.find("text");
            if (t != self->props.end()) return Value::str(t->second.toString());
            std::string cn = self->className.empty() ? std::string("Object") : self->className;
            return Value::str("[object " + cn + "]");
        };
        c->classDef->instanceMembers.push_back(m);
        Member hv; hv.kind = Member::Method; hv.name = "hasOwnProperty";
        hv.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.empty()) return Value::boolean(false);
            return Value::boolean(self->props.count(a[0].toString()) > 0);
        };
        c->classDef->instanceMembers.push_back(hv);
    }

    // ---- Array ----
    {
        auto c = mkClass("Array", ObjKind::Array);
        Member len; len.kind = Member::Getter; len.name = "length";
        len.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::intg(0);
            auto p = self->props.find("$length");
            return p != self->props.end() ? p->second : Value::intg(0);
        };
        c->classDef->instanceMembers.push_back(len);
        Member push; push.kind = Member::Method; push.name = "push";
        push.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::intg(0);
            int n = self->props.count("$length") ? self->props["$length"].toInt() : 0;
            for (const auto& v : a) { self->props[std::to_string(n)] = v; ++n; }
            self->props["$length"] = Value::intg(n);
            return Value::intg(n);
        };
        c->classDef->instanceMembers.push_back(push);
        Member pop; pop.kind = Member::Method; pop.name = "pop";
        pop.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::undefined();
            int n = self->props.count("$length") ? self->props["$length"].toInt() : 0;
            if (n <= 0) return Value::undefined();
            auto it = self->props.find(std::to_string(n - 1));
            Value r = (it != self->props.end()) ? it->second : Value::undefined();
            self->props.erase(std::to_string(n - 1));
            self->props["$length"] = Value::intg(n - 1);
            return r;
        };
        c->classDef->instanceMembers.push_back(pop);
        Member shift; shift.kind = Member::Method; shift.name = "shift";
        shift.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::undefined();
            int n = self->props.count("$length") ? self->props["$length"].toInt() : 0;
            if (n <= 0) return Value::undefined();
            Value r = Value::undefined();
            auto it0 = self->props.find("0");
            if (it0 != self->props.end()) { r = it0->second; self->props.erase(it0); }
            for (int i = 1; i < n; ++i) {
                auto it = self->props.find(std::to_string(i));
                if (it != self->props.end()) self->props[std::to_string(i - 1)] = it->second;
                else self->props.erase(std::to_string(i - 1));
            }
            self->props.erase(std::to_string(n - 1));
            self->props["$length"] = Value::intg(n - 1);
            return r;
        };
        c->classDef->instanceMembers.push_back(shift);
        Member join; join.kind = Member::Method; join.name = "join";
        join.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::str("");
            std::string sep = a.empty() ? "," : a[0].toString();
            int n = self->props.count("$length") ? self->props["$length"].toInt() : 0;
            std::string out;
            for (int i = 0; i < n; ++i) {
                if (i) out += sep;
                auto it = self->props.find(std::to_string(i));
                if (it != self->props.end()) out += it->second.toString();
            }
            return Value::str(out);
        };
        c->classDef->instanceMembers.push_back(join);
        Member idx; idx.kind = Member::Method; idx.name = "indexOf";
        idx.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.empty()) return Value::intg(-1);
            int n = self->props.count("$length") ? self->props["$length"].toInt() : 0;
            for (int i = 0; i < n; ++i) {
                auto it = self->props.find(std::to_string(i));
                if (it != self->props.end() && it->second.toString() == a[0].toString()) return Value::intg(i);
            }
            return Value::intg(-1);
        };
        c->classDef->instanceMembers.push_back(idx);
        Member sp; sp.kind = Member::Method; sp.name = "splice";
        sp.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto out = std::make_shared<Object>();
            out->kind = ObjKind::Array;
            out->className = "Array";
            out->props["$length"] = Value::intg(0);
            if (!self) return Value::object(out);
            int n = self->props.count("$length") ? self->props["$length"].toInt() : 0;
            int start = a.empty() ? 0 : a[0].toInt();
            if (start < 0) start = std::max(0, n + start);
            if (start > n) start = n;
            int del = (a.size() > 1) ? a[1].toInt() : n - start;
            del = std::max(0, std::min(del, n - start));
            std::vector<Value> tail;
            for (int i = start + del; i < n; ++i) {
                auto it = self->props.find(std::to_string(i));
                tail.push_back(it != self->props.end() ? it->second : Value::undefined());
            }
            for (int i = 0; i < del; ++i) {
                auto it = self->props.find(std::to_string(start + i));
                out->props[std::to_string(i)] = it != self->props.end() ? it->second : Value::undefined();
                self->props.erase(std::to_string(start + i));
            }
            out->props["$length"] = Value::intg(del);
            std::vector<Value> ins;
            for (std::size_t i = 2; i < a.size(); ++i) ins.push_back(a[i]);
            int w = start;
            for (const auto& v : ins) self->props[std::to_string(w++)] = v;
            for (const auto& v : tail) self->props[std::to_string(w++)] = v;
            self->props["$length"] = Value::intg(w);
            return Value::object(out);
        };
        c->classDef->instanceMembers.push_back(sp);
    }

    // ---- String ----
    {
        auto c = mkClass("String", ObjKind::String);
        Member len; len.kind = Member::Getter; len.name = "length";
        len.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("$str");
            return Value::intg(static_cast<int32_t>(p != self->props.end() ? p->second.s.size() : 0));
        };
        c->classDef->instanceMembers.push_back(len);
        Member ts; ts.kind = Member::Method; ts.name = "toString";
        ts.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("$str");
            return p != self->props.end() ? p->second : Value::str("");
        };
        c->classDef->instanceMembers.push_back(ts);
        Member ca; ca.kind = Member::Method; ca.name = "charAt";
        ca.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            int i = a.empty() ? 0 : a[0].toInt();
            if (i < 0 || i >= static_cast<int>(s.size())) return Value::str("");
            return Value::str(std::string(1, s[static_cast<std::size_t>(i)]));
        };
        c->classDef->instanceMembers.push_back(ca);
        Member sub; sub.kind = Member::Method; sub.name = "substring";
        sub.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            int i0 = a.size() > 0 ? a[0].toInt() : 0;
            int i1 = a.size() > 1 ? a[1].toInt() : static_cast<int>(s.size());
            if (i0 < 0) i0 = 0;
            if (i1 > static_cast<int>(s.size())) i1 = static_cast<int>(s.size());
            if (i0 >= i1) return Value::str("");
            return Value::str(s.substr(i0, i1 - i0));
        };
        c->classDef->instanceMembers.push_back(sub);
        // AS3 String.substr(start, len)：start 为负时从末尾计，len 省略到串尾。
        // 本样本的语言选择框用 `name.substr(2)` 取语言代码（l_de → de），缺这个方法
        // 时整条本地化链路都被判成 'undefined' language not found。
        Member sb; sb.kind = Member::Method; sb.name = "substr";
        sb.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            int n = static_cast<int>(s.size());
            int i0 = a.size() > 0 ? a[0].toInt() : 0;
            if (i0 < 0) i0 = std::max(0, n + i0);
            if (i0 > n) return Value::str("");
            int len = a.size() > 1 ? a[1].toInt() : n - i0;
            if (len <= 0) return Value::str("");
            return Value::str(s.substr(i0, std::min(len, n - i0)));
        };
        c->classDef->instanceMembers.push_back(sb);
        Member sl; sl.kind = Member::Method; sl.name = "slice";
        sl.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            int n = static_cast<int>(s.size());
            int i0 = a.size() > 0 ? a[0].toInt() : 0;
            int i1 = a.size() > 1 ? a[1].toInt() : n;
            if (i0 < 0) i0 += n;
            if (i1 < 0) i1 += n;
            i0 = std::max(0, std::min(i0, n));
            i1 = std::max(0, std::min(i1, n));
            if (i0 >= i1) return Value::str("");
            return Value::str(s.substr(i0, i1 - i0));
        };
        c->classDef->instanceMembers.push_back(sl);
        Member cca; cca.kind = Member::Method; cca.name = "charCodeAt";
        cca.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            int i = a.empty() ? 0 : a[0].toInt();
            if (i < 0 || i >= static_cast<int>(s.size())) return Value::num(std::nan(""));
            return Value::intg(static_cast<unsigned char>(s[static_cast<std::size_t>(i)]));
        };
        c->classDef->instanceMembers.push_back(cca);
        Member lio; lio.kind = Member::Method; lio.name = "lastIndexOf";
        lio.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            if (a.empty()) return Value::intg(-1);
            std::string pat = a[0].toString();
            std::size_t from = (a.size() > 1 && a[1].toNumber() == a[1].toNumber())
                                   ? static_cast<std::size_t>(std::max(0, a[1].toInt()))
                                   : std::string::npos;
            auto pos = s.rfind(pat, from);
            return Value::intg(pos == std::string::npos ? -1 : static_cast<int32_t>(pos));
        };
        c->classDef->instanceMembers.push_back(lio);
        Member spl; spl.kind = Member::Method; spl.name = "split";
        spl.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            auto arr = std::make_shared<Object>();
            arr->kind = ObjKind::Array;
            arr->className = "Array";
            std::vector<std::string> parts;
            if (a.empty() || a[0].kind == VKind::Undefined) {
                parts.push_back(s);
            } else {
                std::string sep = a[0].toString();
                if (sep.empty()) {
                    for (char ch : s) parts.push_back(std::string(1, ch));
                } else {
                    std::size_t start = 0;
                    for (;;) {
                        auto pos = s.find(sep, start);
                        if (pos == std::string::npos) { parts.push_back(s.substr(start)); break; }
                        parts.push_back(s.substr(start, pos - start));
                        start = pos + sep.size();
                    }
                }
            }
            int limit = a.size() > 1 ? a[1].toInt() : -1;
            if (limit >= 0 && static_cast<int>(parts.size()) > limit)
                parts.resize(static_cast<std::size_t>(limit));
            for (std::size_t i = 0; i < parts.size(); ++i)
                arr->props[std::to_string(i)] = Value::str(parts[i]);
            arr->props["$length"] = Value::intg(static_cast<int32_t>(parts.size()));
            return Value::object(arr);
        };
        c->classDef->instanceMembers.push_back(spl);
        Member io; io.kind = Member::Method; io.name = "indexOf";
        io.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            if (a.empty()) return Value::intg(-1);
            auto pos = s.find(a[0].toString());
            return Value::intg(pos == std::string::npos ? -1 : static_cast<int32_t>(pos));
        };
        c->classDef->instanceMembers.push_back(io);
        // FIX-2026-020：String.replace 缺失——换装关的 onListClick1 用
        // int(e.target.name.replace('a','')) 取物品序号，replace 不存在时表达式
        // 得 undefined → gotoAndStop(0) 把 LV 部件重置回底帧，点击任何装饰都
        // 表现为「没反应」。AS3 语义：pattern 为字符串时只替换第一处。
        // AS3 的 String.replace 还接受 RegExp + 替换函数。spill.localisation 的
        // LocalizedTextField 就用 text.replace(new RegExp("{([^{}]*)","g"), replaceFn)
        // 把 "{key}" 换成语言包文案；此前只按普通子串处理，RegExp 的 toString()
        // （"/{...}/g"）永远匹配不到，占位符原样保留。
        Member rp; rp.kind = Member::Method; rp.name = "replace";
        rp.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            if (a.size() < 2) return Value::str(s);
            // 替换串里的 $&、$1..$9、$$ 展开（AS3 与 JS 一致）。
            auto expandRep = [](const std::string& rep, const std::smatch& m) {
                std::string r;
                for (std::size_t i = 0; i < rep.size(); ++i) {
                    if (rep[i] == '$' && i + 1 < rep.size()) {
                        const char n = rep[i + 1];
                        if (n == '&') { r += m.str(0); ++i; continue; }
                        if (n == '$') { r += '$'; ++i; continue; }
                        if (n >= '0' && n <= '9') {
                            const std::size_t g = static_cast<std::size_t>(n - '0');
                            if (g < m.size() && m[g].matched) r += m[g].str();
                            ++i; continue;
                        }
                    }
                    r += rep[i];
                }
                return r;
            };
            auto isFn = [](const Value& v) {
                return v.kind == VKind::Object && v.obj &&
                       (v.obj->props.count("$method") || v.obj->props.count("$native"));
            };
            if (a[0].kind == VKind::Object && a[0].obj) {
                auto reo = a[0].obj;
                auto pi = reo->props.find("$pattern");
                if (pi != reo->props.end()) {
                    std::regex_constants::syntax_option_type opt = std::regex_constants::ECMAScript;
                    auto ic = reo->props.find("ignoreCase");
                    if (ic != reo->props.end() && ic->second.toBool())
                        opt |= std::regex_constants::icase;
                    auto gl = reo->props.find("global");
                    const bool global = gl != reo->props.end() && gl->second.toBool();
                    std::regex re;
                    try { re = std::regex(asRegexPatternCompat(pi->second.toString()), opt); }
                    catch (const std::regex_error&) { return Value::str(s); }
                    std::string out;
                    std::size_t last = 0, search = 0;
                    std::smatch m;
                    while (search <= s.size() &&
                           std::regex_search(s.cbegin() + static_cast<std::ptrdiff_t>(search), s.cend(), m, re)) {
                        const std::size_t pos = search + static_cast<std::size_t>(m.position(0));
                        out.append(s, last, pos - last);
                        std::string rep;
                        if (isFn(a[1])) {
                            std::vector<Value> args;
                            args.push_back(Value::str(m.str(0)));
                            for (std::size_t g = 1; g < m.size(); ++g)
                                args.push_back(m[g].matched ? Value::str(m[g].str()) : Value::undefined());
                            args.push_back(Value::intg(static_cast<int32_t>(pos)));
                            args.push_back(Value::str(s));
                            rep = invokeValue(a[1], args, nullptr).toString();
                        } else {
                            rep = expandRep(a[1].toString(), m);
                        }
                        out += rep;
                        const std::size_t len = m.length(0);
                        last = pos + len;
                        if (!global) break;
                        if (len == 0) {
                            if (last < s.size()) { out.push_back(s[last]); ++last; }
                        }
                        search = last;
                    }
                    out.append(s, last, std::string::npos);
                    return Value::str(out);
                }
            }
            std::string pat = a[0].toString();
            if (pat.empty()) return Value::str(s);
            auto pos = s.find(pat);
            if (pos == std::string::npos) return Value::str(s);
            std::string rep = a[1].toString();
            // 非 RegExp 时 $& 仍展开为匹配串。
            std::string expanded;
            for (std::size_t i = 0; i < rep.size(); ++i) {
                if (rep[i] == '$' && i + 1 < rep.size() && rep[i + 1] == '&') { expanded += pat; ++i; }
                else if (rep[i] == '$' && i + 1 < rep.size() && rep[i + 1] == '$') { expanded += '$'; ++i; }
                else expanded += rep[i];
            }
            return Value::str(s.substr(0, pos) + expanded + s.substr(pos + pat.size()));
        };
        c->classDef->instanceMembers.push_back(rp);
        Member up; up.kind = Member::Method; up.name = "toUpperCase";
        up.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            for (auto& ch : s) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 32);
            return Value::str(s);
        };
        c->classDef->instanceMembers.push_back(up);
        Member lo; lo.kind = Member::Method; lo.name = "toLowerCase";
        lo.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("$str");
            std::string s = (p != self->props.end()) ? p->second.s : std::string();
            for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
            return Value::str(s);
        };
        c->classDef->instanceMembers.push_back(lo);
    }

    // ---- Math ----
    {
        auto c = mkClass("Math", ObjKind::Math);
        auto addMath = [&](const char* n, int nargs, NativeFn fn) {
            Member m; m.kind = Member::Method; m.name = n; m.native = fn;
            c->classDef->staticMembers.push_back(m);
        };
        auto addConst = [&](const char* n, double v) {
            Member m; m.kind = Member::Const; m.name = n; m.defaultValue = Value::num(v);
            m.isStatic = true;
            c->classDef->staticMembers.push_back(m);
        };
        addMath("abs", 1, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.empty() ? 0.0 : std::fabs(a[0].toNumber())); });
        addMath("floor", 1, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.empty() ? 0.0 : std::floor(a[0].toNumber())); });
        addMath("ceil", 1, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.empty() ? 0.0 : std::ceil(a[0].toNumber())); });
        addMath("round", 1, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.empty() ? 0.0 : std::round(a[0].toNumber())); });
        addMath("sqrt", 1, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.empty() ? 0.0 : std::sqrt(a[0].toNumber())); });
        addMath("pow", 2, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.size() < 2 ? 0.0 : std::pow(a[0].toNumber(), a[1].toNumber())); });
        // Math.random 用固定种子保证逐帧可复现；SWF_AS_SEED 可显式指定种子。
        addMath("random", 0, [](std::shared_ptr<Object>, const std::vector<Value>&) {
            static const bool seeded = [] {
                const char* s = std::getenv("SWF_AS_SEED");
                std::srand(s ? static_cast<unsigned>(std::strtoul(s, nullptr, 10)) : 1u);
                return true;
            }();
            (void)seeded;
            return Value::num(static_cast<double>(std::rand()) / RAND_MAX); });
        addMath("max", 0, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            if (a.empty()) return Value::num(-INFINITY);
            double r = asNumber(a[0]);
            for (std::size_t i = 1; i < a.size(); ++i) r = std::fmax(r, asNumber(a[i]));
            return Value::num(r); });
        addMath("min", 0, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            if (a.empty()) return Value::num(INFINITY);
            double r = asNumber(a[0]);
            for (std::size_t i = 1; i < a.size(); ++i) r = std::fmin(r, asNumber(a[i]));
            return Value::num(r); });
        for (const auto& mf : {std::make_pair("sin",  (double(*)(double))&std::sin),
                               std::make_pair("cos",  (double(*)(double))&std::cos),
                               std::make_pair("tan",  (double(*)(double))&std::tan),
                               std::make_pair("asin", (double(*)(double))&std::asin),
                               std::make_pair("acos", (double(*)(double))&std::acos),
                               std::make_pair("atan", (double(*)(double))&std::atan),
                               std::make_pair("log",  (double(*)(double))&std::log),
                               std::make_pair("exp",  (double(*)(double))&std::exp)}) {
            addMath(mf.first, 1, [f = mf.second](std::shared_ptr<Object>,
                                                 const std::vector<Value>& a) {
                return Value::num(a.empty() ? 0.0 : f(asNumber(a[0]))); });
        }
        addMath("atan2", 2, [](std::shared_ptr<Object>, const std::vector<Value>& a) {
            return Value::num(a.size() < 2 ? 0.0 : std::atan2(asNumber(a[0]), asNumber(a[1]))); });
        addConst("PI", 3.14159265358979323846);
        addConst("E", 2.7182818284590452354);
    }

    // ---- Number ----
    {
        auto c = mkClass("Number", ObjKind::Number);
        Member tv; tv.kind = Member::Method; tv.name = "toString";
        tv.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("$num");
            return Value::str(p != self->props.end() ? p->second.toString() : "0");
        };
        c->classDef->instanceMembers.push_back(tv);
        Member tf; tf.kind = Member::Method; tf.name = "toFixed";
        tf.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            auto p = self->props.find("$num");
            double v = (p != self->props.end()) ? p->second.toNumber() : 0.0;
            int digits = a.empty() ? 0 : a[0].toInt();
            char buf[64];
            snprintf(buf, sizeof(buf), "%.*f", digits, v);
            return Value::str(std::string(buf));
        };
        c->classDef->instanceMembers.push_back(tf);
        globals_->props["parseFloat"] = Value::undefined();
        globals_->props["isNaN"] = Value::undefined();
    }

    // ---- int / uint / Boolean ----
    for (const char* tn : {"int", "uint", "Boolean"}) {
        auto c = mkClass(tn, ObjKind::Number);
        Member tv; tv.kind = Member::Method; tv.name = "toString";
        tv.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("$num");
            return Value::str(p != self->props.end() ? p->second.toString() : "0");
        };
        c->classDef->instanceMembers.push_back(tv);
    }

    // ---- Function ----
    {
        auto c = mkClass("Function", ObjKind::Function);
        Member cl; cl.kind = Member::Method; cl.name = "call";
        cl.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::undefined();
            auto mi = self->props.find("$method");
            if (mi == self->props.end()) return Value::undefined();
            uint32_t midx = mi->second.u;
            if (midx >= abc_.methods.size()) return Value::undefined();
            int bi = abc_.methods[midx].bodyIndex;
            if (bi < 0 || bi >= static_cast<int>(abc_.methodBodies.size())) return Value::undefined();
            std::vector<Value> args(a.size() > 1 ? a.size() - 1 : 0);
            for (size_t k = 1; k < a.size(); ++k) args[k - 1] = a[k];
            auto th = a.empty() ? nullptr : (a[0].kind == VKind::Object ? a[0].obj : nullptr);
            return exec(abc_.methodBodies[bi], args, th);
        };
        c->classDef->instanceMembers.push_back(cl);
        Member ap; ap.kind = Member::Method; ap.name = "apply";
        ap.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::undefined();
            auto mi = self->props.find("$method");
            if (mi == self->props.end()) return Value::undefined();
            uint32_t midx = mi->second.u;
            if (midx >= abc_.methods.size()) return Value::undefined();
            int bi = abc_.methods[midx].bodyIndex;
            if (bi < 0 || bi >= static_cast<int>(abc_.methodBodies.size())) return Value::undefined();
            std::vector<Value> args;
            if (a.size() > 1 && a[1].kind == VKind::Object && a[1].obj) {
                auto arr = a[1].obj;
                int n = arr->props.count("$length") ? arr->props["$length"].toInt() : 0;
                for (int k = 0; k < n; ++k) {
                    auto it = arr->props.find(std::to_string(k));
                    if (it != arr->props.end()) args.push_back(it->second);
                }
            }
            auto th = a.empty() ? nullptr : (a[0].kind == VKind::Object ? a[0].obj : nullptr);
            return exec(abc_.methodBodies[bi], args, th);
        };
        c->classDef->instanceMembers.push_back(ap);
    }

    // ---- Date ----
    {
        auto c = mkClass("Date", ObjKind::Generic);
        c->classDef->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            double ms = 0;
            if (a.empty()) {
                ms = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            } else if (a.size() == 1) {
                ms = asNumber(a[0]);
            } else {
                std::tm t{};
                t.tm_year = a[0].toInt() - 1900;
                t.tm_mon = a.size() > 1 ? a[1].toInt() : 0;
                t.tm_mday = a.size() > 2 ? a[2].toInt() : 1;
                t.tm_hour = a.size() > 3 ? a[3].toInt() : 0;
                t.tm_min = a.size() > 4 ? a[4].toInt() : 0;
                t.tm_sec = a.size() > 5 ? a[5].toInt() : 0;
                t.tm_isdst = -1;
                ms = static_cast<double>(std::mktime(&t)) * 1000.0 +
                     (a.size() > 6 ? a[6].toNumber() : 0.0);
            }
            if (self) self->props["$time"] = Value::num(ms);
            return Value::undefined();
        };
        auto add = [&](const char* n, NativeFn fn) {
            Member m; m.kind = Member::Method; m.name = n; m.native = std::move(fn);
            c->classDef->instanceMembers.push_back(m);
        };
        add("getTime", [](std::shared_ptr<Object> self, const std::vector<Value>&) {
            return Value::num(dateTimeOf(self)); });
        add("valueOf", [](std::shared_ptr<Object> self, const std::vector<Value>&) {
            return Value::num(dateTimeOf(self)); });
        add("setTime", [](std::shared_ptr<Object> self, const std::vector<Value>& a) {
            const double ms = a.empty() ? 0.0 : asNumber(a[0]);
            if (self) self->props["$time"] = Value::num(ms);
            return Value::num(ms); });
        struct DateGetter { const char* name; int which; bool local; };
        const DateGetter getters[] = {
            {"getFullYear", 0, true},   {"getMonth", 1, true},
            {"getDate", 2, true},       {"getDay", 3, true},
            {"getHours", 4, true},      {"getMinutes", 5, true},
            {"getSeconds", 6, true},
            {"getUTCFullYear", 0, false}, {"getUTCMonth", 1, false},
            {"getUTCDate", 2, false},     {"getUTCDay", 3, false},
            {"getUTCHours", 4, false},    {"getUTCMinutes", 5, false},
            {"getUTCSeconds", 6, false},
        };
        for (const auto& g : getters) {
            add(g.name, [w = g.which, loc = g.local](std::shared_ptr<Object> self,
                                                      const std::vector<Value>&) {
                return Value::intg(dateField(dateTm(dateTimeOf(self), loc), w)); });
        }
        add("getMilliseconds", [](std::shared_ptr<Object> self, const std::vector<Value>&) {
            const double ms = dateTimeOf(self);
            return Value::intg(static_cast<int32_t>(std::fmod(std::fmod(ms, 1000.0) + 1000.0, 1000.0))); });
        add("getTimezoneOffset", [](std::shared_ptr<Object> self, const std::vector<Value>&) {
            const std::tm lt = dateTm(dateTimeOf(self), true);
            const std::tm gt = dateTm(dateTimeOf(self), false);
            const int diff = (lt.tm_yday - gt.tm_yday) * 1440 +
                             (lt.tm_hour - gt.tm_hour) * 60 + (lt.tm_min - gt.tm_min);
            return Value::num(-static_cast<double>(diff)); });
        add("getUTCMilliseconds", [](std::shared_ptr<Object> self, const std::vector<Value>&) {
            const double ms = dateTimeOf(self);
            return Value::intg(static_cast<int32_t>(std::fmod(std::fmod(ms, 1000.0) + 1000.0, 1000.0))); });
        // which: 0=年 1=月 2=日 4=时 5=分 6=秒 7=毫秒
        struct DateSetter { const char* name; int which; bool local; };
        const DateSetter setters[] = {
            {"setFullYear", 0, true}, {"setMonth", 1, true}, {"setDate", 2, true},
            {"setHours", 4, true}, {"setMinutes", 5, true}, {"setSeconds", 6, true},
            {"setMilliseconds", 7, true},
            {"setUTCFullYear", 0, false}, {"setUTCMonth", 1, false}, {"setUTCDate", 2, false},
            {"setUTCHours", 4, false}, {"setUTCMinutes", 5, false}, {"setUTCSeconds", 6, false},
            {"setUTCMilliseconds", 7, false},
        };
        for (const auto& s : setters) {
            add(s.name, [w = s.which, loc = s.local](std::shared_ptr<Object> self,
                                                     const std::vector<Value>& a) -> Value {
                const double ms = dateTimeOf(self);
                const double arg = a.empty() ? 0.0 : asNumber(a[0]);
                const double millis = std::fmod(std::fmod(ms, 1000.0) + 1000.0, 1000.0);
                double out;
                if (w == 7) {
                    out = std::floor(ms / 1000.0) * 1000.0 + arg;
                } else {
                    std::tm t = dateTm(ms, loc);
                    switch (w) {
                        case 0: t.tm_year = static_cast<int>(arg) - 1900; break;
                        case 1: t.tm_mon = static_cast<int>(arg); break;
                        case 2: t.tm_mday = static_cast<int>(arg); break;
                        case 4: t.tm_hour = static_cast<int>(arg); break;
                        case 5: t.tm_min = static_cast<int>(arg); break;
                        case 6: t.tm_sec = static_cast<int>(arg); break;
                        default: break;
                    }
                    out = dateAssemble(t, loc, millis);
                }
                if (self) self->props["$time"] = Value::num(out);
                return Value::num(out); });
        }
        struct DateFmt { const char* name; int which; };
        const DateFmt fmts[] = {
            {"toString", 0}, {"toLocaleString", 0}, {"toUTCString", 1}, {"toGMTString", 1},
            {"toISOString", 2}, {"toJSON", 2}, {"toDateString", 3}, {"toLocaleDateString", 3},
            {"toTimeString", 4}, {"toLocaleTimeString", 4},
        };
        for (const auto& f : fmts) {
            add(f.name, [w = f.which](std::shared_ptr<Object> self,
                                      const std::vector<Value>&) -> Value {
                return Value::str(dateFormat(dateTimeOf(self), w)); });
        }
    }

    // ---- JSON ----
    {
        auto c = mkClass("JSON", ObjKind::Generic);
        Member st; st.kind = Member::Method; st.name = "stringify"; st.isStatic = true;
        st.native = [](std::shared_ptr<Object>, const std::vector<Value>& a) -> Value {
            if (a.empty()) return Value::undefined();
            const std::string out = jsonStringify(a[0], 0);
            return out.empty() ? Value::undefined() : Value::str(out);
        };
        c->classDef->staticMembers.push_back(st);
        Member ps; ps.kind = Member::Method; ps.name = "parse"; ps.isStatic = true;
        ps.native = [this](std::shared_ptr<Object>, const std::vector<Value>& a) -> Value {
            if (a.empty() || a[0].kind != VKind::String) return Value::undefined();
            std::size_t p = 0;
            Value v;
            if (!jsonParseValue(*this, a[0].s, p, v, 0)) return Value::undefined();
            jsonSkipWs(a[0].s, p);
            if (p != a[0].s.size()) return Value::undefined();
            if (a.size() > 1 && jsonIsCallable(a[1]))
                return jsonRevive(*this, a[1], "", v, 0);
            return v;
        };
        c->classDef->staticMembers.push_back(ps);
    }

    // ---- ContextMenu（右键菜单；游戏常用 hideBuiltInItems 隐藏内置项）----
    {
        auto c = mkClass("ContextMenu", ObjKind::Generic);
        globals_->props["flash.ui.ContextMenu"] = Value::object(c);
        c->classDef->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (self) {
                auto a = std::make_shared<Object>();
                a->kind = ObjKind::Array;
                a->className = "Array";
                a->props["$length"] = Value::intg(0);
                self->props["customItems"] = Value::object(a);
            }
            return Value::undefined();
        };
        Member h; h.kind = Member::Method; h.name = "hideBuiltInItems";
        h.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (self) {
                auto bi = std::make_shared<Object>();
                bi->className = "ContextMenuBuiltInItems";
                for (const char* k : {"save", "zoom", "quality", "play", "loop", "rewind",
                                      "forwardAndBack", "print", "showAll", "normalView"})
                    bi->props[k] = Value::boolean(false);
                self->props["builtInItems"] = Value::object(bi);
            }
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(h);
    }

    // ---- Stage ----
    {
        auto c = mkClass("Stage", ObjKind::Stage);
        Member sw; sw.kind = Member::Getter; sw.name = "stageWidth";
        sw.native = [this](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
            return Value::num((movie_.frameSize.x1 - movie_.frameSize.x0) / 20.0);
        };
        c->classDef->instanceMembers.push_back(sw);
        Member sh; sh.kind = Member::Getter; sh.name = "stageHeight";
        sh.native = [this](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
            return Value::num((movie_.frameSize.y1 - movie_.frameSize.y0) / 20.0);
        };
        c->classDef->instanceMembers.push_back(sh);
        Member fr; fr.kind = Member::Getter; fr.name = "frameRate";
        fr.native = [this](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
            return Value::num(movie_.frameRate);
        };
        c->classDef->instanceMembers.push_back(fr);
        // stage.loaderInfo：与 DisplayObject.loaderInfo 同语义（本地整片加载），
        // preloader 脚本普遍经 stage.loaderInfo 取进度。
        Member sli; sli.kind = Member::Getter; sli.name = "loaderInfo";
        sli.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::nullv();
            auto& cache = self->props["loaderInfo"];
            if (cache.kind == VKind::Object && cache.obj) return cache;
            auto info = newObject(ObjKind::Generic, "LoaderInfo");
            info->props["bytesLoaded"] = Value::intg(100);
            info->props["bytesTotal"] = Value::intg(100);
            info->props["url"] = Value::str("file://local.swf");
            if (self->display)
                info->props["content"] = Value::object(self);
            info->props["contentLoaderInfo"] = Value::object(info);
            loaderInfos_.push_back(info);
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] stage.loaderInfo accessed\n");
            cache = Value::object(info);
            return cache;
        };
        c->classDef->instanceMembers.push_back(sli);
    }

    // ---- Event ----
    {
        auto c = mkClass("Event", ObjKind::Event);
        Member tp; tp.kind = Member::Getter; tp.name = "type";
        tp.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("type");
            return p != self->props.end() ? p->second : Value::str("");
        };
        c->classDef->instanceMembers.push_back(tp);
        for (const char* pn : {"target", "currentTarget", "bubbles", "cancelable"}) {
            Member g; g.kind = Member::Getter; g.name = pn;
            g.native = [pn](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                auto p = self->props.find(pn);
                return p != self->props.end() ? p->second : Value::nullv();
            };
            c->classDef->instanceMembers.push_back(g);
        }
        // new Event(type, bubbles=false, cancelable=false)：完整初始化事件流字段。
        c->classDef->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            initEventProps(self, a.empty() ? Value::str("") : a[0],
                           a.size() > 1 && a[1].toBool(), a.size() > 2 && a[2].toBool());
            return Value::undefined();
        };
        Member ph; ph.kind = Member::Getter; ph.name = "eventPhase";
        ph.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto p = self->props.find("eventPhase");
            return p != self->props.end() ? p->second : Value::intg(2);
        };
        c->classDef->instanceMembers.push_back(ph);
        for (const char* mn : {"stopPropagation", "stopImmediatePropagation",
                              "preventDefault", "isDefaultPrevented", "clone"}) {
            Member m; m.kind = Member::Method; m.name = mn;
            m.native = [mn](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::undefined();
                const std::string n = mn;
                if (n == "stopPropagation") self->props["$stop"] = Value::boolean(true);
                else if (n == "stopImmediatePropagation") {
                    self->props["$stop"] = Value::boolean(true);
                    self->props["$stopImmediate"] = Value::boolean(true);
                } else if (n == "preventDefault") {
                    auto c = self->props.find("cancelable");
                    if (c != self->props.end() && c->second.toBool())
                        self->props["$defaultPrevented"] = Value::boolean(true);
                } else if (n == "isDefaultPrevented") {
                    auto p = self->props.find("$defaultPrevented");
                    return Value::boolean(p != self->props.end() && p->second.toBool());
                } else if (n == "clone") {
                    auto o = std::make_shared<Object>();
                    o->kind = ObjKind::Event;
                    o->className = self->className;
                    o->cls = self->cls;
                    o->props = self->props;
                    o->props["target"] = Value::nullv();
                    o->props["currentTarget"] = Value::nullv();
                    o->props["eventPhase"] = Value::intg(2);
                    o->props["$stop"] = Value::boolean(false);
                    o->props["$stopImmediate"] = Value::boolean(false);
                    return Value::object(o);
                }
                return Value::undefined();
            };
            c->classDef->instanceMembers.push_back(m);
        }
        for (const auto& pc : {std::make_pair("CAPTURING_PHASE", 1),
                               std::make_pair("AT_TARGET", 2),
                               std::make_pair("BUBBLING_PHASE", 3)}) {
            Member m; m.kind = Member::Const; m.name = pc.first;
            m.isStatic = true; m.defaultValue = Value::intg(pc.second);
            c->classDef->staticMembers.push_back(m);
        }
        struct { const char* name; const char* val; } consts[] = {
            {"ENTER_FRAME", "enterFrame"}, {"FRAME_CONSTRUCTED", "frameConstructed"},
            {"EXIT_FRAME", "exitFrame"}, {"ADDED_TO_STAGE", "addedToStage"},
            {"REMOVED_FROM_STAGE", "removedFromStage"}, {"ADDED", "added"},
            {"REMOVED", "removed"}, {"COMPLETE", "complete"}, {"CHANGE", "change"},
            {"ACTIVATE", "activate"}, {"DEACTIVATE", "deactivate"}, {"CANCEL", "cancel"},
            {"CLOSE", "close"}, {"CONNECT", "connect"}, {"INIT", "init"},
            {"OPEN", "open"}, {"RESIZE", "resize"}, {"SELECT", "select"},
            {"UNLOAD", "unload"}, {"TIMER", "timer"}, {"TIMER_COMPLETE", "timerComplete"},
            {"SCROLL", "scroll"}, {"SOUND_COMPLETE", "soundComplete"}, {"RENDER", "render"},
            {"MOUSE_LEAVE", "mouseLeave"},
        };
        for (const auto& k : consts) {
            Member en; en.kind = Member::Method; en.name = k.name; en.isStatic = true;
            en.defaultValue = Value::str(k.val);
            c->classDef->staticMembers.push_back(en);
        }
    }

    // ---- TimerEvent：Timer 派发的事件类型常量与 type/target getter ----
    {
        auto c = mkClass("TimerEvent", ObjKind::Event);
        c->classDef->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (self) {
                self->props["type"] = a.empty() ? Value::str("timer") : a[0];
                if (a.size() > 1) self->props["bubbles"] = a[1];
                if (a.size() > 2) self->props["cancelable"] = a[2];
            }
            return Value::undefined();
        };
        for (const auto& k : {std::make_pair("TIMER", "timer"),
                              std::make_pair("TIMER_COMPLETE", "timerComplete")}) {
            Member en; en.kind = Member::Method; en.name = k.first; en.isStatic = true;
            en.defaultValue = Value::str(k.second);
            c->classDef->staticMembers.push_back(en);
        }
        for (const char* n : {"type", "target", "currentTarget", "bubbles", "cancelable"}) {
            Member g; g.kind = Member::Getter; g.name = n;
            g.native = [n](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::nullv();
                auto p = self->props.find(n);
                return p == self->props.end() ? Value::nullv() : p->second;
            };
            c->classDef->instanceMembers.push_back(g);
        }
    }

    // ---- ProgressEvent：Loader / URLLoader 的进度事件 ----
    // preloader 普遍用 ProgressEvent.PROGRESS 注册监听并读 bytesLoaded/bytesTotal。
    // 此前完全没有这个类：常量解析成 undefined，监听被注册在 "undefined" 键上，
    // 加载事件永远收不到，预加载条恒停在 0%。
    {
        auto c = mkClass("ProgressEvent", ObjKind::Event);
        c->classDef->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::undefined();
            initEventProps(self, a.empty() ? Value::str("progress") : a[0],
                           a.size() > 1 && a[1].toBool(), a.size() > 2 && a[2].toBool());
            self->props["bytesLoaded"] = a.size() > 3 ? a[3] : Value::intg(0);
            self->props["bytesTotal"] = a.size() > 4 ? a[4] : Value::intg(0);
            return Value::undefined();
        };
        for (const char* n : {"bytesLoaded", "bytesTotal"}) {
            Member g; g.kind = Member::Getter; g.name = n;
            g.native = [n](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::intg(0);
                auto p = self->props.find(n);
                return p == self->props.end() ? Value::intg(0) : p->second;
            };
            c->classDef->instanceMembers.push_back(g);
        }
        struct { const char* name; const char* val; } consts[] = {
            {"PROGRESS", "progress"}, {"SOCKET_DATA", "socketData"},
            {"STANDARD_ERROR", "standardError"}, {"STANDARD_WARNING", "standardWarning"},
        };
        for (const auto& k : consts) {
            Member en; en.kind = Member::Method; en.name = k.name; en.isStatic = true;
            en.defaultValue = Value::str(k.val);
            c->classDef->staticMembers.push_back(en);
        }
    }

    // ---- BitmapData / Bitmap：AS3 运行时位图 ----
    // swf3 的大地图完全由 MapData 画进 BitmapData（`bmd.draw(bigMap)`），再
    // copyPixels 成 16×16 的 Bitmap 铺到屏幕上；小地图同理。此前这两个类只是
    // 空壳（没有 draw/copyPixels），Bitmap 也不是显示对象，于是进入游戏后
    // 地图与小地图全空白，只剩 HUD 与治疗面板。
    {
        auto c = mkClass("BitmapData", ObjKind::BitmapData);
        auto cd = c->classDef;
        cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::undefined();
            int w = a.size() > 0 ? a[0].toInt() : 0;
            int h = a.size() > 1 ? a[1].toInt() : 0;
            if (w < 0) w = 0;
            if (h < 0) h = 0;
            const bool transparent = a.size() > 2 ? a[2].toBool() : true;
            const std::uint32_t fill = a.size() > 3 ? a[3].toUInt() : 0xFFFFFFFFu;
            // 超大位图按比例降采样：地表块按 2200×2200 分配，全分辨率保存会占 GB 级内存。
            const double kMaxPixels = 2.0e6;
            double scale = 1.0;
            if (w > 0 && h > 0 && static_cast<double>(w) * h > kMaxPixels)
                scale = std::sqrt(kMaxPixels / (static_cast<double>(w) * h));
            const int pw = static_cast<int>(std::lround(w * scale));
            const int ph = static_cast<int>(std::lround(h * scale));
            self->bdW = w; self->bdH = h;
            self->bdScale = (w > 0 && pw > 0) ? static_cast<double>(pw) / w : 1.0;
            self->bdPixels = std::make_shared<std::vector<std::uint8_t>>(
                static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph) * 4, 0);
            self->props["width"] = Value::intg(w);
            self->props["height"] = Value::intg(h);
            self->props["transparent"] = Value::boolean(transparent);
            if (!transparent) {
                const std::uint8_t r = static_cast<std::uint8_t>((fill >> 16) & 0xFF);
                const std::uint8_t g = static_cast<std::uint8_t>((fill >> 8) & 0xFF);
                const std::uint8_t b = static_cast<std::uint8_t>(fill & 0xFF);
                auto& px = *self->bdPixels;
                for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
                    px[i] = r; px[i + 1] = g; px[i + 2] = b; px[i + 3] = 0xFF;
                }
            }
            return Value::undefined();
        };
        {
            // draw(source)：按 Flash 语义以源对象原点为 (0,0)、1 单位 = 1 像素绘制。
            Member m; m.kind = Member::Method; m.name = "draw";
            m.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self || !self->bdPixels || self->bdW <= 0 || self->bdH <= 0) return Value::undefined();
                if (a.empty() || a[0].kind != VKind::Object || !a[0].obj || !a[0].obj->display)
                    return Value::undefined();
                const int pw = static_cast<int>(std::lround(self->bdW * self->bdScale));
                const int ph = static_cast<int>(std::lround(self->bdH * self->bdScale));
                if (pw <= 0 || ph <= 0) return Value::undefined();
                Matrix m;
                m.sx = m.sy = static_cast<float>(self->bdScale / 20.0);
                // draw(source, matrix, ...)：第二个参数的 AS3 Matrix 把源像素再变换到目标。
                // 小地图正是用 draw(大地图, 缩小矩阵) 生成的，忽略它只会画进左上角一小块，
                // 结果就是一张几乎全黑的圆形小地图。
                if (a.size() > 1 && a[1].kind == VKind::Object && a[1].obj) {
                    const auto& pr = a[1].obj->props;
                    auto pn = [&pr](const char* n, float def) -> float {
                        auto it = pr.find(n);
                        return it == pr.end() ? def : static_cast<float>(it->second.toNumber());
                    };
                    Matrix M;
                    M.sx = pn("a", 1.0f); M.sy = pn("d", 1.0f);
                    M.r0 = pn("c", 0.0f); M.r1 = pn("b", 0.0f);
                    M.tx = pn("tx", 0.0f); M.ty = pn("ty", 0.0f);
                    Matrix B = m;
                    m = M.post(B);
                }
                renderRuntimeObject(a[0].obj->display, m, movie_, self->bdPixels->data(), pw, ph, 0, 1.0f);

                return Value::undefined();
            };
            cd->instanceMembers.push_back(m);
        }
        {
            // copyPixels(source, sourceRect, destPoint)
            Member m; m.kind = Member::Method; m.name = "copyPixels";
            m.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self || !self->bdPixels || a.size() < 3) return Value::undefined();
                if (a[0].kind != VKind::Object || !a[0].obj || !a[0].obj->bdPixels) {

                    return Value::undefined();
                }
                const auto& src = *a[0].obj->bdPixels;
                const int sw = a[0].obj->bdW, sh = a[0].obj->bdH;
                const double ss = a[0].obj->bdScale > 0 ? a[0].obj->bdScale : 1.0;
                const int swp = static_cast<int>(std::lround(sw * ss));
                auto field = [](const Value& v, const char* k, double def) {
                    if (v.kind != VKind::Object || !v.obj) return def;
                    auto it = v.obj->props.find(k);
                    return it == v.obj->props.end() ? def : it->second.toNumber();
                };
                const double rx = field(a[1], "x", 0), ry = field(a[1], "y", 0);
                const double rw = field(a[1], "width", sw), rh = field(a[1], "height", sh);
                const double dx = field(a[2], "x", 0), dy = field(a[2], "y", 0);
                const double ds = self->bdScale > 0 ? self->bdScale : 1.0;
                const int dwp = static_cast<int>(std::lround(self->bdW * ds));
                const int dhp = static_cast<int>(std::lround(self->bdH * ds));
                if (dwp <= 0 || dhp <= 0) return Value::undefined();
                auto& dst = *self->bdPixels;
                const int cols = static_cast<int>(std::lround(rw * ds));
                const int rows = static_cast<int>(std::lround(rh * ds));
                const int ox = static_cast<int>(std::lround(dx * ds));
                std::size_t copied = 0, copiedNz = 0;
                const int oy = static_cast<int>(std::lround(dy * ds));
                for (int j = 0; j < rows; ++j) {
                    for (int i = 0; i < cols; ++i) {
                        const int sx = static_cast<int>(std::lround((rx + i / ds) * ss));
                        const int sy = static_cast<int>(std::lround((ry + j / ds) * ss));
                        if (sx < 0 || sy < 0 || sx >= swp || sy >= sh) continue;
                        const int tx = ox + i, ty = oy + j;
                        if (tx < 0 || ty < 0 || tx >= dwp || ty >= dhp) continue;
                        const std::size_t si = (static_cast<std::size_t>(sy) * swp + sx) * 4;
                        const std::size_t ti = (static_cast<std::size_t>(ty) * dwp + tx) * 4;
                        if (si + 3 >= src.size() || ti + 3 >= dst.size()) continue;
                        dst[ti] = src[si]; dst[ti + 1] = src[si + 1];
                        dst[ti + 2] = src[si + 2]; dst[ti + 3] = src[si + 3];
                        ++copied; if (src[si + 3]) ++copiedNz;
                    }
                }
                return Value::undefined();
            };
            cd->instanceMembers.push_back(m);
        }
        {
            // dispose()/lock()/unlock()：见名知义的空操作，避免脚本走到未解析路径。
            for (const char* mn : {"dispose", "lock", "unlock"}) {
                Member m; m.kind = Member::Method; m.name = mn;
                m.native = [](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
                    return Value::undefined();
                };
                cd->instanceMembers.push_back(m);
            }
        }
    }
    {
        auto c = mkClass("Bitmap", ObjKind::Bitmap);
        auto cd = c->classDef;
        cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display) return Value::undefined();
            if (!a.empty() && a[0].kind == VKind::Object && a[0].obj && a[0].obj->bdPixels) {
                self->display->bdPixels = a[0].obj->bdPixels;
                self->display->bdW = a[0].obj->bdW;
                self->display->bdH = a[0].obj->bdH;
                self->display->bdScale = a[0].obj->bdScale;
                self->props["bitmapData"] = a[0];
            }
            return Value::undefined();
        };
        Member g; g.kind = Member::Getter; g.name = "bitmapData";
        g.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::nullv();
            auto it = self->props.find("bitmapData");
            return it == self->props.end() ? Value::nullv() : it->second;
        };
        cd->instanceMembers.push_back(g);
        Member st; st.kind = Member::Setter; st.name = "bitmapData";
        st.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty()) return Value::undefined();
            if (a[0].kind == VKind::Object && a[0].obj && a[0].obj->bdPixels) {
                self->display->bdPixels = a[0].obj->bdPixels;
                self->display->bdW = a[0].obj->bdW;
                self->display->bdH = a[0].obj->bdH;
                self->display->bdScale = a[0].obj->bdScale;
            }
            self->props["bitmapData"] = a[0];
            return Value::undefined();
        };
        cd->instanceMembers.push_back(st);
    }

    // ---- 其余常用类（Shape / Bitmap / BitmapData / Loader / LoaderInfo / Sound /
    //      SoundChannel / URLLoader / XML / RegExp / ByteArray / Vector / Dictionary /
    //      SharedObject / Error / MouseEvent / KeyboardEvent ----
    for (const char* nm : {"Shape", "Loader", "LoaderInfo",
                           "Sound", "SoundChannel", "URLLoader", "URLRequest", "XML",
                           "XMLList", "RegExp", "ByteArray", "Vector", "Dictionary",
                           "SharedObject", "Error", "MouseEvent", "KeyboardEvent",
                           "TextFormat", "StyleSheet", "Point", "Rectangle", "Matrix", "ColorTransform",
                           "SoundTransform",
                           "Tween", "TweenLite", "TweenMax", "NetConnection", "NetStream"}) {
        auto c = mkClass(nm, ObjKind::Generic);
        auto cd = c->classDef;
        // Error：AS3 代码用 new Error("…") 报错，message/name 若不保存，
        // 未捕获异常的日志只剩 [object Error]，无法定位真正的原因。
        if (std::strcmp(nm, "Error") == 0) {
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (self) {
                    self->props["name"] = Value::str("Error");
                    self->props["message"] = Value::str(a.empty() ? "" : a[0].toString());
                    self->props["errorID"] = Value::intg(a.size() > 1 ? a[1].toInt() : 0);
                }
                return Value::undefined();
            };
        }
        // Point / Rectangle：copyPixels(src, rect, point) 与地图格子定位依赖
        // 这些成员（此前只是空壳类，rect.width / point.x 恒为 undefined）。
        if (std::strcmp(nm, "Point") == 0) {
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                self->props["x"] = Value::num(a.empty() ? 0.0 : a[0].toNumber());
                self->props["y"] = Value::num(a.size() > 1 ? a[1].toNumber() : 0.0);
                return Value::undefined();
            };
        }
        if (std::strcmp(nm, "Rectangle") == 0) {
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                self->props["x"] = Value::num(a.empty() ? 0.0 : a[0].toNumber());
                self->props["y"] = Value::num(a.size() > 1 ? a[1].toNumber() : 0.0);
                self->props["width"] = Value::num(a.size() > 2 ? a[2].toNumber() : 0.0);
                self->props["height"] = Value::num(a.size() > 3 ? a[3].toNumber() : 0.0);
                return Value::undefined();
            };
        }
        const bool isByteArray = std::strcmp(nm, "ByteArray") == 0;
        const bool isXml = std::strcmp(nm, "XML") == 0 || std::strcmp(nm, "XMLList") == 0;
        // 通用：toString（XML/XMLList 用真实序列化实现，稍后单独挂接）
        if (!isXml) {
            Member ts; ts.kind = Member::Method; ts.name = "toString";
            ts.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                std::string cn = self && !self->className.empty() ? self->className : std::string("Object");
                return Value::str("[object " + cn + "]");
            };
            cd->instanceMembers.push_back(ts);
        }
        // 常用无副作用方法；ByteArray 的字节读写方法留给用户可见的真实实现。
        for (const char* mn : {"start", "stop", "play", "close", "load", "reset",
                               "writeByte", "writeBytes", "readByte", "readBytes",
                               "getBytesTotal", "getBytesLoaded", "clear", "flush",
                               "setProperty", "getProperty", "clone", "concat"}) {
            if (isByteArray &&
                (std::strcmp(mn, "writeByte") == 0 || std::strcmp(mn, "writeBytes") == 0 ||
                 std::strcmp(mn, "readByte") == 0 || std::strcmp(mn, "readBytes") == 0 ||
                 std::strcmp(mn, "getBytesTotal") == 0 || std::strcmp(mn, "getBytesLoaded") == 0 ||
                 std::strcmp(mn, "clear") == 0 || std::strcmp(mn, "flush") == 0))
                continue;
            Member m; m.kind = Member::Method; m.name = mn;
            m.native = [](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
                return Value::undefined();
            };
            cd->instanceMembers.push_back(m);
        }
        // ---- RegExp：test()/exec() ----
        // Google Analytics 的 Utils.validateAccount 用 /^UA-\d+-\d+$/ 校验跟踪 ID；
        // 之前 RegExp 只是占位类，test() 返回 undefined，Tracker 构造器因此抛
        // Error("Account ... is not valid.")，ShowScreen 在 GATracker 处中断，
        // 游戏画面永远加不进显示列表（加载屏消失后一片空白）。
        if (std::string(nm) == "RegExp") {
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                self->props["$pattern"] = Value::str(a.empty() ? std::string() : a[0].toString());
                const std::string flags = a.size() > 1 ? a[1].toString() : std::string();
                self->props["global"] = Value::boolean(flags.find('g') != std::string::npos);
                self->props["ignoreCase"] = Value::boolean(flags.find('i') != std::string::npos);
                self->props["multiline"] = Value::boolean(flags.find('m') != std::string::npos);
                self->props["lastIndex"] = Value::intg(0);
                return Value::undefined();
            };
            {
                Member g; g.kind = Member::Getter; g.name = "source";
                g.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                    if (!self) return Value::str("");
                    auto p = self->props.find("$pattern");
                    return p == self->props.end() ? Value::str("") : p->second;
                };
                cd->instanceMembers.push_back(g);
            }
            {
                Member m; m.kind = Member::Method; m.name = "test";
                m.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                    std::smatch mt;
                    return Value::boolean(asRegExpSearch(self, a.empty() ? std::string() : a[0].toString(), mt));
                };
                cd->instanceMembers.push_back(m);
            }
            {
                Member m; m.kind = Member::Method; m.name = "exec";
                m.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                    std::smatch mt;
                    if (!asRegExpSearch(self, a.empty() ? std::string() : a[0].toString(), mt))
                        return Value::nullv();
                    // 无 Vm 上下文时无法分配 Array：用带 $length/索引属性的普通对象近似，
                    // 至少能让 index/length 读取与 for-each 派发走通。
                    auto arr = std::make_shared<Object>();
                    arr->kind = ObjKind::Array;
                    arr->className = "Array";
                    arr->props["0"] = Value::str(mt.str(0));
                    arr->props["$length"] = Value::intg(1);
                    arr->props["index"] = Value::intg(mt.position(0));
                    return Value::object(arr);
                };
                cd->instanceMembers.push_back(m);
            }
        }
        if (std::string(nm) == "MouseEvent" || std::string(nm) == "KeyboardEvent") {
            // new MouseEvent(type, bubbles, cancelable, localX, localY, ...)
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                if (!a.empty()) self->props["type"] = a[0];
                if (a.size() > 3) self->props["localX"] = a[3];
                if (a.size() > 4) self->props["localY"] = a[4];
                return Value::undefined();
            };
            struct { const char* name; const char* val; } mconsts[] = {
                {"CLICK", "click"}, {"DOUBLE_CLICK", "doubleClick"},
                {"MOUSE_DOWN", "mouseDown"}, {"MOUSE_UP", "mouseUp"},
                {"MOUSE_MOVE", "mouseMove"}, {"MOUSE_OVER", "mouseOver"},
                {"MOUSE_OUT", "mouseOut"}, {"ROLL_OVER", "rollOver"},
                {"ROLL_OUT", "rollOut"}, {"MOUSE_WHEEL", "mouseWheel"},
                {"KEY_DOWN", "keyDown"}, {"KEY_UP", "keyUp"},
            };
            for (const auto& k : mconsts) {
                Member en; en.kind = Member::Method; en.name = k.name; en.isStatic = true;
                en.defaultValue = Value::str(k.val);
                cd->staticMembers.push_back(en);
            }
        }
        // IOErrorEvent / SecurityErrorEvent：静态常量常被 preloader 用于注册网络
        // 失败监听；缺省时监听键解析为 undefined，失败路径静默断裂。
        if (std::string(nm) == "IOErrorEvent") {
            Member en; en.kind = Member::Method; en.name = "IO_ERROR"; en.isStatic = true;
            en.defaultValue = Value::str("ioError");
            cd->staticMembers.push_back(en);
        }
        if (std::string(nm) == "SecurityErrorEvent") {
            Member en; en.kind = Member::Method; en.name = "SECURITY_ERROR"; en.isStatic = true;
            en.defaultValue = Value::str("securityError");
            cd->staticMembers.push_back(en);
        }
    }

    // ---- flash.system.Security（AVM2 内建类）----
    // 运行时没有 URL 来源信息，按"具备网络加载能力"统一报告 remote 沙箱：
    // URLLoader.load() 会派发 COMPLETE，SWF 的网络分支因而可正常执行。
    // allowDomain / allowInsecureDomain 在本地沙箱下为 no-op。
    {
        auto c = mkClass("Security", ObjKind::Generic);
        globals_->props["flash.system.Security"] = Value::object(c);
        auto cd = c->classDef;
        Member st; st.kind = Member::Method; st.name = "sandboxType"; st.isStatic = true;
        st.defaultValue = Value::str("remote");
        cd->staticMembers.push_back(st);
        Member ad; ad.kind = Member::Method; ad.name = "allowDomain"; ad.isStatic = true;
        ad.native = [](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
            return Value::undefined();   // 本地沙箱：允许即 no-op
        };
        cd->staticMembers.push_back(ad);
        Member ad2; ad2.kind = Member::Method; ad2.name = "allowInsecureDomain"; ad2.isStatic = true;
        ad2.native = ad.native;
        cd->staticMembers.push_back(ad2);
        Member ld; ld.kind = Member::Method; ld.name = "loadPolicyFile"; ld.isStatic = true;
        ld.native = ad.native;
        cd->staticMembers.push_back(ld);
    }

    // ---- 内建数据 / XML / 补间 / 加载 / 媒体：把占位换成真实运行时语义 ----
    {
        auto classObj = [&](const char* n) -> std::shared_ptr<Object> {
            auto it = globals_->props.find(n);
            return (it != globals_->props.end() && it->second.kind == VKind::Object)
                ? it->second.obj : nullptr;
        };
        auto classDefOf = [&](const char* n) -> std::shared_ptr<ClassDef> {
            auto o = classObj(n);
            return o ? o->classDef : nullptr;
        };
        // 同名成员就地替换：通用占位（load/play/...）不能挡住后面的真实实现，
        // 因为 callMethod / getPropertyImpl 都只取成员链上的第一个匹配。
        auto addMethod = [](const std::shared_ptr<ClassDef>& cd, const char* n,
                            NativeFn fn, bool stat = false) {
            if (!cd) return;
            auto& dst = stat ? cd->staticMembers : cd->instanceMembers;
            for (auto& m : dst) {
                if (m.name != n) continue;
                m.kind = Member::Method; m.isStatic = stat; m.native = std::move(fn);
                return;
            }
            Member m; m.kind = Member::Method; m.name = n; m.isStatic = stat;
            m.native = std::move(fn);
            dst.push_back(m);
        };
        auto noop = [](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
            return Value::undefined();
        };

        // ---- StyleSheet：parseCSS / setStyle / getStyle / styleNames ----
        // 本地化模块常用 `new StyleSheet()` + parseCSS(css) + tf.styleSheet = sheet
        // + tf.htmlText = html 的组合；缺类时 styleSheet 为 undefined，htmlText 里的
        // <span class="..."> 样式全部丢失。
        if (auto cd = classDefOf("StyleSheet")) {
            globals_->props["flash.text.StyleSheet"] = Value::object(classObj("StyleSheet"));
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::undefined();
                auto css = std::make_shared<Object>();
                css->className = "Object";
                self->props["$css"] = Value::object(css);
                return Value::undefined();
            };
            auto cssOf = [](const std::shared_ptr<Object>& self) -> std::shared_ptr<Object> {
                if (!self) return nullptr;
                auto it = self->props.find("$css");
                if (it == self->props.end() || it->second.kind != VKind::Object || !it->second.obj) {
                    auto css = std::make_shared<Object>();
                    css->className = "Object";
                    self->props["$css"] = Value::object(css);
                    return css;
                }
                return it->second.obj;
            };
            addMethod(cd, "parseCSS", [cssOf](std::shared_ptr<Object> self,
                                               const std::vector<Value>& a) -> Value {
                auto css = cssOf(self);
                if (!css || a.empty()) return Value::undefined();
                std::string s = a[0].toString();
                // 去注释
                for (;;) {
                    const std::size_t b = s.find("/*");
                    if (b == std::string::npos) break;
                    const std::size_t e = s.find("*/", b + 2);
                    s.erase(b, e == std::string::npos ? std::string::npos : e + 2 - b);
                }
                std::size_t p = 0;
                while (p < s.size()) {
                    const std::size_t lb = s.find('{', p);
                    if (lb == std::string::npos) break;
                    const std::size_t rb = s.find('}', lb + 1);
                    if (rb == std::string::npos) break;
                    const std::string selectors = htmlTrim(s.substr(p, lb - p));
                    const std::string decls = s.substr(lb + 1, rb - lb - 1);
                    p = rb + 1;
                    if (selectors.empty()) continue;
                    auto styleObj = std::make_shared<Object>();
                    styleObj->className = "Object";
                    std::size_t dp = 0;
                    while (dp < decls.size()) {
                        const std::size_t semi = decls.find(';', dp);
                        const std::string one = decls.substr(dp, semi == std::string::npos ? std::string::npos : semi - dp);
                        const std::size_t colon = one.find(':');
                        if (colon != std::string::npos) {
                            const std::string k = htmlTrim(one.substr(0, colon));
                            const std::string v = htmlTrim(one.substr(colon + 1));
                            if (!k.empty()) styleObj->props[k] = Value::str(v);
                        }
                        if (semi == std::string::npos) break;
                        dp = semi + 1;
                    }
                    std::size_t sp = 0;
                    while (sp <= selectors.size()) {
                        const std::size_t comma = selectors.find(',', sp);
                        const std::string sel = htmlTrim(selectors.substr(
                            sp, comma == std::string::npos ? std::string::npos : comma - sp));
                        if (!sel.empty()) css->props[sel] = Value::object(styleObj);
                        if (comma == std::string::npos) break;
                        sp = comma + 1;
                    }
                }
                return Value::undefined();
            });
            addMethod(cd, "setStyle", [cssOf](std::shared_ptr<Object> self,
                                              const std::vector<Value>& a) -> Value {
                auto css = cssOf(self);
                if (!css || a.size() < 2) return Value::undefined();
                const std::string sel = a[0].toString();
                auto styleObj = std::make_shared<Object>();
                styleObj->className = "Object";
                if (a[1].kind == VKind::Object && a[1].obj)
                    for (const auto& kv : a[1].obj->props)
                        if (kv.first.empty() || kv.first[0] != '$') styleObj->props[kv.first] = kv.second;
                css->props[sel] = Value::object(styleObj);
                return Value::undefined();
            });
            addMethod(cd, "getStyle", [cssOf](std::shared_ptr<Object> self,
                                              const std::vector<Value>& a) -> Value {
                auto css = cssOf(self);
                if (!css || a.empty()) return Value::nullv();
                auto it = css->props.find(a[0].toString());
                return it == css->props.end() ? Value::nullv() : it->second;
            });
            addMethod(cd, "clear", [cssOf](std::shared_ptr<Object> self,
                                           const std::vector<Value>&) -> Value {
                auto css = cssOf(self);
                if (css) css->props.clear();
                return Value::undefined();
            });
            {
                Member g; g.kind = Member::Getter; g.name = "styleNames";
                g.native = [cssOf](std::shared_ptr<Object> self,
                                   const std::vector<Value>&) -> Value {
                    auto arr = std::make_shared<Object>();
                    arr->kind = ObjKind::Array;
                    arr->className = "Array";
                    int n = 0;
                    if (auto css = cssOf(self))
                        for (const auto& kv : css->props)
                            if (!kv.first.empty() && kv.first[0] != '$')
                                arr->props[std::to_string(n++)] = Value::str(kv.first);
                    arr->props["$length"] = Value::intg(n);
                    return Value::object(arr);
                };
                cd->instanceMembers.push_back(g);
            }
        }

        // ---- ByteArray：小端字节缓冲，与 applicationDomain.domainMemory 共享 ----
        if (auto cd = classDefOf("ByteArray")) {
            globals_->props["flash.utils.ByteArray"] = Value::object(classObj("ByteArray"));
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::undefined();
                self->bytes = std::make_shared<std::vector<std::uint8_t>>();
                self->props["position"] = Value::intg(0);
                self->props["endian"] = Value::str("littleEndian");
                return Value::undefined();
            };
            auto getter = [&](const char* n, NativeFn fn) {
                Member m; m.kind = Member::Getter; m.name = n; m.native = std::move(fn);
                cd->instanceMembers.push_back(m);
            };
            getter("length", [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                return Value::intg(static_cast<int32_t>(baBytes(self).size())); });
            getter("bytesAvailable", [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                const std::size_t n = baBytes(self).size(), p = baPos(self);
                return Value::intg(static_cast<int32_t>(n > p ? n - p : 0)); });
            struct BinMethod { const char* name; int width; bool sign, isFloat, write; };
            const BinMethod bms[] = {
                {"readByte", 1, true, false, false},
                {"readUnsignedByte", 1, false, false, false},
                {"readShort", 2, true, false, false},
                {"readUnsignedShort", 2, false, false, false},
                {"readInt", 4, true, false, false},
                {"readUnsignedInt", 4, false, false, false},
                {"readFloat", 4, false, true, false},
                {"readDouble", 8, false, true, false},
                {"writeByte", 1, true, false, true},
                {"writeShort", 2, true, false, true},
                {"writeInt", 4, true, false, true},
                {"writeUnsignedInt", 4, false, false, true},
                {"writeFloat", 4, false, true, true},
                {"writeDouble", 8, false, true, true},
            };
            for (const auto& bm : bms) {
                addMethod(cd, bm.name,
                    [w = bm.width, sg = bm.sign, fl = bm.isFloat, wr = bm.write]
                    (std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                        if (wr) {
                            const double v = a.empty() ? 0.0 : a[0].toNumber();
                            if (fl) baWriteFloat(self, w == 8, v);
                            else baWriteInt(self, w, v);
                            return Value::undefined();
                        }
                        if (fl) return baReadFloat(self, w == 8);
                        return baReadInt(self, w, sg);
                    });
            }
            addMethod(cd, "readBoolean", [](std::shared_ptr<Object> self,
                                            const std::vector<Value>&) -> Value {
                const Value v = baReadInt(self, 1, false);
                return Value::boolean(!v.isUndefined() && v.toBool()); });
            addMethod(cd, "writeBoolean", [](std::shared_ptr<Object> self,
                                             const std::vector<Value>& a) -> Value {
                baWriteInt(self, 1, (a.empty() || !a[0].toBool()) ? 0.0 : 1.0);
                return Value::undefined(); });
            addMethod(cd, "clear", [](std::shared_ptr<Object> self,
                                      const std::vector<Value>&) -> Value {
                baBytes(self).clear(); baSetPos(self, 0); return Value::undefined(); });
            addMethod(cd, "getBytesTotal", [](std::shared_ptr<Object> self,
                                              const std::vector<Value>&) -> Value {
                return Value::intg(static_cast<int32_t>(baBytes(self).size())); });
            addMethod(cd, "getBytesLoaded", [](std::shared_ptr<Object> self,
                                               const std::vector<Value>&) -> Value {
                return Value::intg(static_cast<int32_t>(baBytes(self).size())); });
            addMethod(cd, "flush", noop);
            addMethod(cd, "compress", noop);
            addMethod(cd, "uncompress", noop);
            addMethod(cd, "readUTFBytes", [](std::shared_ptr<Object> self,
                                             const std::vector<Value>& a) -> Value {
                auto& b = baBytes(self);
                const std::size_t p = baPos(self);
                int n = a.empty() ? 0 : std::max(0, a[0].toInt());
                if (p >= b.size() || n == 0) return Value::str("");
                if (static_cast<std::size_t>(n) > b.size() - p) n = static_cast<int>(b.size() - p);
                std::string s(reinterpret_cast<const char*>(b.data() + p),
                              static_cast<std::size_t>(n));
                baSetPos(self, p + static_cast<std::size_t>(n));
                return Value::str(s); });
            addMethod(cd, "writeUTFBytes", [](std::shared_ptr<Object> self,
                                              const std::vector<Value>& a) -> Value {
                const std::string s = a.empty() ? std::string() : a[0].toString();
                if (s.empty()) return Value::undefined();
                auto& b = baBytes(self);
                const std::size_t p = baPos(self);
                if (p + s.size() > b.size()) b.resize(p + s.size(), 0);
                std::memcpy(b.data() + p, s.data(), s.size());
                baSetPos(self, p + s.size());
                return Value::undefined(); });
            addMethod(cd, "readUTF", [](std::shared_ptr<Object> self,
                                        const std::vector<Value>&) -> Value {
                const Value l = baReadInt(self, 2, false);
                if (l.isUndefined()) return Value::undefined();
                const int n = l.toInt();
                auto& b = baBytes(self);
                const std::size_t p = baPos(self);
                if (n <= 0) return Value::str("");
                if (p + static_cast<std::size_t>(n) > b.size()) return Value::undefined();
                std::string s(reinterpret_cast<const char*>(b.data() + p),
                              static_cast<std::size_t>(n));
                baSetPos(self, p + static_cast<std::size_t>(n));
                return Value::str(s); });
            addMethod(cd, "writeUTF", [](std::shared_ptr<Object> self,
                                         const std::vector<Value>& a) -> Value {
                const std::string s = a.empty() ? std::string() : a[0].toString();
                baWriteInt(self, 2, static_cast<double>(static_cast<int>(s.size()) & 0xFFFF));
                if (s.empty()) return Value::undefined();
                auto& b = baBytes(self);
                const std::size_t p = baPos(self);
                if (p + s.size() > b.size()) b.resize(p + s.size(), 0);
                std::memcpy(b.data() + p, s.data(), s.size());
                baSetPos(self, p + s.size());
                return Value::undefined(); });
            addMethod(cd, "writeBytes", [](std::shared_ptr<Object> self,
                                           const std::vector<Value>& a) -> Value {
                if (a.empty() || !a[0].obj) return Value::undefined();
                const auto& src = baBytes(a[0].obj);
                const std::size_t off = a.size() > 1
                    ? static_cast<std::size_t>(std::max(0, a[1].toInt())) : 0;
                if (off >= src.size()) return Value::undefined();
                std::size_t len = a.size() > 2
                    ? static_cast<std::size_t>(std::max(0, a[2].toInt())) : 0;
                if (len == 0 || off + len > src.size()) len = src.size() - off;
                auto& dst = baBytes(self);
                const std::size_t p = baPos(self);
                if (p + len > dst.size()) dst.resize(p + len, 0);
                if (len) std::memcpy(dst.data() + p, src.data() + off, len);
                baSetPos(self, p + len);
                return Value::undefined(); });
            addMethod(cd, "readBytes", [](std::shared_ptr<Object> self,
                                          const std::vector<Value>& a) -> Value {
                if (a.empty() || !a[0].obj) return Value::undefined();
                const auto& src = baBytes(self);
                const std::size_t p = baPos(self);
                if (p >= src.size()) return Value::undefined();
                const std::size_t off = a.size() > 1
                    ? static_cast<std::size_t>(std::max(0, a[1].toInt())) : 0;
                std::size_t len = a.size() > 2
                    ? static_cast<std::size_t>(std::max(0, a[2].toInt())) : 0;
                if (len == 0 || p + len > src.size()) len = src.size() - p;
                auto& dst = baBytes(a[0].obj);
                if (off + len > dst.size()) dst.resize(off + len, 0);
                if (len) std::memcpy(dst.data() + off, src.data() + p, len);
                baSetPos(self, p + len);
                return Value::undefined(); });
        }

        // ---- XML / XMLList（E4X 轻量 DOM）----
        {
            auto xmlCls = classObj("XML");
            auto listCls = classObj("XMLList");
            if (xmlCls) globals_->props["flash.xml.XML"] = Value::object(xmlCls);
            if (listCls) globals_->props["flash.xml.XMLList"] = Value::object(listCls);
            auto xcd = xmlCls ? xmlCls->classDef : nullptr;
            auto lcd = listCls ? listCls->classDef : nullptr;
            if (xcd) {
                xcd->ctor = [this](std::shared_ptr<Object> self,
                                   const std::vector<Value>& a) -> Value {
                    if (!self) return Value::undefined();
                    const std::string text = a.empty() ? std::string() : a[0].toString();
                    const Value parsed = xmlParseToValue(*this, text);
                    if (parsed.obj)
                        for (const auto& kv : parsed.obj->props) self->props[kv.first] = kv.second;
                    return Value::undefined();
                };
            }
            NativeFn nodeRaw = [](std::shared_ptr<Object> self,
                                  const std::vector<Value>&) -> Value {
                if (!self) return Value::str("");
                auto r = self->props.find("$xmlRaw");
                if (r != self->props.end()) return r->second;
                auto t = self->props.find("$xmlText");
                return t == self->props.end() ? Value::str("") : t->second;
            };
            NativeFn listRaw = [](std::shared_ptr<Object> self,
                                  const std::vector<Value>&) -> Value {
                std::string out;
                if (!self) return Value::str(out);
                auto lp = self->props.find("$length");
                const int n = lp == self->props.end() ? 0 : lp->second.toInt();
                for (int i = 0; i < n; ++i) {
                    auto it = self->props.find(std::to_string(i));
                    if (it == self->props.end() || !it->second.obj) continue;
                    const auto& p = it->second.obj->props;
                    auto r = p.find("$xmlRaw");
                    if (r != p.end()) out += r->second.toString();
                    else {
                        auto t = p.find("$xmlText");
                        if (t != p.end()) out += t->second.toString();
                    }
                }
                return Value::str(out);
            };
            auto addXmlCommon = [&](const std::shared_ptr<ClassDef>& cd, bool isList) {
                if (!cd) return;
                NativeFn raw = isList ? listRaw : nodeRaw;
                addMethod(cd, "toString", raw);
                addMethod(cd, "toXMLString", raw);
                addMethod(cd, "valueOf", [](std::shared_ptr<Object> self,
                                            const std::vector<Value>&) -> Value {
                    return Value::object(self); });
                addMethod(cd, "length", [isList](std::shared_ptr<Object> self,
                                                 const std::vector<Value>&) -> Value {
                    if (!isList) return Value::intg(1);
                    if (!self) return Value::intg(0);
                    auto it = self->props.find("$length");
                    return it == self->props.end() ? Value::intg(0) : it->second; });
                addMethod(cd, "child", [isList](std::shared_ptr<Object> self,
                                                const std::vector<Value>& a) -> Value {
                    if (!self) return Value::undefined();
                    const Value key = a.empty() ? Value::intg(0) : a[0];
                    if (isList) {
                        auto it = self->props.find(std::to_string(key.toInt()));
                        return it == self->props.end() ? Value::undefined() : it->second;
                    }
                    int n = 0;
                    const Value* ch = xmlChildValues(self, n);
                    if (!ch || !ch->obj) return Value::undefined();
                    if (key.kind == VKind::Int || key.kind == VKind::UInt ||
                        key.kind == VKind::Number) {
                        auto it = ch->obj->props.find(std::to_string(key.toInt()));
                        return it == ch->obj->props.end() ? Value::undefined() : it->second;
                    }
                    const std::string want = key.toString();
                    for (int i = 0; i < n; ++i) {
                        auto it = ch->obj->props.find(std::to_string(i));
                        if (it == ch->obj->props.end() || !it->second.obj) continue;
                        auto nm = it->second.obj->props.find("$xmlName");
                        if (nm != it->second.obj->props.end() && nm->second.toString() == want)
                            return it->second;
                    }
                    return Value::undefined(); });
                addMethod(cd, "descendants", [this, isList](std::shared_ptr<Object> self,
                                                            const std::vector<Value>& a) -> Value {
                    const std::string want = a.empty() ? std::string("*") : a[0].toString();
                    std::vector<Value> found;
                    if (self) {
                        if (isList) {
                            auto lp = self->props.find("$length");
                            const int n = lp == self->props.end() ? 0 : lp->second.toInt();
                            for (int i = 0; i < n; ++i) {
                                auto it = self->props.find(std::to_string(i));
                                if (it != self->props.end() && it->second.obj)
                                    xmlCollectDescendants(it->second.obj, want, found, 0);
                            }
                        } else xmlCollectDescendants(self, want, found, 0);
                    }
                    auto out = newObject(ObjKind::Array, "XMLList");
                    for (std::size_t k = 0; k < found.size(); ++k)
                        out->props[std::to_string(k)] = found[k];
                    out->props["$length"] = Value::intg(static_cast<int32_t>(found.size()));
                    return Value::object(out); });
                // E4X 的 children() 返回所有子节点，元素节点之外还包括文本节点。
                // Spil 的语言表就是靠 `lang.children()[0].toString()` 取文本：
                // `<en_us>START</en_us>` 的 children() 必须有一项，否则长度 0、
                // 每个语言都写成空串，界面就只剩占位符 {START}。
                addMethod(cd, "children", [isList, this](std::shared_ptr<Object> self,
                                                         const std::vector<Value>&) -> Value {
                    if (isList) return Value::object(self);
                    if (!self) return Value::undefined();
                    auto it = self->props.find("$xmlChildren");
                    auto tx = self->props.find("$xmlText");
                    const std::string txt = tx == self->props.end() ? std::string()
                                                                    : tx->second.toString();
                    if (txt.empty()) return it == self->props.end() ? Value::undefined() : it->second;
                    auto out = newObject(ObjKind::Array, "XMLList");
                    int n = 0;
                    auto tn = newObject(ObjKind::XML, "XML");
                    tn->props["$xmlName"] = Value::str("");
                    tn->props["$xmlText"] = Value::str(txt);
                    tn->props["$xmlRaw"] = Value::str(txt);
                    tn->props["$xmlTextNode"] = Value::boolean(true);
                    out->props[std::to_string(n++)] = Value::object(tn);
                    if (it != self->props.end() && it->second.obj) {
                        auto lp = it->second.obj->props.find("$length");
                        const int cn = lp == it->second.obj->props.end() ? 0 : lp->second.toInt();
                        for (int i = 0; i < cn; ++i) {
                            auto cv = it->second.obj->props.find(std::to_string(i));
                            if (cv != it->second.obj->props.end()) out->props[std::to_string(n++)] = cv->second;
                        }
                    }
                    out->props["$length"] = Value::intg(n);
                    return Value::object(out); });
                addMethod(cd, "elements", [isList](std::shared_ptr<Object> self,
                                                   const std::vector<Value>&) -> Value {
                    if (isList) return Value::object(self);
                    if (!self) return Value::undefined();
                    auto it = self->props.find("$xmlChildren");
                    return it == self->props.end() ? Value::undefined() : it->second; });
                addMethod(cd, "attributes", [](std::shared_ptr<Object> self,
                                               const std::vector<Value>&) -> Value {
                    if (!self) return Value::undefined();
                    auto it = self->props.find("$xmlAttrs");
                    return it == self->props.end() ? Value::undefined() : it->second; });
                addMethod(cd, "attribute", [](std::shared_ptr<Object> self,
                                              const std::vector<Value>& a) -> Value {
                    if (!self || a.empty()) return Value::undefined();
                    auto it = self->props.find("$xmlAttrs");
                    if (it == self->props.end() || !it->second.obj) return Value::undefined();
                    auto av = it->second.obj->props.find(a[0].toString());
                    return av == it->second.obj->props.end() ? Value::undefined() : av->second; });
                addMethod(cd, "name", [](std::shared_ptr<Object> self,
                                         const std::vector<Value>&) -> Value {
                    if (!self) return Value::undefined();
                    auto it = self->props.find("$xmlName");
                    return it == self->props.end() ? Value::undefined() : it->second; });
                addMethod(cd, "localName", [](std::shared_ptr<Object> self,
                                              const std::vector<Value>&) -> Value {
                    if (!self) return Value::undefined();
                    auto it = self->props.find("$xmlName");
                    if (it == self->props.end()) return Value::undefined();
                    const std::string n = it->second.toString();
                    const std::size_t colon = n.find(':');
                    return Value::str(colon == std::string::npos ? n : n.substr(colon + 1)); });
                addMethod(cd, "text", [](std::shared_ptr<Object> self,
                                         const std::vector<Value>&) -> Value {
                    if (!self) return Value::undefined();
                    auto it = self->props.find("$xmlText");
                    return it == self->props.end() ? Value::str("") : it->second; });
                addMethod(cd, "nodeKind", [](std::shared_ptr<Object> self,
                                             const std::vector<Value>&) -> Value {
                    if (self && self->props.count("$xmlTextNode")) return Value::str("text");
                    return Value::str("element"); });
                addMethod(cd, "hasSimpleContent", [](std::shared_ptr<Object> self,
                                                     const std::vector<Value>&) -> Value {
                    int n = 0; xmlChildValues(self, n); return Value::boolean(n == 0); });
                addMethod(cd, "hasComplexContent", [](std::shared_ptr<Object> self,
                                                      const std::vector<Value>&) -> Value {
                    int n = 0; xmlChildValues(self, n); return Value::boolean(n != 0); });
                for (const char* mn : {"appendChild", "prependChild", "setAttribute",
                                       "insertChildAfter", "insertChildBefore", "setChildren",
                                       "setName", "setNamespace", "replace", "copy",
                                       "normalize", "toJSON"})
                    addMethod(cd, mn, noop);
            };
            addXmlCommon(xcd, false);
            addXmlCommon(lcd, true);
            if (lcd) {
                addMethod(lcd, "getItemAt", [](std::shared_ptr<Object> self,
                                               const std::vector<Value>& a) -> Value {
                    if (!self || a.empty()) return Value::undefined();
                    auto it = self->props.find(std::to_string(a[0].toInt()));
                    return it == self->props.end() ? Value::undefined() : it->second; });
            }
        }

        // ---- TweenLite / TweenMax / Tween：按虚拟时钟插值目标属性 ----
        // vars 中除保留键外的每个数值属性都是一条补间；delay/onComplete 按 AS3 语义处理。
        static const std::vector<std::string> kReservedVars = {
            "delay", "ease", "easeParams", "onComplete", "onCompleteParams", "onCompleteScope",
            "onUpdate", "onUpdateParams", "onStart", "onStartParams", "useFrames",
            "immediateRender", "overwrite", "paused", "repeat", "repeatDelay", "yoyo",
            "onReverseComplete", "onReverseCompleteParams", "startAt", "visible"
        };
        // SWF_TWEEN_DBG=1：打印每条补间的创建参数。用于判断"悬停没有动画"这类
        // 问题是补间根本没被创建（注册/命中链问题），还是创建了但驱动不对。
        auto logTween = [](int mode, const std::vector<Value>& a) {
            if (!std::getenv("SWF_TWEEN_DBG")) return;
            std::fprintf(stderr, "[tween] mode=%d argc=%zu", mode, a.size());
            // delayedCall(mode 3) 的第二参数是回调，不是时长，不能当数字打印。
            if (mode != 3 && a.size() > 1)
                std::fprintf(stderr, " dur=%.3f", asNumber(a[1]));
            Value vars;
            if (mode == 2 && a.size() > 3) vars = a[3];
            else if (a.size() > 2) vars = a[2];
            if (vars.kind == VKind::Object && vars.obj) {
                std::fprintf(stderr, " vars=");
                for (const auto& kv : vars.obj->props) {
                    if (kv.first.empty() || kv.first[0] == '$') continue;
                    std::fprintf(stderr, " %s", kv.first.c_str());
                    if (kv.first == "ease")
                        std::fprintf(stderr, "=%s",
                                     kv.second.obj ? kv.second.obj->className.c_str() : "?");
                }
            }
            std::fprintf(stderr, "\n");
        };
        auto buildTween = [this, logTween](const std::vector<Value>& a, int mode) -> Value {
            auto handle = newObject(ObjKind::Generic, "Tween");
            logTween(mode, a);
            if (mode == 3) {   // delayedCall(delaySeconds, onComplete, params)
                TweenTask t;
                t.startMs = timerNowMs_;
                t.delayMs = a.empty() ? 0.0 : asNumber(a[0]) * 1000.0;
                t.durationMs = 0.0;
                if (a.size() > 1 && a[1].kind == VKind::Object && a[1].obj) {
                    t.onComplete = a[1];
                    t.hasComplete = true;
                    for (std::size_t k = 2; k < a.size(); ++k) t.completeParams.push_back(a[k]);
                    if (a.size() > 2 && a[2].obj && a[2].obj->kind == ObjKind::Array) {
                        t.completeParams.clear();
                        int n = 0;
                        auto lp = a[2].obj->props.find("$length");
                        if (lp != a[2].obj->props.end()) n = lp->second.toInt();
                        for (int k = 0; k < n; ++k) {
                            auto it = a[2].obj->props.find(std::to_string(k));
                            if (it != a[2].obj->props.end()) t.completeParams.push_back(it->second);
                        }
                    }
                }
                tweens_.push_back(std::move(t));
                return Value::object(handle);
            }
            if (a.size() < 2) return Value::object(handle);
            const double durMs = std::max(0.0, asNumber(a[1]) * 1000.0);
            Value vars, fromVars;
            if (mode == 2) {   // fromTo(target, duration, fromVars, toVars)
                if (a.size() > 2) fromVars = a[2];
                if (a.size() > 3) vars = a[3];
            } else if (a.size() > 2) vars = a[2];
            const Value* varObj = (vars.kind == VKind::Object && vars.obj) ? &vars : nullptr;
            const Value* fromObj = (fromVars.kind == VKind::Object && fromVars.obj) ? &fromVars : nullptr;
            std::vector<std::shared_ptr<Object>> targets;
            if (a[0].kind == VKind::Object && a[0].obj) {
                if (a[0].obj->kind == ObjKind::Array) {
                    int n = 0;
                    auto lp = a[0].obj->props.find("$length");
                    if (lp != a[0].obj->props.end()) n = lp->second.toInt();
                    for (int k = 0; k < n; ++k) {
                        auto it = a[0].obj->props.find(std::to_string(k));
                        if (it != a[0].obj->props.end() && it->second.obj)
                            targets.push_back(it->second.obj);
                    }
                } else targets.push_back(a[0].obj);
            }
            double delayMs = 0.0;
            Value onComplete;
            bool hasComplete = false;
            std::vector<Value> completeParams;
            Value easeFn;
            bool hasEase = false;
            if (varObj) {
                const auto& vp = varObj->obj->props;
                auto dp = vp.find("delay");
                if (dp != vp.end()) delayMs = asNumber(dp->second) * 1000.0;
                // ease 可以是 GreenSock 的 EaseBase 实例（用 getRatio(p)），也可以是
                // 直接传入的函数（TweenLite 允许 ease 为 Function，签名 (p,t,b,c,d)）。
                auto ep = vp.find("ease");
                if (ep != vp.end() && ep->second.obj) { easeFn = ep->second; hasEase = true; }
                auto cp = vp.find("onComplete");
                if (cp != vp.end() && cp->second.obj) { onComplete = cp->second; hasComplete = true; }
                auto pp = vp.find("onCompleteParams");
                if (pp != vp.end()) {
                    if (pp->second.obj && pp->second.obj->kind == ObjKind::Array) {
                        int n = 0;
                        auto lp = pp->second.obj->props.find("$length");
                        if (lp != pp->second.obj->props.end()) n = lp->second.toInt();
                        for (int k = 0; k < n; ++k) {
                            auto it = pp->second.obj->props.find(std::to_string(k));
                            if (it != pp->second.obj->props.end())
                                completeParams.push_back(it->second);
                        }
                    } else completeParams.push_back(pp->second);
                }
            }
            for (auto& tg : targets) {
                TweenTask t;
                t.target = tg;
                t.startMs = timerNowMs_;
                t.durationMs = durMs;
                t.delayMs = delayMs;
                t.onComplete = onComplete;
                t.completeParams = completeParams;
                t.hasComplete = hasComplete;
                t.easeFn = easeFn;
                t.hasEase = hasEase;
                if (varObj) {
                    for (const auto& kv : varObj->obj->props) {
                        if (kv.first.empty() || kv.first[0] == '$' ||
                            std::find(kReservedVars.begin(), kReservedVars.end(), kv.first) !=
                                kReservedVars.end())
                            continue;
                        const double now = getProperty(tg, kv.first).toNumber();
                        double from = now, to = asNumber(kv.second);
                        if (mode == 1) { from = to; to = now; }
                        else if (mode == 2 && fromObj) {
                            auto fv = fromObj->obj->props.find(kv.first);
                            if (fv != fromObj->obj->props.end()) from = asNumber(fv->second);
                        }
                        t.fromTo[kv.first] = {from, to};
                    }
                }
                // GreenSock 默认 overwrite=auto：同一目标上的新补间会终止（kill）旧补间
                // 中正在推进的相同属性，否则快速 mouseOver/mouseOut 重入时旧补间与
                // 新补间同时写同一属性，画面来回拉扯且 tween 队列无限增长。
                if (!t.fromTo.empty()) {
                    bool dbg = std::getenv("SWF_TWEEN_DBG") != nullptr;
                    for (auto it = tweens_.begin(); it != tweens_.end();) {
                        bool sameTarget = it->target && it->target.get() == tg.get();
                        bool overlap = false;
                        if (sameTarget) {
                            for (const auto& kv : t.fromTo) {
                                if (it->fromTo.count(kv.first)) { overlap = true; break; }
                            }
                        }
                        if (sameTarget && overlap) {
                            if (dbg) {
                                std::fprintf(stderr, "[tween-kill] target=%p killedProp=",
                                             (void*)tg.get());
                                for (const auto& kv : it->fromTo)
                                    std::fprintf(stderr, "%s ", kv.first.c_str());
                                std::fprintf(stderr, "byProp=");
                                for (const auto& kv : t.fromTo)
                                    std::fprintf(stderr, "%s ", kv.first.c_str());
                                std::fprintf(stderr, "\n");
                            }
                            it = tweens_.erase(it);
                        } else ++it;
                    }
                }
                tweens_.push_back(std::move(t));
            }
            handle->props["$target"] = a[0];
            handle->props["$duration"] = Value::num(durMs / 1000.0);
            return Value::object(handle);
        };
        for (const char* tn : {"TweenLite", "TweenMax", "Tween"}) {
            auto co = classObj(tn);
            auto cd = co ? co->classDef : nullptr;
            if (!cd) continue;
            if (std::getenv("SWF_CLASS_DBG"))
                std::fprintf(stderr, "  [gs-reg] %s co=%p cd=%p classObject=%p statics=%zu\n",
                             tn, (void*)co.get(), (void*)cd.get(),
                             (void*)cd->classObject.get(), cd->staticMembers.size());
            globals_->props[std::string("com.greensock.") + tn] = Value::object(co);
            globals_->props[std::string("gs.") + tn] = Value::object(co);
            auto wrap = [this, buildTween, cd](int mode) -> NativeFn {
                return [this, buildTween, cd, mode](std::shared_ptr<Object>,
                                                    const std::vector<Value>& a) -> Value {
                    Value h = buildTween(a, mode);
                    if (h.obj) h.obj->cls = cd;
                    return h;
                };
            };
            addMethod(cd, "to", wrap(0), true);
            addMethod(cd, "from", wrap(1), true);
            addMethod(cd, "fromTo", wrap(2), true);
            addMethod(cd, "delayedCall", wrap(3), true);
            addMethod(cd, "killTweensOf", [this](std::shared_ptr<Object>,
                                                 const std::vector<Value>& a) -> Value {
                if (!a.empty()) {
                    auto tp = a[0].obj;
                    tweens_.erase(std::remove_if(tweens_.begin(), tweens_.end(),
                        [tp](const TweenTask& t) { return t.target == tp; }), tweens_.end());
                }
                return Value::undefined(); }, true);
            addMethod(cd, "killAllTweens", [this](std::shared_ptr<Object>,
                                                  const std::vector<Value>&) -> Value {
                tweens_.clear(); return Value::undefined(); }, true);
            addMethod(cd, "killAll", [this](std::shared_ptr<Object>,
                                            const std::vector<Value>&) -> Value {
                tweens_.clear(); return Value::undefined(); }, true);
            addMethod(cd, "kill", [this](std::shared_ptr<Object> self,
                                         const std::vector<Value>&) -> Value {
                if (self) {
                    auto it = self->props.find("$target");
                    auto tp = it == self->props.end() ? nullptr : it->second.obj;
                    tweens_.erase(std::remove_if(tweens_.begin(), tweens_.end(),
                        [tp](const TweenTask& t) { return t.target == tp; }), tweens_.end());
                }
                return Value::undefined(); });
        }

        // ---- flash.text.TextFormat 构造函数 ----
        // AS3 签名：TextFormat(font, size, color, bold, italic, underline, url, target,
        // align, leftMargin, rightMargin, indent, leading)。此前 TextFormat 只是空壳
        // Generic 类，构造实参全部丢弃，`new TextFormat(null, 16, 0xFFFFFF, ...)` 的
        // 白色/字号因此丢失。
        if (auto cd = classDefOf("TextFormat")) {
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                static const char* names[] = {"font", "size", "color", "bold", "italic", "underline",
                                              "url", "target", "align", "leftMargin", "rightMargin",
                                              "indent", "leading"};
                for (std::size_t i = 0; i < a.size() && i < 13; ++i)
                    if (!a[i].isNullOrUndef()) self->props[names[i]] = a[i];
                return Value::undefined();
            };
        }

        // ---- flash.filters：GlowFilter / BlurFilter / DropShadowFilter /
        //      ColorMatrixFilter ----
        // 换装道具的悬停效果是 `curOB.filters = [new GlowFilter(0xFFFFFF,1,10,10)]`
        // 再 `curOB.gotoAndPlay(2)`。此前这几个类完全没注册（上面的 mkClass 名单里
        // 没有它们），而 constructObject 对未注册类**不抛异常**、只返回一个不带任何
        // 参数的空 Generic 对象 —— 于是构造实参（颜色/alpha/blurX/blurY）全部丢失，
        // 再叠加 DisplayObject.filters 赋值没接进渲染层，光晕两头都是断的。
        // 参数名与默认值按 AS3 签名给出；单位换算（像素→twips）在 filters 赋值处做。
        {
            struct FParam { const char* name; double def; };
            struct FSpec { const char* name; std::vector<FParam> params; };
            const FSpec specs[] = {
                {"GlowFilter", {{"color", 0xFF0000}, {"alpha", 1.0}, {"blurX", 6.0}, {"blurY", 6.0},
                                {"strength", 2.0}, {"quality", 1}, {"inner", 0}, {"knockout", 0},
                                {"expanded", 0}}},
                {"BlurFilter", {{"blurX", 4.0}, {"blurY", 4.0}, {"quality", 1}}},
                {"DropShadowFilter", {{"distance", 4.0}, {"angle", 45.0}, {"color", 0}, {"alpha", 1.0},
                                      {"blurX", 4.0}, {"blurY", 4.0}, {"strength", 1.0}, {"quality", 1},
                                      {"inner", 0}, {"knockout", 0}, {"hideObject", 0}}},
                {"ColorMatrixFilter", {{"matrix", 0}}},
            };
            for (const auto& sp : specs) {
                auto c = mkClass(sp.name, ObjKind::Generic);
                globals_->props[std::string("flash.filters.") + sp.name] = Value::object(c);
                auto cd = c->classDef;
                if (!cd) continue;
                const std::vector<FParam> params = sp.params;
                cd->ctor = [params](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                    if (!self) return Value::undefined();
                    for (std::size_t i = 0; i < params.size(); ++i)
                        self->props[params[i].name] =
                            (i < a.size() && !a[i].isNullOrUndef()) ? a[i] : Value::num(params[i].def);
                    return Value::undefined();
                };
            }
        }

        // ---- 加载 / 网络 / 媒体 / 本地存储：无外部 I/O，但对象结构与常用方法完整 ----
        if (auto cd = classDefOf("URLRequest")) {
            globals_->props["flash.net.URLRequest"] = Value::object(classObj("URLRequest"));
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                self->props["url"] = a.empty() ? Value::str("") : a[0];
                self->props["method"] = Value::str("GET");
                self->props["data"] = Value::undefined();
                return Value::undefined();
            };
        }
        if (auto cd = classDefOf("URLLoader")) {
            globals_->props["flash.net.URLLoader"] = Value::object(classObj("URLLoader"));
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::undefined();
                self->props["data"] = Value::str("");
                self->props["dataFormat"] = Value::str("text");
                self->props["bytesLoaded"] = Value::intg(0);
                self->props["bytesTotal"] = Value::intg(0);
                return Value::undefined();
            };
            addMethod(cd, "load", [this](std::shared_ptr<Object> self,
                                         const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                if (!a.empty() && a[0].obj) {
                    auto u = a[0].obj->props.find("url");
                    if (u != a[0].obj->props.end()) self->props["url"] = u->second;
                }
                self->props["data"] = Value::str("");
                auto it = globals_->props.find("Event");
                if (it != globals_->props.end() && it->second.obj) {
                    const Value ev = constructObject(it->second, {Value::str("complete")});
                    callMethod(self, "dispatchEvent", {ev});
                }
                return Value::undefined(); });
        }
        if (auto cd = classDefOf("LoaderInfo")) {
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::undefined();
                // 本地整片加载：按已完整加载处理（同 DisplayObject.loaderInfo getter）
                self->props["bytesLoaded"] = Value::intg(100);
                self->props["bytesTotal"] = Value::intg(100);
                self->props["url"] = Value::str("file://local.swf");
                return Value::undefined();
            };
        }
        if (auto cd = classDefOf("Loader")) {
            globals_->props["flash.display.Loader"] = Value::object(classObj("Loader"));
            // contentLoaderInfo 在构造时就存在（preloader 会先 addEventListener 再 load），
            // 未开始加载时字节数为 0，只有 load() 之后才转为"本地整片加载"完成态。
            cd->ctor = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (self) {
                    auto info = newObject(ObjKind::Generic, "LoaderInfo");
                    info->props["bytesLoaded"] = Value::intg(0);
                    info->props["bytesTotal"] = Value::intg(0);
                    info->props["url"] = Value::str("");
                    self->props["contentLoaderInfo"] = Value::object(info);
                }
                return Value::undefined();
            };
            addMethod(cd, "load", [this](std::shared_ptr<Object> self,
                                         const std::vector<Value>& a) -> Value {
                if (!self) return Value::undefined();
                // contentLoaderInfo 必须是同一个对象：监听器挂在它上面，事件也从它派发。
                std::shared_ptr<Object> info;
                auto it = self->props.find("contentLoaderInfo");
                if (it != self->props.end() && it->second.kind == VKind::Object && it->second.obj)
                    info = it->second.obj;
                else {
                    info = newObject(ObjKind::Generic, "LoaderInfo");
                    self->props["contentLoaderInfo"] = Value::object(info);
                }
                // 入参可以是 URLRequest 也可以是字符串；本地无外部 I/O，URL 只用于
                // 记录与报错路径（相对路径按"加载失败但仍完成"处理）。
                std::string url;
                if (!a.empty()) {
                    if (a[0].kind == VKind::Object && a[0].obj) {
                        auto u = a[0].obj->props.find("url");
                        if (u != a[0].obj->props.end()) url = u->second.toString();
                    } else if (!a[0].isNullOrUndef()) {
                        url = a[0].toString();
                    }
                }
                auto content = newObject(ObjKind::Sprite, "Sprite");
                self->props["content"] = Value::object(content);
                info->props["content"] = Value::object(content);
                info->props["url"] = Value::str(url.empty() ? std::string("file://local.swf") : url);
                // 本地整片加载语义：一次 load() 即视作完整下载（bytesLoaded == bytesTotal），
                // 事件由 tick() 的 fireLoaderEvents 在监听器就绪后惰性补发，因此
                // "先 load 后 addEventListener" 的 preloader 也能收到 init/progress/complete。
                info->props["bytesLoaded"] = Value::intg(100);
                info->props["bytesTotal"] = Value::intg(100);
                info->props["$loaderFired"] = Value::boolean(false);
                bool known = false;
                for (auto& e : loaderInfos_)
                    if (e == info) { known = true; break; }
                if (!known) loaderInfos_.push_back(info);
                if (std::getenv("SWF_AS_DEBUG"))
                    std::fprintf(stderr, "[as] Loader.load url=%s\n", url.c_str());
                return Value::undefined(); });
            addMethod(cd, "unload", noop);
            addMethod(cd, "unloadAndStop", noop);
        }
        if (auto cd = classDefOf("Sound")) {
            globals_->props["flash.media.Sound"] = Value::object(classObj("Sound"));
            addMethod(cd, "play", [this](std::shared_ptr<Object> self,
                                         const std::vector<Value>& a) -> Value {
                // AS3 嵌入式声音（`new BgMusic()` 这类 SymbolClass 导出的类）：类名在
                // SymbolClass 表里映射到 DefineSound 角色 id（swf2 里 BgMusic=15、
                // DianJi=16、Do=17 等）。此前这里只 new 一个 SoundChannel 返回，
                // 从不调用注入的 soundPlay_，所以 AVM2 影片的背景乐/按键音全是静音。
                auto lookup = [this](const std::string& nm) -> std::uint16_t {
                    if (nm.empty()) return 0;
                    std::uint16_t cid = 0;
                    auto it = movie_.symbolClasses.find(nm);
                    if (it != movie_.symbolClasses.end()) cid = it->second;
                    else {
                        const std::size_t p = nm.rfind('.');
                        if (p != std::string::npos) {
                            it = movie_.symbolClasses.find(nm.substr(p + 1));
                            if (it != movie_.symbolClasses.end()) cid = it->second;
                        }
                    }
                    if (cid == 0 || movie_.sounds.find(cid) == movie_.sounds.end()) return 0;
                    return cid;
                };
                std::uint16_t sid = 0;
                if (self) {
                    auto p = self->props.find("$soundId");     // 构造时按 SymbolClass 记下的 id
                    if (p != self->props.end())
                        sid = static_cast<std::uint16_t>(p->second.toInt());
                    if (sid == 0) sid = lookup(self->className);
                    if (sid == 0 && self->cls) sid = lookup(self->cls->name);
                    if (sid == 0) {                             // 显式声明的 soundId 兜底
                        auto q = self->props.find("soundId");
                        if (q != self->props.end()) {
                            const std::uint16_t v = static_cast<std::uint16_t>(q->second.toInt());
                            if (movie_.sounds.find(v) != movie_.sounds.end()) sid = v;
                        }
                    }
                }
                // Flash 的 loops 是总播放次数：1 = 播一次，2 = 播两次，0 也按一次处理。
                // AudioOut::queue 的参数是"额外重复次数"，所以这里要减 1——否则游戏里
                // 一次性按钮音效（Sound.play(0,1)）会被播成两遍。
                const int plays = (a.size() > 1 && a[1].toInt() > 0) ? a[1].toInt() : 1;
                int handle = 0;
                if (sid != 0 && soundPlay_) handle = soundPlay_(sid, plays - 1);
                auto it = globals_->props.find("SoundChannel");
                if (it == globals_->props.end() || !it->second.obj) return Value::undefined();
                Value ch = constructObject(it->second, {});
                if (ch.obj) ch.obj->props["__handle"] = Value::intg(handle);
                return ch; });
        }
        if (auto cd = classDefOf("SoundChannel")) {
            Member g; g.kind = Member::Getter; g.name = "position";
            g.native = [](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
                return Value::num(0.0); };
            cd->instanceMembers.push_back(g);
            // SoundChannel.stop()：按 play() 时拿到的声道句柄停止该段音频。
            addMethod(cd, "stop", [this](std::shared_ptr<Object> self,
                                         const std::vector<Value>&) -> Value {
                if (self && soundStop_) {
                    auto h = self->props.find("__handle");
                    if (h != self->props.end()) soundStop_(h->second.toInt());
                }
                return Value::undefined(); });
            // SoundChannel.soundTransform：游戏的 MusicController / MusicButton 通过它
            // 调音量、静音。之前没有这个类，也没这个属性，赋值只能落到动态属性上，
            // 音频增益永远不变（表现为"静音按钮没用"）。
            {
                Member get; get.kind = Member::Getter; get.name = "soundTransform";
                get.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                    if (!self) return Value::undefined();
                    auto p = self->props.find("soundTransform");
                    return p == self->props.end() ? Value::undefined() : p->second; };
                cd->instanceMembers.push_back(get);
                Member set; set.kind = Member::Setter; set.name = "soundTransform";
                set.native = [this](std::shared_ptr<Object> self,
                                    const std::vector<Value>& a) -> Value {
                    if (!self || a.empty()) return Value::undefined();
                    self->props["soundTransform"] = a[0];
                    auto h = self->props.find("__handle");
                    if (h == self->props.end() || !soundVolume_) return Value::undefined();
                    float vol = 1.0f;
                    if (a[0].kind == VKind::Object && a[0].obj) {
                        auto v = a[0].obj->props.find("volume");
                        if (v != a[0].obj->props.end()) vol = static_cast<float>(v->second.toNumber());
                    } else if (!a[0].isNullOrUndef()) {
                        vol = static_cast<float>(a[0].toNumber());
                    }
                    soundVolume_(h->second.toInt(), vol);
                    return Value::undefined(); };
                cd->instanceMembers.push_back(set);
            }
        }
        if (auto cd = classDefOf("SoundTransform")) {
            globals_->props["flash.media.SoundTransform"] = Value::object(classObj("SoundTransform"));
            // new SoundTransform(volume = 1, pan = 0)
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (self) {
                    double v = a.empty() ? 1.0 : a[0].toNumber();
                    if (!(v == v)) v = 1.0;                 // NaN 按原音量
                    if (v < 0.0) v = 0.0;
                    if (v > 1.0) v = 1.0;
                    self->props["volume"] = Value::num(v);
                    self->props["pan"] = Value::num(a.size() > 1 ? a[1].toNumber() : 0.0);
                }
                return Value::undefined();
            };
            Member g; g.kind = Member::Getter; g.name = "volume";
            g.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self) return Value::num(1.0);
                auto p = self->props.find("volume");
                return p == self->props.end() ? Value::num(1.0) : p->second; };
            cd->instanceMembers.push_back(g);
            Member sv; sv.kind = Member::Setter; sv.name = "volume";
            sv.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self || a.empty()) return Value::undefined();
                double v = a[0].toNumber();
                if (!(v == v)) v = 1.0;
                if (v < 0.0) v = 0.0;
                if (v > 1.0) v = 1.0;
                self->props["volume"] = Value::num(v);
                return Value::undefined(); };
            cd->instanceMembers.push_back(sv);
        }
        if (auto cd = classDefOf("NetConnection")) {
            globals_->props["flash.net.NetConnection"] = Value::object(classObj("NetConnection"));
            cd->ctor = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (self) self->props["connected"] = Value::boolean(false);
                return Value::undefined();
            };
            addMethod(cd, "connect", [](std::shared_ptr<Object> self,
                                        const std::vector<Value>& a) -> Value {
                if (self) {
                    self->props["connected"] = Value::boolean(true);
                    self->props["uri"] = a.empty() ? Value::str("") : a[0];
                }
                return Value::boolean(true); });
            addMethod(cd, "call", noop);
        }
        if (auto cd = classDefOf("NetStream")) {
            globals_->props["flash.net.NetStream"] = Value::object(classObj("NetStream"));
            cd->ctor = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (self) self->props["client"] = Value::object(newObject(ObjKind::Generic, "Object"));
                return Value::undefined();
            };
            addMethod(cd, "attach", noop);
            addMethod(cd, "seek", noop);
        }
        // flash.system.Capabilities：真实播放器由宿主提供，本地化 SWF 用 language 挑选
        // 内置文案（swf3 等游戏的标题屏/按钮文字就是按它选语言的），缺类则回落 English US。
        {
            auto c = mkClass("Capabilities", ObjKind::Generic);
            auto sc = [&](const char* k, Value v) { c->props[k] = std::move(v); };
            sc("language", Value::str(hostLanguageTag()));
            sc("playerType", Value::str("StandAlone"));
            sc("version", Value::str("WIN 32,0,0,0"));
            sc("os", Value::str("Windows 10"));
            sc("manufacturer", Value::str("swfparser"));
            sc("isDebugger", Value::boolean(false));
            sc("hasAudio", Value::boolean(true));
            sc("hasAudioEncoder", Value::boolean(false));
            sc("hasPrinting", Value::boolean(false));
            sc("hasEmbeddedVideo", Value::boolean(true));
            sc("screenResolutionX", Value::intg(1920));
            sc("screenResolutionY", Value::intg(1080));
            sc("pixelAspectRatio", Value::num(1.0));
            globals_->props["flash.system.Capabilities"] = Value::object(c);
        }
        if (auto cd = classDefOf("SharedObject")) {
            globals_->props["flash.net.SharedObject"] = Value::object(classObj("SharedObject"));
            addMethod(cd, "getLocal", [this](std::shared_ptr<Object>,
                                             const std::vector<Value>&) -> Value {
                auto so = newObject(ObjKind::Generic, "SharedObject");
                so->props["data"] = Value::object(newObject(ObjKind::Generic, "Object"));
                return Value::object(so); }, true);
        }
        // applicationDomain：Alchemy 的 domainMemory 通过 Vm::setProperty 绑定字节缓冲。
        // currentDomain 是实例；同名全局符号是类对象，hasDefinition/getDefinition
        // 按 AS3 语义查询全局类表（全名与短名都可命中）。
        {
            auto ad = newObject(ObjKind::Generic, "ApplicationDomain");
            auto cd = std::make_shared<ClassDef>();
            cd->name = "ApplicationDomain";
            ad->cls = cd;
            auto hasDef = [this](const std::vector<Value>& a) -> bool {
                if (a.empty()) return false;
                const std::string q = a[0].toString();
                if (globals_->props.count(q)) return true;
                const std::size_t dot = q.rfind('.');
                return dot != std::string::npos && globals_->props.count(q.substr(dot + 1));
            };
            addMethod(cd, "hasDefinition", [hasDef](std::shared_ptr<Object>,
                                                     const std::vector<Value>& a) -> Value {
                return Value::boolean(hasDef(a)); });
            addMethod(cd, "getDefinition", [this, hasDef](std::shared_ptr<Object>,
                                                          const std::vector<Value>& a) -> Value {
                if (a.empty() || !hasDef(a)) return Value::undefined();
                const std::string q = a[0].toString();
                auto it = globals_->props.find(q);
                if (it == globals_->props.end()) {
                    const std::size_t dot = q.rfind('.');
                    if (dot != std::string::npos) it = globals_->props.find(q.substr(dot + 1));
                }
                return it == globals_->props.end() ? Value::undefined() : it->second; });
            addMethod(cd, "hasOwnProperty", [this](std::shared_ptr<Object>,
                                                   const std::vector<Value>& a) -> Value {
                if (a.empty()) return Value::boolean(false);
                return Value::boolean(globals_->props.count(a[0].toString()) != 0); });
            addMethod(cd, "toString", [](std::shared_ptr<Object>,
                                         const std::vector<Value>&) -> Value {
                return Value::str("[object ApplicationDomain]"); });
            auto cls = newObject(ObjKind::Class, "ApplicationDomain");
            cls->classDef = cd;
            cls->props["currentDomain"] = Value::object(ad);
            ad->props["currentDomain"] = Value::object(ad);
            globals_->props["applicationDomain"] = Value::object(ad);
            globals_->props["ApplicationDomain"] = Value::object(cls);
            globals_->props["flash.system.ApplicationDomain"] = Value::object(cls);
        }
    }

    // ---- 全局函数 ----
    // 此前用 undefined 占位，getlex 取出的函数值无法被调用（var f = parseInt; f(s)）。
    // 统一注册为绑定 $this=全局对象的原生函数对象；callproperty 仍按名字走 callMethod。
    // 注意 String/Number/Math 等类对象不能被覆盖。
    for (const char* g : {"parseInt", "parseFloat", "isNaN", "isFinite", "int", "uint",
                          "Boolean", "getTimer", "trace",
                          "getDefinitionByName", "getQualifiedClassName",
                          "getQualifiedSuperclassName", "describeType",
                          "encodeURI", "encodeURIComponent", "decodeURI",
                          "decodeURIComponent", "escape", "unescape",
                          "setTimeout", "setInterval", "clearTimeout", "clearInterval",
                          "navigateToURL"}) {
        auto f = newObject(ObjKind::Function, g);
        f->props["$native"] = Value::str(g);
        f->props["$this"] = Value::object(globals_);
        globals_->props[g] = Value::object(f);
    }
    globals_->props["NaN"] = Value::num(NAN);
    globals_->props["Infinity"] = Value::num(INFINITY);
    globals_->props["undefined"] = Value::undefined();
}

// ---- Flash 显示 API ----
void Vm::registerFlashApi() {
    auto mkClass = [&](const char* name, ObjKind k) -> std::shared_ptr<Object> {
        auto c = newObject(ObjKind::Class, name);
        auto cd = std::make_shared<ClassDef>();
        cd->name = name;
        c->classDef = cd;
        c->kind = ObjKind::Class;
        Value v = Value::object(c);
        globals_->props[name] = v;
        std::string qn = std::string("flash.display.") + name;
        globals_->props[qn] = v;
        std::string qe = std::string("flash.events.") + name;
        globals_->props[qe] = v;
        return c;
    };

    // ---- EventDispatcher（事件系统，游戏逻辑核心）----
    {
        auto c = mkClass("EventDispatcher", ObjKind::EventDispatcher);
        // AS3: addEventListener(type, listener, useCapture=false, priority=0, useWeakReference=false)
        // 捕获监听器单独存 "$cap:<type>"；优先级存 "$prio:<key>"（与监听器一一对应）。
        Member add; add.kind = Member::Method; add.name = "addEventListener";
        add.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.size() < 2) return Value::undefined();
            const bool capture = a.size() > 2 && a[2].toBool();
            const int priority = a.size() > 3 ? asIntCast(asNumber(a[3])) : 0;
            const std::string type = listenerKey(a[0]);
            const std::string key = (capture ? "$cap:" : "") + type;
            auto& ls = self->listeners[key];
            for (const auto& lv : ls)
                if (sameListener(lv, a[1])) return Value::undefined();  // 同一监听器不重复注册
            ls.push_back(a[1]);
            self->listeners["$prio:" + key].push_back(Value::intg(priority));
            const char* ed = std::getenv("SWF_EVT_DBG");
            if (ed || std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[evt] ADD self=%s key=%s lisNow=%d cid=%d\n",
                             self->className.c_str(), key.c_str(), (int)ls.size(),
                             self->display ? (int)self->display->characterId : -1);
            if (std::getenv("SWF_ADD_CALLER") &&
                (key == "enterFrame" || key == "timer")) {
                static int s_prints = 0;
                if (s_prints++ < 30) {
                    std::fprintf(stderr, "[addcaller] key=%s stack=", key.c_str());
                    for (size_t i = g_callStack_.size(); i-- > 0; ) {
                        uint32_t mi = g_callStack_[i];
                        std::string nm;
                        if (mi < abc_.methods.size()) nm = abc_.methods[mi].name;
                        if (nm.empty()) nm = "<mi" + std::to_string(mi) + ">";
                        std::fprintf(stderr, "%s ", nm.c_str());
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(add);
        Member rem; rem.kind = Member::Method; rem.name = "removeEventListener";
        rem.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.empty()) return Value::undefined();
            const bool capture = a.size() > 2 && a[2].toBool();
            const std::string key = (capture ? "$cap:" : "") + listenerKey(a[0]);
            auto lit = self->listeners.find(key);
            const bool evdbg = std::getenv("SWF_EVT_DBG") || std::getenv("SWF_AS_DEBUG");
            if (lit == self->listeners.end()) {
                if (evdbg)
                    std::fprintf(stderr, "[evt] REM-MISS self=%s key=%s\n",
                                 self->className.c_str(), key.c_str());
                return Value::undefined();
            }
            if (evdbg)
                std::fprintf(stderr, "[evt] REM self=%s key=%s had=%d\n",
                             self->className.c_str(), key.c_str(), (int)lit->second.size());
            auto pit = self->listeners.find("$prio:" + key);
            // 未传监听器时清空该类型的全部监听器（并同步优先级表）。
            if (a.size() < 2 || a[1].kind != VKind::Object || !a[1].obj) {
                self->listeners.erase(lit);
                if (pit != self->listeners.end()) self->listeners.erase(pit);
                return Value::undefined();
            }
            auto& ls = lit->second;
            for (std::size_t i = 0; i < ls.size(); ++i) {
                if (!sameListener(ls[i], a[1])) continue;
                ls.erase(ls.begin() + static_cast<std::ptrdiff_t>(i));
                if (pit != self->listeners.end() && i < pit->second.size())
                    pit->second.erase(pit->second.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
            if (ls.empty()) {
                self->listeners.erase(lit);
                if (pit != self->listeners.end()) self->listeners.erase(pit);
            }
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(rem);
        // dispatchEvent：完整的三段事件流（捕获 -> 目标 -> 冒泡），
        // 设置 target/currentTarget/eventPhase，尊重 stopPropagation /
        // stopImmediatePropagation / preventDefault，返回是否未被取消。
        Member disp; disp.kind = Member::Method; disp.name = "dispatchEvent";
        disp.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.empty() || a[0].kind != VKind::Object || !a[0].obj) return Value::boolean(false);
            const Value ev = a[0];
            const std::string type = listenerKey(ev);
            ev.obj->props["target"] = Value::object(self);
            ev.obj->props["$stop"] = Value::boolean(false);
            ev.obj->props["$stopImmediate"] = Value::boolean(false);

            // self -> parent -> ... -> Stage
            std::vector<std::shared_ptr<Object>> chain{self};
            if (self->display) {
                auto p = self->display->parent;
                for (int guard = 0; p && guard < 64; ++guard) {
                    chain.push_back(objectForDisplay(p));
                    p = p->parent;
                }
                for (const auto& root : stage) {
                    if (!root) continue;
                    bool present = false;
                    for (const auto& o : chain)
                        if (o && o->display == root) { present = true; break; }
                    if (!present) chain.push_back(objectForDisplay(root));
                }
            }
            auto flag = [&](const char* n) {
                const auto it = ev.obj->props.find(n);
                return it != ev.obj->props.end() && it->second.toBool();
            };
            auto fire = [&](const std::shared_ptr<Object>& node, const std::string& key, int phase) {
                if (!node || flag("$stopImmediate")) return;
                ev.obj->props["currentTarget"] = Value::object(node);
                ev.obj->props["eventPhase"] = Value::intg(phase);
                const auto lit = node->listeners.find(key);
                if (lit == node->listeners.end()) return;
                const std::vector<Value> snapshot = lit->second;  // 回调可增删监听器
                for (const std::size_t idx : listenerOrder(node, key, snapshot.size())) {
                    if (flag("$stopImmediate")) break;
                    invokeListener(snapshot[idx], {ev}, node, key.c_str());
                }
            };
            const std::string capKey = "$cap:" + type;
            for (std::size_t i = chain.size(); i-- > 1;) {   // 捕获：外 -> 内
                fire(chain[i], capKey, 1);
                if (flag("$stop")) break;
            }
            if (!flag("$stop") && !flag("$stopImmediate")) {  // 目标：两类监听器都触发
                fire(self, capKey, 2);
                fire(self, type, 2);
            }
            const auto bp = ev.obj->props.find("bubbles");
            const bool bubbles = bp != ev.obj->props.end() && bp->second.toBool();
            if (bubbles && !flag("$stop") && !flag("$stopImmediate")) {
                for (std::size_t i = 1; i < chain.size(); ++i) {  // 冒泡：内 -> 外
                    fire(chain[i], type, 3);
                    if (flag("$stop")) break;
                }
            }
            ev.obj->props["currentTarget"] = Value::nullv();
            const auto cp = ev.obj->props.find("cancelable");
            const bool cancelable = cp != ev.obj->props.end() && cp->second.toBool();
            return Value::boolean(!(cancelable && flag("$defaultPrevented")));
        };
        c->classDef->instanceMembers.push_back(disp);
        Member has; has.kind = Member::Method; has.name = "hasEventListener";
        has.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.empty()) return Value::boolean(false);
            const std::string type = listenerKey(a[0]);
            for (const auto& kv : self->listeners) {
                if (kv.first.compare(0, 6, "$prio:") == 0 || kv.second.empty()) continue;
                if (kv.first == type || kv.first == "$cap:" + type) return Value::boolean(true);
            }
            return Value::boolean(false);
        };
        c->classDef->instanceMembers.push_back(has);
        Member will; will.kind = Member::Method; will.name = "willTrigger";
        will.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || a.empty()) return Value::boolean(false);
            const std::string type = listenerKey(a[0]);
            auto hasType = [&](const std::shared_ptr<Object>& o) {
                if (!o) return false;
                for (const auto& kv : o->listeners) {
                    if (kv.first.compare(0, 6, "$prio:") == 0 || kv.second.empty()) continue;
                    if (kv.first == type || kv.first == "$cap:" + type) return true;
                }
                return false;
            };
            if (hasType(self)) return Value::boolean(true);
            auto p = self->display ? self->display->parent : nullptr;
            for (int guard = 0; p && guard < 64; ++guard) {
                if (hasType(objectForDisplay(p))) return Value::boolean(true);
                p = p->parent;
            }
            return Value::boolean(false);
        };
        c->classDef->instanceMembers.push_back(will);
    }

    // ---- DisplayObject / Sprite / MovieClip（显示列表操作）----
    auto addDisplayMembers = [this](std::shared_ptr<ClassDef> cd, ObjKind k) {
        Member addChild; addChild.kind = Member::Method; addChild.name = "addChild";
        addChild.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] addChild ENTER self=%s disp=%d argc=%zu child=%s childDisp=%d\n",
                             self ? self->className.c_str() : "-", (int)(self && self->display), a.size(),
                             (!a.empty() && a[0].obj) ? a[0].obj->className.c_str() : "-",
                             (!a.empty() && a[0].obj) ? (int)(bool)a[0].obj->display : -1);
            if (!self || !self->display || a.empty() || !a[0].obj || !a[0].obj->display) return a.empty() ? Value::undefined() : a[0];
            auto child = a[0].obj->display;
            detachFromParent(child);
            child->parent = self->display;
            child->depth = -1;   // 脚本添加的对象没有 SWF PlaceObject depth
            child->scriptOrdered = false;   // addChild：追加到显示列表末尾
            self->display->children.push_back(child);
            // Flash 语义：影片剪辑一进入显示列表（构造后 addChild）就已经持有其时间轴
            // 第 1 帧的子实例。此前一律拖到下一帧才构建，构造函数里紧接着的
            // `popup.l_br` 这类具名子实例访问全部拿到 undefined（语言选择框 19 个
            // 国旗按钮被判为 "not a MovieClip"）。
            if (!child->timelineBuilt) applyTimelineFrame(child, child->currentFrame);
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] addChild parent=%s child=%s name='%s'\n",
                             self->className.c_str(), a[0].obj->className.c_str(), child->name.c_str());
            return a[0];
        };
        cd->instanceMembers.push_back(addChild);
        Member removeChild; removeChild.kind = Member::Method; removeChild.name = "removeChild";
        removeChild.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty() || !a[0].obj || !a[0].obj->display) return Value::undefined();
            auto& ch = self->display->children;
            bool removed = false;
            for (auto it = ch.begin(); it != ch.end(); ++it)
                if (it->get() == a[0].obj->display.get()) {
                    if ((*it)->depth >= 0) self->display->removedTimelineDepths.insert((*it)->depth);
                    ch.erase(it);
                    a[0].obj->display->parent.reset();   // Flash：移除后 parent 变为 null
                    removed = true;
                    break;
                }
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] removeChild self=%s cid=%u child=%s cid=%u found=%d\n",
                             self->className.c_str(),
                             (unsigned)(self->display ? self->display->characterId : 0),
                             a[0].obj->className.c_str(),
                             (unsigned)(a[0].obj->display ? a[0].obj->display->characterId : 0),
                             (int)removed);
            return a[0];
        };
        cd->instanceMembers.push_back(removeChild);
        // addFrameScript(frameIndex, func, frameIndex2, func2, ...) —— 进入对应帧时执行。
        // AS3 允许一次传入多对参数（main 剪辑构造函数就一次性注册了 frame7 与 frame8 两对）。
        Member afs; afs.kind = Member::Method; afs.name = "addFrameScript";
        afs.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (self && self->display) {
                for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                    // Flash 语义：addFrameScript 的帧索引是 0 基（0 = 第 1 帧）；
                    // VM 内部 currentFrame 同为 0 基（AS3 getter 才 +1），直接存储。
                    int frame = a[i].toInt();
                    Value fn = a[i + 1];
                    if (fn.isNullOrUndef()) {
                        self->display->frameScripts.erase(frame);
                    } else {
                        self->display->frameScripts[frame] = fn;
                    }
                    if (std::getenv("SWF_AS_DEBUG"))
                        std::fprintf(stderr, "[as] addFrameScript self=%s frame=%d valKind=%d cls=%s\n",
                                     self->className.c_str(), frame, static_cast<int>(fn.kind),
                                     (fn.obj) ? fn.obj->className.c_str() : "-");
                }
            }
            return Value::undefined();
        };
        cd->instanceMembers.push_back(afs);
        Member numChildren; numChildren.kind = Member::Getter; numChildren.name = "numChildren";
        numChildren.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            return Value::intg(self && self->display ? static_cast<int32_t>(self->display->children.size()) : 0);
        };
        cd->instanceMembers.push_back(numChildren);
        // getChildAt(i) —— 若该显示对象已有 AS3 实例则返回原实例，保留属性/状态
        Member gca; gca.kind = Member::Method; gca.name = "getChildAt";
        gca.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty()) return Value::nullv();
            int i = a[0].toInt();
            const auto& ch = self->display->children;
            if (i < 0 || i >= static_cast<int>(ch.size())) return Value::nullv();
            if (auto ow = ch[i]->owner.lock()) return Value::object(ow);
            auto o = newObject(ch[i]->kind == ObjKind::DisplayObject ? ObjKind::MovieClip : ch[i]->kind, "DisplayObject");
            o->display = ch[i];
            return Value::object(o);
        };
        cd->instanceMembers.push_back(gca);
        // getChildByName(n)
        Member gcn; gcn.kind = Member::Method; gcn.name = "getChildByName";
        gcn.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty()) return Value::nullv();
            // 与 property 路径一致：时间轴子实例在其构造函数运行前
            // 就已存在，本引擎未建帧时这里先补建首帧。
            if (self->display->characterId != 0 && !self->display->timelineBuilt)
                ensureFirstFrameBuilt(self->display);
            std::string n = a[0].toString();
            for (auto& c : self->display->children) {
                if (c && c->name == n) return Value::object(objectForDisplay(c));
            }
            if (std::getenv("SWF_AS_DEBUG")) {
                std::string kids;
                for (auto& c : self->display->children)
                    kids += c->name + "(" + (c->owner.lock() ? c->owner.lock()->className : std::string("-")) +
                            ",cid" + std::to_string(c->characterId) + ")|";
                std::fprintf(stderr, "[as] getChildByName MISS self=%s want='%s' kids=%s\n",
                             self->className.c_str(), n.c_str(), kids.c_str());
            }
            return Value::nullv();
        };
        cd->instanceMembers.push_back(gcn);
        // getChildIndex(child)
        Member gci; gci.kind = Member::Method; gci.name = "getChildIndex";
        gci.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty() || !a[0].obj || !a[0].obj->display) return Value::intg(-1);
            const auto& ch = self->display->children;
            for (size_t i = 0; i < ch.size(); ++i)
                if (ch[i].get() == a[0].obj->display.get()) return Value::intg(static_cast<int32_t>(i));
            return Value::intg(-1);
        };
        cd->instanceMembers.push_back(gci);
        // removeChildAt(i)
        Member rca; rca.kind = Member::Method; rca.name = "removeChildAt";
        rca.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty()) return Value::undefined();
            int i = a[0].toInt();
            auto& ch = self->display->children;
            if (i >= 0 && i < static_cast<int>(ch.size())) {
                auto removed = ch[i];
                if (removed && removed->depth >= 0) self->display->removedTimelineDepths.insert(removed->depth);
                ch.erase(ch.begin() + i);
                if (removed->parent == self->display) removed->parent.reset();
                if (auto ow = removed->owner.lock()) return Value::object(ow);
                auto o = std::make_shared<Object>();
                o->kind = ObjKind::MovieClip;
                o->className = "DisplayObject";
                o->display = removed;
                return Value::object(o);
            }
            return Value::nullv();
        };
        cd->instanceMembers.push_back(rca);
        // 层级操作：Flash 动态创建的元件常按指定深度插入/换层，缺失会静默失败。
        Member aca; aca.kind = Member::Method; aca.name = "addChildAt";
        aca.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.size() < 2 || !a[0].obj || !a[0].obj->display)
                return a.empty() ? Value::undefined() : a[0];
            auto child = a[0].obj->display;
            detachFromParent(child);
            auto& ch = self->display->children;
            child->parent = self->display;
            child->depth = -1;
            child->scriptOrdered = true;   // addChildAt：位置由脚本显式指定
            int i = a[1].toInt();
            if (i < 0) i = 0;
            if (i > static_cast<int>(ch.size())) i = static_cast<int>(ch.size());
            ch.insert(ch.begin() + i, child);
            return a[0];
        };
        cd->instanceMembers.push_back(aca);
        Member sci; sci.kind = Member::Method; sci.name = "setChildIndex";
        sci.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.size() < 2 || !a[0].obj || !a[0].obj->display)
                return Value::undefined();
            auto child = a[0].obj->display;
            auto& ch = self->display->children;
            auto it = std::find_if(ch.begin(), ch.end(),
                                   [&](const std::shared_ptr<DisplayObject>& c) { return c.get() == child.get(); });
            if (it == ch.end()) return Value::undefined();
            ch.erase(it);
            child->scriptOrdered = true;   // setChildIndex：位置由脚本显式指定
            int i = a[1].toInt();
            if (i < 0) i = 0;
            if (i > static_cast<int>(ch.size())) i = static_cast<int>(ch.size());
            ch.insert(ch.begin() + i, child);
            return Value::undefined();
        };
        cd->instanceMembers.push_back(sci);
        Member swc; swc.kind = Member::Method; swc.name = "swapChildren";
        swc.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.size() < 2 || !a[0].obj || !a[0].obj->display ||
                !a[1].obj || !a[1].obj->display) return Value::undefined();
            auto& ch = self->display->children;
            auto p = ch.end(), q = ch.end();
            for (auto it = ch.begin(); it != ch.end(); ++it) {
                if (it->get() == a[0].obj->display.get()) p = it;
                if (it->get() == a[1].obj->display.get()) q = it;
            }
            if (p != ch.end() && q != ch.end()) {
                std::iter_swap(p, q);
                (*p)->scriptOrdered = true;   // swapChildren：位置由脚本显式指定
                (*q)->scriptOrdered = true;
            }
            return Value::undefined();
        };
        cd->instanceMembers.push_back(swc);
        // swapChildrenAt(i, j) / removeChildren(begin=0, end=numChildren)
        Member swa; swa.kind = Member::Method; swa.name = "swapChildrenAt";
        swa.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.size() < 2) return Value::undefined();
            auto& ch = self->display->children;
            const int i = a[0].toInt(), j = a[1].toInt();
            if (i >= 0 && j >= 0 && i < static_cast<int>(ch.size()) && j < static_cast<int>(ch.size())) {
                std::iter_swap(ch.begin() + i, ch.begin() + j);
                ch[static_cast<std::size_t>(i)]->scriptOrdered = true;
                ch[static_cast<std::size_t>(j)]->scriptOrdered = true;
            }
            return Value::undefined();
        };
        cd->instanceMembers.push_back(swa);
        Member rmc; rmc.kind = Member::Method; rmc.name = "removeChildren";
        rmc.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display) return Value::undefined();
            auto& ch = self->display->children;
            int lo = a.empty() ? 0 : a[0].toInt();
            int hi = a.size() > 1 ? a[1].toInt() : static_cast<int>(ch.size());
            if (lo < 0) lo = 0;
            if (hi > static_cast<int>(ch.size())) hi = static_cast<int>(ch.size());
            for (int k = lo; k < hi && k < static_cast<int>(ch.size()); ++k)
                if (ch[static_cast<std::size_t>(k)]->parent == self->display) {
                    if (ch[static_cast<std::size_t>(k)]->depth >= 0)
                        self->display->removedTimelineDepths.insert(ch[static_cast<std::size_t>(k)]->depth);
                    ch[static_cast<std::size_t>(k)]->parent.reset();
                }
            if (lo < hi && lo < static_cast<int>(ch.size()))
                ch.erase(ch.begin() + lo, ch.begin() + std::min(hi, static_cast<int>(ch.size())));
            return Value::undefined();
        };
        cd->instanceMembers.push_back(rmc);
        // contains(child)
        Member cont; cont.kind = Member::Method; cont.name = "contains";
        cont.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty() || !a[0].obj || !a[0].obj->display) return Value::boolean(false);
            for (auto& c : self->display->children)
                if (c.get() == a[0].obj->display.get()) return Value::boolean(true);
            return Value::boolean(false);
        };
        cd->instanceMembers.push_back(cont);
        // parent
        Member par; par.kind = Member::Getter; par.name = "parent";
        par.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self || !self->display || !self->display->parent) return Value::nullv();
            if (auto ow = self->display->parent->owner.lock()) return Value::object(ow);
            auto o = newObject(ObjKind::MovieClip, "DisplayObject");
            o->display = self->display->parent;
            return Value::object(o);
        };
        cd->instanceMembers.push_back(par);
        // 显示对象的几何/外观属性 getter（与 setProperty 的同步字段对应）
        for (const char* pn : {"x", "y", "scaleX", "scaleY", "rotation", "alpha"}) {
            Member gm; gm.kind = Member::Getter; gm.name = pn;
            gm.native = [pn](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self || !self->display) return Value::num(0);
                const auto& d = *self->display;
                std::string n = pn;
                if (n == "x") return Value::num(d.x);
                if (n == "y") return Value::num(d.y);
                if (n == "scaleX") return Value::num(d.scaleX);
                if (n == "scaleY") return Value::num(d.scaleY);
                if (n == "rotation") return Value::num(d.rotation);
                return Value::num(d.alpha);
            };
            cd->instanceMembers.push_back(gm);
        }
        // setTextFormat(format[, beginIndex, endIndex])：AS3 TextField 的文本格式入口。
        // 此前完全没有注册，标题屏 LocalizedTextField 每次排版都调用它，却落入未实现
        // 方法分支——白色/居中的 TextFormat 从未生效（表现为黑字、左对齐）。本引擎按
        // 整域文本排版，忽略可选的区间参数（用在单个字段上语义相同）。
        if (k == ObjKind::TextField) {
            Member stf; stf.kind = Member::Method; stf.name = "setTextFormat";
            stf.native = [](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                if (!self || !self->display || a.empty() || a[0].kind != VKind::Object) return Value::undefined();
                applyTextFormatToDisplay(*self->display, a[0].obj);
                return Value::undefined();
            };
            cd->instanceMembers.push_back(stf);
        }
        // width/height：对象局部坐标系下内容的包围盒尺寸（Flash 语义）。
        // 下拉框（CountriesBox.setPop）用它们计算弹出列表的网格尺寸与偏移，
        // 缺了这两个 getter 会退化成 NaN/0，导致 21 个语言项全部堆叠在一点。
        for (const char* pn : {"width", "height"}) {
            Member gm; gm.kind = Member::Getter; gm.name = pn;
            gm.native = [this, pn](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self || !self->display) return Value::num(0);
                double w = 0, h = 0;
                displayLocalBounds(self->display, w, h);
                return Value::num(std::string(pn) == "width" ? w : h);
            };
            cd->instanceMembers.push_back(gm);
        }
        // localToGlobal/globalToLocal：局部↔舞台坐标（像素）。
        // 语言下拉框的 CountriesBox.initPos 用 localToGlobal(0,0).y 判断往哪个方向
        // 展开；缺了它会得到 undefined，导致 21 项的大列表朝屏幕外展开。
        Member l2g; l2g.kind = Member::Method; l2g.name = "localToGlobal";
        l2g.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            double px = 0, py = 0;
            if (!a.empty() && a[0].kind == VKind::Object && a[0].obj) {
                auto ix = a[0].obj->props.find("x"), iy = a[0].obj->props.find("y");
                if (ix != a[0].obj->props.end()) px = ix->second.toNumber();
                if (iy != a[0].obj->props.end()) py = iy->second.toNumber();
            }
            float ox = static_cast<float>(px), oy = static_cast<float>(py);
            if (self && self->display) {
                Matrix w = displayWorldMatrix(self->display, movie_);
                w.apply(static_cast<float>(px * 20.0), static_cast<float>(py * 20.0), ox, oy);
            }
            auto p = newObject(ObjKind::Generic, "Point");
            p->props["x"] = Value::num(ox);
            p->props["y"] = Value::num(oy);
            auto g = globals_->props.find("Point");
            if (g != globals_->props.end() && g->second.kind == VKind::Object && g->second.obj)
                p->cls = g->second.obj->classDef;
            return Value::object(p);
        };
        cd->instanceMembers.push_back(l2g);
        Member g2l; g2l.kind = Member::Method; g2l.name = "globalToLocal";
        g2l.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            double sx = 0, sy = 0;
            if (!a.empty() && a[0].kind == VKind::Object && a[0].obj) {
                auto ix = a[0].obj->props.find("x"), iy = a[0].obj->props.find("y");
                if (ix != a[0].obj->props.end()) sx = ix->second.toNumber();
                if (iy != a[0].obj->props.end()) sy = iy->second.toNumber();
            }
            float ox = static_cast<float>(sx), oy = static_cast<float>(sy);
            if (self && self->display) {
                Matrix inv;
                if (displayWorldMatrix(self->display, movie_).invert(inv))
                    inv.apply(static_cast<float>(sx), static_cast<float>(sy), ox, oy);
                ox /= 20.0f;
                oy /= 20.0f;
            }
            auto p = newObject(ObjKind::Generic, "Point");
            p->props["x"] = Value::num(ox);
            p->props["y"] = Value::num(oy);
            auto g = globals_->props.find("Point");
            if (g != globals_->props.end() && g->second.kind == VKind::Object && g->second.obj)
                p->cls = g->second.obj->classDef;
            return Value::object(p);
        };
        cd->instanceMembers.push_back(g2l);
        Member visG; visG.kind = Member::Getter; visG.name = "visible";
        visG.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            return Value::boolean(self && self->display && self->display->visible);
        };
        cd->instanceMembers.push_back(visG);
        for (const char* pn : {"mouseEnabled", "mouseChildren"}) {
            Member gm; gm.kind = Member::Getter; gm.name = pn;
            gm.native = [pn](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self || !self->display) return Value::boolean(true);
                return Value::boolean(std::string(pn) == "mouseEnabled"
                                          ? self->display->mouseEnabled
                                          : self->display->mouseChildren);
            };
            cd->instanceMembers.push_back(gm);
        }
        Member nameG; nameG.kind = Member::Getter; nameG.name = "name";
        nameG.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            return Value::str(self && self->display ? self->display->name : std::string());
        };
        cd->instanceMembers.push_back(nameG);
        Member stageM; stageM.kind = Member::Getter; stageM.name = "stage";
        stageM.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self || !self->display) return Value::nullv();
            auto d = self->display;
            while (d->parent) d = d->parent;
            bool isRoot = false;
            for (auto& s : stage) if (s.get() == d.get()) { isRoot = true; break; }
            if (!isRoot) return Value::nullv();
            // 同一根舞台缓存同一 Stage 实例，保证 === 比较与事件监听一致
            auto& cache = stageCache_[d.get()];
            if (!cache) {
                cache = newObject(ObjKind::Stage, "Stage");
                cache->display = d;
                auto st = globals_->props.find("Stage");   // Stage 继承 DisplayObject 的成员
                if (st != globals_->props.end() && st->second.kind == VKind::Object && st->second.obj)
                    cache->cls = st->second.obj->classDef;
            }
            return Value::object(cache);
        };
        cd->instanceMembers.push_back(stageM);
        // loaderInfo：文档类/显示对象的加载信息。本地整片加载语义下视为已完整加载
        // （bytesLoaded==bytesTotal>0），否则 GameMain 等文档类的加载轮询永远不通过，
        // 无法驱动主时间轴 gotoAndStop 到门户/标题屏（表现为主时间轴自由播放、跳过开场）。
        Member liG; liG.kind = Member::Getter; liG.name = "loaderInfo";
        liG.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self || !self->display) return Value::nullv();
            auto& cache = self->props["loaderInfo"];
            if (cache.kind == VKind::Object && cache.obj) return cache;
            auto info = newObject(ObjKind::Generic, "LoaderInfo");
            info->props["bytesLoaded"] = Value::intg(100);
            info->props["bytesTotal"] = Value::intg(100);
            info->props["url"] = Value::str("file://local.swf");
            info->props["content"] = Value::object(self);
            info->props["contentLoaderInfo"] = Value::object(info);
            loaderInfos_.push_back(info);
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] loaderInfo accessed self=%s\n", self->className.c_str());
            cache = Value::object(info);
            return cache;
        };
        cd->instanceMembers.push_back(liG);
        // root：Flash 语义 = 主 SWF 的文档类实例（MovieClip 子类的时间轴对象），
        // 而不是 Stage 单例；stage 才是 Stage。preloader 的 progreso 用
        // MovieClip(root).loaderInfo.bytesTotal 取真实字节。
        // 闭包/监听处理器里的 `root` 经作用域链解析到 Stage 包装对象时，
        // 该对象的类链没有 play/gotoAndStop 等时间轴方法，MovieClip(root).play()
        // 会静默失效，导致门户的 Play 按钮无法把根时间轴推进到游戏帧。
        // 因此统一返回舞台根时间轴（cid=0）的 AS3 实例。
        Member rtG; rtG.kind = Member::Getter; rtG.name = "root";
        rtG.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self || !self->display) return Value::nullv();
            for (auto& s : stage) {
                if (s && s->characterId == 0) {
                    if (auto ow = s->owner.lock()) return Value::object(ow);
                    break;
                }
            }
            auto d = self->display;
            while (d->parent) d = d->parent;
            return Value::object(objectForDisplay(d));
        };
        cd->instanceMembers.push_back(rtG);
        // mouseX / mouseY：指针在对象局部坐标系中的像素位置
        for (const char* pn : {"mouseX", "mouseY"}) {
            Member mm; mm.kind = Member::Getter; mm.name = pn;
            mm.native = [this, pn](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
                if (!self || !self->display) return Value::num(0);
                double lx = 0, ly = 0;
                if (!displayLocalPoint(self->display, movie_, mouseX_, mouseY_, lx, ly)) return Value::num(0);
                return Value::num(std::string(pn) == "mouseX" ? lx : ly);
            };
            cd->instanceMembers.push_back(mm);
        }
        // hitTestPoint(x, y, shapeFlag=false)：舞台像素坐标；shapeFlag 为 true 时按实际几何判定
        Member htp; htp.kind = Member::Method; htp.name = "hitTestPoint";
        htp.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.size() < 2) return Value::boolean(false);
            bool shape = a.size() >= 3 && a[2].toBool();
            bool r = hitTestRuntimeObject(movie_, self->display,
                                          a[0].toNumber(), a[1].toNumber(), shape);
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] hitTestPoint self=%s cid=%u name=%s (%.1f,%.1f) shape=%d -> %d\n",
                             self->className.c_str(), static_cast<unsigned>(self->display->characterId),
                             self->display->name.c_str(), a[0].toNumber(), a[1].toNumber(),
                             static_cast<int>(shape), static_cast<int>(r));
            return Value::boolean(r);
        };
        cd->instanceMembers.push_back(htp);
        (void)k;
    };

    // 原生类继承链：DisplayObject → EventDispatcher，Sprite/MovieClip/TextField 逐级继承，
    // 这样 AS3 子类沿 superClass 链能访问 addEventListener 等基类成员。
    auto inheritNative = [this](const std::shared_ptr<ClassDef>& cd, const char* baseName) {
        auto p = globals_->props.find(baseName);
        if (p != globals_->props.end() && p->second.kind == VKind::Object && p->second.obj)
            cd->superClass = p->second.obj->classDef;
    };
    // LoaderInfo / Loader / URLLoader / Sound / NetStream 等在 AS3 中都继承
    // EventDispatcher。此前它们只是无基类的空壳类，loaderInfo.addEventListener(...)
    // 会静默失败：preloader 收不到 ProgressEvent/COMPLETE，进度条永远停在 0%。
    for (const char* evtSub : {"LoaderInfo", "Loader", "URLLoader", "Sound",
                               "SoundChannel", "NetConnection", "NetStream",
                               "SharedObject"}) {
        auto p = globals_->props.find(evtSub);
        if (p != globals_->props.end() && p->second.kind == VKind::Object && p->second.obj)
            inheritNative(p->second.obj->classDef, "EventDispatcher");
    }
    {
        auto c = mkClass("DisplayObject", ObjKind::DisplayObject);
        inheritNative(c->classDef, "EventDispatcher");
        addDisplayMembers(c->classDef, ObjKind::DisplayObject);
    }
    // Flash 原生类链的两个中间类型此前没有类对象：ABC 里
    // `getChildByName("btnPlay") as InteractiveObject` 的 getlex 取到 undefined，
    // astypelate 于是返回 null，标题屏 PLAY / MORE GAMES 的 CLICK 监听注册被跳过。
    {
        auto c = mkClass("InteractiveObject", ObjKind::InteractiveObject);
        inheritNative(c->classDef, "DisplayObject");
        addDisplayMembers(c->classDef, ObjKind::InteractiveObject);
    }
    {
        auto c = mkClass("DisplayObjectContainer", ObjKind::DisplayObjectContainer);
        inheritNative(c->classDef, "InteractiveObject");
        addDisplayMembers(c->classDef, ObjKind::DisplayObjectContainer);
    }
    // DefineButton2 角色在 ABC 中以 flash.display.SimpleButton 访问。
    // 关卡 play 里 `getChildByName("nextBtn") as SimpleButton` / skipBtn / btnMore
    // 取不到类对象就会得到 null，next / skip 的 CLICK 监听全部注册不上。
    {
        auto c = mkClass("SimpleButton", ObjKind::InteractiveObject);
        inheritNative(c->classDef, "InteractiveObject");
        addDisplayMembers(c->classDef, ObjKind::InteractiveObject);
    }
    {
        auto c = mkClass("Sprite", ObjKind::Sprite);
        inheritNative(c->classDef, "DisplayObjectContainer");
        addDisplayMembers(c->classDef, ObjKind::Sprite);
        Member g; g.kind = Member::Getter; g.name = "graphics";
        g.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::undefined();
            // Flash 语义：重复访问 sprite.graphics 返回同一 Graphics 实例；实例经
            // gfxTarget 绑定宿主显示对象，绘制命令落进宿主 DisplayObject::graphics。
            auto cached = self->props.find("$graphics");
            if (cached != self->props.end() && cached->second.kind == VKind::Object &&
                cached->second.obj)
                return cached->second;
            auto go = newObject(ObjKind::Graphics, "Graphics");
            go->props["$owner"] = Value::object(self);
            go->gfxTarget = self->display;
            self->props["$graphics"] = Value::object(go);
            return Value::object(go);
        };
        c->classDef->instanceMembers.push_back(g);
        // startDrag(lockCenter=false, bounds=null)：拖动期间对象跟随指针（由 tick 前的鼠标移动更新）
        Member sdm; sdm.kind = Member::Method; sdm.name = "startDrag";
        sdm.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display) return Value::undefined();
            auto d = self->display;
            bool lockCenter = !a.empty() && a[0].toBool();
            dragTarget_ = d;
            dragOffsetX_ = dragOffsetY_ = 0.0;
            if (d->parent) {
                double lx = 0, ly = 0;
                if (displayLocalPoint(d->parent, movie_, mouseX_, mouseY_, lx, ly)) {
                    dragOffsetX_ = lockCenter ? 0.0 : lx - d->x;
                    dragOffsetY_ = lockCenter ? 0.0 : ly - d->y;
                }
            }
            if (std::getenv("SWF_AS_DEBUG"))
                std::fprintf(stderr, "[as] startDrag self=%s cid=%u name=%s depth=%d parent=%s lock=%d\n",
                             self->className.c_str(), static_cast<unsigned>(d->characterId),
                             d->name.c_str(), d->depth, d->parent ? d->parent->name.c_str() : "-",
                             static_cast<int>(lockCenter));
            updateDragPosition();
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(sdm);
        // stopDrag() 结束的是舞台级拖动状态：Flash 允许在任意 Sprite 上调用，
        // 不要求调用者就是 startDrag() 的那个对象。
        Member sdm2; sdm2.kind = Member::Method; sdm2.name = "stopDrag";
        sdm2.native = [this](std::shared_ptr<Object>, const std::vector<Value>&) -> Value {
            dragTarget_.reset();
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(sdm2);
    }
    {
        auto c = mkClass("MovieClip", ObjKind::MovieClip);
        inheritNative(c->classDef, "Sprite");
        addDisplayMembers(c->classDef, ObjKind::MovieClip);
        Member playM; playM.kind = Member::Method; playM.name = "play";
        playM.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (self && self->display) self->display->playing = true;
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(playM);
        Member stopM; stopM.kind = Member::Method; stopM.name = "stop";
        stopM.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (self && self->display) self->display->playing = false;
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(stopM);
        Member gf; gf.kind = Member::Getter; gf.name = "currentFrame";
        gf.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            // AS3 语义：currentFrame 为 1 基（内部 currentFrame 为 0 基索引）。
            return Value::intg(self && self->display ? self->display->currentFrame + 1 : 1);
        };
        c->classDef->instanceMembers.push_back(gf);
        Member tf; tf.kind = Member::Getter; tf.name = "totalFrames";
        tf.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (self && self->display && self->display->characterId) {
                auto it = movie_.characters.find(self->display->characterId);
                if (it != movie_.characters.end() && it->second &&
                    it->second->kind == Character::Kind::Sprite)
                    return Value::intg(static_cast<int32_t>(it->second->spriteFrames.size()));
            }
            // 主时间轴（文档类 / root，characterId == 0）的总帧数即影片主时间轴帧数，
            // 不能为 1，否则 getFrameIndexByLabel 的 Math.min(result, totalFrames-1)
            // 会把合法标签钳成 0，并误触发“帧标签不存在”报错。
            return Value::intg(static_cast<int32_t>(movie_.frames.size()));
        };
        c->classDef->instanceMembers.push_back(tf);
        // currentLabels：帧标签数组（元素含 name / frame，frame 为 1 基），
        // FrameUtils.getFrameIndexByLabel 依赖它把字符串标签解析为帧号。
        Member cl; cl.kind = Member::Getter; cl.name = "currentLabels";
        cl.native = [this](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            auto o = newObject(ObjKind::Array, "Array");
            auto ac = globals_->props.find("Array");
            if (ac != globals_->props.end() && ac->second.kind == VKind::Object && ac->second.obj)
                o->cls = ac->second.obj->classDef;
            // 文档类/root 的时间轴就是主时间轴。self->display 为空的纯 AS3 包装
            // 对象也按 root 处理：否则 currentLabels 返回空数组，AS3 的按标签跳转
            // （FrameUtils.getFrameIndexByLabel）会把合法标签误判为不存在。
            const std::map<std::string, int>* labels = &movie_.frameLabels;
            if (self && self->display && self->display->characterId != 0) {
                auto it = movie_.characters.find(self->display->characterId);
                if (it != movie_.characters.end() && it->second &&
                    it->second->kind == Character::Kind::Sprite &&
                    !it->second->frameLabels.empty())
                    labels = &it->second->frameLabels;
            }
            int n = 0;
            if (std::getenv("SWF_AS_DEBUG") && self &&
                self->className.find("GameMain") != std::string::npos) {
                std::string labList;
                if (labels) for (const auto& kv : *labels)
                    labList += "'" + kv.first + "'=" + std::to_string(kv.second) + " ";
                std::fprintf(stderr, "[lbl-GM] cid=%d cur=%d [%s]\n",
                    self->display ? self->display->characterId : -1,
                    self->display ? self->display->currentFrame : -1,
                    labList.c_str());
            }
            if (labels) {
                for (const auto& kv : *labels) {
                    auto l = newObject(ObjKind::Generic, "Object");
                    l->props["name"] = Value::str(kv.first);
                    l->props["frame"] = Value::intg(kv.second);
                    o->props[std::to_string(n++)] = Value::object(l);
                }
            }
            o->props["$length"] = Value::intg(n);
            return Value::object(o);
        };
        c->classDef->instanceMembers.push_back(cl);
        // currentLabel：当前帧所在（或之前最近的）帧标签名；AS3 无标签时为 ""。
        Member cLabel; cLabel.kind = Member::Getter; cLabel.name = "currentLabel";
        cLabel.native = [this](std::shared_ptr<Object> self,
                               const std::vector<Value>&) -> Value {
            const std::map<std::string, int>* labels = &movie_.frameLabels;
            if (self && self->display && self->display->characterId != 0) {
                auto it = movie_.characters.find(self->display->characterId);
                if (it != movie_.characters.end() && it->second &&
                    it->second->kind == Character::Kind::Sprite &&
                    !it->second->frameLabels.empty())
                    labels = &it->second->frameLabels;
            }
            const int cur = (self && self->display) ? self->display->currentFrame + 1 : 1;
            std::string best;
            int bestFrame = -1;
            for (const auto& kv : *labels) {
                if (kv.second <= cur && kv.second > bestFrame) {
                    best = kv.first;
                    bestFrame = kv.second;
                }
            }
            return Value::str(best);
        };
        c->classDef->instanceMembers.push_back(cLabel);
        Member gap; gap.kind = Member::Method; gap.name = "gotoAndPlay";
        gap.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty()) return Value::undefined();
            auto d = self->display;
            int idx = resolveFrameIndex(d, a[0]);
            d->currentFrame = idx;
            d->playing = true;
            applyTimelineFrame(d, idx);
            if (std::getenv("SWF_AS_DEBUG")) {
                auto ci = movie_.characters.find(d->characterId);
                int total = (d->characterId == 0) ? static_cast<int>(movie_.frames.size())
                          : (ci != movie_.characters.end() && ci->second ? static_cast<int>(ci->second->spriteFrames.size()) : 0);
                std::fprintf(stderr, "[gotoPlay] name=%s cid=%d total=%d -> %d fs=%d\n",
                             d->name.c_str(), d->characterId, total, idx,
                             (int)d->frameScripts.count(idx));
            }
            // Flash 语义：goto 到目标帧后立即执行该帧的 addFrameScript
            // （若脚本又重新 goto 到同一帧则不重复执行，避免自递归）
            bool reenter = (d->lastScriptFrame == idx);
            d->lastScriptFrame = idx;
            auto fs = d->frameScripts.find(idx);
            if (!reenter && fs != d->frameScripts.end() && fs->second.kind == VKind::Object && fs->second.obj)
                invokeValue(fs->second, {}, self);
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(gap);
        Member gas; gas.kind = Member::Method; gas.name = "gotoAndStop";
        gas.native = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self || !self->display || a.empty()) return Value::undefined();
            auto d = self->display;
            int idx = resolveFrameIndex(d, a[0]);
            d->currentFrame = idx;
            d->playing = false;
            applyTimelineFrame(d, idx);
            if (std::getenv("SWF_AS_DEBUG")) {
                auto ci = movie_.characters.find(d->characterId);
                int total = (d->characterId == 0) ? static_cast<int>(movie_.frames.size())
                          : (ci != movie_.characters.end() && ci->second ? static_cast<int>(ci->second->spriteFrames.size()) : 0);
                std::fprintf(stderr, "[gotoStop] name=%s cid=%d total=%d -> %d fs=%d keys=",
                             d->name.c_str(), d->characterId, total, idx,
                             (int)d->frameScripts.count(idx));
                for (const auto& kv : d->frameScripts) std::fprintf(stderr, "%d,", kv.first);
                std::fprintf(stderr, "\n");
            }
            // Flash 语义：goto 到目标帧后立即执行该帧的 addFrameScript
            // （若脚本又重新 goto 到同一帧则不重复执行，避免自递归）
            bool reenter = (d->lastScriptFrame == idx);
            d->lastScriptFrame = idx;
            auto fs = d->frameScripts.find(idx);
            if (!reenter && fs != d->frameScripts.end() && fs->second.kind == VKind::Object && fs->second.obj)
                invokeValue(fs->second, {}, self);
            return Value::undefined();
        };
        c->classDef->instanceMembers.push_back(gas);
        // nextFrame()/prevFrame()：Flash 语义是"移到下一/上一帧并停住"。
        // 此前两个方法都没实现，调用落到 undefined 被当 no-op；而预加载/菜单屏
        // 普遍靠它们控制播放头：swf4.swf（《动物收容所》）主时间轴第 12 帧用
        // prevFrame() 停在加载帧等待、第 29 帧用 prevFrame() 把播放头定在菜单帧。
        // 丢失后时间轴会不停绕回第 1 帧，每圈重跑第 24 帧的 init，开场被反复重建。
        auto stepFrame = [this](std::shared_ptr<Object> self, int delta) -> Value {
            if (!self || !self->display) return Value::undefined();
            auto d = self->display;
            const std::vector<Frame>* frames = nullptr;
            if (d->characterId) {
                auto it = movie_.characters.find(d->characterId);
                if (it != movie_.characters.end() && it->second &&
                    it->second->kind == Character::Kind::Sprite)
                    frames = &it->second->spriteFrames;
            } else if (!d->parent) {
                frames = &movie_.frames;      // 主时间轴只在文档类根上推进
            }
            if (!frames || frames->empty()) return Value::undefined();
            const int total = static_cast<int>(frames->size());
            // 主时间轴上的 prevFrame() 分两种语义：
            //   * 末尾两帧的自停："停在菜单/最后一帧"的惯用法（swf4 第 29 帧），保留 stop。
            //   * 更早的停帧：preloader 的"等待加载"循环。本地整片是一次性解锁，
            //     等待条件永远已满足；若真停下来就再也不会被唤醒（swf4 会卡在发布商
            //     开机动画，永远走不到第 24 帧的 init）。此时按"加载已完成"再放一帧。
            const bool rootPark = !d->parent && !d->characterId && delta < 0;
            if (rootPark && d->currentFrame < total - 2) {
                int idx = std::min(d->currentFrame + 1, total - 1);
                d->currentFrame = idx;
                d->playing = true;
                applyTimelineFrame(d, idx);
                const bool re = (d->lastScriptFrame == idx);
                d->lastScriptFrame = idx;
                auto fs = d->frameScripts.find(idx);
                if (!re && fs != d->frameScripts.end() && fs->second.kind == VKind::Object && fs->second.obj)
                    invokeValue(fs->second, {}, self);
                return Value::undefined();
            }
            int idx = d->currentFrame + delta;
            if (idx < 0) idx = 0;
            if (idx >= total) idx = total - 1;
            d->currentFrame = idx;
            d->playing = false;               // Flash：移到该帧并停止播放
            applyTimelineFrame(d, idx);
            // 与 gotoAndStop 一致：到达新帧时执行该帧的 addFrameScript。
            const bool reenter = (d->lastScriptFrame == idx);
            d->lastScriptFrame = idx;
            auto fs = d->frameScripts.find(idx);
            if (!reenter && fs != d->frameScripts.end() && fs->second.kind == VKind::Object && fs->second.obj)
                invokeValue(fs->second, {}, self);
            return Value::undefined();
        };
        Member nf; nf.kind = Member::Method; nf.name = "nextFrame";
        nf.native = [stepFrame](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            return stepFrame(self, 1);
        };
        c->classDef->instanceMembers.push_back(nf);
        Member pf; pf.kind = Member::Method; pf.name = "prevFrame";
        pf.native = [stepFrame](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            return stepFrame(self, -1);
        };
        c->classDef->instanceMembers.push_back(pf);
    }
    {
        auto c = mkClass("TextField", ObjKind::TextField);
        inheritNative(c->classDef, "DisplayObject");
        addDisplayMembers(c->classDef, ObjKind::TextField);
        Member txt; txt.kind = Member::Getter; txt.name = "text";
        txt.native = [](std::shared_ptr<Object> self, const std::vector<Value>&) -> Value {
            if (!self) return Value::str("");
            auto p = self->props.find("text");
            return p != self->props.end() ? p->second : Value::str("");
        };
        c->classDef->instanceMembers.push_back(txt);
    }
    {
        auto c = mkClass("Timer", ObjKind::Timer);
        auto cd = c->classDef;
        // new Timer(delay, repeatCount = 0)
        cd->ctor = [this](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
            if (!self) return Value::undefined();
            TimerObjectTask t;
            t.obj = self;
            t.delayMs = a.empty() ? 0.0 : a[0].toNumber();
            t.repeatCount = a.size() > 1 ? a[1].toInt() : 0;
            t.dueMs = timerNowMs_ + t.delayMs;
            timerObjects_.push_back(t);
            self->props["delay"] = Value::num(t.delayMs);
            self->props["repeatCount"] = Value::intg(t.repeatCount);
            return Value::undefined();
        };
        auto findTask = [this](const std::shared_ptr<Object>& self) -> TimerObjectTask* {
            for (auto& t : timerObjects_) {
                auto o = t.obj.lock();
                if (o && o.get() == self.get()) return &t;
            }
            return nullptr;
        };
        auto add = [&](const char* n, std::function<Value(const std::shared_ptr<Object>&,
                                                          const std::vector<Value>&)> fn) {
            Member m; m.kind = Member::Method; m.name = n;
            m.native = [fn](std::shared_ptr<Object> self, const std::vector<Value>& a) -> Value {
                return fn(self, a);
            };
            cd->instanceMembers.push_back(m);
        };
        add("start", [this, findTask](const std::shared_ptr<Object>& self, const std::vector<Value>&) {
            auto* t = findTask(self);
            if (t) {
                t->currentCount = 0;
                t->running = true;
                t->dueMs = timerNowMs_ + (t->delayMs > 0 ? t->delayMs : 1.0);
            }
            return Value::undefined();
        });
        add("stop", [this, findTask](const std::shared_ptr<Object>& self, const std::vector<Value>&) {
            auto* t = findTask(self);
            if (t) t->running = false;
            return Value::undefined();
        });
        add("reset", [this, findTask](const std::shared_ptr<Object>& self, const std::vector<Value>&) {
            auto* t = findTask(self);
            if (t) { t->currentCount = 0; t->running = false; }
            return Value::undefined();
        });
        for (const char* n : {"delay", "repeatCount", "currentCount", "running"}) {
            Member g; g.kind = Member::Getter; g.name = n;
            g.native = [this, findTask, n](std::shared_ptr<Object> self,
                                           const std::vector<Value>&) -> Value {
                auto* t = self ? findTask(self) : nullptr;
                if (!t) return Value::num(0);
                if (std::string(n) == "delay") return Value::num(t->delayMs);
                if (std::string(n) == "repeatCount") return Value::intg(t->repeatCount);
                if (std::string(n) == "currentCount") return Value::intg(t->currentCount);
                return Value::boolean(t->running);
            };
            cd->instanceMembers.push_back(g);
        }
    }
    {
        // ---- Graphics：绘制命令记录（渲染端 Render.cpp renderGraphicsInto 回放）----
        // 此前整组方法为 no-op，AVM2 游戏经 graphics 动态绘制的内容完全不可见。
        auto c = mkClass("Graphics", ObjKind::Graphics);
        auto cmdsOf = [](const std::shared_ptr<Object>& self)
                -> std::shared_ptr<std::vector<GraphicsCmd>> {
            auto d = self ? self->gfxTarget.lock() : nullptr;
            if (!d) return nullptr;
            if (!d->graphics) d->graphics = std::make_shared<std::vector<GraphicsCmd>>();
            return d->graphics;
        };
        auto argN = [](const std::vector<Value>& a, std::size_t i) -> double {
            return i < a.size() ? a[i].toNumber() : 0.0;
        };
        // AS3 颜色为 0xRRGGBB + 独立 alpha(0..1)；命令内统一存 ARGB（高字节 alpha）。
        auto argbOf = [](const std::vector<Value>& a, std::size_t ci, std::size_t ai) -> std::uint32_t {
            const std::uint32_t rgb = (ci < a.size() ? a[ci].toUInt() : 0u) & 0xFFFFFFu;
            const double al = ai < a.size() ? a[ai].toNumber() : 1.0;
            const std::uint32_t av = al <= 0.0 ? 0u : al >= 1.0 ? 255u
                                      : static_cast<std::uint32_t>(al * 255.0 + 0.5);
            return (av << 24) | rgb;
        };
        auto push = [cmdsOf](const std::shared_ptr<Object>& self, GraphicsCmd::Op op)
                -> std::shared_ptr<std::vector<GraphicsCmd>> {
            auto v = cmdsOf(self);
            if (v) {
                GraphicsCmd m;
                m.op = op;
                v->push_back(m);
            }
            return v;
        };
        auto member = [c](const char* n, NativeFn fn) {
            Member m;
            m.kind = Member::Method;
            m.name = n;
            m.native = std::move(fn);
            c->classDef->instanceMembers.push_back(m);
        };
        member("beginFill", [push, argbOf](std::shared_ptr<Object> self,
                                           const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::BeginFill)) v->back().color = argbOf(a, 0, 1);
            return Value::undefined();
        });
        // beginGradientFill 最小近似：取第一个色停做纯色填充（渐变渲染待接入）。
        member("beginGradientFill", [push, argbOf](std::shared_ptr<Object> self,
                                                   const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::BeginFill)) {
                std::uint32_t color = 0xFF808080;
                if (a.size() > 1 && a[1].kind == VKind::Object && a[1].obj) {
                    auto it = a[1].obj->props.find("0");
                    if (it != a[1].obj->props.end()) {
                        std::vector<Value> one{it->second, Value::num(1.0)};
                        color = argbOf(one, 0, 1);
                    }
                }
                v->back().color = color;
            }
            return Value::undefined();
        });
        // beginBitmapFill / lineGradientStyle 暂不支持（无害 no-op）。
        member("beginBitmapFill", [](std::shared_ptr<Object>,
                                     const std::vector<Value>&) -> Value {
            return Value::undefined();
        });
        member("lineGradientStyle", [](std::shared_ptr<Object>,
                                       const std::vector<Value>&) -> Value {
            return Value::undefined();
        });
        member("endFill", [push](std::shared_ptr<Object> self,
                                 const std::vector<Value>&) -> Value {
            push(self, GraphicsCmd::Op::EndFill);
            return Value::undefined();
        });
        member("lineStyle", [push, argN, argbOf](std::shared_ptr<Object> self,
                                                 const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::LineStyle)) {
                const double t = argN(a, 0);
                v->back().a = (t == t) ? t : 0.0;   // NaN（省略参数）= 关闭描边
                v->back().color = argbOf(a, 1, 2);
            }
            return Value::undefined();
        });
        member("moveTo", [push, argN](std::shared_ptr<Object> self,
                                      const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::MoveTo)) {
                v->back().x = argN(a, 0);
                v->back().y = argN(a, 1);
            }
            return Value::undefined();
        });
        member("lineTo", [push, argN](std::shared_ptr<Object> self,
                                      const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::LineTo)) {
                v->back().x = argN(a, 0);
                v->back().y = argN(a, 1);
            }
            return Value::undefined();
        });
        member("curveTo", [push, argN](std::shared_ptr<Object> self,
                                       const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::CurveTo)) {
                v->back().cx = argN(a, 0);
                v->back().cy = argN(a, 1);
                v->back().x = argN(a, 2);
                v->back().y = argN(a, 3);
            }
            return Value::undefined();
        });
        member("drawRect", [push, argN](std::shared_ptr<Object> self,
                                        const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::Rect)) {
                v->back().x = argN(a, 0);
                v->back().y = argN(a, 1);
                v->back().w = argN(a, 2);
                v->back().h = argN(a, 3);
            }
            return Value::undefined();
        });
        member("drawRoundRect", [push, argN](std::shared_ptr<Object> self,
                                             const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::RoundRect)) {
                v->back().x = argN(a, 0);
                v->back().y = argN(a, 1);
                v->back().w = argN(a, 2);
                v->back().h = argN(a, 3);
                const double ew = argN(a, 4), eh = argN(a, 5);
                v->back().r = std::min(ew, eh) * 0.5;
            }
            return Value::undefined();
        });
        member("drawCircle", [push, argN](std::shared_ptr<Object> self,
                                          const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::Circle)) {
                v->back().x = argN(a, 0);
                v->back().y = argN(a, 1);
                v->back().r = argN(a, 2);
            }
            return Value::undefined();
        });
        member("drawEllipse", [push, argN](std::shared_ptr<Object> self,
                                           const std::vector<Value>& a) -> Value {
            if (auto v = push(self, GraphicsCmd::Op::Ellipse)) {
                v->back().x = argN(a, 0);
                v->back().y = argN(a, 1);
                v->back().w = argN(a, 2);
                v->back().h = argN(a, 3);
            }
            return Value::undefined();
        });
        member("clear", [cmdsOf](std::shared_ptr<Object> self,
                                 const std::vector<Value>&) -> Value {
            if (auto v = cmdsOf(self)) v->clear();
            return Value::undefined();
        });
    }

    // Stage 注册早于 DisplayObject，此处补继承链（获得 addEventListener / mouseX 等成员）
    {
        auto st = globals_->props.find("Stage");
        auto dobj = globals_->props.find("DisplayObject");
        if (st != globals_->props.end() && dobj != globals_->props.end() &&
            st->second.kind == VKind::Object && st->second.obj && st->second.obj->classDef &&
            dobj->second.kind == VKind::Object && dobj->second.obj && dobj->second.obj->classDef)
            st->second.obj->classDef->superClass = dobj->second.obj->classDef;
    }
}

// ---- 文档类实例化 ----
void Vm::instantiateDocumentClasses() {
    const bool dbg = std::getenv("SWF_AS_DEBUG") != nullptr;
    std::vector<std::shared_ptr<DisplayObject>> created;
    bool hasRoot = false;
    // 临时诊断：dump 元件137_112 (cid 1280) 精灵时间轴各帧具名放置
    if (dbg) {
        auto it1280 = movie_.characters.find(1280);
        if (it1280 != movie_.characters.end() && it1280->second &&
            it1280->second->kind == Character::Kind::Sprite) {
            auto& sf = it1280->second->spriteFrames;
            std::fprintf(stderr, "[as] dump 1280 frames=%zu\n", sf.size());
            for (const auto& kv : it1280->second->frameLabels)
                std::fprintf(stderr, "[as] 1280 label '%s' -> %d\n", kv.first.c_str(), kv.second);
            for (size_t fi = 0; fi < sf.size(); ++fi)
                std::fprintf(stderr, "[as] 1280 f%zu items=%zu acts=%zu\n", fi, sf[fi].items.size(),
                             sf[fi].doActions.size());
            for (size_t fi = 0; fi < sf.size(); ++fi) {
                for (const auto& di : sf[fi].items)
                    if (!di.name.empty())
                        std::fprintf(stderr, "[as] 1280 f%zu name='%s' cid=%u x=%.0f y=%.0f\n", fi,
                                     di.name.c_str(), (unsigned)di.characterId,
                                     di.matrix.tx / 20.0, di.matrix.ty / 20.0);
            }
        }
        // Show 精灵 (cid 1185) 各帧结构与具名放置
        auto itShow = movie_.characters.find(1185);
        if (itShow != movie_.characters.end() && itShow->second &&
            itShow->second->kind == Character::Kind::Sprite) {
            auto& sf = itShow->second->spriteFrames;
            std::fprintf(stderr, "[as] dump 1185 frames=%zu\n", sf.size());
            for (size_t fi = 0; fi < sf.size(); ++fi) {
                std::fprintf(stderr, "[as] 1185 f%zu items=%zu actions=%zu\n", fi, sf[fi].items.size(),
                             sf[fi].doActions.size());
                for (const auto& di : sf[fi].items)
                    if (!di.name.empty())
                        std::fprintf(stderr, "[as] 1185 f%zu name='%s' cid=%u\n", fi, di.name.c_str(),
                                     (unsigned)di.characterId);
            }
        }
        // LV 子精灵各帧结构
        for (uint16_t lv : {1184, 1174, 1165, 1156}) {
            auto it = movie_.characters.find(lv);
            if (it == movie_.characters.end() || !it->second ||
                it->second->kind != Character::Kind::Sprite) continue;
            auto& sf = it->second->spriteFrames;
            std::fprintf(stderr, "[as] dump %u frames=%zu\n", lv, sf.size());
            for (size_t fi = 0; fi < sf.size(); ++fi) {
                std::string names;
                for (const auto& di : sf[fi].items)
                    if (!di.name.empty()) names += di.name + "(" + std::to_string(di.characterId) + ") ";
                std::fprintf(stderr, "[as] %u f%zu items=%zu acts=%zu named=[%s]\n", lv, fi,
                             sf[fi].items.size(), sf[fi].doActions.size(), names.c_str());
            }
        }
        // 主时间轴各帧具名放置
        std::fprintf(stderr, "[as] dump root frames=%zu\n", movie_.frames.size());
        for (size_t fi = 0; fi < movie_.frames.size(); ++fi)
            for (const auto& di : movie_.frames[fi].items)
                if (!di.name.empty())
                    std::fprintf(stderr, "[as] root f%zu name='%s' cid=%u\n", fi, di.name.c_str(),
                                 (unsigned)di.characterId);
    }
    // 角色 id -> AS3 类名（SymbolClass 反向映射），供时间轴实例选择具体类
    classByCid_.clear();
    for (const auto& kv : movie_.symbolClasses)
        if (!classByCid_.count(kv.second)) classByCid_[kv.second] = kv.first;

    for (const auto& kv : movie_.symbolClasses) {
        const std::string& cname = kv.first;
        std::uint16_t cid = kv.second;
        // 在 globals 中查找该类（限定名或短名）
        auto it = globals_->props.find(cname);
        if (it == globals_->props.end() || it->second.kind != VKind::Object || !it->second.obj) {
            size_t p = cname.rfind('.');
            if (p == std::string::npos) continue;
            it = globals_->props.find(cname.substr(p + 1));
            if (it == globals_->props.end() || it->second.kind != VKind::Object || !it->second.obj) continue;
        }
        auto* clsObj = it->second.obj.get();
        if (clsObj->instanceIndex < 0 || clsObj->instanceIndex >= static_cast<int>(abc_.instances.size())) continue;

        int ii = clsObj->instanceIndex;
        auto cd = buildClass(ii);
        auto inst = newObject(ObjKind::MovieClip, cname);
        inst->cls = cd;
        inst->instanceIndex = ii;
        inst->display->characterId = cid;
        if (dbg) std::fprintf(stderr, "[as] instantiate %s cid=%u iinit=%u\n", cname.c_str(), cid,
                              abc_.instances[ii].iinit);

        // 执行实例构造函数
        if (ii < static_cast<int>(abc_.instances.size())) {
            uint32_t init = abc_.instances[ii].iinit;
            if (init < abc_.methods.size()) {
                int bi = abc_.methods[init].bodyIndex;
                if (bi >= 0 && bi < static_cast<int>(abc_.methodBodies.size()))
                    exec(abc_.methodBodies[bi], {}, inst);
            }
        }
        created.push_back(inst->display);
        if (cid == 0 && !hasRoot) {
            hasRoot = true;
            // 根时间轴（主时间轴）实例：按第 1 帧的放置列表建立 AS3 显示子对象，
            // 这样 getChildByName("main"/"menu"...) 才能命中时间轴上的实例。
            if (inst->display && !movie_.frames.empty()) {
                auto parent = inst->display;
                // 按 Flash 语义从第 1 帧（索引 0）开始建根：静态渲染首帧时
                // （setInitialFrame(0)）同样取第 0 帧，不把后续帧的游戏内容提前画出来。
                // 后续内容由根时间轴推进 + gotoAndStop 驱动。
                size_t rootFrame = initialFrame_ >= 0 ? static_cast<size_t>(initialFrame_) : 0;
                // 主时间轴仍从第 1 帧（索引 0）开始播放，保证 addFrameScript(0) 的入口逻辑执行
                if (dbg) std::fprintf(stderr, "[as] root frame=%zu items=%zu\n", rootFrame,
                                      movie_.frames[rootFrame].items.size());
                for (const auto& di : movie_.frames[rootFrame].items) {
                    if (!di.characterId) continue;
                    std::shared_ptr<Object> child;
                    auto ci = classByCid_.find(di.characterId);
                    if (ci != classByCid_.end()) {
                        auto git = globals_->props.find(ci->second);
                        if (git == globals_->props.end() || git->second.kind != VKind::Object) {
                            size_t p = ci->second.rfind('.');
                            if (p != std::string::npos) git = globals_->props.find(ci->second.substr(p + 1));
                        }
                        if (git != globals_->props.end() && git->second.kind == VKind::Object && git->second.obj &&
                            git->second.obj->instanceIndex >= 0)
                            child = constructObject(git->second, {}).obj;
                    }
                    ObjKind ck = ObjKind::MovieClip;
                    if (di.character) {
                        if (di.character->kind == Character::Kind::Shape) ck = ObjKind::Shape;
                        else if (di.character->kind == Character::Kind::Text ||
                                 di.character->kind == Character::Kind::EditText) ck = ObjKind::TextField;
                    }
                    if (!child) child = newObject(ck, "MovieClip");
                    if (!child->display) {
                        child->display = std::make_shared<DisplayObject>();
                        child->display->owner = child;
                    }
                    auto d = child->display;
                    d->characterId = di.characterId;
                    d->name = di.name;
                    d->depth = static_cast<int>(di.depth);
                    // PlaceObject3 的混合模式与滤镜列表：与静态显示列表等价，
                    // 运行时树此前完全丢弃这两项，导致发光/投影与混合叠加丢失。
                    d->blend = di.blend;
                    if (!di.filters.empty())
                        d->filters = std::make_shared<std::vector<Filter>>(di.filters);
                    d->x = di.matrix.tx / 20.0;
                    d->y = di.matrix.ty / 20.0;
                    // 矩阵 [sx r0; r1 sy] → scaleX/scaleY/rotation（Matrix::decompose 统一定义）
                    double cxs = di.matrix.sx, cys = di.matrix.sy;
                    di.matrix.decompose(d->scaleX, d->scaleY, d->rotation);
                    // 完整 2x2 线性部分（无量纲比例，与渲染器 Lt 的 sx/r0/r1/sy 约定一致；
                    // 平移仍由 x/y（像素）承载）。渲染器直接用它，保留错切/旋转的非正交分量。
                    // scaleX/scaleY/rotation 只是 3 自由度近似，对带错切的矩阵（如浴垫粉色圆点
                    // 770）会丢分量导致图形错位。
                    d->hasFull = true;
                    d->fullA = cxs;            d->fullB = di.matrix.r0;
                    d->fullC = di.matrix.r1;    d->fullD = cys;
                    if (di.cxform.hasMult) d->alpha = di.cxform.ma;
                    // 完整 ColorTransform：rgb 乘/加项（ma 已并入 alpha，aa 罕见忽略）
                    d->cxMr = di.cxform.mr; d->cxMg = di.cxform.mg; d->cxMb = di.cxform.mb;
                    d->cxAr = di.cxform.ar; d->cxAg = di.cxform.ag; d->cxAb = di.cxform.ab;
                    d->parent = parent;
                    parent->children.push_back(d);
                    created.push_back(d);
                }
                // 递归构建该帧内嵌套精灵的内部帧内容（复用上面的子实例，不重复创建）
                applyTimelineFrame(parent, static_cast<int>(rootFrame));
            }
        }
    }
    if (hasRoot) {
        // 仅文档类（cid=0）作为舞台根；其余 SymbolClass 只是类定义，由时间轴/代码按需实例化
        for (auto& d : created)
            if (!d->parent && d->characterId == 0) stage.push_back(d);
    } else {
        for (auto& d : created)
            if (!d->parent) stage.push_back(d);
    }
}

// 时间轴放置记录的变换指纹。累积快照里静止对象每帧都会出现同一个 item，
// 用它区分「本帧有新的 Place/Move」和「只是沿用上一帧的放置」。
static std::string timelineTransformStamp(const DisplayItem& di) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%.3f|%.3f|%.6f|%.6f|%.6f|%.6f|%.6f|%.6f|%.6f|%.6f",
                  di.matrix.tx / 20.0, di.matrix.ty / 20.0,
                  static_cast<double>(di.matrix.sx), static_cast<double>(di.matrix.sy),
                  static_cast<double>(di.matrix.r0), static_cast<double>(di.matrix.r1),
                  static_cast<double>(di.cxform.ma), static_cast<double>(di.cxform.mr),
                  static_cast<double>(di.cxform.mg), static_cast<double>(di.cxform.mb));
    return buf;
}

// 按时间轴某帧（0 基）重建显示对象的子实例。
// SWF 中每帧的 items 是 ShowFrame 时的累积放置列表快照（按 depth 排序），
// 因此这里以 depth 为键复用实例：同一 depth 同一角色则只更新变换/名字，
// 角色被替换时重建 AS3 对象，快照中已不存在的 depth 从显示树移除。
// AS3 代码 addChild 创建的子树（depth < 0）保持不动、放在时间轴内容之后。
void Vm::applyTimelineFrame(const std::shared_ptr<DisplayObject>& d, int frameIndex) {
    if (!d) return;
    // 防重入：建帧会实例化子对象并执行它们的构造函数，构造函数访问
    // this.xxx 时会反过来触发同一对象按需建帧。
    if (d->timelineBuilding) return;
    struct BuildGuard {
        const std::shared_ptr<DisplayObject>& d;
        ~BuildGuard() { d->timelineBuilding = false; }
    } buildGuard{d};
    d->timelineBuilding = true;
    const std::vector<Frame>* frames = nullptr;
    if (d->characterId == 0) {
        // 只有文档类根（主时间轴实例，没有父级）才按主时间轴帧建子对象。
        // 脚本 new Sprite()/new Loader() 得到的是 characterId==0 的普通对象，
        // 本身没有时间轴；此前一律落到主时间轴分支，addChild 时被塞进主时间轴
        // 的放置记录（swf4.swf：《动物收容所》开场里那个空 Sprite 被挂上主
        // 时间轴的粉色爪印底 308，整帧被盖住，表现为卡在加载屏、游戏进不去）。
        if (!d->parent) frames = &movie_.frames;
    } else {
        auto it = movie_.characters.find(d->characterId);
        if (it != movie_.characters.end() && it->second &&
            it->second->kind == Character::Kind::Sprite)
            frames = &it->second->spriteFrames;
    }
    if (!frames || frames->empty()) return;
    if (frameIndex < 0) frameIndex = 0;
    if (frameIndex >= static_cast<int>(frames->size()))
        frameIndex = static_cast<int>(frames->size()) - 1;
    const Frame& frame = (*frames)[frameIndex];
    // 换帧时时间轴会重新执行该帧的 PlaceObject 记录，脚本此前移除的角色可能
    // 被重新放置；同一帧内则保持“已移除”状态（Flash 的显示列表语义）。
    if (d->lastTimelineFrame != frameIndex) {
        d->removedTimelineDepths.clear();
        d->lastTimelineFrame = frameIndex;
    }
    if (std::getenv("SWF_TL_DBG") && d->characterId == 386) {
        static int _n = 0;
        if (_n < 50) {
            std::fprintf(stderr, "[tl386] f=%d items=%d:", frameIndex, (int)frame.items.size());
            for (auto& x : frame.items) std::fprintf(stderr, " %d:%d", x.depth, x.characterId);
            std::fprintf(stderr, "\n"); ++_n;
        }
    }
    if (std::getenv("SWF_TL_DBG") && d->characterId == 378) {
        static int _n = 0;
        if (_n < 40) {
            std::fprintf(stderr, "[tl378] f=%d:", frameIndex);
            for (auto& x : frame.items) std::fprintf(stderr, " %d:%d", x.depth, x.characterId);
            std::fprintf(stderr, "\n"); ++_n;
        }
    }

    std::map<int, std::shared_ptr<DisplayObject>> existing;
    // 记录 AS3 动态子对象在重建前的绝对索引。此前每帧都把它们整体追加到
    // 时间轴内容末尾，导致 addChildAt / setChildIndex / swapChildren 设定的
    // 层级在下一帧被重置。按原索引插回即可跨帧保持脚本设定的显示顺序。
    std::vector<std::pair<int, std::shared_ptr<DisplayObject>>> codePositions;
    // 普通 addChild 的动态子对象：Flash 语义是追加到显示列表末尾（最上层）。
    // 之前一律按"重建前的绝对索引"插回，索引是在数组还短时记下的，时间轴后来
    // 新增的子对象会把它们挤到时间轴内容之前 → 被底板盖住（swf3 标题屏按钮
    // 的 LocalizedTextField 文字就是这样消失的）。
    std::vector<std::shared_ptr<DisplayObject>> tailChildren;
    for (std::size_t k = 0; k < d->children.size(); ++k) {
        const auto& c = d->children[k];
        if (!c) continue;
        if (c->depth >= 0) existing[c->depth] = c;
        else if (c->scriptOrdered) codePositions.emplace_back(static_cast<int>(k), c);
        else tailChildren.push_back(c);
    }

    std::vector<std::shared_ptr<DisplayObject>> out;
    for (const auto& di : frame.items) {
        const int depth = static_cast<int>(di.depth);
        // 被脚本移除的时间轴子对象不再重建（见 removedTimelineDepths 注释）。
        if (d->removedTimelineDepths.count(depth)) continue;
        std::shared_ptr<DisplayObject> child;
        auto e = existing.find(depth);
        if (e != existing.end() && e->second->characterId == di.characterId && di.characterId != 0) {
            // 同一角色复用：沿用已存在实例
            if (std::getenv("SWF_TL_DBG") && d->characterId == 386 && di.characterId == 378 &&
                depth == 9 && (frameIndex == 14 || frameIndex == 100))
                std::fprintf(stderr, "[reuse386] f=%d depth=%d tx=%.0f ty=%.0f\n",
                             frameIndex, depth, di.matrix.tx, di.matrix.ty);
            child = e->second;
            existing.erase(e);
        } else if (e != existing.end() && di.characterId == 0) {
            // Modify 记录（PlaceObject 不带 characterId，仅携带新矩阵/属性）：沿用
            // 已存在实例，仅更新其变换。这是逐帧位移动画（飘落装饰、入场补间、
            // 气泡标签动效）的驱动方式；之前被顶层 if(!di.characterId) continue 跳过，
            // 导致所有 Move 驱动的动画静止在初始帧。
            child = e->second;
            existing.erase(e);
        } else if (di.characterId != 0) {
            // 新建时间轴子实例：优先用 SymbolClass 关联的 AS3 类（执行其构造函数）
            std::shared_ptr<Object> obj;
            auto ci = classByCid_.find(di.characterId);
            if (ci != classByCid_.end() && globals_) {
                auto git = globals_->props.find(ci->second);
                if (git == globals_->props.end() || git->second.kind != VKind::Object) {
                    size_t p = ci->second.rfind('.');
                    if (p != std::string::npos) git = globals_->props.find(ci->second.substr(p + 1));
                }
                if (git != globals_->props.end() && git->second.kind == VKind::Object &&
                    git->second.obj && git->second.obj->instanceIndex >= 0) {
                    // Flash 语义：时间轴实例化带 SymbolClass 的精灵时，显示对象及其
                    // 首帧子实例在构造函数运行前就已经存在（构造函数里
                    // this.leftBt / this.dateMc 立即可用）。此前是构造完才设
                    // characterId，构造期这些属性全是 undefined，事件监听器丢失。
                    auto pre = std::make_shared<DisplayObject>();
                    pre->kind = ObjKind::MovieClip;
                    pre->characterId = di.characterId;
                    pendingDisplay_ = pre;
                    auto v = constructObject(git->second, {});
                    pendingDisplay_.reset();
                    if (v.kind == VKind::Object) obj = v.obj;
                }
            }
            if (!obj) {
                ObjKind ck = ObjKind::MovieClip;
                std::string cname = "MovieClip";
                if (di.character) {
                    if (di.character->kind == Character::Kind::Shape) { ck = ObjKind::Shape; cname = "Shape"; }
                    else if (di.character->kind == Character::Kind::Text ||
                             di.character->kind == Character::Kind::EditText) {
                        ck = ObjKind::TextField; cname = "TextField";
                    } else if (di.character->kind == Character::Kind::Bitmap) { ck = ObjKind::Bitmap; cname = "Bitmap"; }
                }
                obj = newObject(ck, cname);
                // 无 SymbolClass 关联的时间轴子实例仍要能调用 DisplayObject/EventDispatcher 原生方法
                // （如 pp1.addEventListener）；按类名挂接内建类定义。
                if (globals_ && cname != "Shape" && cname != "Bitmap") {
                    auto git = globals_->props.find(cname);
                    if (git != globals_->props.end() && git->second.kind == VKind::Object && git->second.obj)
                        obj->cls = git->second.obj->classDef;
                }
            }
            if (!obj->display) {
                obj->display = std::make_shared<DisplayObject>();
                obj->display->owner = obj;
            }
            child = obj->display;
            child->characterId = di.characterId;
            child->depth = depth;
            child->parent = d;
            // 新建实例时带入 PlaceObject3 的 blend / filters；复用实例不覆盖，
            // 因为 Move 记录不带这些字段（Flash 语义是沿用上一次放置的值）。
            child->blend = di.blend;
            if (!di.filters.empty())
                child->filters = std::make_shared<std::vector<Filter>>(di.filters);
        } else {
            continue;  // 孤立 modify（无 character 且 depth 不在当前显示树），跳过
        }
        child->depth = depth;
        child->parent = d;
        child->clipDepth = di.clipDepth;
        child->ratio = di.ratio;
        if (!di.name.empty()) child->name = di.name;
        // 脚本/时间轴变换优先级：脚本写过几何属性后，只有时间轴本帧产生了
        // 新的变换（Place/Move）才重新接管；静止的累积放置记录不再冲刷脚本值。
        const std::string stamp = timelineTransformStamp(di);
        const bool keepScript = child->scriptTransform &&
                                !child->tlStamp.empty() && child->tlStamp == stamp;
        if (!keepScript) {
            child->x = di.matrix.tx / 20.0;
            child->y = di.matrix.ty / 20.0;
            // 矩阵 [sx r0; r1 sy] → scaleX/scaleY/rotation（Matrix::decompose 统一定义）
            double cxs = di.matrix.sx, cys = di.matrix.sy;
            di.matrix.decompose(child->scaleX, child->scaleY, child->rotation);
            // 完整 2x2 线性部分：时间轴放置的矩阵一律保留原样（含镜像/错切/旋转），
            // 渲染器直接使用它；AS3 改写 scaleX/scaleY/rotation 后 hasFull 才失效。
            // 此前只保留三自由度近似，镜像矩阵（拍手动画的手掌 d910、手臂 d792）
            // 分解后与原矩阵不符 → 手掌被甩到腹部、手臂倾斜。
            child->hasFull = true;
            child->fullA = cxs;             child->fullB = di.matrix.r0;
            child->fullC = di.matrix.r1;     child->fullD = cys;
            child->alpha = di.cxform.hasMult ? di.cxform.ma : 1.0;
            // 完整 ColorTransform：rgb 乘/加项（ma 已并入 alpha，aa 罕见忽略）
            child->cxMr = di.cxform.mr; child->cxMg = di.cxform.mg; child->cxMb = di.cxform.mb;
            child->cxAr = di.cxform.ar; child->cxAg = di.cxform.ag; child->cxAb = di.cxform.ab;
            child->tlStamp = stamp;
            child->scriptTransform = false;
        }
        // 嵌套精灵：首次进入显示树时构建其第 1 帧内容
        if (!child->timelineBuilt) applyTimelineFrame(child, child->currentFrame);
        out.push_back(child);
    }
    // 依次按记录索引插入：插入本身会把后续元素右移，因此当时间轴子对象数量
    // 不变时能精确还原原顺序；数量变化时索引 clamp 到末尾（仍保持相对顺序）。
    for (const auto& cp : codePositions) {
        int idx = cp.first;
        if (idx < 0) idx = 0;
        if (idx > static_cast<int>(out.size())) idx = static_cast<int>(out.size());
        out.insert(out.begin() + idx, cp.second);
    }
    for (const auto& c : tailChildren) out.push_back(c);
    // 本帧已不存在的旧时间轴子实例：从显示树脱离（AS3 中的引用仍可继续使用）
    for (auto& kv : existing)
        if (kv.second) kv.second->parent.reset();
    if (std::getenv("SWF_TL_DBG") && d->characterId == 386) {
        static int _m = 0;
        if (_m < 2 && (frameIndex == 20 || frameIndex == 30)) {
            std::function<void(const std::shared_ptr<DisplayObject>&, int)> dumpTree =
                [&](const std::shared_ptr<DisplayObject>& c, int lv) {
                    if (!c || lv > 6) return;
                    std::fprintf(stderr, "%*s cid=%-5d depth=%-4d a=%.2f kids=%zu cf=%-3d built=%d vis=%d clip=%u x=%.0f y=%.0f sx=%.2f sy=%.2f\n",
                                 lv * 2, "", c->characterId, c->depth, c->alpha,
                                 c->children.size(), c->currentFrame, (int)c->timelineBuilt,
                                 (int)c->visible, c->clipDepth, c->x, c->y, c->scaleX, c->scaleY);
                    for (auto& k : c->children) dumpTree(k, lv + 1);
                };
            for (auto& c : out) {
                if (c->depth == 9) {
                    std::fprintf(stderr, "[tree] f=%d depth9:\n", frameIndex);
                    dumpTree(c, 0);
                }
            }
            ++_m;
        }
    }
    d->children.swap(out);
    d->timelineBuilt = true;

}

// gotoAndStop 语义：先改播放头，再按目标帧重建放置列表。
void Vm::setClipFrame(const std::shared_ptr<DisplayObject>& d, int frameIndex) {
    if (!d) return;
    d->currentFrame = frameIndex;
    applyTimelineFrame(d, frameIndex);
}

// gotoAndStop/gotoAndPlay 的帧参数：字符串先按帧标签，再按数字；数字为 AS3 的 1 基帧号。
int Vm::resolveFrameIndex(const std::shared_ptr<DisplayObject>& d, const Value& v) const {
    if (!d) return 0;
    int total = 0;
    if (d->characterId == 0) {
        total = static_cast<int>(movie_.frames.size());
    } else {
        auto it = movie_.characters.find(d->characterId);
        if (it != movie_.characters.end() && it->second &&
            it->second->kind == Character::Kind::Sprite)
            total = static_cast<int>(it->second->spriteFrames.size());
    }
    // 文档类实例底层是某个 sprite 定义（characterId != 0），但它的时间轴就是主
    // SWF 时间轴，帧标签应优先从主时间轴解析；找不到再回退到自身 sprite 标签。
    // 否则 gotoAndPlay("startFrame") 等会在文档类上失败，游戏主流程无法前进。
    auto resolveLabel = [&](const std::string& name) -> int {
        auto m = movie_.frameLabels.find(name);
        if (m != movie_.frameLabels.end()) return m->second - 1;
        if (d->characterId != 0) {
            auto ci = movie_.characters.find(d->characterId);
            if (ci != movie_.characters.end() && ci->second &&
                ci->second->kind == Character::Kind::Sprite) {
                auto s = ci->second->frameLabels.find(name);
                if (s != ci->second->frameLabels.end()) return s->second - 1;
            }
        }
        return -1;
    };
    if (v.kind == VKind::String) {
        int r = resolveLabel(v.s);
        if (r >= 0) {
            if (total > 0 && r >= total) r = total - 1;
            return r;
        }
        char* endp = nullptr;
        long n = std::strtol(v.s.c_str(), &endp, 10);
        if (endp == v.s.c_str()) return total > 0 ? 0 : 0;
        int idx = static_cast<int>(n) - 1;
        if (idx < 0) idx = 0;
        if (total > 0 && idx >= total) idx = total - 1;
        return idx;
    }
    int idx = v.toInt() - 1;
    if (idx < 0) idx = 0;
    if (total > 0 && idx >= total) idx = total - 1;
    return idx;
}

void Vm::run() {
    // SWF_AS_DIS=<mi>[,<mi>...]：静态反汇编指定方法（不需要该方法被执行）。
    // traceOps 只能看到实际走过的路径；判断"某段逻辑为何没跑"必须看全量字节码，
    // 包括条件跳转后未进入的分支。支持逗号分隔的多个 methodIndex。
    if (const char* disEnv = std::getenv("SWF_AS_DIS")) {
        std::vector<uint32_t> targets;
        std::string spec(disEnv);
        for (size_t p = 0; p < spec.size();) {
            size_t q = spec.find(',', p);
            if (q == std::string::npos) q = spec.size();
            if (q > p) {
                std::string tok = spec.substr(p, q - p);
                bool numeric = !tok.empty() &&
                    tok.find_first_not_of("0123456789") == std::string::npos;
                if (numeric) {
                    targets.push_back(static_cast<uint32_t>(std::atoi(tok.c_str())));
                } else {
                    // 也接受 AS3 方法名（精确匹配），便于反汇编帧脚本 frameN。
                    for (size_t m = 0; m < abc_.methods.size(); ++m)
                        if (abc_.methods[m].name == tok)
                            targets.push_back(static_cast<uint32_t>(m));
                }
            }
            p = q + 1;
        }
        for (uint32_t want : targets) {
            for (const auto& body : abc_.methodBodies) {
                if (body.methodIndex != want) continue;
                std::fprintf(stderr, "[dis] method=%u code=%zu\n", want, body.code.size());
                for (size_t pc = 0; pc < body.code.size();) {
                    avm2::Instruction ins = avm2::decode(body.code.data(), body.code.size(), pc);
                    if (ins.size == 0) break;
                    const char* nm = ins.info && ins.info->valid() ? ins.info->name : "db";
                    std::string out = "[" + std::to_string(pc) + "] " + nm;
                    if (ins.info && ins.info->nameOperand != avm2::kNoOperand &&
                        ins.info->nameOperand < ins.operands.size()) {
                        uint32_t mn = static_cast<uint32_t>(ins.operands[ins.info->nameOperand]);
                        std::string lbl = (mn < abc_.multinames.size())
                            ? abc_.str(abc_.multinames[mn].name) : "?";
                        out += " [" + lbl + "]";
                    }
                    for (size_t k = 0; k < ins.operands.size(); ++k)
                        out += " " + std::to_string(ins.operands[k]);
                    // pushstring 只给字符串池索引，附上实际文本便于读
                    // getChildByName("...") / clip["..."] 一类的实例名。
                    if (std::string(nm) == "pushstring" && !ins.operands.empty()) {
                        uint32_t si = static_cast<uint32_t>(ins.operands[0]);
                        out += " str=\"" + abc_.str(si) + "\"";
                    }
                    std::fprintf(stderr, "[dis] %s\n", out.c_str());
                    pc += ins.size;
                }
            }
        }
    }
    // SWF_AS_FIND=<子串>：静态扫描所有方法体，列出引用该 multiname 的指令。
    // 用于回答"某个 AS3 方法究竟被谁调用"，不依赖运行时是否真的走到。
    if (const char* findEnv = std::getenv("SWF_AS_FIND")) {
        std::string needle(findEnv);
        for (const auto& body : abc_.methodBodies) {
            for (size_t pc = 0; pc < body.code.size();) {
                avm2::Instruction ins = avm2::decode(body.code.data(), body.code.size(), pc);
                if (ins.size == 0) break;
                if (ins.info && ins.info->nameOperand != avm2::kNoOperand &&
                    ins.info->nameOperand < ins.operands.size()) {
                    uint32_t mn = static_cast<uint32_t>(ins.operands[ins.info->nameOperand]);
                    std::string lbl = (mn < abc_.multinames.size())
                        ? abc_.str(abc_.multinames[mn].name) : "?";
                    if (lbl.find(needle) != std::string::npos)
                        std::fprintf(stderr, "[find] '%s' mi=%u pc=%zu op=%s\n",
                                     lbl.c_str(), body.methodIndex, pc,
                                     ins.info->valid() ? ins.info->name : "db");
                }
                pc += ins.size;
            }
        }
    }
    if (std::getenv("SWF_AS_DEBUG")) {
        for (size_t i = 0; i < 10 && i < abc_.methods.size(); ++i)
            std::fprintf(stderr, "[as] method[%zu] nameIdx=%u name='%s' params=%u body=%d\n", i,
                         abc_.methods[i].nameIndex, abc_.methods[i].name.c_str(),
                         abc_.methods[i].param_count, abc_.methods[i].bodyIndex);
        for (size_t i = 0; i < 5 && i < abc_.methodBodies.size(); ++i)
            std::fprintf(stderr, "[as] body[%zu] methodIndex=%u size=%zu\n", i,
                         abc_.methodBodies[i].methodIndex, abc_.methodBodies[i].code.size());
        // 全量具名放置（按 Sprite characterId 去重）：核对 getChildByName /
        // clip["instanceName"] 依赖的实例名是否真的存在于 SWF 显示列表。
        std::map<uint16_t, std::set<std::string>> namedByCid;
        for (const auto& kv : movie_.characters) {
            if (!kv.second || kv.second->kind != Character::Kind::Sprite) continue;
            for (const auto& fr : kv.second->spriteFrames)
                for (const auto& di : fr.items)
                    if (!di.name.empty()) namedByCid[kv.first].insert(di.name);
        }
        for (const auto& kv : namedByCid) {
            std::string s;
            for (const auto& n : kv.second) s += n + " ";
            std::string line = "[as] named cid=" + std::to_string(kv.first) + " [" + s + "]\n";
            std::fputs(line.c_str(), stderr);
        }
        // 关卡 stepMC 的前几帧具名清单：as3 的 frame1 脚本会访问
        // this["gensui"] 等跨帧实例，需确认它们在当前帧是否被放置。
        for (uint16_t cid : {750u, 932u, 1042u, 1108u, 1236u}) {
            auto it = movie_.characters.find(cid);
            if (it == movie_.characters.end() || !it->second ||
                it->second->kind != Character::Kind::Sprite) continue;
            const auto& sf = it->second->spriteFrames;
            for (size_t fi = 0; fi < sf.size() && fi < 3; ++fi) {
                std::string s;
                for (const auto& di : sf[fi].items)
                    if (!di.name.empty()) s += di.name + " ";
                std::string line = "[as] tl cid=" + std::to_string(cid) + " f" +
                    std::to_string(fi) + " named=[" + s + "]\n";
                std::fputs(line.c_str(), stderr);
            }
        }
        for (const auto& kv : movie_.symbolClasses)
            if (kv.first.find("ProgressBar") != std::string::npos)
                std::fprintf(stderr, "[as] symbolClass cid=%u cls=%s\n",
                             static_cast<unsigned>(kv.second), kv.first.c_str());
        // 关卡首帧放置明细：便于把具名实例映射到舞台坐标并复现拖拽。
        for (uint16_t cid : {750u, 932u, 1042u}) {
            auto it = movie_.characters.find(cid);
            if (it == movie_.characters.end() || !it->second ||
                it->second->kind != Character::Kind::Sprite ||
                it->second->spriteFrames.empty()) continue;
            for (const auto& di : it->second->spriteFrames[0].items)
                std::fprintf(stderr,
                    "[as] item cid=%u f0 name='%s' child=%u depth=%u x=%.0f y=%.0f\n",
                    static_cast<unsigned>(cid), di.name.c_str(),
                    static_cast<unsigned>(di.characterId),
                    static_cast<unsigned>(di.depth), di.matrix.tx / 20.0,
                    di.matrix.ty / 20.0);
        }
    }
    globals_ = newObject(ObjKind::Generic, "$global");
    registerNativeClasses();
    registerFlashApi();

    // 执行各 script 的 init（AS3 顶层代码）
    for (const auto& scr : abc_.scripts) {
        if (scr.init >= abc_.methods.size()) continue;
        int bi = abc_.methods[scr.init].bodyIndex;
        if (bi < 0 || bi >= static_cast<int>(abc_.methodBodies.size())) continue;
        execScript(abc_.methodBodies[bi], globals_);
    }
    instantiateDocumentClasses();
    reportFvmUnknownOps("run");
}

void Vm::ensureFirstFrameBuilt(const std::shared_ptr<DisplayObject>& d) {
    if (d && !d->timelineBuilt) applyTimelineFrame(d, d->currentFrame);
}

// 推进一个显示对象及其子对象的时间轴（动画驱动）。
void Vm::advanceTimeline(const std::shared_ptr<DisplayObject>& d) {
    if (!d) return;
    // 任何指向 DefineSprite 且处于播放态的显示对象都按帧循环推进。
    // Flash 语义上"可播放的精灵"由"characterId 指向 DefineSprite"决定，
    // 与运行时包装对象的 ObjKind 无关；只认 MovieClip 会漏掉一部分
    // 带时间轴补间/帧脚本的精灵（它们的 currentFrame 停在 0，帧脚本不触发）。
    // 根时间轴（stage 根，characterId==0，parent==null）同样按 movie_.frames
    // 逐帧推进——这是根第 1 帧内容得以显示与等待点击的前提；
    // stop()/play() 原生已作用于根的 playing 标志。
    const bool isStageRoot = !d->parent;
    if (std::getenv("SWF_AS_DEBUG") && (isStageRoot || d->characterId == 0))
        std::fprintf(stderr, "[as] adv cls=%s cid=%d parent=%s playing=%d frame=%d lastScript=%d\n",
                     d->name.c_str(), d->characterId, d->parent ? "Y" : "N",
                     (int)d->playing, d->currentFrame, d->lastScriptFrame);
    if (d->playing && (d->characterId || isStageRoot)) {
        const std::vector<Frame>* frames = nullptr;
        if (d->characterId) {
            auto it = movie_.characters.find(d->characterId);
            if (it != movie_.characters.end() && it->second &&
                it->second->kind == Character::Kind::Sprite)
                frames = &it->second->spriteFrames;
            // 按钮节点也要有播放头：Flash 里按钮状态中可以嵌套 MovieClip（swf2.swf：
            // 元件3_24→Button198→194→193→177/180 的 "p5" 扫光精灵，106/117 帧逐帧动画），
            // 静态递归渲染时以本节点 currentFrame 作时钟；不推进则内嵌剪辑永远画第 0 帧。
            // 按钮自身没有帧内容，时钟仅需单调增长并在回绕处避免 0（渲染按 >0 取用）。
            else if (it != movie_.characters.end() && it->second &&
                     it->second->kind == Character::Kind::Button) {
                ++d->currentFrame;
                if (d->currentFrame >= 65535) d->currentFrame = 1;
            }
        } else if (isStageRoot) {
            frames = &movie_.frames;
        }
        if (frames) {
            int total = static_cast<int>(frames->size());
            if (total > 0) {
                // 新实例先停留在首帧：让 addFrameScript(0, ...) 有机会执行
                // （否则创建当帧就被推进到第 2 帧，首帧脚本永远不触发）。
                // FIX-2026-017：仅对注册了第 0 帧脚本的对象保持首帧。此前所有
                // 新建精灵一律停首帧一拍，而 lastScriptFrame 只有执行过帧脚本
                // 才 >=0，导致**无任何帧脚本的纯补间动画精灵**（转场 loading 屏的
                // 泡泡/白云/水瓶 cid770/767/552 等）lastScriptFrame 永远为 -1，
                // 被永久锁死在第 0 帧，动画整体冻结。
                // FIX-2026-024（已回退）：曾试过默认关闭持有以让加载转盘转动，
                // 但这会**跳过所有第 0 帧脚本**——大量本应停在首帧的剪辑（其
                // addFrameScript(0,..) 调用 stop()）全部失控播放（用户反馈
                // "很多都没有 stop"）。首帧持有是正确的 AS3 语义，必须保留。
                // 加载转盘的旋转应走脚本驱动路径（enterFrame/_rotation），
                // 见 FIX-2026-025。
                // 根时间轴（cid==0）同样必须首帧持有：主时间轴第 1 帧上的子剪辑
                // （如 preloader）注册的 addFrameScript(0,..) 中含 stop()/parent.stop()，
                // 若根在第一次 tick 就推进到第 2 帧，这些首帧脚本永远不执行、首页被跳过。
                // 持有只持续一拍：runFrameScripts 随后把 lastScriptFrame 置 0，下一 tick
                // 条件失效；若脚本调用了 parent.stop()，根的 playing 已为 false 不再推进。
                const bool holdFirst =
                    (isStageRoot && d->currentFrame == 0 && d->lastScriptFrame < 0) ||
                    (d->currentFrame == 0 && d->lastScriptFrame < 0 &&
                     d->characterId && d->frameScripts.count(0));
                if (holdFirst) {
                    // 保持第 0 帧，脚本由本帧稍后的 runFrameScripts 执行。
                    // 但首帧的放置列表必须先建好：Flash 的帧脚本是"帧内容就位后"
                    // 才执行的，组件参数初始化代码（如 swf3 按钮里的
                    // __id29_.text = "{START}"）依赖同帧的具名子实例；若此时
                    // timelineBuilt 仍为 false，getlex __idNN_ 全是 undefined，
                    // 标题页标签就永远停在 LocalizedTextField 的默认值上。
                    if (!d->timelineBuilt) applyTimelineFrame(d, d->currentFrame);
                } else {
                    ++d->currentFrame;
                    if (d->currentFrame >= total) d->currentFrame = 0;   // 循环播放
                    applyTimelineFrame(d, d->currentFrame);              // 进入新帧：重建放置列表
                }
            }
        }
    }
    // 快照后再递归：推进子剪辑时可能执行 AS3 构造器/事件（addChild 会修改
    // 父级 children 向量），直接遍历原向量会在 realloc 后拿到悬空引用。
    auto kids = d->children;
    for (auto& c : kids) advanceTimeline(c);
}

// 进入新帧时执行该显示对象注册的 frame script（addFrameScript）。
void Vm::runFrameScripts(const std::shared_ptr<DisplayObject>& d) {
    if (!d) return;
    if (d->currentFrame != d->lastScriptFrame) {
        d->lastScriptFrame = d->currentFrame;
        auto it = d->frameScripts.find(d->currentFrame);
        if (it != d->frameScripts.end() && it->second.kind == VKind::Object && it->second.obj) {
            if (std::getenv("SWF_AS_DEBUG")) {
                std::string ownerCls = "-";
                if (auto ow = d->owner.lock()) ownerCls = ow->className;
                std::fprintf(stderr, "[as] runFrameScript frame=%d obj=%s owner=%s dispName=%s\n",
                             d->currentFrame, it->second.obj->className.c_str(),
                             ownerCls.c_str(), d->name.c_str());
            }
            const char* flt = std::getenv("SWF_AS_OPS");
            const bool mine = flt && it->second.obj->className.find(flt) != std::string::npos;
            if (mine) g_traceOpsActive = true;
            invokeValue(it->second, {}, d->owner.lock());
            if (mine) g_traceOpsActive = false;
        }
    }
    for (auto& c : d->children) runFrameScripts(c);
}

// 向所有注册了该类型监听器的对象派发事件（以注册者自身作为回调 this）。
// SWF_STATE_DBG 下累计各事件类型的 dispatchToAll 耗时（含全表快照 + 监听器查找
// + 回调执行），tick() 的 [state] 探针每 N 帧读取并清零，用于归因每帧成本。
static std::map<std::string, double> g_dispatchMs_;
// tick() 各子阶段的累计耗时（loaderEvents/timers/timerObjects/timeline/
// frameScripts/drag/tweens/report 等），同样由 [state] 探针读取并清零。
static std::map<std::string, double> g_phaseMs_;
// SWF_STATE_DBG 下按方法索引累计执行的 opcode 数，[state] 探针每 N 帧打印 Top12
// 并清零——用于定位"单个 enterFrame 回调为何每帧 ~11ms"：看哪些方法体在烧 CPU。
static std::map<uint32_t, std::uint64_t> g_opsByMi_;
static std::uint64_t g_opsTotal_ = 0;

void Vm::dispatchToAll(const std::string& type) {
    double dT0 = 0;
    const bool dt = std::getenv("SWF_STATE_DBG") != nullptr;
    if (dt) dT0 = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto ev = std::make_shared<Object>();
    ev->kind = ObjKind::Event;
    ev->className = "Event";
    ev->props["type"] = Value::str(type);

    // 快照对象表，避免回调中新增/删除对象导致迭代器失效
    std::vector<std::shared_ptr<Object>> snap = objects_;
    const bool dbg = std::getenv("SWF_AS_DEBUG") != nullptr;
    if (dbg) {
        std::size_t nl = 0;
        for (auto& o : snap) if (o && o->listeners.count(type)) ++nl;
        std::fprintf(stderr, "[as] dispatch %s objects=%zu listeners=%zu", type.c_str(), snap.size(), nl);
        for (auto& o : snap)
            if (o && o->listeners.count(type)) {
                std::fprintf(stderr, " [%s fn:", o->className.c_str());
                for (auto& lv : o->listeners[type])
                    std::fprintf(stderr, " %s", (lv.obj ? lv.obj->className.c_str() : "-"));
                std::fprintf(stderr, "]");
            }
        std::fprintf(stderr, "\n");
    }
    for (auto& obj : snap) {
        if (!obj) continue;
        auto lit = obj->listeners.find(type);
        if (lit == obj->listeners.end()) continue;
        std::vector<Value> ls = lit->second;          // 监听器快照
        // Flash 语义：监听者自身即事件目标（onE 等用 e.currentTarget.mouseX 取坐标）
        ev->props["target"] = Value::object(obj);
        ev->props["currentTarget"] = Value::object(obj);
        for (auto& lv : ls) {
            // SWF_AS_OPS 事件派发版钩子：监听闭包类名匹配时打开 opcode 轨迹
            //（帧脚本路径在 runFrameScripts 已有同类钩子；事件监听器如 progreso
            // 是普通闭包，方法名为空，只能按闭包类名匹配）。
            const char* flt = std::getenv("SWF_AS_OPS");
            const bool mine = flt && lv.obj && lv.obj->className.find(flt) != std::string::npos;
            if (mine) g_traceOpsActive = true;
            invokeListener(lv, {Value::object(ev)}, obj, type.c_str());
            if (mine) g_traceOpsActive = false;
        }
    }
    if (dt) {
        double dNow = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        g_dispatchMs_[type] += (dNow - dT0) * 1000.0;
    }
}

// TweenLite/TweenMax 补间：按同一虚拟时钟插值目标属性；到达终点后触发
// onComplete。回调中可能再创建补间，所以先把完成项摘出再统一派发。
void Vm::advanceTweens() {
    if (tweens_.empty()) return;
    std::vector<Value> callbacks;
    std::vector<std::vector<Value>> callbackArgs;
    std::vector<TweenTask> pending;
    for (auto& t : tweens_) {
        const double elapsed = timerNowMs_ - t.startMs - t.delayMs;
        if (elapsed < 0.0) { pending.push_back(t); continue; }   // delay 未到
        const bool done = t.durationMs <= 0.0 || elapsed >= t.durationMs;
        const double k = done ? 1.0 : elapsed / t.durationMs;
        // ease 生效：GreenSock 的 EaseBase 用 getRatio(p)；直接传函数时按
        // TweenLite 的 (p, time, begin, change, duration) 约定调用。取不到有效
        // 数值就退回线性，避免一个坏 ease 把整条补间变成静止。
        // 末帧不应用 ease：合法 ease 满足 f(1)=1，但强制取 1.0 才能保证补间一定
        // 精确落在目标值（onComplete 之后的状态不能依赖回调方实现是否正确）。
        double ek = k;
        if (!done && t.hasEase && t.easeFn.obj) {
            auto numeric = [](const Value& v) {
                return v.kind == VKind::Number || v.kind == VKind::Int || v.kind == VKind::UInt;
            };
            Value r;
            if (t.easeFn.obj->className != "Function")
                r = callMethod(t.easeFn.obj, "getRatio", {Value::num(k)});
            if (!numeric(r))
                r = invokeValue(t.easeFn, {Value::num(k), Value::num(elapsed),
                                           Value::num(0.0), Value::num(1.0),
                                           Value::num(t.durationMs)}, nullptr);
            if (numeric(r)) ek = r.toNumber();
        }
        if (t.target) {
            for (const auto& kv : t.fromTo)
                setProperty(t.target, kv.first,
                            Value::num(kv.second.first +
                                       (kv.second.second - kv.second.first) * ek));
        }
        if (done) {
            if (t.hasComplete) {
                callbacks.push_back(t.onComplete);
                callbackArgs.push_back(t.completeParams);
            }
        } else {
            pending.push_back(t);
        }
    }
    tweens_.swap(pending);
    for (std::size_t i = 0; i < callbacks.size(); ++i)
        invokeValue(callbacks[i], callbackArgs[i], nullptr);
}

// 播放一帧：先推进所有时间轴，再派发 Flash 标准帧事件。
// 本地整片加载语义：向已创建且已有监听器的 loaderInfo 派发 init/progress/complete。
// 监听器注册时机不定（构造函数/帧脚本均可），故惰性派发：每个 loaderInfo 在
// 首次"有监听器"的 tick 补发一次完整加载事件序列；事件携带 bytesLoaded/bytesTotal。
void Vm::fireLoaderEvents() {
    if (loaderInfos_.empty()) return;
    auto evC = globals_->props.find("ProgressEvent");
    if (evC == globals_->props.end() || evC->second.kind != VKind::Object || !evC->second.obj)
        evC = globals_->props.find("Event");
    if (evC == globals_->props.end() || evC->second.kind != VKind::Object || !evC->second.obj)
        return;
    auto mkEv = [&](const char* type) -> Value {
        Value ev = constructObject(evC->second, {Value::str(type)});
        if (ev.kind == VKind::Object && ev.obj) {
            ev.obj->props["bytesLoaded"] = Value::intg(100);
            ev.obj->props["bytesTotal"] = Value::intg(100);
        }
        return ev;
    };
    std::vector<std::shared_ptr<Object>> snap = loaderInfos_;
    for (auto& info : snap) {
        if (!info || info->listeners.empty()) continue;
        auto fired = info->props.find("$loaderFired");
        if (fired != info->props.end() && fired->second.toBool()) continue;
        info->props["$loaderFired"] = Value::boolean(true);
        if (std::getenv("SWF_AS_DEBUG"))
            std::fprintf(stderr, "[as] loader events -> %s (listeners=%zu)\n",
                         info->className.c_str(), info->listeners.size());
        callMethod(info, "dispatchEvent", {mkEv("init")});
        callMethod(info, "dispatchEvent", {mkEv("progress")});
        callMethod(info, "dispatchEvent", {mkEv("complete")});
    }
}

// 舞台归属事件：ADDED_TO_STAGE / REMOVED_FROM_STAGE。
// 此前的实现只有 Event.ADDED_TO_STAGE 常量，从不派发这两个事件；而 preloader
// （如 lib.Loading 把初始化挂在 addedToStage 上）注册了监听却永远收不到，
// 整个加载流程停在 0%。这里按"每帧对比舞台可达性"惰性派发：对象进入舞台树后
// 补发 addedToStage，离开后补发 removedFromStage。惰性派发同时覆盖"构造函数里
// 先注册监听、稍后才被挂到显示列表"的真实时序。
void Vm::fireStageEvents() {
    auto evC = globals_->props.find("Event");
    if (evC == globals_->props.end() || evC->second.kind != VKind::Object || !evC->second.obj)
        return;
    // 舞台根自身不派发 addedToStage（Flash 语义），故只从根的子树开始收集。
    std::unordered_set<const DisplayObject*> onStage;
    std::vector<std::shared_ptr<DisplayObject>> stack;
    for (auto& root : stage) {
        if (!root) continue;
        for (auto& c : root->children)
            if (c) stack.push_back(c);
    }
    while (!stack.empty()) {
        auto d = stack.back();
        stack.pop_back();
        if (!d || !onStage.insert(d.get()).second) continue;
        for (auto& c : d->children)
            if (c) stack.push_back(c);
    }
    const bool dbg = std::getenv("SWF_AS_DEBUG") != nullptr;
    std::vector<std::shared_ptr<Object>> snap = objects_;
    for (auto& o : snap) {
        if (!o || !o->display) continue;
        auto f = o->props.find("$onStage");
        const bool was = f != o->props.end() && f->second.toBool();
        const bool is = onStage.count(o->display.get()) != 0;
        if (was == is) continue;
        o->props["$onStage"] = Value::boolean(is);
        const char* type = is ? "addedToStage" : "removedFromStage";
        auto lit = o->listeners.find(type);
        if (lit == o->listeners.end() || lit->second.empty()) continue;
        if (dbg)
            std::fprintf(stderr, "[evt] %s -> %s (listeners=%zu)\n",
                         type, o->className.c_str(), lit->second.size());
        callMethod(o, "dispatchEvent",
                   {constructObject(evC->second, {Value::str(type)})});
    }
}

void Vm::tick() {
    const bool dbg = std::getenv("SWF_AS_DEBUG") != nullptr;
    if (dbg) std::fprintf(stderr, "[as] tick begin stage=%zu objects=%zu\n", stage.size(), objects_.size());
    // SWF_STATE_DBG 下对 tick() 的每个子阶段累计计时，由 [state] 探针每 N 帧读取清零，
    // 用于定位"反复 hover 后持续变慢"中每帧成本（事件派发已实测 <0.05ms，故重点
    // 看 timeline/frameScripts/timers/tweens 等非派发阶段）。
    const bool tphase = std::getenv("SWF_STATE_DBG") != nullptr;
    auto nowMs = []() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() * 1000.0;
    };
    double phT = nowMs();
    auto phAccum = [this, tphase, nowMs](const char* name, double start) {
        if (tphase) g_phaseMs_[name] += nowMs() - start;
    };
    fireLoaderEvents();
    phAccum("loader", phT); phT = nowMs();
    // 定时器：虚拟时间按舞台帧率推进；到期的回调在帧事件前执行（Flash 语义近似）。
    timerNowMs_ += 1000.0 / (movie_.frameRate > 0 ? movie_.frameRate : 12.0);
    std::vector<int> dueIds;
    for (auto& t : timers_)
        if (t.dueMs <= timerNowMs_) dueIds.push_back(t.id);
    for (int id : dueIds) {
        auto it = std::find_if(timers_.begin(), timers_.end(),
                               [id](const TimerTask& t) { return t.id == id; });
        if (it == timers_.end()) continue;      // 已被回调清掉
        TimerTask t = *it;                       // 拷贝：回调中可能增删 timers_
        if (t.intervalMs > 0) it->dueMs = timerNowMs_ + t.intervalMs;
        else timers_.erase(it);
        if (dbg) std::fprintf(stderr, "[as] timer fire id=%d\n", t.id);
        invokeValue(t.fn, t.args, nullptr);
    }
    phAccum("timers", phT); phT = nowMs();
    // flash.utils.Timer：到期的 Timer 只向自身注册的监听器派发，
    // 不能走 dispatchToAll（那会唤醒所有对象上的同名监听器）。
    {
        std::vector<std::weak_ptr<Object>> snap;
        snap.reserve(timerObjects_.size());
        for (const auto& t : timerObjects_) snap.push_back(t.obj);
        auto fire = [this](const std::shared_ptr<Object>& to, const char* type) {
            auto ev = newObject(ObjKind::Event, "TimerEvent");
            ev->props["type"] = Value::str(type);
            ev->props["target"] = Value::object(to);
            ev->props["currentTarget"] = Value::object(to);
            auto lit = to->listeners.find(type);
            if (lit == to->listeners.end()) return;
            const std::vector<Value> ls = lit->second;
            for (const auto& lv : ls) invokeListener(lv, {Value::object(ev)}, to, type);
        };
        for (const auto& wp : snap) {
            auto to = wp.lock();
            if (!to) continue;
            TimerObjectTask* t = nullptr;
            for (auto& q : timerObjects_) {
                auto o = q.obj.lock();
                if (o && o.get() == to.get()) { t = &q; break; }
            }
            if (!t || !t->running || t->dueMs > timerNowMs_) continue;
            if (std::getenv("SWF_EVT_DBG"))
                std::fprintf(stderr, "[evt] TIMER fire to=%s count=%d rep=%d delay=%f dueMs=%f now=%f\n",
                             to->className.c_str(), t->currentCount + 1, t->repeatCount,
                             t->delayMs, t->dueMs, timerNowMs_);
            ++t->currentCount;
            const int cnt = t->currentCount;
            const int rep = t->repeatCount;
            const double delay = t->delayMs > 0 ? t->delayMs : 1.0;
            const bool complete = rep > 0 && cnt >= rep;
            if (complete) t->running = false;
            else {
                t->dueMs += delay;
                if (t->dueMs <= timerNowMs_) t->dueMs = timerNowMs_ + delay;
            }
            fire(to, "timer");          // 回调可能增删 timerObjects_，此后不再使用 t
            if (complete) fire(to, "timerComplete");
        }
    }
    phAccum("timerObjs", phT); phT = nowMs();
    // 快照 stage：推进过程中 AS3 的 addChild 会 push_back 到 stage，
    // realloc 会让原引用失效（曾在 applyTimelineFrame 里读到已释放的 shared_ptr）。
    auto roots = stage;
    for (auto& d : roots) advanceTimeline(d);
    phAccum("timeline", phT); phT = nowMs();
    for (auto& d : stage) runFrameScripts(d);
    phAccum("frameScripts", phT); phT = nowMs();
    // 显示树结构已就位（时间轴 + 帧脚本），补发舞台归属事件。
    fireStageEvents();
    phAccum("stageEvents", phT); phT = nowMs();
    // 拖动位置的应用时机必须是时间轴更新之后：applyTimelineFrame 每帧会把子实例的
    // x/y 重置回时间轴矩阵值，若拖动位置只在鼠标事件时更新，播放中的被拖对象会
    // 逐帧在“时间轴位置”和“鼠标位置”之间来回跳（表现为乱晃）。
    updateDragPosition();
    phAccum("drag", phT); phT = nowMs();
    // 补间属性必须在 enterFrame 监听器之前就位（Flash 的 TweenLite 也基于帧事件）。
    advanceTweens();
    phAccum("tweens", phT); phT = nowMs();
    if (dbg) std::fprintf(stderr, "[as] advanceTimeline done\n");
    dispatchToAll("enterFrame");
    phAccum("dispatch", phT); phT = nowMs();
    if (dbg) std::fprintf(stderr, "[as] enterFrame done\n");
    dispatchToAll("frameConstructed");
    if (dbg) std::fprintf(stderr, "[as] frameConstructed done\n");
    dispatchToAll("exitFrame");
    if (dbg) std::fprintf(stderr, "[as] exitFrame done\n");
    reportFvmUnknownOps("tick");
    phAccum("report", phT);
    // SWF_STATE_DBG=N：每 N 个 tick 打印运行时状态规模（tween/timer/显示树节点），
    // 用于复现"反复 hover 后持续变慢"——定位每帧成本随活动累积增长的来源。
    if (const char* sd = std::getenv("SWF_STATE_DBG")) {
        const int every = std::atoi(sd);
        if (every > 0) {
            static thread_local std::uint64_t s_tickNo = 0;
            if (++s_tickNo % every == 0) {
                std::size_t nodes = 0;
                std::function<void(const std::shared_ptr<DisplayObject>&)> countNodes =
                    [&](const std::shared_ptr<DisplayObject>& n) {
                        if (!n) return;
                        ++nodes;
                        for (const auto& c : n->children) countNodes(c);
                    };
                for (const auto& r : stage) countNodes(r);
                if (!movie_.runtimeStage.empty())
                    for (const auto& r : movie_.runtimeStage) countNodes(r);
                std::size_t listeners = 0;
                // 按事件类型细分监听器数量：区分「每帧派发的事件类型」上挂的
                // 监听器是否随 hover 累积（enterFrame/exitFrame/mouseMove 等）。
                std::map<std::string, std::size_t> byType;
                for (const auto& o : objects_)
                    if (o) for (const auto& kv : o->listeners) {
                        if (kv.first.rfind('$', 0) == 0) continue;   // 跳过 $cap:/$prio: 合成键
                        listeners += kv.second.size();
                        byType[kv.first] += kv.second.size();
                    }
                // 累计每种事件类型的 dispatchToAll 耗时（由 dispatchToAll 内累加，
                // SWF_STATE_DBG 打开时）与 tick() 各子阶段耗时（由 tick() 内累加）。
                // 均为「自上次打印以来」的累计（本配置下 = 20 个 tick 的总和，ms）。
                std::map<std::string, double> dispMs;
                for (auto& kv : g_dispatchMs_) dispMs[kv.first] = kv.second;
                g_dispatchMs_.clear();
                std::map<std::string, double> phMs;
                for (auto& kv : g_phaseMs_) phMs[kv.first] = kv.second;
                g_phaseMs_.clear();
                std::fprintf(stderr, "[state] tick=%llu tweens=%zu timers=%zu timerObjs=%zu "
                                     "nodes=%zu objs=%zu listeners=%zu",
                             (unsigned long long)s_tickNo, tweens_.size(), timers_.size(),
                             timerObjects_.size(), nodes, objects_.size(), listeners);
                for (auto& kv : byType)
                    if (kv.second > 0)
                        std::fprintf(stderr, " %s=%zu", kv.first.c_str(), kv.second);
                double totDisp = 0;
                for (auto& kv : dispMs) {
                    std::fprintf(stderr, " [disp %s=%.2fms]", kv.first.c_str(), kv.second);
                    totDisp += kv.second;
                }
                std::fprintf(stderr, " dispTotal=%.2fms", totDisp);
                double totPh = 0;
                for (auto& kv : phMs) {
                    std::fprintf(stderr, " [%s=%.2fms]", kv.first.c_str(), kv.second);
                    totPh += kv.second;
                }
                std::fprintf(stderr, " phaseTotal=%.2fms", totPh);
                // opcode 归因：自上次打印以来（=20 tick）按方法索引累计的指令数 Top12
                if (!g_opsByMi_.empty()) {
                    std::vector<std::pair<std::uint32_t, std::uint64_t>> top(g_opsByMi_.begin(), g_opsByMi_.end());
                    std::sort(top.begin(), top.end(),
                              [](const std::pair<std::uint32_t, std::uint64_t>& a,
                                 const std::pair<std::uint32_t, std::uint64_t>& b) {
                                  return a.second > b.second; });
                    std::fprintf(stderr, " opsTotal=%llu", (unsigned long long)g_opsTotal_);
                    for (std::size_t i = 0; i < top.size() && i < 12; ++i) {
                        std::string nm;
                        if (top[i].first < abc_.methods.size())
                            nm = abc_.methods[top[i].first].name;
                        std::fprintf(stderr, " mi=%u(%s)=%llu", top[i].first, nm.c_str(),
                                     (unsigned long long)top[i].second);
                    }
                    g_opsByMi_.clear();
                    g_opsTotal_ = 0;
                }
                std::fprintf(stderr, "\n");
            }
        }
    }
}

// ---------- 鼠标输入与事件派发 ----------
// 显示对象局部 twips -> 舞台像素的世界变换（与 Render.cpp 的 renderDisplayObject 一致）。
static Matrix displayWorldMatrix(const std::shared_ptr<DisplayObject>& d, const Movie& movie) {
    std::vector<const DisplayObject*> chain;
    for (auto c = d; c; c = c->parent) chain.push_back(c.get());
    Matrix world;
    world.sx = 1.0f / 20.0f; world.sy = 1.0f / 20.0f;
    world.tx = -movie.frameSize.x0 / 20.0f;
    world.ty = -movie.frameSize.y0 / 20.0f;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const DisplayObject& o = **it;
        Matrix lt;
        if (o.hasFull) {
            lt.sx = static_cast<float>(o.fullA);
            lt.r0 = static_cast<float>(o.fullB);
            lt.r1 = static_cast<float>(o.fullC);
            lt.sy = static_cast<float>(o.fullD);
        } else {
            double rad = o.rotation * 3.141592653589793 / 180.0;
            double ca = std::cos(rad), sa = std::sin(rad);
            lt.sx = static_cast<float>(o.scaleX * ca);
            lt.r0 = static_cast<float>(-o.scaleX * sa);
            lt.r1 = static_cast<float>(o.scaleY * sa);
            lt.sy = static_cast<float>(o.scaleY * ca);
        }
        lt.tx = static_cast<float>(o.x * 20.0);
        lt.ty = static_cast<float>(o.y * 20.0);
        world = world.post(lt);
    }
    return world;
}

// AS3 的 width/height：对象自身坐标系（像素）下内容的包围盒。
// Flash 中这两个值在对象刚构造、尚未渲染时就已可用，所以这里先按需展开时间轴帧
// （与 getChildByName 一致），再累计形状/按钮的包围盒；不含对象自身的 scale/rotation
// （Flash 语义：width/height 是未缩放尺寸）。
void Vm::displayLocalBounds(const std::shared_ptr<DisplayObject>& root, double& outW, double& outH) {
    outW = outH = 0.0;
    if (!root) return;
    bool any = false;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    auto addRect = [&](const RectB& b, const Matrix& mm) {
        const float cxs[4] = {static_cast<float>(b.x0), static_cast<float>(b.x1),
                              static_cast<float>(b.x1), static_cast<float>(b.x0)};
        const float cys[4] = {static_cast<float>(b.y0), static_cast<float>(b.y0),
                              static_cast<float>(b.y1), static_cast<float>(b.y1)};
        for (int k = 0; k < 4; ++k) {
            float px = 0, py = 0;
            mm.apply(cxs[k], cys[k], px, py);
            if (!any) { x0 = x1 = px; y0 = y1 = py; any = true; }
            else {
                x0 = std::min(x0, px); y0 = std::min(y0, py);
                x1 = std::max(x1, px); y1 = std::max(y1, py);
            }
        }
    };
    std::function<void(const std::shared_ptr<DisplayObject>&, const Matrix&)> walk =
        [&](const std::shared_ptr<DisplayObject>& d, const Matrix& m) {
        if (!d) return;
        if (d->characterId) {
            auto it = movie_.characters.find(d->characterId);
            if (it != movie_.characters.end() && it->second) {
                const auto& ch = *it->second;
                if (ch.shape) addRect(ch.shape->bounds, m);
                else if (ch.kind == Character::Kind::Button && ch.button) {
                    const auto& bucket = !ch.button->hit.empty() ? ch.button->hit : ch.button->up;
                    for (const auto& sub : bucket)
                        if (sub.character && sub.character->shape)
                            addRect(sub.character->shape->bounds, m.post(sub.matrix));
                }
            }
        }
        for (auto& c : d->children) {
            if (!c) continue;
            if (c->characterId && !c->timelineBuilt) applyTimelineFrame(c, c->currentFrame);
            Matrix lt;
            if (c->hasFull) {
                lt.sx = static_cast<float>(c->fullA);
                lt.r0 = static_cast<float>(c->fullB);
                lt.r1 = static_cast<float>(c->fullC);
                lt.sy = static_cast<float>(c->fullD);
            } else {
                double rad = c->rotation * 3.141592653589793 / 180.0;
                double ca = std::cos(rad), sa = std::sin(rad);
                lt.sx = static_cast<float>(c->scaleX * ca);
                lt.r0 = static_cast<float>(-c->scaleX * sa);
                lt.r1 = static_cast<float>(c->scaleY * sa);
                lt.sy = static_cast<float>(c->scaleY * ca);
            }
            lt.tx = static_cast<float>(c->x * 20.0);
            lt.ty = static_cast<float>(c->y * 20.0);
            walk(c, m.post(lt));
        }
    };
    if (root->characterId && !root->timelineBuilt) applyTimelineFrame(root, root->currentFrame);
    Matrix ident;
    walk(root, ident);
    if (!any) return;
    outW = (x1 - x0) / 20.0;
    outH = (y1 - y0) / 20.0;
}

// 舞台像素点 -> 对象局部像素坐标（AS3 mouseX/mouseY、MouseEvent.localX 语义）。
static bool displayLocalPoint(const std::shared_ptr<DisplayObject>& d, const Movie& movie,
                              double sx, double sy, double& lx, double& ly) {
    if (!d) return false;
    Matrix inv;
    if (!displayWorldMatrix(d, movie).invert(inv)) return false;
    float ox = 0, oy = 0;
    inv.apply(static_cast<float>(sx), static_cast<float>(sy), ox, oy);
    lx = ox / 20.0;   // 局部 twips -> 局部像素
    ly = oy / 20.0;
    return true;
}

// 显示对象对应的 AS3 对象：优先时间轴/代码创建的实例；根为 Stage；其余动态包装。
std::shared_ptr<Object> Vm::objectForDisplay(const std::shared_ptr<DisplayObject>& d) {
    if (!d) return nullptr;
    if (auto ow = d->owner.lock()) return ow;
    if (!d->parent) {
        auto& cache = stageCache_[d.get()];
        if (!cache) {
            cache = newObject(ObjKind::Stage, "Stage");
            cache->display = d;
            d->owner = cache;
            auto g = globals_->props.find("Stage");
            if (g != globals_->props.end() && g->second.kind == VKind::Object && g->second.obj)
                cache->cls = g->second.obj->classDef;
        }
        return cache;
    }
    auto o = newObject(d->kind == ObjKind::DisplayObject ? ObjKind::MovieClip : d->kind, "DisplayObject");
    o->display = d;
    d->owner = o;
    return o;
}

// 临时诊断（SWF_AS_DUMP_TREE）：打印运行时显示树（含舞台世界坐标，便于定位点击点）。
static void dumpDisplayTree(const std::shared_ptr<DisplayObject>& d, int level, const Movie& movie) {
    if (!d) return;
    Matrix w = displayWorldMatrix(d, movie);   // 已是设备像素
    std::string ownerCls = "-";
    if (auto ow = d->owner.lock()) ownerCls = ow->className;
    std::printf("[tree] lvl=%d name=%s cid=%u depth=%d kids=%zu f=%d built=%d vis=%d a=%.2f clip=%u "
                "xy=(%.1f,%.1f) world=(%.1f,%.1f) scale=(%.2f,%.2f) rot=%.1f cls=%s\n",
                level, d->name.c_str(), static_cast<unsigned>(d->characterId), d->depth,
                d->children.size(), d->currentFrame, static_cast<int>(d->timelineBuilt),
                static_cast<int>(d->visible), d->alpha, d->clipDepth,
                d->x, d->y, w.tx, w.ty, d->scaleX, d->scaleY, d->rotation, ownerCls.c_str());
    if (d->characterId) {
        auto it = movie.characters.find(d->characterId);
        if (it != movie.characters.end() && it->second && it->second->shape) {
            const RectB& b = it->second->shape->bounds;
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            const float cxs[4] = {static_cast<float>(b.x0), static_cast<float>(b.x1),
                                  static_cast<float>(b.x1), static_cast<float>(b.x0)};
            const float cys[4] = {static_cast<float>(b.y0), static_cast<float>(b.y0),
                                  static_cast<float>(b.y1), static_cast<float>(b.y1)};
            for (int k = 0; k < 4; ++k) {
                float px = 0, py = 0;
                w.apply(cxs[k], cys[k], px, py);
                x0 = std::min(x0, px); y0 = std::min(y0, py);
                x1 = std::max(x1, px); y1 = std::max(y1, py);
            }
            std::printf("       bounds twips=(%d,%d)-(%d,%d) dev=(%.1f,%.1f)-(%.1f,%.1f)\n",
                        b.x0, b.y0, b.x1, b.y1, x0, y0, x1, y1);
        }
        // 临时诊断：按钮命中区域在设备像素下的包围盒（用于定位 --click 坐标）
        if (it->second && it->second->kind == Character::Kind::Button && it->second->button) {
            const auto& bd = *it->second->button;
            const auto& bucket = !bd.hit.empty() ? bd.hit : bd.up;
            for (const auto& sub : bucket) {
                if (!sub.character || !sub.character->shape) continue;
                const RectB& b = sub.character->shape->bounds;
                Matrix m = w.post(sub.matrix);
                float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
                const float cxs[4] = {static_cast<float>(b.x0), static_cast<float>(b.x1),
                                      static_cast<float>(b.x1), static_cast<float>(b.x0)};
                const float cys[4] = {static_cast<float>(b.y0), static_cast<float>(b.y0),
                                      static_cast<float>(b.y1), static_cast<float>(b.y1)};
                for (int k = 0; k < 4; ++k) {
                    float px = 0, py = 0; m.apply(cxs[k], cys[k], px, py);
                    bx0 = std::min(bx0, px); by0 = std::min(by0, py);
                    bx1 = std::max(bx1, px); by1 = std::max(by1, py);
                }
                std::printf("       btnHit shape=%u dev=(%.1f,%.1f)-(%.1f,%.1f)\n",
                            static_cast<unsigned>(sub.characterId), bx0, by0, bx1, by1);
            }
        }
    }
    if (level < 8)
        for (auto& c : d->children) dumpDisplayTree(c, level + 1, movie);
}

std::vector<std::shared_ptr<DisplayObject>> Vm::hitChain(double x, double y) {
    if (std::getenv("SWF_AS_DUMP_TREE")) {
        const char* msEnv = std::getenv("SWF_AS_DUMP_MS");   // 仅在该虚拟时刻之后打印（临时诊断）
        if (!msEnv || timerNowMs_ >= std::atof(msEnv))
            for (auto& r : stage) dumpDisplayTree(r, 0, movie_);
    }
    std::vector<std::shared_ptr<DisplayObject>> chain;
    if (!hitTestRuntimeStage(movie_, stage, x, y, &chain) || chain.empty()) {
        chain.clear();
        if (!stage.empty()) chain.push_back(stage.front());   // 空白区域仍由舞台接收
    }
    return chain;
}

void Vm::dispatchMouseEvent(const std::string& type,
                            const std::vector<std::shared_ptr<DisplayObject>>& chain,
                            bool bubbles) {
    auto ev = std::make_shared<Object>();
    ev->kind = ObjKind::Event;
    ev->className = "MouseEvent";
    ev->props["type"] = Value::str(type);
    ev->props["bubbles"] = Value::boolean(bubbles);
    ev->props["cancelable"] = Value::boolean(false);
    ev->props["stageX"] = Value::num(mouseX_);
    ev->props["stageY"] = Value::num(mouseY_);
    double lx = mouseX_, ly = mouseY_;
    if (!chain.empty()) {
        displayLocalPoint(chain.back(), movie_, mouseX_, mouseY_, lx, ly);
        ev->props["target"] = Value::object(objectForDisplay(chain.back()));
    }
    ev->props["localX"] = Value::num(lx);
    ev->props["localY"] = Value::num(ly);

    // 事件目标（链尾）-> 祖先（链首）-> Stage（显示树最外层祖先）
    std::vector<std::shared_ptr<Object>> targets;
    for (int i = static_cast<int>(chain.size()) - 1; i >= 0; --i) {
        auto o = objectForDisplay(chain[static_cast<std::size_t>(i)]);
        if (o) targets.push_back(o);
    }
    if (!chain.empty()) {
        auto top = chain.front();
        while (top && top->parent) top = top->parent;
        if (top) {
            auto& st = stageCache_[top.get()];
            if (!st) {
                st = newObject(ObjKind::Stage, "Stage");
                st->display = top;
                // 只在根对象尚无 AS3 包装时接管 owner。文档类实例（MovieClip 子类）
                // 才是 Flash 的 root，事件派发若无条件覆盖会让它退化为没有
                // play/gotoAndStop 的 Stage 包装，门户 Play 按钮因此无法推进主时间轴。
                if (!top->owner.lock()) top->owner = st;
                auto g = globals_->props.find("Stage");
                if (g != globals_->props.end() && g->second.kind == VKind::Object && g->second.obj)
                    st->cls = g->second.obj->classDef;
            }
            if (std::find(targets.begin(), targets.end(), st) == targets.end()) targets.push_back(st);
        }
    }

    if (std::getenv("SWF_AS_DEBUG")) {
        std::size_t nl = 0;
        for (auto& o : targets) if (o->listeners.count(type)) ++nl;
        std::fprintf(stderr, "[mouse] %s (%.0f,%.0f) target=%s depth=%d chain=%zu listeners=%zu\n",
                     type.c_str(), mouseX_, mouseY_,
                     chain.empty() ? "-" : chain.back()->name.c_str(),
                     chain.empty() ? -1 : chain.back()->depth, targets.size(), nl);
        for (auto& d : chain)
            std::fprintf(stderr, "   chain name=%s cid=%u depth=%d\n", d->name.c_str(),
                         static_cast<unsigned>(d->characterId), d->depth);
        for (auto& o : targets) {
            std::fprintf(stderr, "   target %s keys=", o->className.c_str());
            for (auto& kv : o->listeners)
                std::fprintf(stderr, " %s(%zu)", kv.first.c_str(), kv.second.size());
            std::fprintf(stderr, "\n");
        }
    }

    // bubbles=false 时只派发目标；同时尊重脚本设置的 stopPropagation。
    auto stopped = [&](const char* n) {
        const auto p = ev->props.find(n);
        return p != ev->props.end() && p->second.toBool();
    };
    if (std::getenv("SWF_EVT_DBG") &&
        (type == "mouseOver" || type == "mouseOut" || type == "rollOver" || type == "rollOut")) {
        std::fprintf(stderr, "[evt] fire %s targets=", type.c_str());
        for (auto& tg : targets)
            std::fprintf(stderr, "%s(%s,cid=%u) ", tg->className.c_str(),
                         tg->display ? tg->display->name.c_str() : "-",
                         tg->display ? (unsigned)tg->display->characterId : 0u);
        std::fprintf(stderr, "\n");
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (stopped("$stopImmediate")) break;
        ev->props["currentTarget"] = Value::object(targets[i]);
        ev->props["eventPhase"] = Value::intg(i == 0 ? 2 : 3);
        const auto lit = targets[i]->listeners.find(type);
        if (lit != targets[i]->listeners.end()) {
            const std::vector<Value> ls = lit->second;   // 回调中可能增删监听
            for (const auto& lv : ls) {
                if (stopped("$stopImmediate")) break;
                invokeValue(lv, {Value::object(ev)}, targets[i]);
            }
        }
        if (!bubbles || stopped("$stop")) break;
    }
    ev->props["currentTarget"] = Value::nullv();
}

// 拖动中的对象跟随指针：把舞台像素坐标换算到父级局部像素后更新 x/y。
void Vm::updateDragPosition() {
    auto d = dragTarget_;
    if (!d || !d->parent) return;
    double lx = 0, ly = 0;
    if (!displayLocalPoint(d->parent, movie_, mouseX_, mouseY_, lx, ly)) return;
    d->x = lx - dragOffsetX_;
    d->y = ly - dragOffsetY_;
}

void Vm::setMousePosition(double x, double y) {
    mouseX_ = x;
    mouseY_ = y;
    updateDragPosition();
    auto chain = hitChain(x, y);
    if (chain != mouseOverChain_) {
        // 离开旧链上的按钮：恢复 Up 态
        for (auto& d : mouseOverChain_)
            if (isButtonDisplay(movie_, d) &&
                std::find(chain.begin(), chain.end(), d) == chain.end())
                d->buttonState = 0;
        // Flash 语义：鼠标进出时除 mouseOut/mouseOver 外还要派发 rollOut/rollOver。
        // roll 事件只发给指针真正离开/进入的对象（从目标向上冒泡），而不是整条命中链；
        // 否则在同一个容器内部移动（例如从下拉框移到它展开的列表项）会误触发容器的
        // rollOut，把刚打开的面板关掉。
        std::vector<std::shared_ptr<DisplayObject>> left, entered;
        for (auto& d : mouseOverChain_)
            if (std::find(chain.begin(), chain.end(), d) == chain.end()) left.push_back(d);
        for (auto& d : chain)
            if (std::find(mouseOverChain_.begin(), mouseOverChain_.end(), d) == mouseOverChain_.end())
                entered.push_back(d);
        if (!mouseOverChain_.empty()) dispatchMouseEvent("mouseOut", mouseOverChain_, true);
        if (!left.empty()) dispatchMouseEvent("rollOut", left, true);
        dispatchMouseEvent("mouseOver", chain, true);
        if (!entered.empty()) dispatchMouseEvent("rollOver", entered, true);
        mouseOverChain_ = chain;
    }
    // 命中链上的按钮：指针在按钮上为 Over，按下且仍在被按按钮内为 Down
    for (auto& d : chain) {
        if (!isButtonDisplay(movie_, d)) continue;
        d->buttonState = (mouseDown_ && mouseDownTarget_ && containsDisplay(d, mouseDownTarget_)) ? 2 : 1;
    }
    dispatchMouseEvent("mouseMove", chain, true);
}

void Vm::mouseDown(double x, double y) {
    setMousePosition(x, y);
    auto chain = hitChain(x, y);
    mouseDown_ = true;
    mouseDownTarget_ = chain.empty() ? nullptr : chain.back();
    for (auto& d : chain)
        if (isButtonDisplay(movie_, d) && containsDisplay(d, mouseDownTarget_))
            d->buttonState = 2;
    dispatchMouseEvent("mouseDown", chain, true);
}

void Vm::mouseUp(double x, double y) {
    setMousePosition(x, y);
    auto chain = hitChain(x, y);
    dispatchMouseEvent("mouseUp", chain, true);
    // Flash 语义：startDrag 是舞台级持续状态，松开鼠标不会自动结束；
    // 只有脚本调用 stopDrag()（或另一个 startDrag 接管）才停止跟随。
    if (mouseDown_) {
        auto isAncestor = [](const std::shared_ptr<DisplayObject>& a,
                             const std::shared_ptr<DisplayObject>& b) {
            for (auto c = b; c; c = c->parent)
                if (c == a) return true;
            return false;
        };
        auto up = chain.empty() ? nullptr : chain.back();
        if (std::getenv("SWF_CLICK_DBG")) {
            std::fprintf(stderr, "[click] (%0.1f,%0.1f) chain=%zu:", x, y, chain.size());
            for (auto& d : chain) std::fprintf(stderr, " %s/%u", d->name.empty() ? "-" : d->name.c_str(), d->characterId);
            std::fprintf(stderr, "\n");
        }
        if (mouseDownTarget_ && up &&
            (mouseDownTarget_ == up || isAncestor(mouseDownTarget_, up) ||
             isAncestor(up, mouseDownTarget_)))
            dispatchMouseEvent("click", chain, true);
    }
    mouseDown_ = false;
    mouseDownTarget_.reset();
    // 抬起后指针仍在按钮上：回到 Over 态
    for (auto& d : chain)
        if (isButtonDisplay(movie_, d)) d->buttonState = 1;
}

void Vm::mouseClick(double x, double y) {
    mouseDown(x, y);
    mouseUp(x, y);
}

// ---- 解释器 ----
namespace {
// AVM2 递归调用此前没有全局深度上限（原先每层 exec 各有独立的 20 万步 guard），
// 用 thread_local 计数 + RAII 递减覆盖 exec 的所有 return 分支。
thread_local int g_execDepth = 0;
struct ExecDepthGuard {
    ExecDepthGuard() { ++g_execDepth; }
    ~ExecDepthGuard() { --g_execDepth; }
};
constexpr int kMaxExecDepth = 64;
}  // namespace

Value Vm::exec(const abc::MethodBody& body, const std::vector<Value>& args,
               std::shared_ptr<Object> thisObj,
               const std::vector<std::shared_ptr<Object>>* capturedScope) {
    ExecDepthGuard depthGuard;
    if (g_execDepth > kMaxExecDepth) return Value::undefined();
    struct DbMiSave { uint32_t prev; DbMiSave(uint32_t n) : prev(g_dbgCurMi) { g_dbgCurMi = n; }
                      ~DbMiSave() { g_dbgCurMi = prev; } } dbMiSave(body.methodIndex);
    const bool opsCount = std::getenv("SWF_STATE_DBG") != nullptr;
    std::vector<Value> stack;
    stack.reserve(body.maxStack + 8);
    std::vector<Value> locals(body.localCount + 8);
    if (!locals.empty()) {
        locals[0] = thisObj ? Value::object(thisObj) : Value::undefined();
    }
    for (size_t i = 0; i < args.size() && i + 1 < locals.size(); ++i) locals[i + 1] = args[i];
    // AVM2 rest 参数（...rest）：method_info.flags 的 NEED_REST(0x04) 表示最后一个形参
    // 是 rest，调用时它拿到的是「超出具名参数的所有实参」组成的数组。
    // Spil 的语言替换函数签名是 function(...args)，用 args[1] 取正则捕获组；之前把实参
    // 直接摊进 locals，args[0] 成了匹配串，args[1] 变成字符串第二个字符，getString 查不到
    // 键，标题按钮便一直停在占位符 {START} / {HOW_TO_PLAY}。
    if (body.methodIndex < abc_.methods.size()) {
        const auto& rmi = abc_.methods[body.methodIndex];
        const bool needRest = (rmi.flags & 0x04) != 0;
        const bool needArgs = (rmi.flags & 0x01) != 0;
        if (needRest) {
            const size_t named = rmi.param_count > 0 ? rmi.param_count - 1 : 0;
            auto restArr = newObject(ObjKind::Array, "Array");
            size_t n = 0;
            for (size_t i = named; i < args.size(); ++i) {
                restArr->props[std::to_string(n)] = args[i];
                ++n;
            }
            restArr->props["$length"] = Value::intg(static_cast<int32_t>(n));
            const size_t li = named + 1;
            if (li < locals.size()) locals[li] = Value::object(restArr);
        } else if (needArgs) {
            // `arguments` 占 local1，具名形参顺延到 local2..；局部变量索引已由编译器
            // 按这个布局分配，所以只需在这里覆盖 1..args.size()+1。
            auto argArr = newObject(ObjKind::Array, "Array");
            for (size_t i = 0; i < args.size(); ++i)
                argArr->props[std::to_string(i)] = args[i];
            argArr->props["$length"] = Value::intg(static_cast<int32_t>(args.size()));
            if (locals.size() > 1) locals[1] = Value::object(argArr);
            for (size_t i = 0; i < args.size() && i + 2 < locals.size(); ++i)
                locals[i + 2] = args[i];
        }
    }
    // AVM2 可选参数默认值：实参不足时，用 method_info 的 option_detail 填充末尾参数。
    if (body.methodIndex < abc_.methods.size()) {
        const auto& mi = abc_.methods[body.methodIndex];
        if (!mi.optionalDefaults.empty()) {
            size_t firstOpt = mi.param_count > mi.optionalDefaults.size()
                                  ? mi.param_count - mi.optionalDefaults.size() : 0;
            for (size_t j = 0; j < mi.optionalDefaults.size(); ++j) {
                size_t paramIdx = firstOpt + j;
                size_t localIdx = paramIdx + 1;
                if (args.size() > paramIdx || localIdx >= locals.size()) continue;
                const auto& d = mi.optionalDefaults[j];
                // AVM2 ConstantKind：0x00 Undefined / 0x01 Utf8 / 0x03 Int /
                // 0x04 UInt / 0x06 Double / 0x0A False / 0x0B True / 0x0C Null。
                // val 是对应常量池索引（False/True/Null/Undefined 时忽略）。
                Value dv = Value::undefined();
                switch (d.kind) {
                    case 0x00: dv = Value::undefined(); break;
                    case 0x01: dv = Value::str(abc_.str(d.val)); break;
                    case 0x03: dv = Value::intg(d.val < abc_.ints.size()
                                    ? static_cast<int32_t>(abc_.ints[d.val]) : 0); break;
                    case 0x04: dv = Value::uintv(d.val < abc_.uints.size()
                                    ? abc_.uints[d.val] : 0u); break;
                    case 0x06: dv = Value::num(d.val < abc_.doubles.size()
                                    ? abc_.doubles[d.val] : 0.0); break;
                    case 0x0A: dv = Value::boolean(false); break;
                    case 0x0B: dv = Value::boolean(true);  break;
                    case 0x0C: dv = Value::nullv();        break;
                    default: break;
                }
                locals[localIdx] = dv;
                if (std::getenv("SWF_AS_DEBUG"))
                    std::fprintf(stderr, "[as] defaultparam mi=%u local=%zu kind=%u val=%u -> %s\n",
                                 body.methodIndex, localIdx, d.kind, d.val, dv.toString().c_str());
            }
        }
    }
    std::vector<std::shared_ptr<Object>> scope;
    if (capturedScope) scope = *capturedScope;
    const size_t baseScopeSize = scope.size();   // catch 入口需要把 try 内 push 的 scope 退掉
    // 注：方法体自身会通过 getlocal0/pushscope 建立作用域（含 activation），此处不再隐式加入 this

    Inst in(body.code);
    // 临时诊断：SWF_AS_TRACE=1 打印方法体执行概况与未捕获异常
    const bool traceExec = std::getenv("SWF_AS_TRACE") != nullptr;
    int traceBody = -1;
    if (!abc_.methodBodies.empty()) {
        auto* base = &abc_.methodBodies[0];
        if (&body >= base && &body < base + abc_.methodBodies.size())
            traceBody = static_cast<int>(&body - base);
    }
    if (traceExec && !abc_.methodBodies.empty()) {
        const char* methodName = "-";
        if (body.methodIndex < abc_.methods.size())
            methodName = abc_.methods[body.methodIndex].name.c_str();
        std::fprintf(stderr, "[as] exec body=%d method=%s size=%zu maxStack=%u locals=%u this=%s traits=%zu\n",
                     traceBody, methodName, body.code.size(), body.maxStack, body.localCount,
                     thisObj ? thisObj->className.c_str() : "-", body.traits.size());
        if (traceBody == 54)
            for (const auto& t : body.traits)
                std::fprintf(stderr, "   activation trait %s kind=%d slot=%u\n",
                             multinameName(t.name).c_str(), t.kind, t.slotId);
        if (std::getenv("SWF_AS_DEBUG") && (traceBody == 145 || traceBody == 231) && thisObj) {
            static int cc145 = 0;
            if (cc145++ < 80)
                std::fprintf(stderr, "[ctor-exec] body=%d this=%p args=%zu\n",
                             traceBody, (void*)thisObj.get(), args.size());
        }
    }
    auto finish = [&](const char* how) -> Value {
        if (traceExec) std::fprintf(stderr, "[as] leave body=%d %s pc=%zu\n", traceBody, how, in.pos());
        return Value::undefined();
    };
    static const bool fvmInited = (registerFvmOps(), true);
    // SWF_AS_ALL：导出全部 ABC instance 的名字与父类名，用于排查同名类/链接。
    if (std::getenv("SWF_AS_ALL")) {
        static bool s_allDone = false;
        if (!s_allDone) {
            s_allDone = true;
            for (std::size_t i = 0; i < abc_.instances.size(); ++i)
                std::fprintf(stderr, "[all] idx=%zu name=%s super=%s\n", i,
                             qualifiedName(abc_.instances[i].name).c_str(),
                             abc_.instances[i].superClass < abc_.multinames.size()
                                 ? qualifiedName(abc_.instances[i].superClass).c_str() : "?");
        }
    }
    // SWF_MI_TABLE：一次性打印 method 表（mi -> bi 映射，bi 为 methodBodies 下标）。
    // mi 与 bi 是两个不同序号（method_index / method_body_index），探针需要对照。
    if (std::getenv("SWF_MI_TABLE") && fvmInited) {
        static bool done = false;
        if (!done) {
            done = true;
            for (std::size_t i = 0; i < abc_.methodBodies.size(); ++i)
                std::fprintf(stderr, "[mi] mi=%u bi=%u size=%zu\n",
                             abc_.methodBodies[i].methodIndex, i, abc_.methodBodies[i].code.size());
        }
    }
    // SWF_AS_OPS=<子串>：打印匹配方法体实际执行的 opcode 序列（含 pc 与栈深），
    // 用于确认关键帧脚本/构造函数是否真的执行到目标逻辑。
    // SWF_OPS_LIMIT=<n>：每类匹配只追踪前 n 次执行（updateAll 等每帧方法防止日志爆炸）。
    // SWF_DUMP_BODY=<n>：首次执行第 n 个 method body 前静态反汇编其完整 opcode 流
    // （照常执行，仅一次性输出，供人工对照）。
    const char* opsFilter = std::getenv("SWF_AS_OPS");
    if (const char* dumpEnv = std::getenv("SWF_DUMP_BODY")) {
        // 逗号分隔（SWF_DUMP_BODY=144,134）：一次性静态反汇编列出的全部 body 到
        // SWF_DUMP_FILE（或 stderr），不依赖这些 body 在本次运行中是否执行。
        if (std::strchr(dumpEnv, ',')) {
            static bool s_batchDumped = false;
            if (!s_batchDumped) {
                s_batchDumped = true;
                FILE* f = nullptr;
                if (const char* df = std::getenv("SWF_DUMP_FILE")) f = std::fopen(df, "w");
                FILE* out = f ? f : stderr;
                const char* q = dumpEnv;
                while (q && *q) {
                    int v = std::atoi(q);
                    if (v >= 0 && v < (int)abc_.methodBodies.size()) {
                        const auto& db = abc_.methodBodies[v];
                        std::fprintf(out, "[dump] body=%d mi=%u size=%zu maxStack=%u locals=%u\n",
                                     v, db.methodIndex, db.code.size(), db.maxStack, db.localCount);
                        std::size_t pc = 0;
                        while (pc < db.code.size()) {
                            avm2::Instruction ins = avm2::decode(db.code.data(), db.code.size(), pc);
                            if (ins.size == 0) break;
                            std::fprintf(out, "  pc=%3zu 0x%02X", pc, ins.code);
                            if (ins.info && ins.info->valid()) std::fprintf(out, " %-14s", ins.info->name);
                            if (ins.info && ins.info->nameOperand != avm2::kNoOperand &&
                                ins.info->nameOperand < ins.operands.size()) {
                                uint32_t mn = static_cast<uint32_t>(ins.operands[ins.info->nameOperand]);
                                std::fprintf(out, " [%s]",
                                             (mn < abc_.multinames.size()) ? abc_.str(abc_.multinames[mn].name).c_str() : "?");
                            }
                            for (std::size_t k = 1; k < ins.size; ++k)
                                std::fprintf(out, " %02X", db.code[pc + k]);
                            std::fprintf(out, "\n");
                            pc += ins.size;
                        }
                    }
                    const char* nx = std::strchr(q, ',');   // 指向逗号本身或 null
                    q = nx ? (nx + 1) : nullptr;            // 跳过逗号，避免 strchr 自指
                }
                if (f) std::fclose(f);
            }
            // 继续正常执行（不 return）
        }
        int want = (std::strchr(dumpEnv, ',')) ? -1 : std::atoi(dumpEnv);   // 逗号列表走上面的批量静态 dump
        if (want >= 0 && want < static_cast<int>(abc_.methodBodies.size()) &&
            &abc_.methodBodies[static_cast<size_t>(want)] == &body) {
            static std::unordered_set<int> s_dumpedBodies;
            if (s_dumpedBodies.insert(want).second) {
                const auto& db = abc_.methodBodies[static_cast<size_t>(want)];
                std::fprintf(stderr, "[dump] body=%d mi=%u size=%zu maxStack=%u locals=%u this=%s\n",
                             want, db.methodIndex, db.code.size(), db.maxStack, db.localCount,
                             thisObj ? thisObj->className.c_str() : "-");
                // SWF_DUMP_FILE=<路径>：完整反汇编（含原始操作数字节）写入文件。
                // stderr 在 120 列终端下长 hex 行会被截断且无法重组，文件输出不受影响。
                FILE* f = nullptr;
                if (const char* df = std::getenv("SWF_DUMP_FILE")) f = std::fopen(df, "w");
                FILE* out = f ? f : stderr;
                std::size_t pc = 0;
                while (pc < db.code.size()) {
                    avm2::Instruction ins = avm2::decode(db.code.data(), db.code.size(), pc);
                    if (ins.size == 0) break;
                    std::fprintf(out, "  pc=%3zu 0x%02X", pc, ins.code);
                    if (ins.info && ins.info->valid()) std::fprintf(out, " %-14s", ins.info->name);
                    if (ins.info && ins.info->nameOperand != avm2::kNoOperand &&
                        ins.info->nameOperand < ins.operands.size()) {
                        uint32_t mn = static_cast<uint32_t>(ins.operands[ins.info->nameOperand]);
                        std::fprintf(out, " [%s]",
                                     (mn < abc_.multinames.size()) ? abc_.str(abc_.multinames[mn].name).c_str() : "?");
                    }
                    for (std::size_t k = 1; k < ins.size; ++k)
                        std::fprintf(out, " %02X", db.code[pc + k]);
                    std::fprintf(out, "\n");
                    pc += ins.size;
                }
                if (f) std::fclose(f);
            }
        }
    }
    // SWF_ADD_CALLER：enterFrame/timer 监听器注册时打印当前 AS3 调用栈，
    // 用来确认泄漏的监听器是游戏 pulse 代码还是 GreenSock ticker 注册的。
    // 栈只存 methodIndex（uint32），打点时才解析名字，避免热路径的字符串拷贝。
    // AS3 调用栈：常开。开销只是 vector 的 push/pop（容量预留后不分配），
    // 但 reportUncaught 要靠它说出“异常从哪条调用链抛出来”。
    const bool csActive = true;
    if (g_callStack_.capacity() < 256) g_callStack_.reserve(256);
    g_callStack_.push_back(body.methodIndex);
    // SWF_CLS_ADR：构造器（locals=1）打印 this 类对象地址，验证同名类是否
    // 被重复 newclass 出多个类对象（静态状态因此分叉）。
    if (std::getenv("SWF_CLS_ADR") && thisObj && thisObj->kind == ObjKind::Class) {
        static std::unordered_map<std::string, int> s_clsSeen;
        int& n = s_clsSeen[thisObj->className];
        if (n++ < 6)
            std::fprintf(stderr, "[clsadr] %s co=%p cd=%p n=%d\n",
                         thisObj->className.c_str(), (void*)thisObj.get(),
                         (void*)(thisObj->classDef ? thisObj->classDef.get() : nullptr), n);
    }
    struct CSDrop { bool on; ~CSDrop() { if (on && !g_callStack_.empty()) g_callStack_.pop_back(); } };
    const CSDrop csDrop{csActive};
    std::string opsName;
    bool traceOps = false;
    if (opsFilter) {
        if (body.methodIndex < abc_.methods.size()) opsName = abc_.methods[body.methodIndex].name;
        traceOps = opsName.find(opsFilter) != std::string::npos;
        // 类名匹配：SWF_AS_OPS=Service 跟踪该类实例上的所有方法体（游戏类方法体名
        // 常为空或与 trait 名不一致，按方法名过滤会漏）。
        if (!traceOps && thisObj) {
            std::string cn = thisObj->className;
            if (thisObj->cls && !thisObj->cls->name.empty()) cn += " " + thisObj->cls->name;
            if (cn.find(opsFilter) != std::string::npos) {
                traceOps = true;
                if (opsName.empty()) opsName = "<" + thisObj->className + ">";
            }
        }
        // SWF_OPS_LIMIT=<n>：同名匹配只追踪前 n 次执行（updateAll 每帧都跑，防日志爆炸）。
        if (traceOps) {
            static std::unordered_map<std::string, int> s_opsExecCount;
            static const int kDefaultLimit = 3;
            int limit = kDefaultLimit;
            if (const char* lEnv = std::getenv("SWF_OPS_LIMIT")) limit = std::atoi(lEnv);
            int& n = s_opsExecCount[opsName];
            if (n >= limit) traceOps = false; else ++n;
        }
    }
    if (g_traceOpsActive) traceOps = true;
    // SWF_AS_MI=<methodIndex>：按方法索引强制追踪（用于 getter 等匿名方法体）。
    if (const char* miEnv = std::getenv("SWF_AS_MI")) {
        if (body.methodIndex == static_cast<uint32_t>(std::atoi(miEnv))) { traceOps = true; if (opsName.empty()) opsName = "<mi" + std::string(miEnv) + ">"; }
    }
    // SWF_TRACE_CALLS=<mi1,mi2,...>：对这些方法索引的前 4 次调用打印入口
    // （this 类名/实例名 + 参数），用于识别 enterFrame 热回调到底是哪个游戏类。
    if (const char* tc = std::getenv("SWF_TRACE_CALLS")) {
        static std::unordered_map<uint32_t, int> s_callsSeen;
        bool want = false;
        for (const char* p = tc; *p; ) {
            char* endp = nullptr;
            uint32_t v = (uint32_t)std::strtoul(p, &endp, 10);
            p = endp;
            if (p && *p == ',') ++p;
            if (v == body.methodIndex) { want = true; break; }
        }
        if (want && ++s_callsSeen[body.methodIndex] <= 4) {
            std::fprintf(stderr, "[call] mi=%u this=%s%s args=", body.methodIndex,
                         thisObj ? thisObj->className.c_str() : "-",
                         thisObj && thisObj->display ? thisObj->display->name.c_str() : "");
            for (size_t ai = 0; ai < args.size() && ai < 6; ++ai)
                std::fprintf(stderr, " %s", args[ai].toString().c_str());
            std::fprintf(stderr, "\n");
        }
    }
    size_t guard = 0;
    while (!in.atEnd()) {
        if (++guard > 200000) break;
        if (opsCount) { ++g_opsTotal_; ++g_opsByMi_[body.methodIndex]; }
        const size_t opPc = in.pos();
        uint8_t op = in.u8();
        if (traceOps) {
            // 附带操作数标签：调用/属性类 op 的 multiname 名、pushstring 的字符串，
            // 让帧脚本（闭包方法名为空）也能被人工读懂。
            std::string extra;
            auto peekU30 = [&body](size_t p, uint32_t& out) -> bool {
                uint32_t v = 0; int shift = 0;
                for (int i = 0; i < 5; ++i) {
                    if (p + static_cast<size_t>(i) >= body.code.size()) return false;
                    uint8_t b = body.code[p + static_cast<size_t>(i)];
                    v |= static_cast<uint32_t>(b & 0x7F) << shift;
                    if (!(b & 0x80)) { out = v; return true; }
                    shift += 7;
                }
                out = v;
                return true;
            };
            static const uint8_t kMnOps[] = {0x46, 0x4F, 0x4A, 0x5D, 0x5E, 0x60, 0x66, 0x61, 0x68, 0x80};
            for (uint8_t mo : kMnOps) {
                if (op == mo) {
                    uint32_t idx = 0;
                    if (peekU30(in.pos(), idx) && idx < abc_.multinames.size()) {
                        uint32_t ni = abc_.multinames[idx].name;
                        if (ni > 0 && ni < abc_.strings.size() && !abc_.strings[ni].empty())
                            extra += " [" + abc_.strings[ni] + "]";
                    }
                    break;
                }
            }
            if (op == 0x2C) {
                uint32_t idx = 0;
                if (peekU30(in.pos(), idx) && idx < abc_.strings.size())
                    extra += " '" + abc_.strings[idx] + "'";
            }
            if (op == 0x24) {  // pushbyte：紧跟 1 字节操作数
                size_t pp = in.pos();
                if (pp < body.code.size()) extra += " =" + std::to_string((int)body.code[pp]);
            }
            {
                std::string lc;
                for (size_t li = 1; li < locals.size() && li <= 9; ++li)
                    lc += " l" + std::to_string(li) + "=" + locals[li].toString();
                std::string st;
                size_t from = stack.size() > 5 ? stack.size() - 5 : 0;
                for (size_t si = from; si < stack.size(); ++si) st += " " + stack[si].toString();
                char opHex[6];
                std::snprintf(opHex, sizeof(opHex), "0x%02X", op);
                std::string line = std::string("[ops] ") + opsName + " pc=" + std::to_string(opPc) +
                    " op=" + opHex + " sd=" + std::to_string(stack.size()) + extra + lc + " stk=[" + st + "]";
                if (const char* of = std::getenv("SWF_OPS_FILE")) {
                    static std::FILE* sf = nullptr;
                    static std::string soff;
                    if (!sf || soff != of) {
                        if (sf) std::fclose(sf);
                        sf = std::fopen(of, "a");
                        soff = of;
                    }
                    if (sf) { std::fputs(line.c_str(), sf); std::fputc('\n', sf); std::fflush(sf); }
                } else {
                    std::fprintf(stderr, "%s\n", line.c_str());
                }
            }
        }
        // M6：注册表统一分发（所有 AVM2 opcode 均已 command 化）
        if (auto* h = fvmOps().find(op)) {
            ExecCtx ec{stack, locals, scope, in, body, thisObj, *this};
            ec.codeSize = body.code.size();
            ec.opPc = opPc;
            try {
                (*h)(ec);
            } catch (const AsThrow& t) {
                // 诊断：记录异常逃逸点。带调用深度的消息用于区分"被 AVM2 catch
                // 正常消化"与"穿过若干原生 C++ 帧"（后者往往意味着异常被静默吞掉，
                // 例如 GS 的 to() 中途失败导致补间从未注册进 masterList）。
                if (std::getenv("SWF_EXC_DBG")) {
                    std::string extra;
                    if (t.value.obj) {
                        auto mi = t.value.obj->props.find("message");
                        if (mi != t.value.obj->props.end()) extra = mi->second.toString();
                        auto ni = t.value.obj->props.find("name");
                        if (ni != t.value.obj->props.end()) extra = ni->second.toString() + ": " + extra;
                    }
                    std::fprintf(stderr, "[exc] depth=%d val=%s msg=%s (pc=%zu)\n",
                                 g_execDepth, t.value.toString().c_str(), extra.c_str(), opPc);
                }
                const int hIdx = ec.findHandler(opPc, t.value);
                if (hIdx >= 0) {
                    const auto& eh = body.exceptionHandlers;
                    const uint32_t target  = eh[static_cast<std::size_t>(hIdx) + 2];
                    const uint32_t varIdx  = eh[static_cast<std::size_t>(hIdx) + 4];
                    // ABC catch 入口：操作数栈清空后只压异常值，作用域栈退回到方法入口。
                    stack.clear();
                    stack.push_back(t.value);
                    if (scope.size() > baseScopeSize) scope.resize(baseScopeSize);
                    if (varIdx < locals.size()) locals[varIdx] = t.value;
                    if (target > body.code.size()) return Value::undefined();
                    in.seek(target);
                } else if (g_execDepth <= 1) {
                    // 顶层脚本未被捕获：与 Flash 一致地中止该脚本，不终止播放器。
                    // 计数与样本无条件记录（播放器日志/窗口叠加读它），行日志仍受开关控制。
                    reportUncaught(t.value, "topLevel");
                    return Value::undefined();
                } else {
                    throw;   // 继续向调用方（外层 exec）传播
                }
            }
            if (ec.done) return ec.returnValue;
            continue;
        }
        // 未注册 opcode：操作数紧跟其后，直接 continue 会把操作数当成下一条指令。
        // 现在用 AVM2 元数据表按规范长度跳过操作数，并按规范栈效应补/弹占位值，
        // 使方法体可以继续往下跑（对暂未实现的扩展指令做优雅降级），而不是整体错位。
        {
            const size_t pc = opPc;
            const swf::avm2::Instruction ins =
                swf::avm2::decode(body.code.data(), body.code.size(), pc);
            if (ins.size == 0) break;
            in.seek(pc + ins.size);
            const swf::avm2::OpInfo& oi = *ins.info;
            int namePops = 0;
            if (oi.nameOperand != swf::avm2::kNoOperand &&
                oi.nameOperand < ins.operands.size())
                namePops = mnRuntimeStackPops(abc_,
                    static_cast<uint32_t>(ins.operands[oi.nameOperand]));
            int pops = 0, pushes = 0;
            swf::avm2::stackEffect(ins, namePops, pops, pushes);
            const int delta = pushes - pops;
            if (delta < 0) {
                for (int k = 0; k < -delta && !stack.empty(); ++k) stack.pop_back();
            } else {
                for (int k = 0; k < delta; ++k) stack.push_back(Value::undefined());
            }

            const long n = ++g_unknownOps[op];
            if (std::getenv("SWF_AS_DEBUG") && n <= 2) {
                std::string hex;
                char b[8];
                for (size_t k = pc; k < body.code.size() && k < pc + 12; ++k) {
                    std::snprintf(b, sizeof(b), "%02X ", body.code[k]);
                    hex += b;
                }
                std::fprintf(stderr,
                             "[as] UNKNOWN op=0x%02X name=%s body=%d method=%s pc=%zu bytes=%s stack=%+d\n",
                             op, oi.name ? oi.name : "reserved", traceBody,
                             (body.methodIndex < abc_.methods.size()
                                  ? abc_.methods[body.methodIndex].name.c_str() : "-"),
                             pc, hex.c_str(), delta);
            }
            // SWF_AS_STRICT=1：未知指令立即终止方法体（便于定位解释器缺口）。
            if (std::getenv("SWF_AS_STRICT")) break;
        }
    }
    return finish("falloff");
}

Value Vm::execScript(const abc::MethodBody& body, std::shared_ptr<Object> thisObj) {
    return exec(body, {}, thisObj);
}

std::vector<std::shared_ptr<Vm>> runMovieScripts(Movie& movie, int initialFrame) {
    std::vector<std::shared_ptr<Vm>> vms;
    if (movie.abcFiles.empty()) return vms;
    for (const auto& abc : movie.abcFiles) {
        auto vm = std::make_shared<Vm>(abc, movie);
        vm->setInitialFrame(initialFrame);
        vm->run();
        if (!vm->stage.empty()) movie.runtimeStage = vm->stage;
        vms.push_back(vm);
    }
    return vms;
}

std::vector<std::shared_ptr<Vm>> runMovieScripts(
    Movie& movie, int initialFrame,
    std::function<int(std::uint16_t, int)> playSound,
    std::function<void(int)> stopSound,
    std::function<void(int, float)> volumeSound,
    std::function<void(std::uint16_t, bool, bool)> frameSound) {
    std::vector<std::shared_ptr<Vm>> vms;
    if (movie.abcFiles.empty()) return vms;
    for (const auto& abc : movie.abcFiles) {
        auto vm = std::make_shared<Vm>(abc, movie);
        vm->setInitialFrame(initialFrame);
        vm->setSoundHandlers(std::move(playSound), std::move(stopSound),
                             std::move(volumeSound), std::move(frameSound));
        vm->run();
        if (!vm->stage.empty()) movie.runtimeStage = vm->stage;
        vms.push_back(vm);
    }
    return vms;
}

// ---------- opcode 覆盖度 ----------
// registerFvmOps() 只是把 handler 写入 map，重复调用是幂等的（覆盖同键）。
std::vector<std::uint8_t> implementedOpcodes() {
    registerFvmOps();
    std::vector<std::uint8_t> out;
    for (int code : fvmOps().codes())
        if (code >= 0 && code <= 0xFF) out.push_back(static_cast<std::uint8_t>(code));
    return out;
}

bool isOpcodeImplemented(std::uint8_t op) {
    registerFvmOps();
    return fvmOps().has(op);
}

}  // namespace fvm
}  // namespace swf
