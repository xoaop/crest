// ============================================================================
// Block 分类速查
// ============================================================================
// comptime block (is_comptime=true) — 编译期求值，不生成 LLVM IR
//   const 声明右值
//   函数定义外层包装块
//   函数返回类型表达式
//   参数类型表达式
//   变量类型标注
//   struct 声明
//   struct 字段类型
//   enum 类型表达式
//   enum 声明
//
// runtime block (is_comptime=false) — 必须生成 LLVM IR
//   函数体
//   嵌套块 { ... }
//   for 循环体
// ============================================================================

#include "print.hpp"
#include <cstring>

#include "cir_builder.hpp"
#include "context.hpp"

static void expand_defered_stmts(CIRBuildContext& ctx, ScopeRef target_scope);
// 展开某个作用域收集的 defer（逆序）。consume：作用域真正结束则清空收集表。
static void emit_scope_defers(CIRBuildContext& ctx, ScopeRef scope, bool consume);

CIRBuildContext CIRBuildContext::init(xpAllocator allocator, ScopeRef scope, CIRBlockRef block) {
    CIRBuildContext ctx = {};
    ctx.allocator = allocator;

    ctx.func = nullptr;
    ctx.pkg = &context()->cir_package;
    ctx.scope = scope;
    ctx.func_body_block = INVALID_INST;
    ctx.building_return_type_decl = false;

    ctx.block_stack = make_array<CIRBlockRef>(allocator);
    ctx.block_stack.push_back(block);

    ctx.loop_body_block_stack = make_array<CIRInstructionRef>(allocator);
    ctx.loop_stack = make_array<CIRInstructionRef>(allocator);
    ctx.scope_defered_stmts = xp_hash_map_make<ScopeRef, Array<const AstStmt *>>(allocator);

    return ctx;
}

void CIRBuildContext::free(CIRBuildContext& ctx) {
    array_free(&ctx.block_stack);
    array_free(&ctx.loop_body_block_stack);
    array_free(&ctx.loop_stack);

    for (auto& entry : ctx.scope_defered_stmts) {
        Array<const AstStmt *> defered_stmts = entry.value;
        array_free(&defered_stmts);
    }
    xp_hash_map_free(ctx.scope_defered_stmts);
}

void CIRBuilder::build_cir_program() {
    CIRBuildContext ctx = CIRBuildContext::init(
        stage_allocator(), context()->global_scope, context()->cir_package.top_blk
    );
    defer(CIRBuildContext::free(ctx));

    for (AstFile *ast_file : context()->ast_files) {
        ctx.scope = ast_file->file_scope;

        for (const AstStmt *ast : ast_file->top_levels) {
            build_top_stmt(ctx, ast);
        }
    }
}

void CIRBuilder::build_top_stmt(CIRBuildContext& ctx, const AstStmt *ast) {
    switch (ast->kind) {
        case AstStmtKind::Decl: {
            auto *decl = static_cast<const AstDeclStmt *>(ast)->decl;
            switch (decl->kind) {
                case AstDeclKind::Const:
                    build_inst_for_const_decl(ctx, static_cast<const AstConstDecl *>(decl));
                    break;

                case AstDeclKind::Import: {
                    auto *import_ast = static_cast<const AstImportDecl *>(decl);
                    if (import_ast->name != GLOBAL_STRING_NONE) {
                        build_inst_for_import_decl(ctx, import_ast);
                    }
                } break;

                case AstDeclKind::Variable:
                    build_inst_for_global_var_decl(ctx, static_cast<const AstVariableDecl *>(decl));
                    break;

                default:
                    context()->reporter.report_error(
                        ast->src_loc, "Unsupported top-level AST type for CIR generation"
                    );
                    break;
            }
        } break;

        case AstStmtKind::UnderIsFileScope:
            break;

        case AstStmtKind::ComptimeIf: {
            auto& ci = *static_cast<const AstComptimeIfStmt *>(ast);

            const AstBlockStmt *live = ci.cond_value ? ci.then_block : ci.else_block;
            if (live != nullptr) {
                for (const AstStmt *s : live->statements) {
                    build_top_stmt(ctx, s);
                }
            }
        } break;

        default: {
            context()->reporter.report_error(
                ast->src_loc, "Unsupported top-level AST type for CIR generation"
            );
        } break;
    }
}

CIRInstructionRef CIRBuilder::build_inst_for_const_decl(
    CIRBuildContext& ctx, const AstConstDecl *const_decl_ast
) {
    SymbolInfo& sym = *const_decl_ast->symbol;

    // 内建：无值，符号仅作识别（is_built_in() 读 AST），标 Solved、不建值块
    if (const_decl_ast->is_builtin) {
        sym.state = SymbolState::Solved;
        return INVALID_INST;
    }

    if (sym.has_val()) {
        return INVALID_INST;
    }

    auto value_ast = const_decl_ast->value_ast;
    auto value_inst = build_block_ref_inst_for_expr(ctx, value_ast, true, true);
    Instruction(ctx, value_inst).info<CIROperator::BlockRef>().require_const = true;

    sym.val(CIRInstResultRef::init(value_inst));
    sym.state = SymbolState::Solved;
    return value_inst;
}

CIRInstructionRef CIRBuilder::build_inst_for_const_decl(const AstConstDecl *const_decl_ast) {
    SymbolInfo& sym = *const_decl_ast->symbol;
    ScopeRef scope = sym.scope->scope_type <= ScopeType::File ? sym.file->file_scope : sym.scope;
    CIRBuildContext ctx =
        CIRBuildContext::init(stage_allocator(), scope, context()->cir_package.top_blk);
    defer(CIRBuildContext::free(ctx));

    auto inst = build_inst_for_const_decl(ctx, const_decl_ast);
    return inst;
}

CIRInstructionRef CIRBuilder::build_inst_for_import_decl(
    CIRBuildContext& ctx, const AstImportDecl *import_ast
) {
    SymbolInfo& sym = *import_ast->symbol;
    if (sym.has_val()) {
        return INVALID_INST;
    }

    CIRBlockRef value_blk = Begin_Block(ctx, true, true, true);

    auto scope_guard = ScopeGuard(ctx, import_ast);

    CIRBlockRef struct_decl_blk = Begin_Block(ctx, true, false);

    // import struct 全局唯一：builder 期按文件定型，解释器只转发
    AstFile *imported_file = nullptr;
    for (AstFile *ast_file : context()->ast_files) {
        if (ast_file->source_code.file_path == import_ast->path) {
            imported_file = ast_file;
            break;
        }
    }
    TypeRef *cached = xp_hash_map_get(context()->import_struct_types, imported_file);
    TypeRef shared_type = nullptr;
    if (cached != nullptr) {
        shared_type = *cached;
    } else {
        shared_type = unfinished_struct_type(import_ast, import_ast->symbol->name);
        shared_type->struct_info.struct_scope = ctx.scope;
        shared_type->struct_info.creation_instance = CIRResultInstanceRef::INVALID_REF;
        xp_hash_map_insert(&context()->import_struct_types, imported_file, shared_type);
    }

    auto decl_init = Make_Instruction<CIROperator::GetOrInitStruct>(
        ctx,
        import_ast,
        {
            .decl_ast = import_ast,
            .symbol = import_ast->symbol,
            .scope = ctx.scope,
            .shared_type = shared_type,
        }
    );

    auto finish = Make_Instruction<CIROperator::FinishStruct>(
        ctx,
        import_ast,
        {
            .struct_decl_inst = decl_init,
            .field_insts = make_array<CIRInstructionRef>(permanent_allocator()),
            .align_inst = INVALID_INST,
        }
    );
    New_Break(ctx, CIRInstructionRef(struct_decl_blk, ctx.pkg), finish, import_ast);
    End_Block(ctx);
    New_BlockRef(ctx, import_ast, struct_decl_blk);

    New_Break(ctx, CIRInstructionRef(value_blk, ctx.pkg), finish, import_ast);
    End_Block(ctx);
    CIRInstructionRef value_inst = New_BlockRef(ctx, import_ast, value_blk);

    sym.val(CIRInstResultRef::init(value_inst));
    sym.state = SymbolState::Solved;
    return value_inst;
}

CIRInstructionRef CIRBuilder::build_inst_for_import_decl(const AstImportDecl *import_ast) {
    SymbolInfo& sym = *import_ast->symbol;
    ScopeRef scope = sym.scope->scope_type <= ScopeType::File ? sym.file->file_scope : sym.scope;
    CIRBuildContext ctx =
        CIRBuildContext::init(stage_allocator(), scope, context()->cir_package.top_blk);
    defer(CIRBuildContext::free(ctx));

    auto inst = build_inst_for_import_decl(ctx, import_ast);
    return inst;
}

CIRInstructionRef CIRBuilder::build_inst_for_symbol_decl(SymbolInfoRef symbol) {
    if (symbol == SymbolInfoRef::INVALID_REF || symbol->has_val() || symbol->ast == nullptr) {
        return INVALID_INST;
    }

    const AstDecl *ast = symbol->ast;
    if (symbol->is_const_decl()) {
        auto *decl = static_cast<const AstConstDecl *>(ast);
        if (decl->resolved) {
            return build_inst_for_const_decl(decl);
        }
    } else if (ast->kind == AstDeclKind::Import) {
        auto *decl = static_cast<const AstImportDecl *>(ast);
        if (decl->name != GLOBAL_STRING_NONE) {
            return build_inst_for_import_decl(decl);
        }
    } else if (ast->kind == AstDeclKind::Variable) {
        auto *decl = static_cast<const AstVariableDecl *>(ast);
        if (decl->resolved) {
            return build_inst_for_global_var_decl(decl);
        }
    }

    return INVALID_INST;
}

