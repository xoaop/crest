#pragma once

#include <cstring>
#include <tuple>
#include <vector>
#include <type_traits>
#include <utility>

#include "xoaop.h"
#include "array.hpp"
#include "value.hpp"
#include "span.hpp"
#include "scope.hpp"
#include "error_msg.hpp"

#include "print.hpp"

#include "cir_instruction_ref.hpp"
#include "symbol_info_ref.hpp"

enum TokenType : u8;
struct Ast;

// 递归收集引用字段：单个 ref / ref 数组 / 元素带 refs() 的数组（如 EnumFieldInit）
template <typename F>
static void collect_refs_impl(F& f, Array<CIRInstructionRef>& r, xpAllocator a) {
    using U = std::remove_cvref_t<F>;
    if constexpr (std::is_same_v<U, CIRInstructionRef>) {
        r.push_back(f);
    } else if constexpr (std::is_same_v<U, Array<CIRInstructionRef>>) {
        for (auto& x : f)
            r.push_back(x);
    } else {
        for (auto& x : f) {
            auto sub = x.refs(a);
            for (auto& ref : sub)
                r.push_back(ref);
        }
    }
}

#define CIR_COLLECT_REFS(a, ...)                                                                   \
    do {                                                                                           \
        Array<CIRInstructionRef> r = make_array<CIRInstructionRef>(a);                             \
        std::apply(                                                                                \
            [&](auto... mp) {                                                                      \
                ((void)[&](auto mpv) { collect_refs_impl(this->*mpv, r, a); }(mp), ...);           \
            },                                                                                     \
            std::tuple(__VA_ARGS__)                                                                \
        );                                                                                         \
        return r;                                                                                  \
    } while (0)

// 结构体内声明操作数（refs）——列出引用字段成员指针
#define CIR_REFS(...)                                                                              \
    Array<CIRInstructionRef> refs(xpAllocator a) const {                                           \
        CIR_COLLECT_REFS(a, __VA_ARGS__);                                                          \
    }

// 结构体内声明 target（个别 op）——默认无 target，只个别覆盖
#define CIR_TARGETS(...)                                                                           \
    Array<CIRInstructionRef> targets(xpAllocator a) const {                                        \
        CIR_COLLECT_REFS(a, __VA_ARGS__);                                                          \
    }

//
// operators
//
#define CIR_OPERATORS                                                                              \
    X(ConstDecl)                                                                                   \
    X(FunctionDecl)                                                                                \
    X(GetOrInitUnion)                                                                              \
    X(FinishUnion)                                                                                 \
    X(VariableDecl)                                                                                \
    X(GlobalVariableDecl)                                                                          \
    X(Binary)                                                                                      \
    X(Unary)                                                                                       \
    X(FieldAccess)                                                                                 \
    X(DestructureCheck)                                                                            \
    X(FieldPtr)                                                                                    \
    X(Call)                                                                                        \
    X(ConstantValue)                                                                               \
    X(StringLiteral)                                                                               \
    X(Cast)                                                                                        \
    X(StructInit)                                                                                  \
    X(ArrayInit)                                                                                   \
    X(Index)                                                                                       \
    X(IndexPtr)                                                                                    \
    X(PointerType)                                                                                 \
    X(ArrayType)                                                                                   \
    X(SliceType)                                                                                   \
    X(AnonStructType)                                                                              \
    X(CondBr)                                                                                      \
    X(IfExpr)                                                                                      \
    X(Break)                                                                                       \
    X(LoadLValToRVal)                                                                              \
    X(Deref)                                                                                       \
    X(Store)                                                                                       \
    X(IdentRef)                                                                                    \
    X(IdentVal)                                                                                    \
    X(DetermineType)                                                                               \
    X(TypeAscribe)                                                                                 \
    X(GetOrInitStruct)                                                                             \
    X(StructField)                                                                                 \
    X(FinishStruct)                                                                                \
    X(EnumDeclInit)                                                                                \
    X(AddrOf)                                                                                      \
    X(FieldTypeOfStruct)                                                                           \
    X(FuncParamType)                                                                               \
    X(InstantiateFunc)                                                                             \
    X(TypeOfInstResult)                                                                            \
    X(FuncType)                                                                                    \
    X(BlockRef)                                                                                    \
    X(PublishReturnValue)                                                                          \
    X(Hook)                                                                                        \
    /**/

