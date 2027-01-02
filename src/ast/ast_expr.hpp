#pragma once

#include "ast.hpp"

struct AstParamDecl;
struct AstTypeParamDecl;
struct AstFieldDecl;
struct AstConstDecl;
struct AstBlockStmt;

struct StructInitField {
    GlobalStringIndex name = GLOBAL_STRING_NONE; // 位置初始化时省略名字
    AstExpr *expr;
};

#define AST_NAMED_EXPR_INFOS                                                                       \
    AST_INFO(Function)                                                                             \
    AST_INFO(Struct)                                                                               \
    AST_INFO(Union)                                                                                \
    AST_INFO(Enum)

#define AST_EXPR_INFOS                                                                             \
    AST_INFO(Bad)                                                                                  \
    AST_INFO(Ident)                                                                                \
    AST_INFO(Constant)                                                                             \
    AST_INFO(StringLiteral)                                                                        \
    AST_INFO(TypeParam)                                                                            \
    AST_INFO(Unary)                                                                                \
    AST_INFO(Binary)                                                                               \
    AST_INFO(If)                                                                                   \
    AST_INFO(FunctionCall)                                                                         \
    AST_INFO(FieldAccess)                                                                          \
    AST_INFO(Index)                                                                                \
    AST_INFO(Cast)                                                                                 \
    AST_INFO(ArrayInit)                                                                            \
    AST_INFO(StructInit)                                                                           \
    AST_INFO(PointerType)                                                                          \
    AST_INFO(SliceType)                                                                            \
    AST_INFO(ArrayType)                                                                            \
    AST_INFO(AnonStructType)                                                                       \
    AST_INFO(FunctionType)                                                                         \
    AST_NAMED_EXPR_INFOS

enum class AstExprKind {
#define AST_INFO(name) name,
    AST_EXPR_INFOS
#undef AST_INFO
};

struct AstExpr : Ast {
    const AstExprKind kind;
};

// 常量声明可以给这四类表达式命名。
struct AstNamedExpr : AstExpr {
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;
};

struct AstBadExpr final : AstExpr {
    AstBadExpr()
        : AstExpr{.kind = AstExprKind::Bad} {
    }
};

struct AstIdentExpr final : AstExpr {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    AstIdentExpr()
        : AstExpr{.kind = AstExprKind::Ident} {
    }
};

struct AstConstantExpr final : AstExpr {
    Value value;

    AstConstantExpr()
        : AstExpr{.kind = AstExprKind::Constant} {
    }
};

struct AstStringLiteralExpr final : AstExpr {
    GlobalStringIndex str = GLOBAL_STRING_NONE;

    AstStringLiteralExpr()
        : AstExpr{.kind = AstExprKind::StringLiteral} {
    }
};

struct AstTypeParamExpr final : AstExpr {
    AstTypeParamDecl *decl;

    AstTypeParamExpr()
        : AstExpr{.kind = AstExprKind::TypeParam} {
    }
};

struct AstUnaryExpr final : AstExpr {
    TokenType op;
    AstExpr *operand;

    AstUnaryExpr()
        : AstExpr{.kind = AstExprKind::Unary} {
    }
};

struct AstBinaryExpr final : AstExpr {
    TokenType op;
    AstExpr *left;
    AstExpr *right;

    AstBinaryExpr()
        : AstExpr{.kind = AstExprKind::Binary} {
    }
};

struct AstIfExpr final : AstExpr {
    AstExpr *condition;
    AstExpr *then_expr;
    AstExpr *else_expr;

    AstIfExpr()
        : AstExpr{.kind = AstExprKind::If} {
    }
};

struct AstFunctionCallExpr final : AstExpr {
    AstExpr *callee;
    Array<AstExpr *> args;

    AstFunctionCallExpr()
        : AstExpr{.kind = AstExprKind::FunctionCall} {
    }
};

struct AstFieldAccessExpr final : AstExpr {
    AstExpr *parent;
    GlobalStringIndex field_name = GLOBAL_STRING_NONE;

    AstFieldAccessExpr()
        : AstExpr{.kind = AstExprKind::FieldAccess} {
    }
};

struct AstIndexExpr final : AstExpr {
    AstExpr *base;
    AstExpr *index_expr;

    AstIndexExpr()
        : AstExpr{.kind = AstExprKind::Index} {
    }
};

struct AstCastExpr final : AstExpr {
    AstExpr *expr;
    AstExpr *target_type_ast;

    AstCastExpr()
        : AstExpr{.kind = AstExprKind::Cast} {
    }
};

struct AstArrayInitExpr final : AstExpr {
    Array<AstExpr *> elements;

    AstArrayInitExpr()
        : AstExpr{.kind = AstExprKind::ArrayInit} {
    }
};

struct AstStructInitExpr final : AstExpr {
    AstExpr *type_ast;
    Array<StructInitField> fields;

    AstStructInitExpr()
        : AstExpr{.kind = AstExprKind::StructInit} {
    }
};

struct AstPointerTypeExpr final : AstExpr {
    AstExpr *pointed_type_ast;

    AstPointerTypeExpr()
        : AstExpr{.kind = AstExprKind::PointerType} {
    }
};

struct AstSliceTypeExpr final : AstExpr {
    AstExpr *element_type_ast;

    AstSliceTypeExpr()
        : AstExpr{.kind = AstExprKind::SliceType} {
    }
};

struct AstArrayTypeExpr final : AstExpr {
    AstExpr *element_type_ast;
    AstExpr *count_expr;

    AstArrayTypeExpr()
        : AstExpr{.kind = AstExprKind::ArrayType} {
    }
};

struct AstAnonStructTypeExpr final : AstExpr {
    Array<AstExpr *> field_types;

    AstAnonStructTypeExpr()
        : AstExpr{.kind = AstExprKind::AnonStructType} {
    }
};

struct AstFunctionTypeExpr final : AstExpr {
    Array<AstExpr *> param_types;
    AstExpr *return_type_ast;
    bool is_extern_c;

    AstFunctionTypeExpr()
        : AstExpr{.kind = AstExprKind::FunctionType} {
    }
};

struct AstFunctionExpr final : AstNamedExpr {
    Array<AstParamDecl *> params;
    AstBlockStmt *block;
    AstExpr *return_type_ast;
    bool is_extern_c;
    bool is_comptime;
    bool infer_return_type;
    bool is_builtin;

    AstFunctionExpr()
        : AstNamedExpr{AstExpr{.kind = AstExprKind::Function}} {
    }
};

struct AstStructExpr final : AstNamedExpr {
    Array<AstFieldDecl *> fields;
    Array<AstConstDecl *> const_decls;
    AstExpr *align_ast;

    AstStructExpr()
        : AstNamedExpr{AstExpr{.kind = AstExprKind::Struct}} {
    }
};

struct AstUnionExpr final : AstNamedExpr {
    Array<AstFieldDecl *> fields;

    AstUnionExpr()
        : AstNamedExpr{AstExpr{.kind = AstExprKind::Union}} {
    }
};

struct AstEnumExpr final : AstNamedExpr {
    AstExpr *type_ast;
    Array<AstDecl *> fields; /* AstEnumFieldDecl or AstConstDecl */

    AstEnumExpr()
        : AstNamedExpr{AstExpr{.kind = AstExprKind::Enum}} {
    }
};

inline bool is_named_expr(const AstExpr *expr) {
    switch (expr->kind) {
#define AST_INFO(name)                                                                             \
    case AstExprKind::name:                                                                        \
        return true;
        AST_NAMED_EXPR_INFOS
#undef AST_INFO
        default:
            return false;
    }
}
