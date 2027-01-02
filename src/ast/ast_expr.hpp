#pragma once

#include "ast.hpp"

struct ParamDecl;
struct TypeParamDecl;
struct FieldDecl;
struct ConstDecl;
struct BlockStmt;

struct StructInitField {
    GlobalStringIndex name = GLOBAL_STRING_NONE; // 位置初始化时省略名字
    AstExpr *expr{};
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

enum class ExprKind {
#define AST_INFO(name) name,
    AST_EXPR_INFOS
#undef AST_INFO
};

struct AstExpr : Ast2 {
    const ExprKind kind;
};

// 常量声明可以给这四类表达式命名。
struct NamedExpr : AstExpr {
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;
};

struct BadExpr final : AstExpr {
    BadExpr() : AstExpr{.kind = ExprKind::Bad} {}
};

struct IdentExpr final : AstExpr {
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    SymbolInfoRef symbol = SymbolInfoRef::INVALID_REF;

    IdentExpr() : AstExpr{.kind = ExprKind::Ident} {}
};

struct ConstantExpr final : AstExpr {
    Value value{};

    ConstantExpr() : AstExpr{.kind = ExprKind::Constant} {}
};

struct StringLiteralExpr final : AstExpr {
    GlobalStringIndex str = GLOBAL_STRING_NONE;

    StringLiteralExpr() : AstExpr{.kind = ExprKind::StringLiteral} {}
};

struct TypeParamExpr final : AstExpr {
    TypeParamDecl *decl{};

    TypeParamExpr() : AstExpr{.kind = ExprKind::TypeParam} {}
};

struct UnaryExpr final : AstExpr {
    TokenType op{};
    AstExpr *operand{};

    UnaryExpr() : AstExpr{.kind = ExprKind::Unary} {}
};

struct BinaryExpr final : AstExpr {
    TokenType op{};
    AstExpr *left{};
    AstExpr *right{};

    BinaryExpr() : AstExpr{.kind = ExprKind::Binary} {}
};

struct IfExpr final : AstExpr {
    AstExpr *condition{};
    AstExpr *then_expr{};
    AstExpr *else_expr{};

    IfExpr() : AstExpr{.kind = ExprKind::If} {}
};

struct FunctionCallExpr final : AstExpr {
    AstExpr *callee{};
    Array<AstExpr *> args{};

    FunctionCallExpr() : AstExpr{.kind = ExprKind::FunctionCall} {}
};

struct FieldAccessExpr final : AstExpr {
    AstExpr *parent{};
    GlobalStringIndex field_name = GLOBAL_STRING_NONE;

    FieldAccessExpr() : AstExpr{.kind = ExprKind::FieldAccess} {}
};

struct IndexExpr final : AstExpr {
    AstExpr *base{};
    AstExpr *index_expr{};

    IndexExpr() : AstExpr{.kind = ExprKind::Index} {}
};

struct CastExpr final : AstExpr {
    AstExpr *expr{};
    AstExpr *target_type_ast{};

    CastExpr() : AstExpr{.kind = ExprKind::Cast} {}
};

struct ArrayInitExpr final : AstExpr {
    Array<AstExpr *> elements{};

    ArrayInitExpr() : AstExpr{.kind = ExprKind::ArrayInit} {}
};

struct StructInitExpr final : AstExpr {
    AstExpr *type_ast{};
    Array<StructInitField> fields{};

    StructInitExpr() : AstExpr{.kind = ExprKind::StructInit} {}
};

struct PointerTypeExpr final : AstExpr {
    AstExpr *pointed_type_ast{};

    PointerTypeExpr() : AstExpr{.kind = ExprKind::PointerType} {}
};

struct SliceTypeExpr final : AstExpr {
    AstExpr *element_type_ast{};

    SliceTypeExpr() : AstExpr{.kind = ExprKind::SliceType} {}
};

struct ArrayTypeExpr final : AstExpr {
    AstExpr *element_type_ast{};
    AstExpr *count_expr{};

    ArrayTypeExpr() : AstExpr{.kind = ExprKind::ArrayType} {}
};

struct AnonStructTypeExpr final : AstExpr {
    Array<AstExpr *> field_types{};

    AnonStructTypeExpr() : AstExpr{.kind = ExprKind::AnonStructType} {}
};

struct FunctionTypeExpr final : AstExpr {
    Array<AstExpr *> param_types{};
    AstExpr *return_type_ast{};
    bool is_extern_c{};

    FunctionTypeExpr() : AstExpr{.kind = ExprKind::FunctionType} {}
};

struct FunctionExpr final : NamedExpr {
    Array<ParamDecl *> params{};
    AstExpr *return_type_ast{};
    BlockStmt *block{};
    bool is_extern_c{};
    bool is_comptime{};
    bool infer_return_type{};
    bool is_builtin{};

    FunctionExpr() : NamedExpr{AstExpr{.kind = ExprKind::Function}} {}
};

struct StructExpr final : NamedExpr {
    Array<FieldDecl *> fields{};
    Array<ConstDecl *> const_decls{};
    AstExpr *align_ast{};

    StructExpr() : NamedExpr{AstExpr{.kind = ExprKind::Struct}} {}
};

struct UnionExpr final : NamedExpr {
    Array<FieldDecl *> fields{};

    UnionExpr() : NamedExpr{AstExpr{.kind = ExprKind::Union}} {}
};

struct EnumExpr final : NamedExpr {
    AstExpr *type_ast{};
    Array<AstDecl *> fields{}; /* EnumFieldDecl or ConstDecl */

    EnumExpr() : NamedExpr{AstExpr{.kind = ExprKind::Enum}} {}
};

inline bool is_named_expr(const AstExpr *expr) {
    switch (expr->kind) {
#define AST_INFO(name) case ExprKind::name: return true;
        AST_NAMED_EXPR_INFOS
#undef AST_INFO
        default:
            return false;
    }
}
