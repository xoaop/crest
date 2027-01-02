#pragma once

#include "ast.hpp"

struct TypeParamDecl;

// a, b := f() 共享一个初始化表达式，每个名字各自绑定符号。
struct VariableBinding {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;
};

#define AST_DECL_INFOS                                                                             \
    AST_INFO(Bad)                                                                                  \
    AST_INFO(Import)                                                                               \
    AST_INFO(Const)                                                                                \
    AST_INFO(Variable)                                                                             \
    AST_INFO(Param)                                                                                \
    AST_INFO(TypeParam)                                                                            \
    AST_INFO(Field)                                                                                \
    AST_INFO(EnumField)

enum class DeclKind {
#define AST_INFO(name) name,
    AST_DECL_INFOS
#undef AST_INFO
};

struct AstDecl : Ast2 {
    const DeclKind kind;
};

struct BadDecl final : AstDecl {
    BadDecl() : AstDecl{.kind = DeclKind::Bad} {}
};

struct ImportDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    GlobalStringIndex path = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    ImportDecl() : AstDecl{.kind = DeclKind::Import} {}
};

struct ConstDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    AstExpr *type_ast{};
    AstExpr *value_ast{};
    bool is_builtin{};
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    ConstDecl() : AstDecl{.kind = DeclKind::Const} {}
};

struct VariableDecl final : AstDecl {
    Array<VariableBinding> bindings{};
    AstExpr *type_ast{};
    AstExpr *expr{};
    bool no_zero_init{};

    VariableDecl() : AstDecl{.kind = DeclKind::Variable} {}
};

struct ParamDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    AstExpr *type_ast{};
    TypeParamDecl *type_param{}; // 仅在此形参引入 $T 时设置，与 TypeParamExpr::decl 指向同一声明。
    bool is_var_arg{};
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    ParamDecl() : AstDecl{.kind = DeclKind::Param} {}
};

struct TypeParamDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    TypeParamDecl() : AstDecl{.kind = DeclKind::TypeParam} {}
};

struct FieldDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    AstExpr *type_ast{};

    FieldDecl() : AstDecl{.kind = DeclKind::Field} {}
};

struct EnumFieldDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;

    EnumFieldDecl() : AstDecl{.kind = DeclKind::EnumField} {}
};