enum class CIROperator {
#define X(name) name,
    CIR_OPERATORS
#undef X
};

// 名字字符串池只生成一份，实例化在 cir_inst.cpp
extern template const char *to_string<CIROperator>(CIROperator);

//
// payloads
//

// 字段标记：dump 遇到带这个注解的字段，就把它指向的块就地展开（见 dump_cir_block）
enum class CIRFieldTag { ChildBlock };

struct CIRConstDeclInfo {
    GlobalStringIndex ident;
    SymbolInfoRef symbol;
    CIRInstructionRef value_inst; // 常量值的指令引用

    CIR_REFS(&CIRConstDeclInfo::value_inst)
};

struct CIRVariableDeclInfo {
    GlobalStringIndex name;
    SymbolInfoRef symbol;
    isize slot;      // 在栈帧中的槽位（参数 0..N-1，局部变量 N..）
    bool is_var_arg; // 是否是变长参数（仅函数参数有效）
    bool is_param;   // 是否函数形参（含类型形参：其类型可以是 type）

    bool no_zero_init;
};

struct CIRGlobalVariableDeclInfo {
    GlobalStringIndex name;
    SymbolInfoRef symbol;
    CIRInstructionRef type_inst;  // 类型标注
    CIRInstructionRef value_inst; // init value block；INVALID_INST 表示零初始化

    CIR_REFS(&CIRGlobalVariableDeclInfo::type_inst, &CIRGlobalVariableDeclInfo::value_inst)
};

struct EnumFieldInit {
    GlobalStringIndex name;
    CIRInstructionRef value_inst; // INVALID_INST 表示自增

    CIR_REFS(&EnumFieldInit::value_inst)
};

struct CIRFunctionDeclInfo {
    SymbolInfoRef symbol; // 绑定的符号（跨文件引用/导出发符号名用）

    [[= CIRFieldTag::ChildBlock]] CIRInstructionRef body_inst;
    CIRInstructionRef return_type_inst; // 返回类型 block 引用, nullopt 表示返回类型由返回值推导
    Array<CIRInstructionRef> arg_type_insts; // 每个参数的类型 block 引用（与 args 平行，var_arg 为
                                             // INVALID_INST）
    Array<CIRInstructionRef> arg_decl_insts; // 每个参数的 VariableDecl 指令引用
    isize return_count;                      // 返回值数量
    bool is_extern_c;                        // 是否是 extern "C" 函数
    bool is_comptime;                        // 是否是编译期函数
    bool is_builtin;                         // 是否是 #builtin 内置函数

    isize slot_count; // 局部变量数量（包括参数）

    // $T 泛型: 类型变量是函数自己的槽, 值由调用点按实参类型填, 每个实例一份
    bool has_generic_param_type;
    Array<CIRInstructionRef> generic_param_type_var_insts;     // 各类型变量的 VariableDecl
    Array<isize> generic_param_type_var_param_indices;         // 各类型变量从第几个实参推导
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef param_types_blk; // 形参类型块
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef return_type_blk; // 返回类型块

    CIR_REFS(
        &CIRFunctionDeclInfo::body_inst,
        &CIRFunctionDeclInfo::return_type_inst,
        &CIRFunctionDeclInfo::arg_type_insts,
        &CIRFunctionDeclInfo::arg_decl_insts
    )
};

struct CIRCondBrInfo {
    CIRInstructionRef condition_inst;
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef true_block; // 直接持有子
                                                          // Block（不插入父块，避免双引用）
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef false_block;
    bool is_short_circuit = false; // &&/|| 短路 CondBr：cond 已知时死分支（右操作数）整体跳过

    CIR_REFS(&CIRCondBrInfo::condition_inst)
};

// if 表达式：自身即结果载体，两臂是两个 Block（臂块以 Break 结尾，break 到本指令所在块）
struct CIRIfExprInfo {
    CIRInstructionRef condition_inst;
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef true_block;
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef false_block;

