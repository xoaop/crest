#pragma once

#include "ast_decl.hpp"
#include "ast_expr.hpp"
#include "ast_stmt.hpp"

// 返回 false 结束整次遍历。要跳过子树，直接返回 true。
struct AstVisitor {
    virtual ~AstVisitor() = default;

    bool visit_ast(AstExpr *expr) {
        switch (expr->kind) {
#define AST_INFO(name)                                                                             \
    case AstExprKind::name:                                                                        \
        return visit(static_cast<Ast##name##Expr *>(expr));
            AST_EXPR_INFOS
#undef AST_INFO
        }
        UNREACHABLE();
    }

    bool visit_ast(AstStmt *stmt) {
        switch (stmt->kind) {
#define AST_INFO(name)                                                                             \
    case AstStmtKind::name:                                                                        \
        return visit(static_cast<Ast##name##Stmt *>(stmt));
            AST_STMT_INFOS
#undef AST_INFO
        }
        UNREACHABLE();
    }

    bool visit_ast(AstDecl *decl) {
        switch (decl->kind) {
#define AST_INFO(name)                                                                             \
    case AstDeclKind::name:                                                                        \
        return visit(static_cast<Ast##name##Decl *>(decl));
            AST_DECL_INFOS
#undef AST_INFO
        }
        UNREACHABLE();
    }

    virtual bool visit(AstBadExpr *) {
        return true;
    }
    virtual bool visit(AstIdentExpr *) {
        return true;
    }
    virtual bool visit(AstConstantExpr *) {
        return true;
    }
    virtual bool visit(AstStringLiteralExpr *) {
        return true;
    }

    virtual bool visit(AstTypeParamExpr *) {
        // decl 由 AstParamDecl::type_param 访问。
        return true;
    }

    virtual bool visit(AstUnaryExpr *expr) {
        return visit_ast(expr->operand);
    }

    virtual bool visit(AstBinaryExpr *expr) {
        return visit_ast(expr->left) && visit_ast(expr->right);
    }

    virtual bool visit(AstIfExpr *expr) {
        return visit_ast(expr->condition) && visit_ast(expr->then_expr)
            && visit_ast(expr->else_expr);
    }

    virtual bool visit(AstFunctionCallExpr *expr) {
        if (!visit_ast(expr->callee)) {
            return false;
        }
        for (auto *child : expr->args) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstFieldAccessExpr *expr) {
        return visit_ast(expr->parent);
    }

    virtual bool visit(AstIndexExpr *expr) {
        return visit_ast(expr->base) && visit_ast(expr->index_expr);
    }

    virtual bool visit(AstCastExpr *expr) {
        return visit_ast(expr->expr) && visit_ast(expr->target_type_ast);
    }

    virtual bool visit(AstArrayInitExpr *expr) {
        for (auto *child : expr->elements) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstStructInitExpr *expr) {
        if (expr->type_ast != nullptr && !visit_ast(expr->type_ast)) {
            return false;
        }
        for (auto& field : expr->fields) {
            if (!visit_ast(field.expr)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstPointerTypeExpr *expr) {
        return visit_ast(expr->pointed_type_ast);
    }

    virtual bool visit(AstSliceTypeExpr *expr) {
        return visit_ast(expr->element_type_ast);
    }

    virtual bool visit(AstArrayTypeExpr *expr) {
        return visit_ast(expr->element_type_ast) && visit_ast(expr->count_expr);
    }

    virtual bool visit(AstAnonStructTypeExpr *expr) {
        for (auto *child : expr->field_types) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstFunctionTypeExpr *expr) {
        for (auto *child : expr->param_types) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return visit_ast(expr->return_type_ast);
    }

    virtual bool visit(AstFunctionExpr *expr) {
        for (auto *child : expr->params) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        if (expr->block != nullptr && !visit_ast(expr->block)) {
            return false;
        }
        return expr->return_type_ast == nullptr || visit_ast(expr->return_type_ast);
    }

    virtual bool visit(AstStructExpr *expr) {
        for (auto *child : expr->fields) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        for (auto *child : expr->const_decls) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return expr->align_ast == nullptr || visit_ast(expr->align_ast);
    }

    virtual bool visit(AstUnionExpr *expr) {
        for (auto *child : expr->fields) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstEnumExpr *expr) {
        if (expr->type_ast != nullptr && !visit_ast(expr->type_ast)) {
            return false;
        }
        for (auto *child : expr->fields) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstBadStmt *) {
        return true;
    }

    virtual bool visit(AstBlockStmt *stmt) {
        for (auto *child : stmt->statements) {
            if (!visit_ast(child)) {
                return false;
            }
        }
        return true;
    }

    virtual bool visit(AstDeclStmt *stmt) {
        return visit_ast(stmt->decl);
    }

    virtual bool visit(AstExprStmt *stmt) {
        return visit_ast(stmt->expr);
    }

    virtual bool visit(AstAssignmentStmt *stmt) {
        return visit_ast(stmt->left) && visit_ast(stmt->right);
    }

    virtual bool visit(AstIfStmt *stmt) {
        if (!visit_ast(stmt->condition)) {
            return false;
        }
        if (!visit_ast(stmt->then_block)) {
            return false;
        }
        return stmt->else_block == nullptr || visit_ast(stmt->else_block);
    }

    virtual bool visit(AstForStmt *stmt) {
        if (stmt->iter_var != nullptr && !visit_ast(stmt->iter_var)) {
            return false;
        }
        if (stmt->index_var != nullptr && !visit_ast(stmt->index_var)) {
            return false;
        }
        if (stmt->iterable != nullptr && !visit_ast(stmt->iterable)) {
            return false;
        }
        if (stmt->iterable_end != nullptr && !visit_ast(stmt->iterable_end)) {
            return false;
        }
        if (stmt->condition != nullptr && !visit_ast(stmt->condition)) {
            return false;
        }
        return visit_ast(stmt->body);
    }

    virtual bool visit(AstBreakStmt *) {
        return true;
    }
    virtual bool visit(AstContinueStmt *) {
        return true;
    }

    virtual bool visit(AstReturnStmt *stmt) {
        return stmt->expr == nullptr || visit_ast(stmt->expr);
    }

    virtual bool visit(AstDeferStmt *stmt) {
        return visit_ast(stmt->statement);
    }

    virtual bool visit(AstComptimeIfStmt *stmt) {
        if (!visit_ast(stmt->condition)) {
            return false;
        }
        if (!visit_ast(stmt->then_block)) {
            return false;
        }
        return stmt->else_block == nullptr || visit_ast(stmt->else_block);
    }

    virtual bool visit(AstUnderIsFileScopeStmt *) {
        return true;
    }
    virtual bool visit(AstBadDecl *) {
        return true;
    }
    virtual bool visit(AstImportDecl *) {
        return true;
    }

    virtual bool visit(AstConstDecl *decl) {
        if (decl->type_ast != nullptr && !visit_ast(decl->type_ast)) {
            return false;
        }
        return decl->value_ast == nullptr || visit_ast(decl->value_ast);
    }

    virtual bool visit(AstVariableDecl *decl) {
        if (decl->expr != nullptr && !visit_ast(decl->expr)) {
            return false;
        }
        return decl->type_ast == nullptr || visit_ast(decl->type_ast);
    }

    virtual bool visit(AstParamDecl *decl) {
        if (decl->type_ast != nullptr && !visit_ast(decl->type_ast)) {
            return false;
        }
        return decl->type_param == nullptr || visit_ast(decl->type_param);
    }

    virtual bool visit(AstTypeParamDecl *) {
        return true;
    }

    virtual bool visit(AstFieldDecl *decl) {
        return visit_ast(decl->type_ast);
    }

    virtual bool visit(AstEnumFieldDecl *) {
        return true;
    }
};