CIRInstructionRef CIRBuilder::build_func_decl(
    CIRBuildContext& ctx, const AstFunctionExpr *fd, std::optional<SymbolInfoRef> func_sym
) {
    auto saved_curr_func = ctx.func;
    auto saved_curr_func_body_block = ctx.func_body_block;
    defer({
        ctx.func = saved_curr_func;
        ctx.func_body_block = saved_curr_func_body_block;
    });

    CIRBlockRef def_blk = Begin_Block(ctx, true, true);

    CIRFunctionDeclInfo func = {};
    func.return_count = 1;
    func.is_extern_c = fd->is_extern_c;
    func.is_comptime = fd->is_comptime;
    func.is_builtin = fd->is_builtin;
    func.arg_type_insts = make_array<CIRInstructionRef>(permanent_allocator());
    func.arg_decl_insts = make_array<CIRInstructionRef>(permanent_allocator());
    func.has_generic_param_type = false;
    func.generic_param_type_var_insts = make_array<CIRInstructionRef>(permanent_allocator());
    func.generic_param_type_var_param_indices = make_array<isize>(permanent_allocator());

    ctx.func = &func;

    FOR(fd->params) {
        if (const auto *type_var_ast = it->type_param) {
            func.has_generic_param_type = true;
            func.generic_param_type_var_param_indices.push_back(it_index);

            auto type_var_inst = Make_Instruction<CIROperator::VariableDecl>(
                ctx,
                type_var_ast,
                {
                    .name = type_var_ast->name,
                    .symbol = type_var_ast->symbol,
                    .slot = -1,
                    .is_var_arg = false,
                    .is_param = true, // 类型形参：其类型就是 type
                    .no_zero_init = false,
                }
            );
            func.generic_param_type_var_insts.push_back(type_var_inst);

            GlobalStringIndex type_str = context()->known_global_strings.type;
            auto ident_val_for_type_type = Make_Instruction<CIROperator::IdentVal>(
                ctx,
                type_var_ast,
                {
                    .ident = type_str,
                    .symbol = find_symbol_ref_curr(
                        context()->global_scope, context()->known_global_strings.type
                    ),
                }
            );

            auto type_ascribe_inst = Make_Instruction<CIROperator::TypeAscribe>(
                ctx, type_var_ast, {.var_inst = type_var_inst, .type_inst = ident_val_for_type_type}
            );
        }
    }

    // 形参类型与返回类型各成一块：非法签名在返回类型求值前就能拦下
    CIRBlockRef param_types_blk = Begin_Block(ctx, true, true);

    // 1. 每个参数：类型 block + 分配 slot
    auto param_decls = make_array<CIRVariableDeclInfo>(ctx.allocator);
    FOR(fd->params) {
        const AstParamDecl *param = it;
        auto param_type = INVALID_INST;
        if (!param->is_var_arg) {
            param_type = build_block_ref_inst_for_expr(ctx, param->type_ast, true, true);
        }

        CIRVariableDeclInfo var = {};
        var.name = param->name;
        var.symbol = param->symbol;
        var.slot = it_index; // 参数槽位: 0, 1, 2, ...
        var.is_var_arg = param->is_var_arg;
        param_decls.push_back(var);
        func.arg_type_insts.push_back(param_type);
    }

    End_Block(ctx); // 形参类型块
    func.param_types_blk = param_types_blk;

    func.return_type_blk = INVALID_BLOCK;
    if (fd->infer_return_type) {
        func.return_type_inst = INVALID_INST;
    } else {
        CIRBlockRef return_type_blk = Begin_Block(ctx, true, true);

        if (fd->return_type_ast != nullptr) {
            func.return_type_inst =
                build_block_ref_inst_for_expr(ctx, fd->return_type_ast, true, true);
        } else {
            CIRBlockRef void_type_blk = Begin_Block(ctx, true, true);

            auto val = make_value(type_type());
            val.type_val(easy_type(Type_void));
            auto void_const = Make_Instruction<CIROperator::ConstantValue>(ctx, fd, {.value = val});

            New_Break(ctx, CIRInstructionRef(void_type_blk, ctx.pkg), void_const, fd);

            End_Block(ctx);

            func.return_type_inst = New_BlockRef(ctx, fd, void_type_blk);
        }

        End_Block(ctx); // 返回类型块
        func.return_type_blk = return_type_blk;
    }

    func.body_inst = INVALID_INST;
    func.symbol = func_sym.value_or(SymbolInfoRef::INVALID_REF);
    auto func_inst = New_Instruction(ctx, CIROperator::FunctionDecl, fd);

    Instruction(ctx, func_inst).info<CIROperator::FunctionDecl>() = func;

    // 有没有函数体由 AST 决定；extern_C 只影响 ABI 降级，不再是“无体”的同义词
    if (!func.is_builtin && fd->block != nullptr) {
        // body 靠 fd.body_inst 显式下降（非父块扫描），不发 BlockRef，句柄即块本身
        CIRBlockRef body_blk = Begin_Block(ctx, false, false);
        auto body_inst = CIRInstructionRef(body_blk, ctx.pkg);
        ctx.func_body_block = body_inst;

        {
            ScopeGuard _func_scope_guard(ctx, fd);
            FOR_MUT(param_decls) {
                auto& var = it;

                // 参数一定由 caller 传值，零初始化会被后面的参数 store 覆盖
                auto vd = Alloc_Var(
                    ctx,
                    var.name,
                    var.is_var_arg,
                    true,
                    fd->params[it_index],
                    var.symbol,
                    true /*is_param*/
                );
                func.arg_decl_insts.push_back(vd);

                auto param_type = func.arg_type_insts[it_index];
                if (param_type != INVALID_INST) {
                    auto ta = Make_Instruction<CIROperator::TypeAscribe>(
                        ctx,
                        fd->params[it_index],
                        {
                            .var_inst = vd,
                            .type_inst = param_type,
                        }
                    );
                }
            }

            if (fd->block != nullptr) {
                build_inst_for_ast_block(ctx, fd->block, false);
            }
        }

        End_Block(ctx);

        // 补齐 FunctionDecl 中之前占位的字段
        Instruction(ctx, func_inst).info<CIROperator::FunctionDecl>().body_inst = body_inst;
        Instruction(ctx, func_inst).info<CIROperator::FunctionDecl>().slot_count = func.slot_count;
        Instruction(ctx, func_inst).info<CIROperator::FunctionDecl>().arg_decl_insts =
            func.arg_decl_insts;
    }

    New_Break(ctx, CIRInstructionRef(def_blk, ctx.pkg), func_inst, fd);

    End_Block(ctx);

    return New_BlockRef(ctx, fd, def_blk);
}

CIRInstructionRef CIRBuilder::build_inst_for_ast_block(
    CIRBuildContext& ctx,
    const AstBlockStmt *block_ast,
    bool new_ir_block,
    bool emit_in_parent,
    CIRBlockRef *out_block
) {
    CIRInstructionRef block_inst = INVALID_INST;
    CIRBlockRef block_blk = INVALID_BLOCK;
    if (new_ir_block) {
        block_blk = Begin_Block(ctx, false, false);
    }

    {
        auto _scope_guard = ScopeGuard(ctx, block_ast);
        for (const AstStmt *stmt : block_ast->statements) {
            build_inst_for_stmt(ctx, stmt);
        }
    }

    if (new_ir_block) {
        End_Block(ctx);
        // emit_in_parent：靠父块线性扫描下降 → 补 BlockRef 标记；否则（CondBr/显式）不发
        if (emit_in_parent) {
            block_inst = New_BlockRef(ctx, block_ast, block_blk);
        }
    }

    if (out_block) {
        *out_block = block_blk;
    }
    return block_inst;
}

CIRInstructionRef CIRBuilder::build_inst_for_stmt(CIRBuildContext& ctx, const AstStmt *stmt) {
    switch (stmt->kind) {
        case AstStmtKind::Decl: {
            auto *decl = static_cast<const AstDeclStmt *>(stmt)->decl;
            switch (decl->kind) {
                case AstDeclKind::Variable:
                    build_inst_for_var_decl(ctx, static_cast<const AstVariableDecl *>(decl));
                    break;
                case AstDeclKind::Const:
                    build_inst_for_const_decl(ctx, static_cast<const AstConstDecl *>(decl));
                    break;
                default:
                    UNREACHABLE();
            }
        } break;

        case AstStmtKind::Assignment: {
            auto& info = *static_cast<const AstAssignmentStmt *>(stmt);
            auto ptr_inst = build_ptr_inst_for_expr(ctx, info.left);
            auto value_inst = build_inst_for_expr(ctx, info.right);

            auto typeof_inst = Make_Instruction<CIROperator::TypeOfInstResult>(
                ctx, stmt, {.target_inst = ptr_inst}
            );

            auto determine_type = Make_Instruction<CIROperator::DetermineType>(
                ctx,
                stmt,
                {
                    .determining_inst = value_inst,
                    .type_inst = typeof_inst,
                }
            );

            auto st = Make_Instruction<CIROperator::Store>(
                ctx,
                stmt,
                {
                    .var_inst = ptr_inst,
                    .value_inst = value_inst,
                }
            );
        } break;

        case AstStmtKind::If: {
            auto& if_stmt = *static_cast<const AstIfStmt *>(stmt);

            auto cond_inst = build_inst_for_expr(ctx, if_stmt.condition);

            // CondBr 引用 then/else 独立子块（不插入父块，由 CondBr 独占引用）
            CIRBlockRef then_blk = INVALID_BLOCK;
            build_inst_for_ast_block(ctx, if_stmt.then_block, true, false, &then_blk);

            CIRBlockRef else_blk = INVALID_BLOCK;
            if (if_stmt.else_block != nullptr) {
                build_inst_for_ast_block(ctx, if_stmt.else_block, true, false, &else_blk);
            } else {
                // 没有 else 块的 if：空块，CondBr 的 exit→merge 桥接即可
                else_blk = Begin_Block(ctx, false, false);
                End_Block(ctx);
            }

            auto condbr_inst = Make_Instruction<CIROperator::CondBr>(
                ctx,
                stmt,
                {
                    .condition_inst = cond_inst,
                    .true_block = then_blk,
                    .false_block = else_blk,
                }
            );
        } break;

        case AstStmtKind::For: {
            build_inst_for_for_stmt(ctx, static_cast<const AstForStmt *>(stmt));
        } break;

        case AstStmtKind::Return: {
            build_inst_for_return_stmt(ctx, static_cast<const AstReturnStmt *>(stmt));
        } break;

        case AstStmtKind::Defer: {
            const AstStmt *defered_stmt = static_cast<const AstDeferStmt *>(stmt)->statement;
            auto& defered_stmts = ctx.scope_defered_stmts.get_or_insert(ctx.scope, [&] {
                return make_array<const AstStmt *>(ctx.allocator);
            });
            defered_stmts.push_back(defered_stmt);

        } break;

        case AstStmtKind::Expr: {
            build_inst_for_expr(ctx, static_cast<const AstExprStmt *>(stmt)->expr);
        } break;

        case AstStmtKind::Block: {
            build_inst_for_ast_block(ctx, static_cast<const AstBlockStmt *>(stmt), true);
        } break;

        case AstStmtKind::Break: {
            New_Break(ctx, ctx.loop_stack.back(), INVALID_INST, stmt); // TODO:
                                                                       // 妥善处理无返回值的Break
        } break;

        case AstStmtKind::Continue: {
            New_Break(
                ctx, ctx.loop_body_block_stack.back(), INVALID_INST, stmt
            ); // TODO: 妥善处理无返回值的Break
        } break;

        default: {
            UNREACHABLE();
        } break;
    }

    // TODO: 妥善处理
    return INVALID_INST;
}