    CIR_REFS(&CIRIfExprInfo::condition_inst)
};

struct CIRBreakInfo {
    CIRInstructionRef break_block; // 指向 Block 指令
    CIRInstructionRef break_value_inst;

    CIR_REFS(&CIRBreakInfo::break_block, &CIRBreakInfo::break_value_inst)
    CIR_TARGETS(&CIRBreakInfo::break_block)

    struct InfoForBackend {
        bool is_return_break : 1; // 这个 Break 同时是函数出口（目标是函数体块）
    } info_for_backend;
};

struct CIRLoadLValToRValInfo {
    CIRInstructionRef ptr_inst;

    CIR_REFS(&CIRLoadLValToRValInfo::ptr_inst)
};

struct CIRStoreInfo {
    CIRInstructionRef var_inst;
    CIRInstructionRef value_inst;

    CIR_REFS(&CIRStoreInfo::var_inst, &CIRStoreInfo::value_inst)
};

struct CIRTypeAscribeInfo {
    CIRInstructionRef var_inst;
    CIRInstructionRef type_inst;

    CIR_REFS(&CIRTypeAscribeInfo::var_inst, &CIRTypeAscribeInfo::type_inst)
    CIR_TARGETS(&CIRTypeAscribeInfo::var_inst)
};

struct CIRCallInfo {
    CIRInstructionRef called_thing;
    Array<CIRInstructionRef> arg_insts;

    CIR_REFS(&CIRCallInfo::called_thing, &CIRCallInfo::arg_insts)
};

// 内建 hook：编译器开的口子，name 决定语义，interp 里硬编码 switch 处理
struct CIRHookInfo {
    GlobalStringIndex name;
    Array<CIRInstructionRef> arg_insts;

    CIR_REFS(&CIRHookInfo::arg_insts)
};

// $T 实例化：把 called_thing 的未实例化模板按实参类型具化，结果写回 called_thing 的结果槽。
// 与 DetermineType 同模式（不写自身结果，靠 CIR_TARGETS 传播）。排在
// TypeOfInstResult/FuncParamType/DetermineType 之前，使后续环节拿到的都是真签名，无需推迟或重跑
struct CIRInstantiateFuncInfo {
    CIRInstructionRef called_thing;
    Array<CIRInstructionRef> arg_insts;

    CIR_REFS(&CIRInstantiateFuncInfo::called_thing, &CIRInstantiateFuncInfo::arg_insts)
    CIR_TARGETS(&CIRInstantiateFuncInfo::called_thing)
};

struct CIRBinaryInfo {
    TokenType op;
    CIRInstructionRef left_inst;
    CIRInstructionRef right_inst;

    CIR_REFS(&CIRBinaryInfo::left_inst, &CIRBinaryInfo::right_inst)
};

struct CIRUnaryInfo {
    TokenType op;
    CIRInstructionRef operand_inst;

    CIR_REFS(&CIRUnaryInfo::operand_inst)
};

struct CIRCastInfo {
    CIRInstructionRef expr_inst;
    CIRInstructionRef target_type_inst;

    CIR_REFS(&CIRCastInfo::expr_inst, &CIRCastInfo::target_type_inst)
};

struct CIRFieldAccessInfo {
    CIRInstructionRef parent_inst;
    GlobalStringIndex field_name;
    CIRInstructionRef field_index_inst = INVALID_INST; // 非 INVALID
                                                       // 时按编译期常量下标取字段（get_field）

    CIR_REFS(&CIRFieldAccessInfo::parent_inst, &CIRFieldAccessInfo::field_index_inst)
};

struct CIRDestructureCheckInfo {
    CIRInstructionRef parent_inst;
    isize field_count = 0;

    CIR_REFS(&CIRDestructureCheckInfo::parent_inst)
};

struct CIRIndexInfo {
    CIRInstructionRef array_inst;
    CIRInstructionRef index_inst;

    CIR_REFS(&CIRIndexInfo::array_inst, &CIRIndexInfo::index_inst)
};

struct CIRStructInitInfo {
    CIRInstructionRef struct_type_inst;
    Array<CIRInstructionRef> field_init_insts;
    Array<GlobalStringIndex> field_names; // 与 field_init_insts 平行，GLOBAL_STRING_NONE = 位置值

