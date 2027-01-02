#pragma once

#include "ast.hpp"

struct VariableDecl;

#define AST_STMT_INFOS                                                                             \
    AST_INFO(Bad)                                                                                  \
    AST_INFO(Block)                                                                                \
    AST_INFO(Decl)                                                                                 \
    AST_INFO(Expr)                                                                                 \
    AST_INFO(Assignment)                                                                           \
    AST_INFO(If)                                                                                   \
    AST_INFO(For)                                                                                  \
    AST_INFO(Break)                                                                                \
    AST_INFO(Continue)                                                                             \
    AST_INFO(Return)                                                                               \
    AST_INFO(Defer)                                                                                \
    AST_INFO(ComptimeIf)                                                                           \
    AST_INFO(UnderIsFileScope)

enum class StmtKind {
#define AST_INFO(name) name,
    AST_STMT_INFOS
#undef AST_INFO
};

struct AstStmt : Ast2 {
    const StmtKind kind;
};

struct BadStmt final : AstStmt {
    BadStmt() : AstStmt{.kind = StmtKind::Bad} {}
};

// 块中只能放语句。声明和独立使用的表达式分别由 DeclStmt、ExprStmt 包装。
struct BlockStmt final : AstStmt {
    Array<AstStmt *> statements{};
    bool is_function_body{};

    BlockStmt() : AstStmt{.kind = StmtKind::Block} {}
};

struct DeclStmt final : AstStmt {
    AstDecl *decl{};

    DeclStmt() : AstStmt{.kind = StmtKind::Decl} {}
};

struct ExprStmt final : AstStmt {
    AstExpr *expr{};

    ExprStmt() : AstStmt{.kind = StmtKind::Expr} {}
};

struct AssignmentStmt final : AstStmt {
    AstExpr *left{};
    AstExpr *right{};

    AssignmentStmt() : AstStmt{.kind = StmtKind::Assignment} {}
};

struct IfStmt final : AstStmt {
    AstExpr *condition{};
    BlockStmt *then_block{};
    BlockStmt *else_block{};

    IfStmt() : AstStmt{.kind = StmtKind::If} {}
};

struct ForStmt final : AstStmt {
    VariableDecl *iter_var{};
    VariableDecl *index_var{};
    AstExpr *iterable{};
    AstExpr *iterable_end{}; /* 范围循环的结束表达式 */
    AstExpr *condition{};
    BlockStmt *body{};
    bool iter_by_ptr{};

    ForStmt() : AstStmt{.kind = StmtKind::For} {}
};

struct BreakStmt final : AstStmt {
    BreakStmt() : AstStmt{.kind = StmtKind::Break} {}
};

struct ContinueStmt final : AstStmt {
    ContinueStmt() : AstStmt{.kind = StmtKind::Continue} {}
};

struct ReturnStmt final : AstStmt {
    AstExpr *expr{};

    ReturnStmt() : AstStmt{.kind = StmtKind::Return} {}
};

struct DeferStmt final : AstStmt {
    AstStmt *statement{};

    DeferStmt() : AstStmt{.kind = StmtKind::Defer} {}
};

struct ComptimeIfStmt final : AstStmt {
    AstExpr *condition{};
    BlockStmt *then_block{};
    BlockStmt *else_block{};

    ComptimeIfStmt() : AstStmt{.kind = StmtKind::ComptimeIf} {}
};

struct UnderIsFileScopeStmt final : AstStmt {
    UnderIsFileScopeStmt() : AstStmt{.kind = StmtKind::UnderIsFileScope} {}
};