// 编译器内部变量：名字含 '$'，不在标识符字符集内，用户源码无法拼出；
// 后缀编号保证内部变量之间不撞名。
static CIRInstructionRef alloc_internal_var(
    CIRBuildContext& ctx, const char *role, AstExpr *init_expr, const Ast *src_ast
) {
    xpString name_str = xp_make_string(xp_heap_allocator(), "$");
    defer(xp_string_free(name_str));

    xp_string_append(&name_str, xp_make_string(permanent_allocator(), role));
    xp_string_append(&name_str, xp_make_string(permanent_allocator(), "."));
    xp_string_append(&name_str, xp_isize_to_string(ctx.internal_var_serial, permanent_allocator()));
    ctx.internal_var_serial += 1;

    GlobalStringIndex name = get_or_insert_global_string(name_str);

    auto *decl =
        ast_alloc<AstVariableDecl>(src_ast != nullptr ? src_ast->src_loc : SourceLocation{});
    decl->bindings = make_array<VariableBinding>(ast_allocator());
    decl->bindings.push_back({.name = name});
    decl->expr = init_expr;
    decl->type_ast = nullptr;
    decl->no_zero_init = false;

    // 解释器通过声明种类判断是否可寻址。
    SymbolInfo symbol = make_symbol(name, nullptr, decl);
    decl->bindings[0].symbol = add_symbol_to_scope(&*ctx.scope, name, symbol);

    return CIRBuilder::build_inst_for_var_decl(ctx, decl);
}

void CIRBuilder::build_inst_for_for_stmt(CIRBuildContext& ctx, const AstForStmt *stmt) {
    auto _scope_guard = ScopeGuard(ctx, stmt);
    auto& fs = *stmt;

    CIRInstructionRef counter_inst = INVALID_INST;
    CIRInstructionRef end_inst = INVALID_INST;
    CIRInstructionRef iterable_expr = INVALID_INST;
    CIRInstructionRef iter_var_inst = INVALID_INST;
    CIRInstructionRef index_var_inst = INVALID_INST;

    // Pre-loop: build invariant values
    if (fs.iter_var != nullptr) {
        if (fs.iterable_end != nullptr) {
            // 范围迭代：用户变量自己充当计数器
            fs.iter_var->expr = fs.iterable;
            counter_inst = build_inst_for_var_decl(ctx, fs.iter_var);
            end_inst = build_inst_for_expr(ctx, fs.iterable_end);
        } else {
            // 集合迭代：iterable 只求值一次，直接取其左值/值引用
            iterable_expr = build_ptr_inst_for_expr(ctx, fs.iterable);

            // 内部下标从 0 开始
            auto *zero_ast = ast_alloc<AstConstantExpr>(stmt->src_loc);
            Value zero_val = make_value(easy_type(Type_isize));
            zero_val.integer_val(0);
            zero_ast->value = zero_val;
            counter_inst = alloc_internal_var(ctx, "inner_var", zero_ast, stmt);

            // 用户元素/下标变量先分配槽，值在每轮迭代写入
            fs.iter_var->expr = nullptr;
            iter_var_inst = build_inst_for_var_decl(ctx, fs.iter_var);
            if (fs.index_var != nullptr) {
                fs.index_var->expr = nullptr;
                index_var_inst = build_inst_for_var_decl(ctx, fs.index_var);
            }

            // 上界 = iterable.count：数组是编译期常量，切片是结构体字段
            end_inst = Make_Instruction<CIROperator::FieldAccess>(
                ctx,
                stmt,
                {
                    .parent_inst = iterable_expr,
                    .field_name = context()->known_global_strings.count,
                }
            );
        }
    }

    CIRBlockRef loop_blk = Begin_Loop(ctx);
    auto loop_inst = CIRInstructionRef(loop_blk, ctx.pkg); // break 目标 = 循环块自己（裸句柄）

    // Build condition inside loop (re-evaluated each iteration)
    CIRInstructionRef cond_inst;
    if (fs.iter_var != nullptr) {
        auto load_var =
            Make_Instruction<CIROperator::LoadLValToRVal>(ctx, stmt, {.ptr_inst = counter_inst});

        cond_inst = Make_Instruction<CIROperator::Binary>(
            ctx, stmt, {.op = TokenType::LessThan, .left_inst = load_var, .right_inst = end_inst}
        );
    } else if (fs.condition != nullptr) {
        cond_inst = build_inst_for_expr(ctx, fs.condition);
    } else {
        auto true_val = make_value(easy_type(Type_bool));
        true_val.bool_val(true);
        cond_inst = Make_Instruction<CIROperator::ConstantValue>(ctx, stmt, {.value = true_val});
    }

    auto body_blk = Begin_Block(ctx, false, false);
    {
        defer(End_Block(ctx));

        CIRBlockRef user_blk = Begin_Block(ctx, false, false);
        auto user_block = CIRInstructionRef(user_blk, ctx.pkg); // continue 的 break 目标：块自己
        {
            ctx.loop_body_block_stack.push_back(user_block);
            defer({
                ASSERT(ctx.loop_body_block_stack.back() == user_block);
                ctx.loop_body_block_stack.pop_back();
            });

            if (iter_var_inst != INVALID_INST) {
                auto load_idx = Make_Instruction<CIROperator::LoadLValToRVal>(
                    ctx, stmt, {.ptr_inst = counter_inst}
                );

                CIRInstructionRef elem_inst = INVALID_INST;
                if (fs.iter_by_ptr) {
                    auto elem_ptr = Make_Instruction<CIROperator::IndexPtr>(
                        ctx,
                        stmt,
                        {
                            .array_inst = iterable_expr,
                            .index_inst = load_idx,
                        }
                    );
                    elem_inst =
                        Make_Instruction<CIROperator::AddrOf>(ctx, stmt, {.lval_inst = elem_ptr});
                } else {
                    elem_inst = Make_Instruction<CIROperator::Index>(
                        ctx,
                        stmt,
                        {
                            .array_inst = iterable_expr,
                            .index_inst = load_idx,
                        }
                    );
                }

                Make_Instruction<CIROperator::Store>(
                    ctx,
                    stmt,
                    {
                        .var_inst = iter_var_inst,
                        .value_inst = elem_inst,
                    }
                );

                if (index_var_inst != INVALID_INST) {
                    Make_Instruction<CIROperator::Store>(
                        ctx,
                        stmt,
                        {
                            .var_inst = index_var_inst,
                            .value_inst = load_idx,
                        }
                    );
                }
            }

            build_inst_for_ast_block(ctx, fs.body, false);
            End_Block(ctx);
            New_BlockRef(ctx, stmt, user_blk); // 父块（loop body）线性扫描下降标记
        }

        if (counter_inst != INVALID_INST) {
            auto load_var = Make_Instruction<CIROperator::LoadLValToRVal>(
                ctx, stmt, {.ptr_inst = counter_inst}
            );

            auto v = make_value(easy_type(Type_untyped_int));
            v.integer_val(1);
            auto one_val = Make_Instruction<CIROperator::ConstantValue>(ctx, stmt, {.value = v});

            auto add_inst = Make_Instruction<CIROperator::Binary>(
                ctx, stmt, {.op = TokenType::Add, .left_inst = load_var, .right_inst = one_val}
            );

            auto store_inc = Make_Instruction<CIROperator::Store>(
                ctx, stmt, {.var_inst = counter_inst, .value_inst = add_inst}
            );
        }
    }

    auto exit_blk = Begin_Block(ctx, false, false);
    {
        defer(End_Block(ctx));
        New_Break(ctx, loop_inst, INVALID_INST, stmt);
    }

    auto condbr = Make_Instruction<CIROperator::CondBr>(
        ctx,
        stmt,
        {
            .condition_inst = cond_inst,
            .true_block = body_blk,
            .false_block = exit_blk,
        }
    );

    End_Loop(ctx, loop_inst);
    New_BlockRef(ctx, stmt, loop_blk); // 父块线性扫描下降标记
}