    CIR_REFS(&CIRStructInitInfo::struct_type_inst, &CIRStructInitInfo::field_init_insts)
};

struct CIRArrayInitInfo {
    Array<CIRInstructionRef> element_insts;

    CIR_REFS(&CIRArrayInitInfo::element_insts)
    CIR_TARGETS(&CIRArrayInitInfo::element_insts)
};

struct CIRPointerTypeInfo {
    CIRInstructionRef pointed_type_inst;

    CIR_REFS(&CIRPointerTypeInfo::pointed_type_inst)
};

struct CIRArrayTypeInfo {
    CIRInstructionRef element_type_inst;
    CIRInstructionRef count_inst;

    CIR_REFS(&CIRArrayTypeInfo::element_type_inst, &CIRArrayTypeInfo::count_inst)
};

struct CIRSliceTypeInfo {
    CIRInstructionRef element_type_inst;

    CIR_REFS(&CIRSliceTypeInfo::element_type_inst)
};

struct CIRAnonStructTypeInfo {
    Array<CIRInstructionRef> field_type_insts;

    CIR_REFS(&CIRAnonStructTypeInfo::field_type_insts)
};

struct CIRGetOrInitStructInfo {
    Ast *decl_ast;
    SymbolInfoRef symbol; // 可选的 ConstDecl 绑定符号，未完成类型创建后立即注册（自引用字段）
    ScopeRef scope;       // resolve 建的 struct scope（含 :: 成员常量）
    // 非空 = builder 已建好的全局唯一类型（如 import struct），解释器直接转发；
    // 空 = 普通 struct，解释器按 decl_ast/symbol 现场造壳（逐实例）
    TypeRef shared_type = nullptr;
};

struct CIRStructFieldInfo {
    CIRInstructionRef type_block_inst;
    GlobalStringIndex name;

    CIR_REFS(&CIRStructFieldInfo::type_block_inst)
};

struct CIRFinishStructInfo {
    CIRInstructionRef struct_decl_inst;
    Array<CIRInstructionRef> field_insts;
    CIRInstructionRef align_inst = INVALID_INST;

    CIR_REFS(
        &CIRFinishStructInfo::struct_decl_inst,
        &CIRFinishStructInfo::field_insts,
        &CIRFinishStructInfo::align_inst
    )
};

struct CIREnumDeclInitInfo {
    CIRInstructionRef tag_type_inst;
    Ast *decl_ast;
    SymbolInfoRef symbol; // 可选，ConstDecl绑定的符号，壳子创建后立即注册
    ScopeRef scope;
    Array<EnumFieldInit> fields;

    CIR_REFS(&CIREnumDeclInitInfo::tag_type_inst, &CIREnumDeclInitInfo::fields)
};

struct CIRGetOrInitUnionInfo {
    Ast *decl_ast;
    SymbolInfoRef symbol; // 可选的 ConstDecl 绑定符号，未完成类型创建后立即注册（自引用字段）
    ScopeRef scope;       // resolve 建的 union scope（模板，analysis 派生每实例独立 scope）
};

struct CIRFinishUnionInfo {
    CIRInstructionRef union_decl_inst;
    Array<CIRInstructionRef> field_insts;

    CIR_REFS(&CIRFinishUnionInfo::union_decl_inst, &CIRFinishUnionInfo::field_insts)
};

struct CIRDetermineTypeInfo {
    CIRInstructionRef determining_inst;
    CIRInstructionRef type_inst; // INVALID_INST 表示"无值"

    CIR_REFS(&CIRDetermineTypeInfo::determining_inst, &CIRDetermineTypeInfo::type_inst)
    CIR_TARGETS(&CIRDetermineTypeInfo::determining_inst)
};

struct CIRAddrOfInfo {
    CIRInstructionRef lval_inst; // 左值指令（LValue of T）

    CIR_REFS(&CIRAddrOfInfo::lval_inst)
};

struct CIRFuncParamTypeInfo {
    CIRInstructionRef type_of_func_type_inst; // type_type(function_type) 的指令
    isize param_index;

    CIR_REFS(&CIRFuncParamTypeInfo::type_of_func_type_inst)
};

