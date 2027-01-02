#pragma once

#include "ast.hpp"

struct AstTypeParamDecl;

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

enum class AstDeclKind {
#define AST_INFO(name) name,
    AST_DECL_INFOS
#undef AST_INFO
};

struct AstDecl : Ast {
    const AstDeclKind kind;
};

struct AstBadDecl final : AstDecl {
    AstBadDecl()
        : AstDecl{.kind = AstDeclKind::Bad} {
    }
};

struct AstImportDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    GlobalStringIndex path = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    AstImportDecl()
        : AstDecl{.kind = AstDeclKind::Import} {
    }
};

struct AstConstDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    AstExpr *type_ast;
    AstExpr *value_ast;
    bool is_builtin;
    bool resolved;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    AstConstDecl()
        : AstDecl{.kind = AstDeclKind::Const} {
    }
};

struct AstVariableDecl final : AstDecl {
    Array<VariableBinding> bindings;
    AstExpr *expr;
    AstExpr *type_ast;
    bool no_zero_init;
    bool resolved;

    AstVariableDecl()
        : AstDecl{.kind = AstDeclKind::Variable} {
    }
};

struct AstParamDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    AstExpr *type_ast;
    AstTypeParamDecl *type_param; // 仅在此形参引入 $T 时设置，与 AstTypeParamExpr::decl
                                  // 指向同一声明。
    bool is_var_arg;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    AstParamDecl()
        : AstDecl{.kind = AstDeclKind::Param} {
    }
};

struct AstTypeParamDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    AstTypeParamDecl()
        : AstDecl{.kind = AstDeclKind::TypeParam} {
    }
};

struct AstFieldDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    AstExpr *type_ast;

    AstFieldDecl()
        : AstDecl{.kind = AstDeclKind::Field} {
    }
};

struct AstEnumFieldDecl final : AstDecl {
    GlobalStringIndex name = GLOBAL_STRING_NONE;

    AstEnumFieldDecl()
        : AstDecl{.kind = AstDeclKind::EnumField} {
    }
};
