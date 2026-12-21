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

    // package作用域, 包括:
    // 包下所有文件的所有函数声明, 结构体声明
    Package,

    // 文件作用域， 包括:
    // import的package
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
        case ScopeType::Package:
            return "Package";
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

    xpHashMap<Ast *, ScopeRef> ast_to_scope;
    Array<ScopeRef> children;

    ScopeIterator begin() const;
    ScopeIterator end() const;

    SymbolInfo& operator[](GlobalStringIndex name);
};

struct ScopeIterator {
    struct ScopeEntry {
        const GlobalStringIndex& name;
        const SymbolInfo& value;
    };

    xpHashMapIterator<GlobalStringIndex, SymbolInfo> outer;

    ScopeIterator(xpHashMapIterator<GlobalStringIndex, SymbolInfo> it) {
        outer = it;
    }

    bool operator!=(const ScopeIterator& other) const {
        return outer != other.outer;
    }

    ScopeEntry operator*() const {
        return ScopeEntry{outer->key, outer->value};
    }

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
    Ast *owner_ast = nullptr
);

void add_sub_scope(Scope *parent, ScopeRef child, Ast *owner_ast = nullptr);

Scope *get_upper_scope_with_type(
    Scope *scope, ScopeType type, std::optional<ScopeType> stop_at = std::nullopt
);

void add_symbol_to_scope(Scope *scope, GlobalStringIndex symbol_ident, SymbolInfo info);
void add_symbol_to_scope(Scope *scope, SymbolInfo info);

SymbolInfo *find_symbol_curr(Scope *scope, GlobalStringIndex symbol_ident);
SymbolInfo *find_symbol_until(
    ScopeType top_scope_type, Scope *scope, GlobalStringIndex symbol_ident
);
SymbolInfo *find_symbol_until_global(Scope *scope, GlobalStringIndex symbol_ident);
SymbolInfo *find_symbol_curr_spec_v(
    Scope *scope, GlobalStringIndex symbol_ident, TypeKind type_kind
);
SymbolInfo *find_symbol_until_spec_v(
    ScopeType top_scope_type, Scope *scope, GlobalStringIndex symbol_ident, TypeKind type_kind
);

SymbolInfoRef find_symbol_ref_until_global(ScopeRef scope, GlobalStringIndex symbol_ident);
SymbolInfoRef find_symbol_ref_curr(ScopeRef scope, GlobalStringIndex symbol_ident);
SymbolInfoRef find_symbol_ref_until(
    ScopeType top_scope_type, ScopeRef scope, GlobalStringIndex symbol_ident
);

ScopeRef try_enter_scope(Scope *parent, Ast *ast_for_child_scope);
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