struct CIRFieldTypeOfStructInfo {
    CIRInstructionRef struct_type_inst;
    isize field_index;
    GlobalStringIndex field_name = GLOBAL_STRING_NONE;

    CIR_REFS(&CIRFieldTypeOfStructInfo::struct_type_inst)
};

struct CIRTypeOfInstResultInfo {
    CIRInstructionRef target_inst; // 要提取类型的指令

    CIR_REFS(&CIRTypeOfInstResultInfo::target_inst)
};

struct CIRFuncTypeInfo {
    Array<CIRInstructionRef> param_type_insts;
    CIRInstructionRef return_type_inst;
    bool is_extern_c = false; // 该函数类型是否是 C ABI 边界

    CIR_REFS(&CIRFuncTypeInfo::param_type_insts, &CIRFuncTypeInfo::return_type_inst)
};

struct CIRDerefInfo {
    CIRInstructionRef operand_inst;

    CIR_REFS(&CIRDerefInfo::operand_inst)
};

struct CIRStringLiteralInfo {
    isize count;
    GlobalStringIndex str;
    CIRInstructionRef string_type_inst;

    CIR_REFS(&CIRStringLiteralInfo::string_type_inst)
};

// 常量值（ConstantValue op）
struct CIRConstantValueInfo {
    Value value;
};

// BlockRef 指令（父→子 Block 引用）
struct CIRBlockRefInfo {
    [[= CIRFieldTag::ChildBlock]] CIRBlockRef block_ref;
    CIRBlockRef in_which_block;
};

struct CIRIdentRefInfo {
    GlobalStringIndex ident; // 标识符名（undefined 错误消息用）
    SymbolInfoRef symbol;
};
struct CIRIdentValInfo {
    GlobalStringIndex ident; // 标识符名（undefined 错误消息用）
    SymbolInfoRef symbol;
};

// 每个 op 独立的 payload 类型（op ↔ payload 一一映射，无共享）
struct CIRFieldPtrInfo {
    CIRInstructionRef parent_inst;
    GlobalStringIndex field_name;

    CIR_REFS(&CIRFieldPtrInfo::parent_inst)
};

struct CIRIndexPtrInfo {
    CIRInstructionRef array_inst;
    CIRInstructionRef index_inst;

    CIR_REFS(&CIRIndexPtrInfo::array_inst, &CIRIndexPtrInfo::index_inst)
};

// 提前登记返回值（return <type-decl> 用）
struct CIRPublishReturnValueInfo {
    CIRInstructionRef target_block;
    CIRInstructionRef value_inst;

    CIR_REFS(&CIRPublishReturnValueInfo::value_inst)
    CIR_TARGETS(&CIRPublishReturnValueInfo::target_block)
};

//
//
//

// op → payload 类型映射（CIR_OPERATORS 生成：CIR##name##Info，每个 op 独立类型）
template <CIROperator Op> struct info_type;

#define X(name)                                                                                    \
    template <> struct info_type<CIROperator::name> {                                              \
        using type = CIR##name##Info;                                                              \
    };
CIR_OPERATORS
#undef X

// 检测 payload 类型是否声明了 refs()/targets()（CIR_REFS/CIR_TARGETS 生成；
// 无 refs() 的类型无需写 CIR_REFS()，自动按空处理）
template <typename T>
concept HasRefs = requires(T& t, xpAllocator a) { t.refs(a); };

template <typename T>
concept HasTargets = requires(T& t, xpAllocator a) { t.targets(a); };

struct CIRInstruction {
    CIRInstruction() {
        // 清零整个对象：trivial 拷贝（default）会复制 union 未初始化字节（UB），
        // Debug -O0 侥幸不崩，Release -O2 会暴露；op 由 New_Instruction 重设。
        memset(this, 0, sizeof(*this));
        new (&ConstantValue_info) CIRConstantValueInfo();
    }
    CIRInstruction(const CIRInstruction&) = default;
    CIRInstruction& operator=(const CIRInstruction&) = default;

    const char *to_string() const {
        return ::to_string(op);
    }

