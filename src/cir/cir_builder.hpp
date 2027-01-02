#pragma once

#include <optional>
#include <utility>

#include "xoaop.h"
#include "array.hpp"
#include "value.hpp"
#include "ast_file.hpp"
#include "ast_decl.hpp"
#include "ast_expr.hpp"
#include "ast_stmt.hpp"
#include "span.hpp"
#include "scope.hpp"

#include "dag.hpp"
#include "stable_ordered_array.hpp"

#include "cir_package.hpp"

struct CIRBuilder;

struct CIRBuildContext {
    static CIRBuildContext init(xpAllocator allocator, ScopeRef scope, CIRBlockRef block);
    static void free(CIRBuildContext& ctx);

    xpAllocator allocator;

    CIRPackageRef pkg = nullptr;
    CIRFunctionDeclInfo *func;
    CIRInstructionRef func_body_block; // 函数体 Block 指令，return 就是 break 到此 block
    ScopeRef scope;
    bool building_return_type_decl = false; // 正在构建 return <type-decl>，声明块内发
                                            // PublishReturnValue
    isize internal_var_serial = 0;          // 编译器内部变量名编号（名不可词法化，用户不可声明）

    Array<CIRBlockRef> block_stack;
    Array<CIRInstructionRef> loop_body_block_stack; // 目前用于continue知道目标在哪
    Array<CIRInstructionRef> loop_stack;            // 目前用于break知道目标在哪

    xpHashMap<ScopeRef, Array<const AstStmt *>> scope_defered_stmts; // 各作用域收集到的 defer
};

struct ScopeGuard {
    CIRBuildContext *ctx;
    bool entered;

    ScopeGuard(CIRBuildContext& ctx, const Ast *ast);
    ~ScopeGuard();
};

struct CIRBuilder {
    static CIRInstructionRef build_inst_for_const_decl(
        CIRBuildContext& ctx, const AstConstDecl *const_decl_ast
    );
    static CIRInstructionRef build_inst_for_const_decl(const AstConstDecl *const_decl_ast);
    static CIRInstructionRef build_inst_for_import_decl(
        CIRBuildContext& ctx, const AstImportDecl *import_ast
    );
    static CIRInstructionRef build_inst_for_import_decl(const AstImportDecl *import_ast);
    static CIRInstructionRef build_inst_for_global_var_decl(const AstVariableDecl *var_decl_ast);
    static CIRInstructionRef build_inst_for_symbol_decl(SymbolInfoRef symbol);
    static CIRInstructionRef build_func_decl(
        CIRBuildContext& ctx, const AstFunctionExpr *fd, std::optional<SymbolInfoRef> func_sym
    );
    static CIRInstructionRef build_inst_for_ast_block(
        CIRBuildContext& ctx,
        const AstBlockStmt *block_ast,
        bool new_ir_block,
        bool emit_in_parent = true,
        CIRBlockRef *out_block = nullptr
    );
    static CIRInstructionRef build_inst_for_stmt(CIRBuildContext& ctx, const AstStmt *stmt);
    static CIRInstructionRef build_inst_for_expr(
        CIRBuildContext& ctx,
        const AstExpr *expr,
        CIRInstructionRef expected_type_inst = INVALID_INST
    );
    static CIRInstructionRef build_block_ref_inst_for_expr(
        CIRBuildContext& ctx,
        const AstExpr *expr,
        bool is_comptime_block,
        bool immediate_eval,
        CIRInstructionRef expected_type_inst = INVALID_INST
    );
    static CIRBlockRef build_block_inst_for_expr(
        CIRBuildContext& ctx,
        const AstExpr *expr,
        bool is_comptime_block,
        bool immediate_eval,
        CIRInstructionRef expected_type_inst = INVALID_INST
    );
    static CIRInstructionRef build_ptr_inst_for_expr(CIRBuildContext& ctx, const AstExpr *expr);

    static CIRInstructionRef build_inst_for_var_decl(
        CIRBuildContext& ctx, const AstVariableDecl *var_decl_ast
    );
    static CIRInstructionRef build_inst_for_global_var_decl(
        CIRBuildContext& ctx, const AstVariableDecl *var_decl_ast
    );
    static void build_inst_for_return_stmt(
        CIRBuildContext& ctx, const AstReturnStmt *return_stmt_ast
    );
    static void build_inst_for_for_stmt(CIRBuildContext& ctx, const AstForStmt *stmt);

    static CIRInstructionRef New_Instruction(CIRBuildContext& ctx, CIROperator op, const Ast *ast);
    static CIRInstructionRef Alloc_Var(
        CIRBuildContext& ctx,
        GlobalStringIndex name,
        bool is_var_arg,
        bool no_zero_init,
        const AstDecl *ast,
        SymbolInfoRef symbol,
        bool is_param = false
    );
    static CIRInstructionRef New_Break(
        CIRBuildContext& ctx,
        CIRInstructionRef break_block,
        CIRInstructionRef break_value_inst,
        const Ast *ast,
        bool is_return = false
    );
    static CIRInstruction& Instruction(CIRBuildContext& ctx, CIRInstructionRef ref);

    template <CIROperator Op>
    static CIRInstructionRef Make_Instruction(
        CIRBuildContext& ctx, const Ast *ast, const typename info_type<Op>::type& payload
    ) {
        auto ref = New_Instruction(ctx, Op, ast);
        Instruction(ctx, ref).info<Op>() = payload;
        return ref;
    }

    static CIRBlockRef Begin_Block(
        CIRBuildContext& ctx, bool is_comptime, bool immediate_eval, bool yields_value = false
    );
    static CIRInstructionRef New_BlockRef(CIRBuildContext& ctx, const Ast *ast, CIRBlockRef blk);
    static void End_Block(CIRBuildContext& ctx);
    static CIRBlockRef Begin_Loop(CIRBuildContext& ctx);
    static void End_Loop(CIRBuildContext& ctx, CIRInstructionRef loop_inst);

    static bool enter_scope(CIRBuildContext& ctx, const Ast *ast);
    static void exit_scope(CIRBuildContext& ctx);

    static void build_cir_program();
    static void build_top_stmt(CIRBuildContext& ctx, const AstStmt *ast);

private:
    struct AccessBuildResult {
        CIRInstructionRef inst;
        bool is_address;
    };
    static AccessBuildResult build_access_inst_for_expr(CIRBuildContext& ctx, const AstExpr *expr);
};

bool is_type_decl_ast(const AstExpr *expr);