static CIRInstructionRef build_field_access_by_index(
    CIRBuildContext& ctx,
    const Ast *ast,
    CIRInstructionRef parent_inst,
    CIRInstructionRef index_inst
) {
    return CIRBuilder::Make_Instruction<CIROperator::FieldAccess>(
        ctx,
        ast,
        {
            .parent_inst = parent_inst,
            .field_name = GLOBAL_STRING_NONE,
            .field_index_inst = index_inst,
        }
    );
}

CIRInstructionRef CIRBuilder::build_inst_for_var_decl(
    CIRBuildContext& ctx, const AstVariableDecl *var_decl_ast
) {
    auto& vd_ast = *var_decl_ast;
    auto& names = vd_ast.bindings;
    ASSERT(names.count > 0);

    const auto is_multi_name = names.count > 1;

    CIRInstructionRef type_block_inst = INVALID_INST;
    if (vd_ast.type_ast != nullptr) {
        type_block_inst = build_block_ref_inst_for_expr(ctx, vd_ast.type_ast, true, true);
    }

    CIRInstructionRef value_inst = INVALID_INST;
    if (vd_ast.expr != nullptr) {
        value_inst = build_inst_for_expr(ctx, vd_ast.expr, type_block_inst);
    }

    // TODO: LIMIT: 目前先把多变量声明 *限制* 在只能够用于匿名结构体解包
    if (is_multi_name && value_inst != INVALID_INST) {
        Make_Instruction<CIROperator::DestructureCheck>(
            ctx,
            var_decl_ast,
            {
                .parent_inst = value_inst,
                .field_count = names.count,
            }
        );
    }

    CIRInstructionRef last_vd = INVALID_INST;
    FOR(names) {
        GlobalStringIndex name = it.name;
        const auto sym = find_symbol_ref_curr(ctx.scope, name);
        ASSERT(sym != SymbolInfoRef::INVALID_REF);
        auto vd = Alloc_Var(
            ctx, name, false, vd_ast.no_zero_init || vd_ast.expr != nullptr, var_decl_ast, sym
        );

        if (vd_ast.type_ast != nullptr) {
            auto ta = Make_Instruction<CIROperator::TypeAscribe>(
                ctx,
                vd_ast.type_ast,
                {
                    .var_inst = vd,
                    .type_inst = type_block_inst,
                }
            );
        }

        // TODO: NOTE: 解包, is_multi_name 由于目前的 *LIMIT*,
        // 可以直接代表 匿名结构体解包, 所以直接硬编码 field_access_by_index
        CIRInstructionRef var_value_inst = value_inst;
        if (is_multi_name && value_inst != INVALID_INST) {
            Value index_val = make_value(easy_type(Type_isize));
            index_val.integer_val(it_index);
            auto index_inst = Make_Instruction<CIROperator::ConstantValue>(
                ctx, var_decl_ast, {.value = index_val}
            );

            var_value_inst = build_field_access_by_index(ctx, var_decl_ast, value_inst, index_inst);
        }

        if (var_value_inst != INVALID_INST) {
            const Ast *value_ast =
                is_multi_name ? static_cast<const Ast *>(var_decl_ast) : vd_ast.expr;
            auto determine_type = Make_Instruction<CIROperator::DetermineType>(
                ctx,
                value_ast,
                {
                    .determining_inst = var_value_inst,
                    .type_inst = type_block_inst,
                }
            );
            if (type_block_inst == INVALID_INST) {
                auto type_of = Make_Instruction<CIROperator::TypeOfInstResult>(
                    ctx, value_ast, {.target_inst = var_value_inst}
                );
                auto ta = Make_Instruction<CIROperator::TypeAscribe>(
                    ctx,
                    value_ast,
                    {
                        .var_inst = vd,
                        .type_inst = type_of,
                    }
                );
            }
            auto st = Make_Instruction<CIROperator::Store>(
                ctx,
                var_decl_ast,
                {
                    .var_inst = vd,
                    .value_inst = var_value_inst,
                }
            );
        }
        last_vd = vd;
    }

    return last_vd;
}

CIRInstructionRef CIRBuilder::build_inst_for_global_var_decl(const AstVariableDecl *var_decl_ast) {
    CIRBuildContext ctx = CIRBuildContext::init(
        stage_allocator(), var_decl_ast->bindings[0].symbol->scope, context()->cir_package.top_blk
    );
    defer(CIRBuildContext::free(ctx));

    auto inst = build_inst_for_global_var_decl(ctx, var_decl_ast);
    return inst;
}

CIRInstructionRef CIRBuilder::build_inst_for_global_var_decl(
    CIRBuildContext& ctx, const AstVariableDecl *var_decl_ast
) {
    SymbolInfo& sym = *var_decl_ast->bindings[0].symbol;

    if (sym.has_val()) {
        return INVALID_INST;
    }

    auto& vd_ast = *var_decl_ast;

    CIRInstructionRef type_inst = INVALID_INST;
    CIRInstructionRef value_inst = INVALID_INST;

    if (vd_ast.expr != nullptr) {
        // type_inst、value_inst、DetermineType 收进同一个 immediate block；
        // Break 返回 DetermineType 之后的 value_inst
        CIRBlockRef init_blk = Begin_Block(ctx, true, true, true);

        if (vd_ast.type_ast != nullptr) {
            type_inst = build_block_ref_inst_for_expr(ctx, vd_ast.type_ast, true, true);
        }
        CIRInstructionRef expr_inst =
            build_block_ref_inst_for_expr(ctx, vd_ast.expr, true, true, type_inst);

        Make_Instruction<CIROperator::DetermineType>(
            ctx,
            vd_ast.expr,
            {
                .determining_inst = expr_inst,
                .type_inst = type_inst,
            }
        );

        New_Break(ctx, CIRInstructionRef(init_blk, ctx.pkg), expr_inst, vd_ast.expr);
        End_Block(ctx);
        value_inst = New_BlockRef(ctx, vd_ast.expr, init_blk);
    } else if (vd_ast.type_ast != nullptr) {
        // 零初始化只需要 type_inst
        type_inst = build_block_ref_inst_for_expr(ctx, vd_ast.type_ast, true, true);
    }

    auto gvd = Make_Instruction<CIROperator::GlobalVariableDecl>(
        ctx,
        var_decl_ast,
        {
            .name = vd_ast.bindings[0].name,
            .symbol = var_decl_ast->bindings[0].symbol,
            .type_inst = type_inst,
            .value_inst = value_inst,
        }
    );

    sym.val(CIRInstResultRef::init(gvd));

    return gvd;
}

void CIRBuilder::build_inst_for_return_stmt(
    CIRBuildContext& ctx, const AstReturnStmt *return_stmt_ast
) {
    CIRInstructionRef value_inst = INVALID_INST;
    if (return_stmt_ast->expr != nullptr) {
        bool saved = ctx.building_return_type_decl;
        defer(ctx.building_return_type_decl = saved);
        ctx.building_return_type_decl = is_type_decl_ast(return_stmt_ast->expr);

        CIRInstructionRef expected_type_inst =
            (ctx.func != nullptr) ? ctx.func->return_type_inst : INVALID_INST;
        value_inst = build_inst_for_expr(ctx, return_stmt_ast->expr, expected_type_inst);
    }

    if (value_inst != INVALID_INST) {
        // 如果 return 语句有表达式, 检查表达式类型是否和函数返回类型兼容
        auto determine_type = Make_Instruction<CIROperator::DetermineType>(
            ctx,
            return_stmt_ast,
            {
                .determining_inst = value_inst,
                .type_inst = ctx.func->return_type_inst,
            }
        );

    } else {
        // 没有返回值的 return, 判断函数返回类型是否为 void

        // 构造一个字面量, 类型为void,
        // 虽然这个压根不存在, 但它的类型信息可以用来判断函数返回类型是否为 void
        // 搭了determine_type需要的结构, 以复用错误检查逻辑
        auto void_type_val = make_value();
        void_type_val.set_type(
            easy_type(Type_void)
        ); // 这个值本身不存在, 但我们需要它的类型信息来判断函数返回类型是否为 void
        auto void_type_inst = Make_Instruction<CIROperator::ConstantValue>(
            ctx, return_stmt_ast, {.value = void_type_val}
        );

        auto determine_type = Make_Instruction<CIROperator::DetermineType>(
            ctx,
            return_stmt_ast,
            {
                .determining_inst = void_type_inst,
                .type_inst = ctx.func->return_type_inst,
            }
        );
    }

    New_Break(ctx, ctx.func_body_block, value_inst, return_stmt_ast, /*is_return=*/true);
}

CIRInstructionRef CIRBuilder::build_block_ref_inst_for_expr(
    CIRBuildContext& ctx,
    const AstExpr *expr,
    bool is_comptime_block,
    bool immediate_eval,
    CIRInstructionRef expected_type_inst
) {
    const auto blk =
        build_block_inst_for_expr(ctx, expr, is_comptime_block, immediate_eval, expected_type_inst);

    return New_BlockRef(ctx, expr, blk); // 父块补发下降标记，消费方读它经回填拿块值
}

CIRBlockRef CIRBuilder::build_block_inst_for_expr(
    CIRBuildContext& ctx,
    const AstExpr *expr,
    bool is_comptime_block,
    bool immediate_eval,
    CIRInstructionRef expected_type_inst
) {
    CIRBlockRef blk = Begin_Block(ctx, is_comptime_block, immediate_eval, true);

    auto value_inst = build_inst_for_expr(ctx, expr, expected_type_inst);
    New_Break(ctx, CIRInstructionRef(blk, ctx.pkg), value_inst, expr); // break 到块自己（裸句柄）

    End_Block(ctx);

    return blk;
}

