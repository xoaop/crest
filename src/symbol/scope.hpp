#pragma once

#include "xoaop.h"

#include <optional>

#include "symbol.hpp"
#include "scope_ref.hpp"
#include "symbol_info_ref.hpp"
// 前向声明AST，不需要引入完整头文件
struct Ast;
enum TypeKind : int;

enum class ScopeType {

    // 全局作用域, 包括:
    // 内置类型, 如string
    Global,

    // 文件对外可见作用域，包括:
    // 文件自身 public 声明，以及 public import 的文件
    PublicFile,

    // 文件内部作用域，包括:
    // #under_is_file_scope 下的声明和 import
    File,

    // 函数的Block, 包括:
    // 函数参数变量
    Function,

    // 不是函数的Block
    Block,

    // 循环块
    LoopBlock,

    // struct块
    StructBlock,

    // enum块
    EnumBlock,

    // union块
    UnionBlock,
};

inline const char *to_string(ScopeType t) {
    switch (t) {
        case ScopeType::Global:
            return "Global";
        case ScopeType::PublicFile:
            return "PublicFile";
        case ScopeType::File:
            return "File";
        case ScopeType::Function:
            return "Function";
        case ScopeType::Block:
            return "Block";
        case ScopeType::LoopBlock:
            return "LoopBlock";
        case ScopeType::StructBlock:
            return "StructBlock";
        case ScopeType::EnumBlock:
            return "EnumBlock";
        case ScopeType::UnionBlock:
            return "UnionBlock";
        default:
            return "Unknown";
    }
}

struct ScopeIterator;

struct Scope {
    ScopeType scope_type;

    SymbolTable symbols;
    ScopeRef parent;            // 根 scope 无父，可空
    Array<ScopeRef> kid_scopes; // 注入的作用域，查找时排在自身符号之后、父作用域之前

    xpHashMap<const Ast *, ScopeRef> ast_to_scope;
    Array<ScopeRef> children;

    ScopeIterator begin() const;
    ScopeIterator end() const;
};

struct ScopeIterator {
    struct ScopeEntry {
        const GlobalStringIndex& name;
        const SymbolInfo& value;
    };

    xpHashMapIterator<GlobalStringIndex, SymbolInfoRef> outer;

    ScopeIterator(xpHashMapIterator<GlobalStringIndex, SymbolInfoRef> it) {
        outer = it;
    }

    bool operator!=(const ScopeIterator& other) const {
        return outer != other.outer;
    }

    ScopeEntry operator*() const;

    void operator++() {
        ++outer;
    }
};

Scope make_scope(ScopeRef parent, ScopeType type, xpAllocator allocator);
ScopeRef alloc_scope(
    Array<Scope> *all_scopes,
    ScopeRef parent,
    ScopeType type,
    xpAllocator allocator,
    const Ast *owner_ast = nullptr
);

void add_sub_scope(Scope *parent, ScopeRef child, const Ast *owner_ast = nullptr);

Scope *get_upper_scope_with_type(
    Scope *scope, ScopeType type, std::optional<ScopeType> stop_at = std::nullopt
);

SymbolInfoRef add_symbol_to_scope(Scope *scope, GlobalStringIndex symbol_ident, SymbolInfo info);
SymbolInfoRef add_symbol_to_scope(Scope *scope, SymbolInfo info);

SymbolInfoRef find_symbol_ref_until_global(ScopeRef scope, GlobalStringIndex symbol_ident);
SymbolInfoRef find_symbol_ref_curr(ScopeRef scope, GlobalStringIndex symbol_ident);
SymbolInfoRef find_symbol_ref_until(
    ScopeType top_scope_type, ScopeRef scope, GlobalStringIndex symbol_ident
);

ScopeRef try_enter_scope(Scope *parent, const Ast *ast_for_child_scope);
ScopeRef try_exit_scope(Scope *current);

void print_scope_tree(Scope *scope, int indent = 0);

template <> struct std::formatter<Scope> {
    constexpr auto parse(std::format_parse_context& ctx) {
        return ctx.begin();
    }

    auto format(const Scope& scope, std::format_context& ctx) const {
        return std::format_to(
            ctx.out(),
            "Scope {{ type: {}, symbols: [\n{}] }}",
            to_string(scope.scope_type),
            scope.symbols
        );
    }
};
