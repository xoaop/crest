#pragma once

#include <optional>
#include <functional>
#include <type_traits>

#include "xoaop.h"
#include "common.hpp"
#include "global_string.hpp"
#include "cir_instruction_ref.hpp"
#include "cir_inst_result_ref.hpp"
#include "scope_ref.hpp"
#include "symbol_info_ref.hpp"

#include "value.hpp"

struct AstFile;
struct Ast;
struct Scope;

enum class SymbolState {
    Unsolved, // 还未解析
    Solving,  // 正在解析中, 用于检测循环依赖
    Solved,   // 已经解析完成
    Error     // 定义求值失败
};

enum class ValueStoreType {
    Nothing,
    InSymbolInfo,
    InCIRInstruction,
};

struct SymbolInfo {
    GlobalStringIndex name;
    SymbolState state;
    AstFile *file;
    Ast *ast;
    ScopeRef scope = ScopeRef::INVALID_REF;

    bool no_shadow = false; // true = 不可被遮蔽，子 scope 不能出现同名符号

    ValueStoreType value_store_type;

public: // @NOTE: 注意使用
    union {
        Value value;
        CIRInstResultRef inst_key; // 该符号是由哪个CIR指令定义的,
                                   // 用于在求值过程中定位到唯一的符号定义, 以便处理循环依赖等情况
    };

public:
    SymbolInfo();
    SymbolInfo(const SymbolInfo& other);
    SymbolInfo& operator=(const SymbolInfo& other);

    CIRInstResultRef val_as_inst_key() const;
    CIRInstResult result(std::optional<FuncCallKey> key = std::nullopt) const;
    void val(Value new_val);
    void val(CIRInstResultRef new_key);

    bool is_var_decl();
    bool is_const_decl();
    bool is_const_decl_and_func();
    bool is_built_in();
    bool has_val() const;
};

SymbolInfo make_symbol(
    GlobalStringIndex name, Value value, AstFile *file, Ast *ast
);
SymbolInfo make_symbol(GlobalStringIndex name, AstFile *file, Ast *ast);

struct SymbolTable {
    xpHashMap<GlobalStringIndex, SymbolInfoRef> symbols;
};
SymbolTable make_symbol_table(xpAllocator allocator);

void add_symbol(SymbolTable *table, GlobalStringIndex name, SymbolInfoRef info);
SymbolInfoRef *find_symbol(SymbolTable *table, GlobalStringIndex name);

// formatter
template <> struct std::formatter<SymbolInfo> {
    constexpr auto parse(std::format_parse_context& ctx) {
        return ctx.begin();
    }

    template <typename FormatContext>
    auto format(const SymbolInfo& symbol_info, FormatContext& ctx) const {
        return std::format_to(
            ctx.out(),
            "SymbolInfo {{ name: '{}', state '{}' }}",
            get_global_string(symbol_info.name),
            to_string(symbol_info.state)
        );
    }
};

template <> struct std::formatter<SymbolTable> {
    constexpr auto parse(std::format_parse_context& ctx) {
        return ctx.begin();
    }

    template <typename FormatContext>
    auto format(const SymbolTable& symbol_table, FormatContext& ctx) const {
        for (const auto& entry : symbol_table.symbols) {
            std::format_to(
                ctx.out(), "  '{}': {}\n", get_global_string(entry.key), *entry.value
            );
        }
        return ctx.out();
    }
};