CIRBuilder::AccessBuildResult CIRBuilder::build_access_inst_for_expr(
    CIRBuildContext& ctx, const AstExpr *expr
) {
    switch (expr->kind) {
        case AstExprKind::Ident: {
            const auto& info = *static_cast<const AstIdentExpr *>(expr);
            if (info.symbol != SymbolInfoRef::INVALID_REF && info.symbol->is_var_decl()) {
                auto inst = CIRBuilder::Make_Instruction<CIROperator::IdentRef>(
                    ctx,
                    expr,
                    {
                        .ident = info.name,
                        .symbol = info.symbol,
                    }
                );
                return {inst, true};
            }
            return {CIRBuilder::build_inst_for_expr(ctx, expr), false};
        } break;

        case AstExprKind::FieldAccess: {
            const auto& info = *static_cast<const AstFieldAccessExpr *>(expr);
            auto parent = build_access_inst_for_expr(ctx, info.parent);
            auto fa = parent.is_address
                ? CIRBuilder::Make_Instruction<CIROperator::FieldPtr>(
                      ctx,
                      expr,
                      {
                          .parent_inst = parent.inst,
                          .field_name = info.field_name,
                      }
                  )
                : CIRBuilder::Make_Instruction<CIROperator::FieldAccess>(
                      ctx,
                      expr,
                      {
                          .parent_inst = parent.inst,
                          .field_name = info.field_name,
                      }
                  );
            return {fa, parent.is_address};
        } break;

        case AstExprKind::Index: {
            const auto& info = *static_cast<const AstIndexExpr *>(expr);
            auto array = build_access_inst_for_expr(ctx, info.base);
            auto index_inst = CIRBuilder::build_inst_for_expr(ctx, info.index_expr);

            auto determine_type = CIRBuilder::Make_Instruction<CIROperator::DetermineType>(
                ctx,
                expr,
                {
                    .determining_inst = index_inst,
                    .type_inst = INVALID_INST,
                }
            );

            auto idx = array.is_address
                ? CIRBuilder::Make_Instruction<CIROperator::IndexPtr>(
                      ctx,
                      expr,
                      {
                          .array_inst = array.inst,
                          .index_inst = index_inst,
                      }
                  )
                : CIRBuilder::Make_Instruction<CIROperator::Index>(
                      ctx,
                      expr,
                      {
                          .array_inst = array.inst,
                          .index_inst = index_inst,
                      }
                  );
            return {idx, array.is_address};
        } break;

        default: {
            return {CIRBuilder::build_inst_for_expr(ctx, expr), false};
        } break;
    }
}

CIRInstructionRef CIRBuilder::build_ptr_inst_for_expr(CIRBuildContext& ctx, const AstExpr *expr) {
    switch (expr->kind) {
        case AstExprKind::Ident: {
            const auto& info = *static_cast<const AstIdentExpr *>(expr);
            if (info.symbol == SymbolInfoRef::INVALID_REF || !info.symbol->is_var_decl()) {
                return build_inst_for_expr(ctx, expr);
            }
            auto inst = Make_Instruction<CIROperator::IdentRef>(
                ctx,
                expr,
                {
                    .ident = info.name,
                    .symbol = info.symbol,
                }
            );
            return inst;
        } break;

        case AstExprKind::FieldAccess: {
            return build_access_inst_for_expr(ctx, expr).inst;
        } break;

        case AstExprKind::Index: {
            const auto& info = *static_cast<const AstIndexExpr *>(expr);
            auto array_ptr = build_ptr_inst_for_expr(ctx, info.base);
            auto index_inst = build_inst_for_expr(ctx, info.index_expr);

            // TODO: SYMPLIFY
            auto determine_type = Make_Instruction<CIROperator::DetermineType>(
                ctx,
                expr,
                {
                    .determining_inst = index_inst,
                    .type_inst = INVALID_INST,
                }
            );

            auto idx = Make_Instruction<CIROperator::IndexPtr>(
                ctx,
                expr,
                {
                    .array_inst = array_ptr,
                    .index_inst = index_inst,
                }
            );
            return idx;
        } break;

        case AstExprKind::Unary: {
            const auto& info = *static_cast<const AstUnaryExpr *>(expr);
            // ^ptr 左值: 取指针值作为地址，产生左值
            if (info.op == TokenType::Caret) {
                auto ptr_val = build_ptr_inst_for_expr(ctx, info.operand);
                auto deref =
                    Make_Instruction<CIROperator::Deref>(ctx, expr, {.operand_inst = ptr_val});
                return deref;
            }
            return build_inst_for_expr(ctx, expr);
        } break;

        default: {
            return build_inst_for_expr(ctx, expr);
        } break;
    }
}

