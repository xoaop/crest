#pragma once

#include "ast.hpp"

struct AstVariableDecl;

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

enum class AstStmtKind {
#define AST_INFO(name) name,
    AST_STMT_INFOS
#undef AST_INFO
};

struct AstStmt : Ast {
    const AstStmtKind kind;
};

struct AstBadStmt final : AstStmt {
    AstBadStmt()
        : AstStmt{.kind = AstStmtKind::Bad} {
    }
};

// 块中只能放语句。声明和独立使用的表达式分别由 AstDeclStmt、AstExprStmt 包装。
struct AstBlockStmt final : AstStmt {
    Array<AstStmt *> statements;
    bool is_function_body;

    AstBlockStmt()
        : AstStmt{.kind = AstStmtKind::Block} {
    }
};

struct AstDeclStmt final : AstStmt {
    AstDecl *decl;

    AstDeclStmt()
        : AstStmt{.kind = AstStmtKind::Decl} {
    }
};

struct AstExprStmt final : AstStmt {
    AstExpr *expr;

    AstExprStmt()
        : AstStmt{.kind = AstStmtKind::Expr} {
    }
};

struct AstAssignmentStmt final : AstStmt {
    AstExpr *left;
    AstExpr *right;

    AstAssignmentStmt()
        : AstStmt{.kind = AstStmtKind::Assignment} {
    }
};

struct AstIfStmt final : AstStmt {
    AstExpr *condition;
    AstBlockStmt *then_block;
    AstBlockStmt *else_block;

    AstIfStmt()
        : AstStmt{.kind = AstStmtKind::If} {
    }
};

struct AstForStmt final : AstStmt {
    AstVariableDecl *iter_var;
    AstVariableDecl *index_var;
    AstExpr *iterable;
    AstExpr *iterable_end; /* 范围循环的结束表达式 */
    AstExpr *condition;
    AstBlockStmt *body;
    bool iter_by_ptr;

    AstForStmt()
        : AstStmt{.kind = AstStmtKind::For} {
    }
};

struct AstBreakStmt final : AstStmt {
    AstBreakStmt()
        : AstStmt{.kind = AstStmtKind::Break} {
    }
};

struct AstContinueStmt final : AstStmt {
    AstContinueStmt()
        : AstStmt{.kind = AstStmtKind::Continue} {
    }
};

struct AstReturnStmt final : AstStmt {
    AstExpr *expr;

    AstReturnStmt()
        : AstStmt{.kind = AstStmtKind::Return} {
    }
};

struct AstDeferStmt final : AstStmt {
    AstStmt *statement;

    AstDeferStmt()
        : AstStmt{.kind = AstStmtKind::Defer} {
    }
};

struct AstComptimeIfStmt final : AstStmt {
    AstExpr *condition;
    AstBlockStmt *then_block;
    AstBlockStmt *else_block;
    bool cond_value;

    AstComptimeIfStmt()
        : AstStmt{.kind = AstStmtKind::ComptimeIf} {
    }
};

struct AstUnderIsFileScopeStmt final : AstStmt {
    AstUnderIsFileScopeStmt()
        : AstStmt{.kind = AstStmtKind::UnderIsFileScope} {
    }
};