    // C++23 deducing this：按 op 取对应 payload（Op = CIROperator 枚举值）
    // if constexpr 展开 CIR_OPERATORS，直接访问对应 union 成员——
    // 标准成员访问（无 reinterpret_cast），const 性由成员访问自动保持
    // auto&& 对左值成员表达式推导为 T&（const 时为 const T&）
    template <CIROperator Op, typename Self> auto&& info(this Self&& self) {
        ASSERT(self.op == Op);

#define X(name)                                                                                    \
    if constexpr (Op == CIROperator::name)                                                         \
        return self.name##_info;
        CIR_OPERATORS
#undef X

        UNREACHABLE();
    }

    CIROperator op;

    SourceLocation src_loc;

private:
    union {
#define X(name) CIR##name##Info name##_info;
        CIR_OPERATORS
#undef X
    };
};

//
// 值 → 文本
//
// 每个值类型一个 CIRFormat 特化：这个值写成什么
//
template <typename T> struct CIRFormat {
    static std::string as_string(const T& v) {
        return std::format("{}", v);
    }
};

// 后端提示只影响代码生成，dump 时给个简写
template <> struct CIRFormat<CIRBreakInfo::InfoForBackend> {
    static std::string as_string(const CIRBreakInfo::InfoForBackend& v) {
        return v.is_return_break ? "return" : "-";
    }
};

// ── 值类型 ──────────────────────────────────────────────

// 名字类字段存的是全局字符串表下标，dump 时取回文本
template <> struct CIRFormat<GlobalStringIndex> {
    static std::string as_string(GlobalStringIndex v) {
        if (v == GLOBAL_STRING_NONE) {
            return "-";
        }
        const xpString r = get_global_string(v);
        return std::string(r, static_cast<size_t>(xp_string_count(r)));
    }
};

template <> struct CIRFormat<CIRInstructionRef> {
    static std::string as_string(const CIRInstructionRef& v) {
        if (v.block_ref < 0) {
            return "-";
        }
        if (v.inst_index < 0) {
            return std::format("block#{}", v.block_ref);
        }

        return std::format("{}.{}", v.block_ref, v.inst_index);
    }
};

template <> struct CIRFormat<EnumFieldInit> {
    static std::string as_string(const EnumFieldInit& v) {
        return std::format(
            "name={} value_inst={}",
            std::format("{}", get_global_string(v.name)),
            CIRFormat<CIRInstructionRef>::as_string(v.value_inst)
        );
    }
};

template <> struct CIRFormat<ScopeRef> {
    static std::string as_string(const ScopeRef& v) {
        return std::format("{}", v.index);
    }
};

template <> struct CIRFormat<SymbolInfoRef> {
    static std::string as_string(const SymbolInfoRef& v) {
        if (v == SymbolInfoRef::INVALID_REF) {
            return "-";
        }

        return CIRFormat<xpString>::as_string(get_global_string(v->name));
    }
};

template <typename T> struct CIRFormat<Array<T>> {
    static std::string as_string(const Array<T>& v) {
        std::string out = "[";
        FOR(v) {
            if (it_index > 0) {
                out += ", ";
            }
            out += CIRFormat<T>::as_string(it);
        }
        out += "]";
        return out;
    }
};

template <> struct CIRFormat<Ast *> {
    static std::string as_string(Ast *v) {
        return std::format("{}", (const void *)v);
    }
};

template <> struct CIRFormat<TokenType> {
    static std::string as_string(TokenType v) {
        return std::format("{}", ::to_string(v));
    }
};

// ── payload ────────────────────────────────────────────
//
// 默认：payload 的每个非静态数据成员给一行 (名字, 值的文本)
//
template <typename T> struct CIRFields {
    static std::vector<std::tuple<std::string, std::string>> field_strings(
        const CIRInstruction&, const T& p
    ) {
        std::vector<std::tuple<std::string, std::string>> out;

        template for (
            constexpr auto m : std::define_static_array(
                std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current())
            )) {
            out.emplace_back(
                std::meta::identifier_of(m),
                CIRFormat<std::remove_cvref_t<decltype(p.[:m:])>>::as_string(p.[:m:])
            );
        }

        return out;
    }
};

// ident 的 symbol 在 payload 里