CIRInstructionRef CIRBuilder::build_inst_for_expr(
    CIRBuildContext& ctx, const AstExpr *expr, CIRInstructionRef expected_type_inst
) {
    RecursionGuard depth_guard;
    if (depth_guard.exceeded) {
        // 返回 error 类型占位，让下游走正常类型检查报错
        auto err_val = make_value(error_type());
        return Make_Instruction<CIROperator::ConstantValue>(ctx, expr, {.value = err_val});
    }

    CIRInstructionRef result = INVALID_INST;
    switch (expr->kind) {
        case AstExprKind::Ident: {
            const auto& info = *static_cast<const AstIdentExpr *>(expr);
            if (info.symbol != SymbolInfoRef::INVALID_REF && info.symbol->is_var_decl()) {
                auto ref = Make_Instruction<CIROperator::IdentRef>(
                    ctx,
                    expr,
                    {
                        .ident = info.name,
                        .symbol = info.symbol,
                    }
                );
                auto load =
                    Make_Instruction<CIROperator::LoadLValToRVal>(ctx, expr, {.ptr_inst = ref});

                result = load;
                break;
            }
            auto inst = Make_Instruction<CIROperator::IdentVal>(
                ctx,
                expr,
                {
                    .ident = info.name,
                    .symbol = info.symbol,
                }
            );

            result = inst;
        } break;

        case AstExprKind::FunctionCall: {
            const auto& info = *static_cast<const AstFunctionCallExpr *>(expr);
            // 内建：callee 解析到 #builtin 符号 → 发 Hook，不走普通 Call / 泛型 / 常量实参
            {
                SymbolInfoRef csym = SymbolInfoRef::INVALID_REF;
                if (info.callee->kind == AstExprKind::Ident) {
                    csym = static_cast<const AstIdentExpr *>(info.callee)->symbol;
                } else if (is_named_expr(info.callee)) {
                    csym = static_cast<const AstNamedExpr *>(info.callee)->symbol;
                }
                if (csym != SymbolInfoRef::INVALID_REF && csym->is_built_in()) {
                    // get_field(v, i)：按编译期常量下标取字段，直接降成 FieldAccess
                    if (csym->name == context()->known_global_strings.get_field_builtin) {
                        if (info.args.count != 2) {
                            context()->reporter.report_error(
                                expr->src_loc, "get_field 需要恰好 2 个参数"
                            );
                            auto err_val = make_value(error_type());
                            result = Make_Instruction<CIROperator::ConstantValue>(
                                ctx, expr, {.value = err_val}
                            );

                            break;
                        }

                        auto parent = build_access_inst_for_expr(ctx, info.args[0]);
                        auto index_inst = build_inst_for_expr(ctx, info.args[1]);
                        result = build_field_access_by_index(ctx, expr, parent.inst, index_inst);
                    } else {
                        auto hook_args = make_array<CIRInstructionRef>(ctx.allocator);
                        for (auto&& it : info.args) {
                            hook_args.push_back(build_inst_for_expr(ctx, it));
                        }
                        result = Make_Instruction<CIROperator::Hook>(
                            ctx,
                            expr,
                            {
                                .name = csym->name,
                                .arg_insts = hook_args.copy(permanent_allocator()),
                            }
                        );
                    }

                    break;
                }
            }

            auto called_thing_inst = build_inst_for_expr(ctx, info.callee);

            Array<CIRInstructionRef> arg_insts = make_array<CIRInstructionRef>(ctx.allocator);
            for (auto&& it : info.args) {
                arg_insts.push_back(build_inst_for_expr(ctx, it));
            }

            // 实例化排在签名消费方之前：$T 模板在此具化，后续拿到的都是真签名
            auto instantiate = Make_Instruction<CIROperator::InstantiateFunc>(
                ctx,
                expr,
                {
                    .called_thing = called_thing_inst,
                    .arg_insts = arg_insts.copy(permanent_allocator()),
                }
            );

            // func_type = TypeOfInstResult(被调对象)。InstantiateFunc 已把 $T 模板具化并
            // 写回 called_thing 的结果，这里读到的就是真函数值
            auto typeof_func = Make_Instruction<CIROperator::TypeOfInstResult>(
                ctx, expr, {.target_inst = called_thing_inst}
            );

            // 每个实参: FunParamType + DetermineType
            FOR(arg_insts) {
                const AstExpr *arg = info.args[it_index];
                auto arg_inst = it;

                // 获取函数参数类型
                auto fpt = Make_Instruction<CIROperator::FuncParamType>(
                    ctx,
                    arg,
                    {
                        .type_of_func_type_inst = typeof_func,
                        .param_index = it_index,
                    }
                );

                auto determine_type = Make_Instruction<CIROperator::DetermineType>(
                    ctx,
                    arg,
                    {
                        .determining_inst = arg_inst,
                        .type_inst = fpt,
                    }
                );
            }

            auto call_inst = Make_Instruction<CIROperator::Call>(
                ctx,
                expr,
                {
                    .called_thing = called_thing_inst,
                    .arg_insts = arg_insts.copy(permanent_allocator()),
                }
            );

            result = call_inst;
        } break;

        case AstExprKind::If: {
            const auto& info = *static_cast<const AstIfExpr *>(expr);
            ASSERT(info.condition != nullptr);
            ASSERT(info.then_expr != nullptr);
            ASSERT(info.else_expr != nullptr);

            auto cond_inst = build_inst_for_expr(ctx, info.condition);

            CIRBlockRef true_blk = INVALID_BLOCK;
            {
                true_blk = Begin_Block(ctx, false, false, true);
                defer(End_Block(ctx));

                auto then_inst = build_inst_for_expr(ctx, info.then_expr);
                New_Break(ctx, CIRInstructionRef(true_blk, ctx.pkg), then_inst, info.then_expr);
            }

            CIRBlockRef false_blk = INVALID_BLOCK;
            {
                false_blk = Begin_Block(ctx, false, false, true);
                defer(End_Block(ctx));

                auto else_inst = build_inst_for_expr(ctx, info.else_expr);
                New_Break(ctx, CIRInstructionRef(false_blk, ctx.pkg), else_inst, info.else_expr);
            }

            result = Make_Instruction<CIROperator::IfExpr>(
                ctx,
                expr,
                {
                    .condition_inst = cond_inst,
                    .true_block = true_blk,
                    .false_block = false_blk,
                }
            );

        } break;

        case AstExprKind::Binary: {
            const auto& info = *static_cast<const AstBinaryExpr *>(expr);
            if (is_logic_operator(info.op)) {
                CIRBlockRef result_blk = Begin_Block(ctx, false, false);

                auto left_inst = build_inst_for_expr(ctx, info.left);

                // @todo 报错很糟糕, 因为要是类型不对, 这些隐式指令没法映射到源码
                // 是否求值右边表达式的条件
                CIRInstructionRef cond = INVALID_INST;
                {
                    switch (info.op) {
                        case TokenType::DoubleAnd: {
                            // &&: 左为真才求值右操作数 → cond = (left == true)
                            auto true_val = make_value(easy_type(Type_bool));
                            true_val.bool_val(true);
                            auto true_const = Make_Instruction<CIROperator::ConstantValue>(
                                ctx, expr, {.value = true_val}
                            );

                            cond = Make_Instruction<CIROperator::Binary>(
                                ctx,
                                expr,
                                {
                                    .op = TokenType::DoubleEqual,
                                    .left_inst = left_inst,
                                    .right_inst = true_const,
                                }
                            );
                        } break;

                        case TokenType::DoubleOr: {
                            // ||: 左为假才求值右操作数 → cond = (left == false)
                            auto false_val = make_value(easy_type(Type_bool));
                            false_val.bool_val(false);
                            auto false_const = Make_Instruction<CIROperator::ConstantValue>(
                                ctx, expr, {.value = false_val}
                            );

                            cond = Make_Instruction<CIROperator::Binary>(
                                ctx,
                                expr,
                                {
                                    .op = TokenType::DoubleEqual,
                                    .left_inst = left_inst,
                                    .right_inst = false_const,
                                }
                            );
                        } break;

                        default: {
                            UNREACHABLE();
                        } break;
                    }
                }

                CIRBlockRef true_blk = INVALID_BLOCK;
                {
                    true_blk = Begin_Block(ctx, false, false);
                    defer(End_Block(ctx));

                    auto right_inst = build_inst_for_expr(ctx, info.right);

                    auto bin = Make_Instruction<CIROperator::Binary>(
                        ctx,
                        expr,
                        {
                            .op = info.op,
                            .left_inst = left_inst,
                            .right_inst = right_inst,
                        }
                    );

                    // NOTE: 直接返回给外层result_blk
                    New_Break(ctx, CIRInstructionRef(result_blk, ctx.pkg), bin, expr);
                }

                CIRBlockRef false_blk = INVALID_BLOCK;
                {
                    false_blk = Begin_Block(ctx, false, false);
                    defer(End_Block(ctx));

                    auto false_val = make_value(easy_type(Type_bool));
                    false_val.bool_val(info.op == TokenType::DoubleOr); // && → false,
                                                                        // || → true
                    auto false_const = Make_Instruction<CIROperator::ConstantValue>(
                        ctx, expr, {.value = false_val}
                    );

                    // NOTE: 直接返回给外层result_blk
                    New_Break(ctx, CIRInstructionRef(result_blk, ctx.pkg), false_const, expr);
                }

                // 判断是否需要求值右边表达式, 如果为真则求值右边表达式, 否则直接返回左边的结果
                // is_short_circuit：TypeOnly 遍历两分支时，死分支（右操作数）关闭常量折叠，
                // 活分支 RHS 常量错误（如 10/0）仍照常报出；普通 if/else 不受影响。
                auto condbr_eval_right = Make_Instruction<CIROperator::CondBr>(
                    ctx,
                    expr,
                    {
                        .condition_inst = cond,
                        .true_block = true_blk,
                        .false_block = false_blk,
                        .is_short_circuit = true,
                    }
                );

                End_Block(ctx);
                result = New_BlockRef(ctx, expr, result_blk); // 父块线性扫描下降标记
            } else {
                auto left_inst = build_inst_for_expr(ctx, info.left);
                auto right_inst = build_inst_for_expr(ctx, info.right);

                auto bin = Make_Instruction<CIROperator::Binary>(
                    ctx,
                    expr,
                    {
                        .op = info.op,
                        .left_inst = left_inst,
                        .right_inst = right_inst,
                    }
                );
                result = bin;
            }

        } break;

        case AstExprKind::Unary: {
            const auto& info = *static_cast<const AstUnaryExpr *>(expr);
            auto op = info.op;

            // &x: 左值取地址 → 指针值
            if (op == TokenType::And) {
                auto lval = build_ptr_inst_for_expr(ctx, info.operand);
                auto addr_of =
                    Make_Instruction<CIROperator::AddrOf>(ctx, expr, {.lval_inst = lval});
                result = addr_of;
                break;
            }
            // ^ptr: 对指针值 LoadLValToRVal
            if (op == TokenType::Caret) {
                auto ptr_val_inst = build_inst_for_expr(ctx, info.operand);
                auto load =
                    Make_Instruction<CIROperator::Deref>(ctx, expr, {.operand_inst = ptr_val_inst});
                result = load;
                break;
            }

            // -, !, ~, 等其他一元运算
            auto operand_inst = build_inst_for_expr(ctx, info.operand);
            auto un = Make_Instruction<CIROperator::Unary>(
                ctx,
                expr,
                {
                    .op = op,
                    .operand_inst = operand_inst,
                }
            );
            result = un;
        } break;

        case AstExprKind::Cast: {
            const auto& info = *static_cast<const AstCastExpr *>(expr);
            auto target_inst = build_inst_for_expr(ctx, info.target_type_ast);
            auto value_inst = build_inst_for_expr(ctx, info.expr, target_inst);
            auto cast = Make_Instruction<CIROperator::Cast>(
                ctx,
                expr,
                {
                    .expr_inst = value_inst,
                    .target_type_inst = target_inst,
                }
            );
            result = cast;
        } break;

        case AstExprKind::Constant: {
            const auto& info = *static_cast<const AstConstantExpr *>(expr);
            auto c = Make_Instruction<CIROperator::ConstantValue>(ctx, expr, {.value = info.value});
            result = c;
        } break;

        case AstExprKind::StructInit: {
            const auto& info = *static_cast<const AstStructInitExpr *>(expr);
            CIRInstructionRef struct_type_inst = INVALID_INST;
            if (info.type_ast != nullptr) {
                struct_type_inst = build_block_ref_inst_for_expr(ctx, info.type_ast, true, true);
            } else {
                struct_type_inst = expected_type_inst;
            }

            const bool is_named_init =
                info.fields.count > 0 && info.fields[0].name != GLOBAL_STRING_NONE;

            Array<CIRInstructionRef> field_insts = make_array<CIRInstructionRef>(ctx.allocator);
            auto field_names = make_array<GlobalStringIndex>(permanent_allocator());
            FOR(info.fields) {
                const AstExpr *field_init = it.expr;
                field_names.push_back(it.name);

                auto field_value_inst = build_inst_for_expr(ctx, field_init);

                if (struct_type_inst != INVALID_INST) {
                    // 确定化各个field的类型
                    auto field_type_of_struct = Make_Instruction<CIROperator::FieldTypeOfStruct>(
                        ctx,
                        field_init,
                        {
                            .struct_type_inst = struct_type_inst,
                            .field_index = it_index,
                            .field_name = is_named_init ? it.name : GLOBAL_STRING_NONE,
                        }
                    );

                    auto determine_type = Make_Instruction<CIROperator::DetermineType>(
                        ctx,
                        field_init,
                        {.determining_inst = field_value_inst, .type_inst = field_type_of_struct}
                    );
                }

                field_insts.push_back(field_value_inst);
            }

            auto init = Make_Instruction<CIROperator::StructInit>(
                ctx,
                expr,
                {
                    .struct_type_inst = struct_type_inst,
                    .field_init_insts = field_insts.copy(permanent_allocator()),
                    .field_names = field_names,
                }
            );
            result = init;
        } break;

        case AstExprKind::FieldAccess: {
            const auto& info = *static_cast<const AstFieldAccessExpr *>(expr);
            auto parent = build_access_inst_for_expr(ctx, info.parent);
            auto fa = Make_Instruction<CIROperator::FieldAccess>(
                ctx,
                expr,
                {
                    .parent_inst = parent.inst,
                    .field_name = info.field_name,
                }
            );
            result = fa;
        } break;

        case AstExprKind::ArrayInit: {
            const auto& info = *static_cast<const AstArrayInitExpr *>(expr);
            Array<CIRInstructionRef> element_insts = make_array<CIRInstructionRef>(ctx.allocator);
            for (const AstExpr *elem : info.elements) {
                element_insts.push_back(build_inst_for_expr(ctx, elem));
            }

            auto init = Make_Instruction<CIROperator::ArrayInit>(
                ctx,
                expr,
                {
                    .element_insts = element_insts.copy(permanent_allocator()),
                }
            );
            result = init;
        } break;

        case AstExprKind::Index: {
            const auto& info = *static_cast<const AstIndexExpr *>(expr);
            auto array = build_access_inst_for_expr(ctx, info.base);
            auto index_inst = build_inst_for_expr(ctx, info.index_expr);

            // TODO: SYMPLIFY 确定化 index_inst 的类型
            auto determine_type = Make_Instruction<CIROperator::DetermineType>(
                ctx,
                expr,
                {
                    .determining_inst = index_inst,
                    .type_inst = INVALID_INST,
                }
            );

            auto idx = Make_Instruction<CIROperator::Index>(
                ctx,
                expr,
                {
                    .array_inst = array.inst,
                    .index_inst = index_inst,
                }
            );
            result = idx;
        } break;

        case AstExprKind::StringLiteral: {
            const auto& info = *static_cast<const AstStringLiteralExpr *>(expr);
            GlobalStringIndex str = info.str;

            ctx.pkg->string_literals.push_back(str);

            auto count_str = static_cast<isize>(xp_string_count(get_global_string(str)));

            // 字面量字节本身就在 permanent 内存里（parser 造的），无需再抄一份

            auto string_ident = Make_Instruction<CIROperator::IdentVal>(
                ctx,
                expr,
                {
                    .ident = context()->known_global_strings.string,
                    .symbol = find_symbol_ref_until_global(
                        context()->global_scope, context()->known_global_strings.string
                    ),
                }
            );

            auto s = Make_Instruction<CIROperator::StringLiteral>(
                ctx,
                expr,
                {
                    .count = count_str,
                    .str = str,
                    .string_type_inst = string_ident,
                }
            );

            result = s;
        } break;

        case AstExprKind::PointerType: {
            const auto& info = *static_cast<const AstPointerTypeExpr *>(expr);
            auto pointed_inst = build_inst_for_expr(ctx, info.pointed_type_ast);
            auto pt = Make_Instruction<CIROperator::PointerType>(
                ctx,
                expr,
                {
                    .pointed_type_inst = pointed_inst,
                }
            );
            result = pt;
        } break;

        case AstExprKind::ArrayType: {
            const auto& info = *static_cast<const AstArrayTypeExpr *>(expr);
            auto elem_inst = build_inst_for_expr(ctx, info.element_type_ast);
            auto count_inst = build_inst_for_expr(ctx, info.count_expr);
            auto at = Make_Instruction<CIROperator::ArrayType>(
                ctx,
                expr,
                {
                    .element_type_inst = elem_inst,
                    .count_inst = count_inst,
                }
            );
            result = at;
        } break;

        case AstExprKind::SliceType: {
            const auto& info = *static_cast<const AstSliceTypeExpr *>(expr);
            auto elem_inst = build_inst_for_expr(ctx, info.element_type_ast);
            auto st = Make_Instruction<CIROperator::SliceType>(
                ctx,
                expr,
                {
                    .element_type_inst = elem_inst,
                }
            );
            result = st;
        } break;

        case AstExprKind::AnonStructType: {
            const auto& info = *static_cast<const AstAnonStructTypeExpr *>(expr);
            Array<CIRInstructionRef> field_type_insts =
                make_array<CIRInstructionRef>(ctx.allocator);
            FOR(info.field_types) {
                field_type_insts.push_back(build_inst_for_expr(ctx, it));
            }
            auto ast = Make_Instruction<CIROperator::AnonStructType>(
                ctx,
                expr,
                {
                    .field_type_insts = field_type_insts.copy(permanent_allocator()),
                }
            );
            result = ast;
        } break;

        case AstExprKind::Struct: {
            const auto& info = *static_cast<const AstStructExpr *>(expr);
            auto scope_guard = ScopeGuard(ctx, expr);

            CIRBlockRef struct_decl_blk = Begin_Block(ctx, true, false);

            // 1. GetOrInitStruct
            auto decl_init = Make_Instruction<CIROperator::GetOrInitStruct>(
                ctx,
                expr,
                {
                    .decl_ast = expr,
                    .symbol = info.symbol,
                    .scope = ctx.scope,
                }
            );

            // return <type-decl>: 类型身份已定, 提前登记返回值以中断递归
            if (ctx.building_return_type_decl) {
                ctx.building_return_type_decl = false;
                Make_Instruction<CIROperator::PublishReturnValue>(
                    ctx,
                    expr,
                    {
                        .target_block = ctx.func_body_block,
                        .value_inst = decl_init,
                    }
                );
            }

            // 2. 每个字段: 类型 Block + StructField（纯数据，不干活）
            Array<CIRInstructionRef> field_insts = make_array<CIRInstructionRef>(ctx.allocator);
            for (const AstFieldDecl *field : info.fields) {
                auto type_block = build_block_ref_inst_for_expr(ctx, field->type_ast, true, false);

                auto sf = Make_Instruction<CIROperator::StructField>(
                    ctx,
                    field,
                    {
                        .type_block_inst = type_block,
                        .name = field->name,
                    }
                );
                field_insts.push_back(sf);
            }

            CIRInstructionRef align_inst = INVALID_INST;
            if (info.align_ast != nullptr) {
                align_inst = build_block_ref_inst_for_expr(ctx, info.align_ast, true, true);
            }

            // 3. FinishStruct — 集中完成所有工作
            auto finish = Make_Instruction<CIROperator::FinishStruct>(
                ctx,
                expr,
                {
                    .struct_decl_inst = decl_init,
                    .field_insts = field_insts.copy(permanent_allocator()),
                    .align_inst = align_inst,
                }
            );
            New_Break(ctx, CIRInstructionRef(struct_decl_blk, ctx.pkg), finish, expr);
            End_Block(ctx);
            New_BlockRef(ctx, expr, struct_decl_blk);

            // 成员由符号按需触发。若把值块放进当前块，取结构体类型也会执行所有成员。
            if (info.const_decls.count > 0) {
                Begin_Block(ctx, true, true);
                for (const AstConstDecl *const_decl : info.const_decls) {
                    build_inst_for_const_decl(ctx, const_decl);
                }
                End_Block(ctx);
            }

            result = finish;
        } break;

        case AstExprKind::Enum: {
            const auto& info = *static_cast<const AstEnumExpr *>(expr);
            auto scope_guard = ScopeGuard(ctx, expr);

            CIRInstructionRef tag_type_inst;
            if (info.type_ast != nullptr) {
                tag_type_inst = build_block_ref_inst_for_expr(ctx, info.type_ast, true, false);
            } else {
                CIRBlockRef ti_blk = Begin_Block(ctx, true, false);

                auto val = make_value(type_type());
                val.type_val(easy_type(Type_i32));
                auto i32_type_inst =
                    Make_Instruction<CIROperator::ConstantValue>(ctx, expr, {.value = val});

                New_Break(ctx, CIRInstructionRef(ti_blk, ctx.pkg), i32_type_inst, expr);

                End_Block(ctx);
                tag_type_inst = New_BlockRef(ctx, expr, ti_blk);
            }

            Array<EnumFieldInit> fields = make_array<EnumFieldInit>(permanent_allocator());
            CIRInstructionRef prev_field_inst = INVALID_INST;
            for (const AstDecl *field : info.fields) {
                EnumFieldInit ef;
                if (field->kind == AstDeclKind::Const) {
                    auto *const_decl = static_cast<const AstConstDecl *>(field);
                    ef.name = const_decl->name;
                    ef.value_inst = build_inst_for_const_decl(ctx, const_decl);

                    Make_Instruction<CIROperator::DetermineType>(
                        ctx,
                        field,
                        {
                            .determining_inst = ef.value_inst,
                            .type_inst = tag_type_inst,
                        }
                    );
                } else {
                    ef.name = static_cast<const AstEnumFieldDecl *>(field)->name;

                    Value offset = make_value(easy_type(Type_untyped_int));
                    offset.integer_val(prev_field_inst == INVALID_INST ? 0 : 1);
                    auto offset_inst =
                        Make_Instruction<CIROperator::ConstantValue>(ctx, field, {.value = offset});

                    if (prev_field_inst == INVALID_INST) {
                        ef.value_inst = offset_inst;
                    } else {
                        ef.value_inst = Make_Instruction<CIROperator::Binary>(
                            ctx,
                            field,
                            {
                                .op = TokenType::Add,
                                .left_inst = prev_field_inst,
                                .right_inst = offset_inst,
                            }
                        );
                    }

                    Make_Instruction<CIROperator::DetermineType>(
                        ctx,
                        field,
                        {
                            .determining_inst = ef.value_inst,
                            .type_inst = tag_type_inst,
                        }
                    );
                }
                prev_field_inst = ef.value_inst;
                fields.push_back(ef);
            }

            auto decl_init = Make_Instruction<CIROperator::EnumDeclInit>(
                ctx,
                expr,
                {
                    .tag_type_inst = tag_type_inst,
                    .decl_ast = expr,
                    .symbol = info.symbol,
                    .scope = ctx.scope,
                    .fields = fields,
                }
            );
            result = decl_init;
        } break;

        case AstExprKind::Function: {
            const auto& info = *static_cast<const AstFunctionExpr *>(expr);
            // 命名取分析期绑好的 symbol（const 直接值或 if 臂）；匿名则无名
            SymbolInfoRef func_sym = info.symbol;

            if (func_sym != SymbolInfoRef::INVALID_REF) {
                result = build_func_decl(ctx, &info, func_sym);
            } else {
                result = build_func_decl(ctx, &info, std::nullopt);
            }
        } break;

        case AstExprKind::Union: {
            const auto& info = *static_cast<const AstUnionExpr *>(expr);
            auto scope_guard = ScopeGuard(ctx, expr);

            CIRBlockRef union_decl_blk = Begin_Block(ctx, true, false);

            // 1. GetOrInitUnion
            auto decl_init = Make_Instruction<CIROperator::GetOrInitUnion>(
                ctx,
                expr,
                {
                    .decl_ast = expr,
                    .symbol = info.symbol,
                    .scope = ctx.scope,
                }
            );

            // return <type-decl>: 类型身份已定, 提前登记返回值以中断递归
            if (ctx.building_return_type_decl) {
                ctx.building_return_type_decl = false;
                Make_Instruction<CIROperator::PublishReturnValue>(
                    ctx,
                    expr,
                    {
                        .target_block = ctx.func_body_block,
                        .value_inst = decl_init,
                    }
                );
            }

            // 2. 每个字段: 类型 Block + StructField（纯数据，不干活）
            Array<CIRInstructionRef> field_insts = make_array<CIRInstructionRef>(ctx.allocator);
            for (const AstFieldDecl *field : info.fields) {
                auto type_block = build_block_ref_inst_for_expr(ctx, field->type_ast, true, false);

                auto sf = Make_Instruction<CIROperator::StructField>(
                    ctx,
                    field,
                    {
                        .type_block_inst = type_block,
                        .name = field->name,
                    }
                );
                field_insts.push_back(sf);
            }

            // 3. FinishUnion — 集中完成所有工作
            auto finish = Make_Instruction<CIROperator::FinishUnion>(
                ctx,
                expr,
                {
                    .union_decl_inst = decl_init,
                    .field_insts = field_insts.copy(permanent_allocator()),
                }
            );
            New_Break(ctx, CIRInstructionRef(union_decl_blk, ctx.pkg), finish, expr);
            End_Block(ctx);
            New_BlockRef(ctx, expr, union_decl_blk);

            result = finish;
        } break;

        case AstExprKind::FunctionType: {
            const auto& info = *static_cast<const AstFunctionTypeExpr *>(expr);
            Array<CIRInstructionRef> param_type_insts =
                make_array<CIRInstructionRef>(ctx.allocator);
            for (const AstExpr *param_type : info.param_types) {
                param_type_insts.push_back(build_inst_for_expr(ctx, param_type));
            }

            CIRInstructionRef return_type_inst = build_inst_for_expr(ctx, info.return_type_ast);

            result = Make_Instruction<CIROperator::FuncType>(
                ctx,
                expr,
                {
                    .param_type_insts = param_type_insts.copy(permanent_allocator()),
                    .return_type_inst = return_type_inst,
                    .is_extern_c = info.is_extern_c,
                }
            );
        } break;

        case AstExprKind::TypeParam: {
            const auto& info = *static_cast<const AstTypeParamExpr *>(expr);
            auto as_ident_val_inst = Make_Instruction<CIROperator::IdentVal>(
                ctx,
                expr,
                {
                    .ident = info.decl->name,
                    .symbol = info.decl->symbol,
                }
            );
            result = as_ident_val_inst;
        } break;

        default: {
            DEBUG_LOG("Unsupported AST type for CIR generation: {}", static_cast<int>(expr->kind));
            UNREACHABLE();
        } break;
    }

    return result;
}

CIRInstructionRef CIRBuilder::Alloc_Var(
    CIRBuildContext& ctx,
    GlobalStringIndex name,
    bool is_var_arg,
    bool no_zero_init,
    const AstDecl *ast,
    SymbolInfoRef symbol,
    bool is_param
) {
    isize slot = ctx.func ? ctx.func->slot_count++ : -1;
    auto vd = Make_Instruction<CIROperator::VariableDecl>(
        ctx,
        ast,
        {
            .name = name,
            .symbol = symbol,
            .slot = slot,
            .is_var_arg = is_var_arg,
            .is_param = is_param,
            .no_zero_init = no_zero_init,
        }
    );
    return vd;
}

CIRInstructionRef CIRBuilder::New_Break(
    CIRBuildContext& ctx,
    CIRInstructionRef break_block,
    CIRInstructionRef break_value_inst,
    const Ast *ast,
    bool is_return
) {
    ASSERT(break_block.is_block());

    expand_defered_stmts(ctx, ctx.pkg->block(break_block.block_ref).scope);

    auto br = Make_Instruction<CIROperator::Break>(
        ctx,
        ast,
        {
            .break_block = break_block,
            .break_value_inst = break_value_inst,
        }
    );
    if (is_return) {
        Instruction(ctx, br).info<CIROperator::Break>().info_for_backend.is_return_break = true;
    }
    return br;
}

CIRInstructionRef CIRBuilder::New_Instruction(
    CIRBuildContext& ctx, CIROperator op, const Ast *ast
) {
    CIRInstruction inst{};
    inst.op = op;
    inst.src_loc = ast ? ast->src_loc : SourceLocation{};

    CIRBlockRef blk = ctx.block_stack.back();
    isize inst_index = ctx.pkg->block_mut(blk).push_back_inst(inst);

    return CIRInstructionRef{blk, inst_index, ctx.pkg};
}

CIRInstruction& CIRBuilder::Instruction(CIRBuildContext& ctx, CIRInstructionRef ref) {
    return ctx.pkg->inst_mut(ref);
}

CIRInstructionRef CIRBuilder::New_BlockRef(CIRBuildContext& ctx, const Ast *ast, CIRBlockRef blk) {
    return Make_Instruction<CIROperator::BlockRef>(ctx, ast, {.block_ref = blk});
}

CIRBlockRef CIRBuilder::Begin_Block(
    CIRBuildContext& ctx, bool is_comptime, bool immediate_eval, bool yields_value
) {
    ASSERT(!immediate_eval || is_comptime);

    CIRBlockRef blk =
        ctx.pkg->create_block(is_comptime, immediate_eval, false, yields_value, ctx.scope);
    ctx.block_stack.push_back(blk);
    return blk;
}

void CIRBuilder::End_Block(CIRBuildContext& ctx) {
    ctx.block_stack.pop_back();
}

CIRBlockRef CIRBuilder::Begin_Loop(CIRBuildContext& ctx) {
    CIRBlockRef blk = ctx.pkg->create_block(false, false, true, false, ctx.scope);

    // 为什么不拓展Begin_Block? 因为我不确定以后的Loop会不会还是基于在Block上加is_loop flag来表示
    // 所以我单独写一个Begin_Loop, 以便以后扩展
    ctx.block_stack.push_back(blk);
    ctx.loop_stack.push_back(CIRInstructionRef(blk, ctx.pkg)); // break 目标 = 块自己（裸句柄）

    return blk;
}

void CIRBuilder::End_Loop(CIRBuildContext& ctx, CIRInstructionRef loop_inst) {
    ASSERT(ctx.loop_stack.back() == loop_inst);

    ctx.loop_stack.pop_back();
    ctx.block_stack.pop_back(); // 同理如上
}

bool CIRBuilder::enter_scope(CIRBuildContext& ctx, const Ast *ast) {
    ScopeRef child = try_enter_scope(&*ctx.scope, ast);
    if (child == ScopeRef::INVALID_REF) {
        return false;
    }

    xp_hash_map_remove(&ctx.scope_defered_stmts, child);
    ctx.scope = child;

    return true;
}

void CIRBuilder::exit_scope(CIRBuildContext& ctx) {
    ScopeRef parent = try_exit_scope(&*ctx.scope);
    if (parent == ScopeRef::INVALID_REF) {
        return;
    }

    // 正常出口展开本作用域的 defer。提前退出路径已由 New_Break 各自展开；
    // 编译期执行时 Break 之后即不可达，不会执行到这里生产的指令。
    emit_scope_defers(ctx, ctx.scope, true);

    ctx.scope = parent;
}

ScopeGuard::ScopeGuard(CIRBuildContext& ctx, const Ast *ast)
    : ctx(&ctx),
      entered(false) {
    if (ast != nullptr) {
        entered = CIRBuilder::enter_scope(ctx, ast);
    }
}

ScopeGuard::~ScopeGuard() {
    if (entered) {
        CIRBuilder::exit_scope(*ctx);
    }
}

bool is_type_decl_ast(const AstExpr *expr) {
    return expr->kind == AstExprKind::Struct || expr->kind == AstExprKind::Union
        || expr->kind == AstExprKind::Enum;
}

// 展开某个作用域收集的 defer（逆序）。consume：作用域真正结束 → 清空收集表；
// 提前退出 → 保留，供同一作用域的其他退出路径各自展开。
static void emit_scope_defers(CIRBuildContext& ctx, ScopeRef scope, bool consume) {
    Array<const AstStmt *> to_build = {};
    if (auto *defered_stmts = xp_hash_map_get(ctx.scope_defered_stmts, scope)) {
        to_build = *defered_stmts; // 拷贝：展开 defer 可能插入同表，触发 rehash
    }
    if (consume) {
        xp_hash_map_remove(&ctx.scope_defered_stmts, scope);
    }

    ScopeRef saved_scope = ctx.scope;
    ctx.scope = scope;
    for (auto j = to_build.count - 1; j >= 0; --j) {
        CIRBuilder::build_inst_for_stmt(ctx, to_build[j]);
    }
    ctx.scope = saved_scope;
}

// 提前退出：把 ctx.scope 到 target_scope 之间各层的 defer 按内→外展开
static void expand_defered_stmts(CIRBuildContext& ctx, ScopeRef target_scope) {
    for (auto scope = ctx.scope; scope != target_scope && scope != ScopeRef::INVALID_REF;
         scope = scope->parent) {
        emit_scope_defers(ctx, scope, false);
    }
}
