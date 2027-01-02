

// 标识符引用与声明各自记录绑定的符号。

#include "analyser.hpp"

#include "common.hpp"

#include "context.hpp"

#include "ast_visit.hpp"

#include "type_check.hpp"

#include "error_msg.hpp"

#include "print.hpp"

#include "path.hpp"
#include "value_ops.hpp"
#include "cir_interpreter.hpp"

struct Analyser {
    ScopeRef current_scope;
    AstFile *curr_ast_file;
    bool under_file_scope = false;
    bool in_defer = false;      // 正在解析 defer 内部的语句
    isize defer_loop_depth = 0; // defer 内已进入的循环层数（循环里的 break/continue 合法）
};

Analyser make_analyser(AstFile *curr_ast_file);
Analyser new_scope(
    Analyser old_state,
    ScopeType type,
    const Ast *related_ast,
    std::optional<ScopeRef> parent_scope = std::nullopt
);

//
// decls
//

void collect_top_level_symbols_in_program();
void collect_top_level_symbols_in_file(AstFile *ast_file);
void collect_var_decl_symbol(
    AstVariableDecl *var_decl_ast, Analyser analyser, bool under_file_scope
);
static std::optional<SymbolInfoRef> add_decl_symbol(
    AstDecl *decl_ast, GlobalStringIndex name, ScopeRef target_scope, AstFile *file, bool no_shadow
);
static std::optional<SymbolInfoRef> collect_const_decl_symbol(
    AstConstDecl *const_decl_ast, ScopeRef target_scope, AstFile *file
);
static bool shadow_blocked(ScopeRef target_scope, SourceLocation loc, GlobalStringIndex name);

void resolve_top_levels();
void resolve_ast_file(AstFile *ast_file, Analyser analyser);
void resolve_top_level_comptime_if();
static bool comptime_if_condition_ready(AstExpr *expr, Analyser analyser, bool report_error);
void resolve_comptime_if_bodies(AstComptimeIfStmt *ast, Analyser analyser);
void resolve_top_stmt(AstStmt *ast, Analyser analyser);
void resolve_fn_param_list(Array<AstParamDecl *>, Analyser);
void resolve_function_decl(AstFunctionExpr *ast, Analyser analyser);
void resolve_import_decl(AstImportDecl *import_ast, Analyser analyser);
void resolve_struct_decl(AstStructExpr *decl, Analyser analyser);
void resolve_enum_decl(AstEnumExpr *decl, Analyser analyser);
void resolve_union_decl(AstUnionExpr *decl, Analyser analyser);

void resolve_var_decl(AstVariableDecl *var_decl_ast, Analyser analyser);
void resolve_local_stmt(AstStmt *stmt_ast, Analyser analyser);
void resolve_defer_stmt(AstDeferStmt *stmt_ast, Analyser analyser);
void resolve_expr(AstExpr *expr_ast, Analyser analyser);
void resolve_expr2(AstExpr *expr_ast, Analyser analyser);
void resolve_block(AstBlockStmt *ast, Analyser analyser, bool need_new_scope);

void resolve_const_decl(AstConstDecl *ast, Analyser analyser);
void resolve_const_decl_body(
    AstConstDecl *const_decl_ast, Analyser analyser, SymbolInfoRef symbol_ref
);
void resolve_const_decl_local(
    AstConstDecl *const_decl_ast, Analyser analyser, TypeRef target_type = nullptr
);
void resolve_top_level_var_decl(AstVariableDecl *ast, Analyser analyser);
void resolve_ident(AstIdentExpr *ident_ast, Analyser analyser);
void resolve_field_access(AstFieldAccessExpr *field_access_ast, Analyser analyser);
bool may_fall_through(AstStmt *ast);

CoroutineTask<void> resolve_comptime_if(
    CoroutineManager& manager,
    AstComptimeIfStmt *ast,
    Analyser analyser,
    Array<CoroutineTask<void>> *tasks,
    bool *report_errors
);

//
// 总流程
//

void resolve_program() {
    resolve_top_levels();

    for (AstFile *ast_file : context()->ast_files) {
        resolve_ast_file(ast_file, make_analyser(ast_file));
    }
}

void resolve_top_levels() {
    // init global scope
    if (context()->global_scope == ScopeRef::INVALID_REF) {
        context()->global_scope = alloc_scope(
            &context()->all_scopes, ScopeRef::INVALID_REF, ScopeType::Global, permanent_allocator()
        );
        init_global_symbols();
    }

    collect_top_level_symbols_in_program();
    resolve_top_level_comptime_if();
}

//
// Symbol Collect
//

// 注册基础类型符号
void init_global_symbols() {
    CIRBuildContext ctx = CIRBuildContext::init(
        stage_allocator(), context()->global_scope, context()->cir_package.top_blk
    );
    defer(CIRBuildContext::free(ctx));

    auto add_type_symbol = [&](GlobalStringIndex name, Value type_val) {
        auto const_inst = CIRBuilder::Make_Instruction<CIROperator::ConstantValue>(
            ctx, nullptr, {.value = type_val}
        );
        SymbolInfo symbol_info = make_symbol(name, nullptr, nullptr);
        symbol_info.val(CIRInstResultRef::init(const_inst));
        symbol_info.state = SymbolState::Solved;
        add_symbol_to_scope(&*context()->global_scope, symbol_info);
    };

    auto insert_basic_type = [&](TypeKind kind) {
        Value type_val = make_value(type_type());
        type_val.type_val(easy_type(kind));
        add_type_symbol(get_type_kind_str(kind), type_val);
    };

    insert_basic_type(Type_void);
    insert_basic_type(Type_bool);
    insert_basic_type(Type_i8);
    insert_basic_type(Type_i16);
    insert_basic_type(Type_i32);
    insert_basic_type(Type_i64);
    insert_basic_type(Type_u8);
    insert_basic_type(Type_u16);
    insert_basic_type(Type_u32);
    insert_basic_type(Type_u64);
    insert_basic_type(Type_f32);
    insert_basic_type(Type_f64);
    insert_basic_type(Type_isize);
    insert_basic_type(Type_usize);

    {
        GlobalStringIndex type_string = context()->known_global_strings.type;
        TypeRef type_type_ref = type_type();
        Value type_type_value = make_value(type_type_ref);
        type_type_value.type_val(type_type_ref);
        add_type_symbol(type_string, type_type_value);
    }
}

void collect_top_level_symbols_in_program() {
    // alloc all scopes for ast_files
    for (AstFile *ast_file : context()->ast_files) {
        if (ast_file->is_builtin) {
            ast_file->public_file_scope = context()->global_scope;
        } else {
            ast_file->public_file_scope = alloc_scope(
                &context()->all_scopes,
                context()->global_scope,
                ScopeType::PublicFile,
                permanent_allocator()
            );
        }

        ast_file->file_scope = alloc_scope(
            &context()->all_scopes,
            ast_file->public_file_scope,
            ScopeType::File,
            permanent_allocator()
        );
    }

    // then collect
    for (AstFile *ast_file : context()->ast_files) {
        collect_top_level_symbols_in_file(ast_file);
    }
}

void collect_top_level_symbols_in_file(AstFile *ast_file) {
    bool under_file_scope = false;

    for (auto&& it : ast_file->top_levels) {
        AstStmt *top_level = it;

        // #under_is_file_scope 每个文件只能有一条；它下面的顶层声明落文件作用域
        if (top_level->kind == AstStmtKind::UnderIsFileScope) {
            if (under_file_scope) {
                context()->reporter.report_error(
                    top_level->src_loc, "directive '#under_is_file_scope' repeated"
                );
            }
            under_file_scope = true;
            continue;
        }

        if (top_level->kind != AstStmtKind::Decl) {
            continue;
        }
        AstDecl *decl = static_cast<AstDeclStmt *>(top_level)->decl;
        if (decl->kind == AstDeclKind::Import) {
            auto *import_ast = static_cast<AstImportDecl *>(decl);
            if (import_ast->name != GLOBAL_STRING_NONE) {
                ScopeRef target_scope =
                    under_file_scope ? ast_file->file_scope : ast_file->public_file_scope;
                add_decl_symbol(import_ast, import_ast->name, target_scope, ast_file, false);
            } else {
                for (AstFile *imported_file : context()->ast_files) {
                    if (imported_file->source_code.file_path != import_ast->path) {
                        continue;
                    }
                    if (imported_file->public_file_scope != ScopeRef::INVALID_REF) {
                        ScopeRef target_scope =
                            under_file_scope ? ast_file->file_scope : ast_file->public_file_scope;
                        target_scope->kid_scopes.push_back(imported_file->public_file_scope);
                    }
                    break;
                }
            }
            continue;
        }

        switch (decl->kind) {
            case AstDeclKind::Const: {
                ScopeRef target_scope =
                    under_file_scope ? ast_file->file_scope : ast_file->public_file_scope;
                collect_const_decl_symbol(
                    static_cast<AstConstDecl *>(decl), target_scope, ast_file
                );
            } break;

            case AstDeclKind::Variable: {
                collect_var_decl_symbol(
                    static_cast<AstVariableDecl *>(decl), make_analyser(ast_file), under_file_scope
                );
            } break;

            default:
                continue;
        }
    }
}

void collect_var_decl_symbol(
    AstVariableDecl *var_decl_ast, Analyser analyser, bool under_file_scope
) {
    // 顶层变量只允许文件作用域（文件外不可见，跨文件访问须显式提供函数）
    if (!under_file_scope) {
        context()->reporter.report_error(var_decl_ast->src_loc, "全局变量必须声明在文件作用域内");
        return;
    }

    auto& names = var_decl_ast->bindings;
    ASSERT(names.count > 0);

    FOR(names) {
        GlobalStringIndex name = it.name;

        SymbolInfoRef info = find_symbol_ref_curr(analyser.current_scope, name);
        if (info != SymbolInfoRef::INVALID_REF) {
            context()->reporter.report_error(
                var_decl_ast->src_loc, "symbol '{}' repeated definition", get_global_string(name)
            );
            return;
        }

        if (shadow_blocked(analyser.current_scope, var_decl_ast->src_loc, name)) {
            return;
        }

        auto new_symbol = make_symbol(name, analyser.curr_ast_file, var_decl_ast);
        const auto symbol_ref = add_symbol_to_scope(&*analyser.current_scope, name, new_symbol);
        names[it_index].symbol = symbol_ref;
    }
}

static std::optional<SymbolInfoRef> add_decl_symbol(
    AstDecl *decl_ast, GlobalStringIndex name, ScopeRef target_scope, AstFile *file, bool no_shadow
) {
    SymbolInfoRef existing = find_symbol_ref_curr(target_scope, name);
    if (existing != SymbolInfoRef::INVALID_REF) {
        context()->reporter.report_error(
            decl_ast->src_loc, "symbol '{}' repeated definition", get_global_string(name)
        );
        return std::nullopt;
    }

    if (shadow_blocked(target_scope, decl_ast->src_loc, name)) {
        return std::nullopt;
    }

    auto new_symbol = make_symbol(name, file, decl_ast);
    new_symbol.no_shadow = no_shadow;

    SymbolInfoRef ref = add_symbol_to_scope(&*target_scope, name, new_symbol);
    if (decl_ast->kind == AstDeclKind::Const) {
        static_cast<AstConstDecl *>(decl_ast)->symbol = ref;
    } else {
        ASSERT(decl_ast->kind == AstDeclKind::Import);
        static_cast<AstImportDecl *>(decl_ast)->symbol = ref;
    }
    return ref;
}

static std::optional<SymbolInfoRef> collect_const_decl_symbol(
    AstConstDecl *const_decl_ast, ScopeRef target_scope, AstFile *file
) {
    return add_decl_symbol(
        const_decl_ast, const_decl_ast->name, target_scope, file, const_decl_ast->is_builtin
    );
}

// 目标作用域里有不可遮蔽的符号则报错，返回 true
static bool shadow_blocked(ScopeRef target_scope, SourceLocation loc, GlobalStringIndex name) {
    SymbolInfoRef shadowed = find_symbol_ref_until_global(target_scope, name);
    if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
        context()->reporter.report_error(
            loc, "symbol '{}' cannot be shadowed", get_global_string(name)
        );
        return true;
    }

    return false;
}

void resolve_top_level_comptime_if() {
    auto& manager = context()->coroutine_manager;
    ASSERT(manager.get_queued_task_count() == 0);

    auto tasks = make_array<CoroutineTask<void>>(stage_allocator());
    defer(array_free(&tasks));
    bool report_errors = false;

    for (AstFile *ast_file : context()->ast_files) {
        Analyser analyser = make_analyser(ast_file);

        for (auto *ast : ast_file->top_levels) {
            if (ast->kind == AstStmtKind::UnderIsFileScope) {
                analyser.under_file_scope = true;
                continue;
            }

            if (ast->kind == AstStmtKind::ComptimeIf) {
                tasks.push_back(resolve_comptime_if(
                    manager, static_cast<AstComptimeIfStmt *>(ast), analyser, &tasks, &report_errors
                ));
            }
        }
    }

    auto completed_comptime_if_count = [](const Array<CoroutineTask<void>>& tasks) {
        isize count = 0;
        for (const auto& task : tasks) {
            if (task.done()) {
                count += 1;
            }
        }
        return count;
    };

    for (;;) {
        const isize completed_before = completed_comptime_if_count(tasks);
        if (completed_before == tasks.count) {
            break;
        }

        const isize round_task_count = tasks.count;
        FOR_0_TO(round_task_count) {
            if (tasks[it].done()) {
                continue;
            }

            ASSERT(
                tasks[it].state() == CoroutineState::Created
                || tasks[it].state() == CoroutineState::Suspended
            );

            const bool scheduled = manager.schedule(tasks[it]);
            ASSERT(scheduled);
            const bool advanced = manager.run_one();
            ASSERT(advanced);
        }

        // 如果一轮遍历都没有完成任何一个任务，说明到头了, 得报错
        const isize completed_after = completed_comptime_if_count(tasks);
        if (completed_after == completed_before) {
            report_errors = true;
            for (auto& it : tasks) {
                if (it.done()) {
                    continue;
                }

                const bool scheduled = manager.schedule(it);
                ASSERT(scheduled);
                const bool advanced = manager.run_one();
                ASSERT(advanced);
                ASSERT(it.done());
            }
            break;
        }
    }

    ASSERT(manager.get_queued_task_count() == 0);

    // 第二阶段：符号收集完成，再统一解析各文件活分支的函数体
    if (report_errors) {
        return;
    }

    for (AstFile *ast_file : context()->ast_files) {
        Analyser analyser = make_analyser(ast_file);

        for (auto *ast : ast_file->top_levels) {
            if (ast->kind == AstStmtKind::UnderIsFileScope) {
                analyser.under_file_scope = true;
                continue;
            }

            if (ast->kind == AstStmtKind::ComptimeIf) {
                resolve_comptime_if_bodies(static_cast<AstComptimeIfStmt *>(ast), analyser);
            }
        }
    }
}

CoroutineTask<void> resolve_comptime_if(
    CoroutineManager& manager,
    AstComptimeIfStmt *ast,
    Analyser analyser,
    Array<CoroutineTask<void>> *tasks,
    bool *report_errors
) {
    while (!comptime_if_condition_ready(ast->condition, analyser, *report_errors)) {
        if (*report_errors) {
            co_return;
        }
        co_await std::suspend_always{};
    }

    auto& ci = *ast;
    resolve_expr(ci.condition, analyser);

    CIRBuildContext ctx = CIRBuildContext::init(
        stage_allocator(), analyser.current_scope, context()->cir_package.top_blk
    );
    defer(CIRBuildContext::free(ctx));

    CIRBlockRef blk = CIRBuilder::build_block_inst_for_expr(ctx, ci.condition, true, true);

    // 解释器自己的执行链：分配器不借用 CIRBuildContext（那是建 CIR 用的）
    Interpreter interp(ctx.allocator);

    CIRInstructionRef blk_ref(blk, ctx.pkg);
    interp.analyze_block(blk);

    if (!interp.result_context().has_result_val(blk_ref)) {
        co_return;
    }

    Value cond = interp.result_context().result_value_opt(blk_ref).value();

    if (cond.type != easy_type(Type_bool)) {
        context()->reporter.report_error(ci.condition->src_loc, "#if 的条件必须是 bool");
        co_return;
    }

    ci.cond_value = cond.bool_val();

    AstBlockStmt *live = ci.cond_value ? ci.then_block : ci.else_block;

    if (live != nullptr) {
        for (AstStmt *s : live->statements) {
            if (s->kind != AstStmtKind::Decl) {
                continue;
            }
            AstDecl *decl = static_cast<AstDeclStmt *>(s)->decl;
            if (decl->kind == AstDeclKind::Const) {
                ScopeRef target_scope = analyser.under_file_scope
                    ? analyser.current_scope
                    : analyser.curr_ast_file->public_file_scope;
                collect_const_decl_symbol(
                    static_cast<AstConstDecl *>(decl), target_scope, analyser.curr_ast_file
                );
            } else if (decl->kind == AstDeclKind::Variable) {
                collect_var_decl_symbol(
                    static_cast<AstVariableDecl *>(decl), analyser, analyser.under_file_scope
                );
            }
        }

        // 只做符号收集：活分支的函数体统一等到所有 #if 的符号都登记完再解析，
        // 否则跨文件引用会受协程调度顺序影响（先解析的文件看不到后注册的 #if 符号）。
        for (AstStmt *s : live->statements) {
            if (s->kind == AstStmtKind::ComptimeIf) {
                tasks->push_back(resolve_comptime_if(
                    manager, static_cast<AstComptimeIfStmt *>(s), analyser, tasks, report_errors
                ));
            }
        }
    }

    co_return;
}

// 第二阶段：所有 #if 的活分支符号都已登记，再解析活分支里的函数体/嵌套 #if。
void resolve_comptime_if_bodies(AstComptimeIfStmt *ast, Analyser analyser) {
    auto& ci = *ast;
    AstBlockStmt *live = ci.cond_value ? ci.then_block : ci.else_block;
    if (live == nullptr) {
        return;
    }

    for (AstStmt *s : live->statements) {
        if (s->kind == AstStmtKind::ComptimeIf) {
            resolve_comptime_if_bodies(static_cast<AstComptimeIfStmt *>(s), analyser);
        } else {
            resolve_top_stmt(s, analyser);
        }
    }
}

struct ComptimeIfVisitor : AstVisitor {
    Analyser analyser;
    bool report_error;
    bool ready;

    bool visit(AstFunctionExpr *) override {
        // 保留原有行为：遇到函数字面量就结束这次检查，ready 不变。
        return false;
    }

    bool visit(AstIdentExpr *node) override {
        const auto name = node->name;
        const auto symbol = find_symbol_ref_until_global(analyser.current_scope, name);
        if (symbol != SymbolInfoRef::INVALID_REF) {
            return true;
        }

        if (report_error) {
            context()->reporter.report_error(
                node->src_loc, "undefined symbol '{}'", get_global_string(name)
            );
        }
        ready = false;
        return false;
    }
};

static bool comptime_if_condition_ready(AstExpr *expr, Analyser analyser, bool report_error) {
    ComptimeIfVisitor check_node;
    check_node.analyser = analyser;
    check_node.report_error = report_error;
    check_node.ready = true;
    check_node.visit_ast(expr);
    return check_node.ready;
}

//
// Analyser
//

void resolve_ast_file(AstFile *ast_file, Analyser analyser) {
    analyser.curr_ast_file = ast_file;

    for (auto&& it : ast_file->top_levels) {
        AstStmt *top_level = it;

        if (top_level->kind == AstStmtKind::UnderIsFileScope) {
            analyser.under_file_scope = true;
            continue;
        } else if (top_level->kind == AstStmtKind::ComptimeIf) {
            continue;
        }

        resolve_top_stmt(top_level, analyser);
    }
}

void resolve_top_stmt(AstStmt *ast, Analyser analyser) {
    if (ast->kind == AstStmtKind::UnderIsFileScope) {
        return;
    }
    if (ast->kind != AstStmtKind::Decl) {
        context()->reporter.report_error(ast->src_loc, "invalid top level declaration");
        return;
    }

    AstDecl *decl = static_cast<AstDeclStmt *>(ast)->decl;
    switch (decl->kind) {
        case AstDeclKind::Const:
            resolve_const_decl(static_cast<AstConstDecl *>(decl), analyser);
            break;

        case AstDeclKind::Import: {
            auto *import_ast = static_cast<AstImportDecl *>(decl);
            if (import_ast->name != GLOBAL_STRING_NONE) {
                resolve_import_decl(import_ast, analyser);
            }
        } break;

        case AstDeclKind::Bad:
            break;

        case AstDeclKind::Variable:
            resolve_top_level_var_decl(static_cast<AstVariableDecl *>(decl), analyser);
            break;

        default: {
            context()->reporter.report_error(ast->src_loc, "invalid top level declaration");

        } break;
    }
}

// 按需解析一条顶层声明
void resolve_symbol_decl(SymbolInfoRef symbol) {
    if (symbol == SymbolInfoRef::INVALID_REF) {
        return;
    }

    SymbolInfo& info = *symbol;
    AstDecl *ast = info.ast;
    AstFile *file = info.file;

    if (ast == nullptr) {
        return;
    }

    const bool is_top_level = symbol->scope->scope_type <= ScopeType::File;
    const bool is_struct_const =
        symbol->scope->scope_type == ScopeType::StructBlock && ast->kind == AstDeclKind::Const;
    if (!is_top_level && !is_struct_const) {
        return;
    }

    if (ast->kind == AstDeclKind::Import) {
        resolve_import_decl(static_cast<AstImportDecl *>(ast), make_analyser(file));
    } else if (ast->kind == AstDeclKind::Const) {
        Analyser analyser = make_analyser(file);
        if (!is_top_level) {
            analyser.current_scope = symbol->scope;
        }
        resolve_const_decl(static_cast<AstConstDecl *>(ast), analyser);
    } else if (ast->kind == AstDeclKind::Variable) {
        resolve_top_level_var_decl(static_cast<AstVariableDecl *>(ast), make_analyser(file));
    }
}

void resolve_top_level_var_decl(AstVariableDecl *ast, Analyser analyser) {
    if (ast->resolved) {
        return;
    }

    // 符号在 collect 阶段建好；没建上说明 collect 已经报过错
    if (ast->bindings[0].symbol == SymbolInfoRef::INVALID_REF) {
        return;
    }

    // 全局变量无初始值即零初始化；'---' 表示不初始化，对全局变量无意义
    if (ast->no_zero_init) {
        context()->reporter.report_error(
            ast->src_loc, "全局变量不能使用 '---'（无初始值即零初始化）"
        );
        return;
    }

    resolve_expr(ast->type_ast, analyser);
    resolve_expr(ast->expr, analyser);
    ast->resolved = true;
}

void resolve_const_decl(AstConstDecl *ast, Analyser analyser) {
    if (ast->resolved) {
        return;
    }

    // 收集时已绑定符号，按名字重查可能找到同名的其他声明。
    // 没建上说明 collect 已经报过错（重复定义 / 不可遮蔽），这里不再解析
    if (ast->symbol == SymbolInfoRef::INVALID_REF) {
        return;
    }

    // #builtin：无值标记，仅 builtin 源文件顶层合法
    if (ast->is_builtin) {
        bool at_top_level = analyser.current_scope->scope_type <= ScopeType::File;
        if (!at_top_level || !analyser.curr_ast_file->is_builtin) {
            context()->reporter.report_error(
                ast->src_loc, "内建（#builtin）只能在 builtin 源文件顶层声明"
            );
        }
        return;
    }

    resolve_const_decl_body(ast, analyser, ast->symbol);
    ast->resolved = true;
}

/*
    {
        import_in_local :: import "foo"; -> ERROR, import不能出现在函数体内
        function_decl_in_local :: () -> i32 {} -> OK,
        function_decl_in_local + 1 :: () -> i32 {} + 1 -> ERROR, 函数声明只能独立作为一个语句,
   不能作为表达式的一部分 expr :: 1 + 2 -> OK expr :: i32   -> OK
    }

*/
void resolve_const_decl_local(
    AstConstDecl *const_decl_ast, Analyser analyser, TypeRef target_type
) {
    GlobalStringIndex const_ident = const_decl_ast->name;

    if (const_decl_ast->is_builtin) {
        context()->reporter.report_error(
            const_decl_ast->src_loc, "内建（#builtin）只能在 builtin 源文件顶层声明"
        );
        return;
    }

    SymbolInfoRef exist = find_symbol_ref_curr(analyser.current_scope, const_ident);
    if (exist != SymbolInfoRef::INVALID_REF) {
        context()->reporter.report_error(
            const_decl_ast->src_loc,
            "symbol '{}' already declared in the same scope",
            get_global_string(const_ident)
        );
        return;
    }

    if (shadow_blocked(analyser.current_scope, const_decl_ast->src_loc, const_ident)) {
        return;
    }

    const auto new_symbol = make_symbol(const_ident, analyser.curr_ast_file, const_decl_ast);
    SymbolInfoRef symbol_ref =
        add_symbol_to_scope(&*analyser.current_scope, const_ident, new_symbol);

    resolve_const_decl_body(const_decl_ast, analyser, symbol_ref);
}

// TODO: I don't exactly know the place of sematic of this func
void resolve_const_decl_body(
    AstConstDecl *const_decl_ast, Analyser analyser, SymbolInfoRef symbol_ref
) {
    ASSERT(symbol_ref != SymbolInfoRef::INVALID_REF);

    // #builtin 无值标记，只能在 builtin 源文件顶层声明；到这里说明是局部/非法位置
    if (const_decl_ast->is_builtin) {
        context()->reporter.report_error(
            const_decl_ast->src_loc, "内建（#builtin）只能在 builtin 源文件顶层声明"
        );
        return;
    }

    AstExpr *val_ast = const_decl_ast->value_ast;
    resolve_expr(val_ast, analyser);

    if (val_ast->kind == AstExprKind::If) {
        // 只给分支里的函数、结构体、枚举和联合体命名，保留标识符原来的绑定。
        auto& if_expr = *static_cast<AstIfExpr *>(val_ast);
        if (is_named_expr(if_expr.then_expr)) {
            static_cast<AstNamedExpr *>(if_expr.then_expr)->symbol = symbol_ref;
        }
        if (is_named_expr(if_expr.else_expr)) {
            static_cast<AstNamedExpr *>(if_expr.else_expr)->symbol = symbol_ref;
        }
    } else if (is_named_expr(val_ast)) {
        // 直接 Vec::struct{} / bar::func：值节点用 const 名命名
        static_cast<AstNamedExpr *>(val_ast)->symbol = symbol_ref;
    }

    const_decl_ast->symbol = symbol_ref;
}

void resolve_function_decl(AstFunctionExpr *decl, Analyser analyser) {
    // // NOTE: 这是为了保证函数内定义的函数的父作用域不是函数, 而是外部,
    // 毕竟函数不能访问别的函数的变量等
    ScopeRef parent_scope = analyser.current_scope;

    Analyser new_sc = new_scope(analyser, ScopeType::Function, decl, parent_scope);
    new_sc.in_defer = false; // 函数体是新的控制流边界
    new_sc.defer_loop_depth = 0;

    resolve_fn_param_list(decl->params, new_sc);

    if (decl->return_type_ast != nullptr) {
        resolve_expr(decl->return_type_ast, new_sc);
    }

    if (decl->block != NULL) {
        resolve_block(decl->block, new_sc, true);

        if (may_fall_through(decl->block)) {
            context()->reporter.report_error(
                decl->block->src_loc, "function body may fall through without returning"
            );
        }
    }
}

void resolve_import_decl(AstImportDecl *import_ast, Analyser analyser) {
    if (try_enter_scope(&*analyser.current_scope, import_ast) != ScopeRef::INVALID_REF) {
        return;
    }

    Analyser struct_analyser = new_scope(analyser, ScopeType::StructBlock, import_ast);

    for (AstFile *imported_file : context()->ast_files) {
        if (imported_file->source_code.file_path != import_ast->path) {
            continue;
        }
        if (imported_file->public_file_scope != ScopeRef::INVALID_REF) {
            struct_analyser.current_scope->kid_scopes.push_back(imported_file->public_file_scope);
        }
        break;
    }
}

void resolve_struct_decl(AstStructExpr *decl, Analyser analyser) {
    AstStructExpr *value_ast = decl;
    if (value_ast->align_ast != nullptr) {
        resolve_expr(value_ast->align_ast, analyser);
    }

    Analyser struct_analyser = new_scope(analyser, ScopeType::StructBlock, value_ast);

    // 第一遍：先收集 struct 内所有 :: 常量声明符号，以支持前向引用与顺序无关
    for (AstConstDecl *const_decl : value_ast->const_decls) {
        collect_const_decl_symbol(
            const_decl, struct_analyser.current_scope, analyser.curr_ast_file
        );
    }

    // 第二遍：解析字段
    auto& struct_fields = value_ast->fields;
    for (AstFieldDecl *field : struct_fields) {
        GlobalStringIndex field_name = field->name;
        SymbolInfoRef existing = find_symbol_ref_curr(struct_analyser.current_scope, field_name);
        if (existing != SymbolInfoRef::INVALID_REF) {
            if (existing->is_const_decl()) {
                context()->reporter.report_error(
                    field->src_loc,
                    "struct field '{}' conflicts with constant declaration",
                    get_global_string(field_name)
                );
            } else {
                context()->reporter.report_error(
                    field->src_loc, "duplicate struct field '{}'", get_global_string(field_name)
                );
            }
        }

        resolve_expr(field->type_ast, struct_analyser);

        if (existing == SymbolInfoRef::INVALID_REF) {
            SymbolInfo field_symbol = make_symbol(field_name, analyser.curr_ast_file, field);
            add_symbol_to_scope(&*struct_analyser.current_scope, field_name, field_symbol);
        }
    }

    // 第三遍：解析 struct 内的 :: 常量声明
    for (AstConstDecl *const_decl : value_ast->const_decls) {
        resolve_const_decl(const_decl, struct_analyser);
    }
}

void resolve_union_decl(AstUnionExpr *decl, Analyser analyser) {
    Analyser union_analyser = new_scope(analyser, ScopeType::UnionBlock, decl);

    for (AstFieldDecl *field : decl->fields) {
        SymbolInfoRef existing = find_symbol_ref_curr(union_analyser.current_scope, field->name);
        if (existing != SymbolInfoRef::INVALID_REF) {
            context()->reporter.report_error(
                field->src_loc, "duplicate union field '{}'", get_global_string(field->name)
            );
        }

        resolve_expr(field->type_ast, union_analyser);

        SymbolInfo field_symbol = make_symbol(field->name, analyser.curr_ast_file, field);
        add_symbol_to_scope(&*union_analyser.current_scope, field->name, field_symbol);
    }
}

void resolve_enum_decl(AstEnumExpr *decl, Analyser analyser) {
    AstEnumExpr *value_ast = decl;
    if (value_ast->type_ast != nullptr) {
        resolve_expr(value_ast->type_ast, analyser);
    }

    Analyser enum_analyser = new_scope(analyser, ScopeType::EnumBlock, value_ast);

    for (auto&& it : value_ast->fields) {
        auto field = it;

        if (field->kind == AstDeclKind::Const) {
            resolve_const_decl_local(static_cast<AstConstDecl *>(field), enum_analyser);
        } else {
            GlobalStringIndex field_name = static_cast<AstEnumFieldDecl *>(field)->name;

            SymbolInfoRef existing = find_symbol_ref_curr(enum_analyser.current_scope, field_name);
            if (existing != SymbolInfoRef::INVALID_REF) {
                context()->reporter.report_error(
                    field->src_loc, "duplicate enum field '{}'", get_global_string(field_name)
                );
            }

            SymbolInfo field_symbol = make_symbol(field_name, analyser.curr_ast_file, field);
            add_symbol_to_scope(&*enum_analyser.current_scope, field_name, field_symbol);
        }
    }
}

void resolve_fn_param_list(Array<AstParamDecl *> params, Analyser analyser) {
    FOR(params) {
        AstParamDecl *param = it;

        const auto existing = find_symbol_ref_curr(analyser.current_scope, param->name);
        if (existing != SymbolInfoRef::INVALID_REF) {
            context()->reporter.report_error(
                param->src_loc, "duplicate parameter name '{}'", get_global_string(param->name)
            );
        }

        if (param->is_var_arg && it_index != params.count - 1) {
            context()->reporter.report_error(
                param->src_loc, "variadic parameter must be the last parameter"
            );
        }

        SymbolInfoRef shadowed = find_symbol_ref_until_global(analyser.current_scope, param->name);
        if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
            context()->reporter.report_error(
                param->src_loc, "symbol '{}' cannot be shadowed", get_global_string(param->name)
            );
            return;
        }

        const auto param_symbol = make_symbol(param->name, analyser.curr_ast_file, param);
        param->symbol = add_symbol_to_scope(&*analyser.current_scope, param->name, param_symbol);

        if (param->is_var_arg) {
            return;
        }

        const auto type_ast = param->type_ast;
        switch (type_ast->kind) {
            case AstExprKind::TypeParam: {
                auto *decl = static_cast<AstTypeParamExpr *>(type_ast)->decl;
                const auto& type_var_name = decl->name;

                if (find_symbol_ref_curr(analyser.current_scope, type_var_name)
                    != SymbolInfoRef::INVALID_REF) {
                    context()->reporter.report_error(
                        type_ast->src_loc,
                        "type variable '{}' already declared in the same scope",
                        get_global_string(type_var_name)
                    );
                    break;
                }

                SymbolInfoRef shadowed =
                    find_symbol_ref_until_global(analyser.current_scope, type_var_name);
                if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
                    context()->reporter.report_error(
                        type_ast->src_loc,
                        "symbol '{}' cannot be shadowed",
                        get_global_string(type_var_name)
                    );
                    break;
                }

                const auto info = make_symbol(type_var_name, analyser.curr_ast_file, decl);
                decl->symbol = add_symbol_to_scope(&*analyser.current_scope, type_var_name, info);

            } break;

            default: {
                resolve_expr(type_ast, analyser);
            } break;
        }
    }
}

void resolve_fn_param(AstParamDecl *param_ast, Analyser analyser) {
    const auto existing = find_symbol_ref_curr(analyser.current_scope, param_ast->name);
    if (existing != SymbolInfoRef::INVALID_REF) {
        context()->reporter.report_error(
            param_ast->src_loc, "duplicate parameter name '{}'", get_global_string(param_ast->name)
        );
    }

    SymbolInfoRef shadowed = find_symbol_ref_until_global(analyser.current_scope, param_ast->name);
    if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
        context()->reporter.report_error(
            param_ast->src_loc, "symbol '{}' cannot be shadowed", get_global_string(param_ast->name)
        );
        return;
    }

    const auto param_symbol = make_symbol(param_ast->name, analyser.curr_ast_file, param_ast);
    param_ast->symbol =
        add_symbol_to_scope(&*analyser.current_scope, param_ast->name, param_symbol);

    resolve_expr(param_ast->type_ast, analyser);
    return;
}

void resolve_block(AstBlockStmt *ast, Analyser analyser, bool need_new_scope) {
    if (ast->is_function_body) {
        FOR(ast->statements) {
            resolve_local_stmt(it, analyser);
        }
        return;
    }

    if (need_new_scope) {
        analyser = new_scope(analyser, ScopeType::Block, ast);
    }

    FOR(ast->statements) {
        resolve_local_stmt(it, analyser);
    }
}

void resolve_local_stmt(AstStmt *stmt_ast, Analyser analyser) {
    switch (stmt_ast->kind) {
        case AstStmtKind::Decl: {
            auto *decl = static_cast<AstDeclStmt *>(stmt_ast)->decl;
            switch (decl->kind) {
                case AstDeclKind::Variable:
                    resolve_var_decl(static_cast<AstVariableDecl *>(decl), analyser);
                    break;
                case AstDeclKind::Const:
                    resolve_const_decl_local(static_cast<AstConstDecl *>(decl), analyser);
                    break;
                case AstDeclKind::Bad:
                    break;
                default:
                    context()->reporter.report_error(stmt_ast->src_loc, "invalid statement");
                    break;
            }
        } break;

        case AstStmtKind::Assignment: {
            auto *stmt = static_cast<AstAssignmentStmt *>(stmt_ast);
            resolve_expr(stmt->left, analyser);
            resolve_expr(stmt->right, analyser);
        } break;

        case AstStmtKind::If: {
            auto *stmt = static_cast<AstIfStmt *>(stmt_ast);
            resolve_expr(stmt->condition, analyser);

            resolve_block(stmt->then_block, analyser, true);

            if (stmt->else_block != NULL) {
                resolve_block(stmt->else_block, analyser, true);
            }
        } break;

        case AstStmtKind::For: {
            auto *stmt = static_cast<AstForStmt *>(stmt_ast);
            Analyser for_scope = new_scope(analyser, ScopeType::LoopBlock, stmt_ast);

            if (stmt->iter_var != NULL) {
                resolve_var_decl(stmt->iter_var, for_scope);

                if (stmt->index_var != NULL) {
                    resolve_var_decl(stmt->index_var, for_scope);
                }

                if (stmt->iterable != NULL) {
                    resolve_expr(stmt->iterable, for_scope);
                }
                if (stmt->iterable_end != NULL) {
                    resolve_expr(stmt->iterable_end, for_scope);
                }
            }

            if (stmt->condition != NULL) {
                resolve_expr(stmt->condition, for_scope);
            }

            // defer 里可以写循环，循环内的 break/continue 是合法的
            if (analyser.in_defer) {
                for_scope.defer_loop_depth = analyser.defer_loop_depth + 1;
            }

            // 循环体是每轮新建的作用域：块级 defer 每轮退出时展开
            resolve_block(stmt->body, for_scope, true);
        } break;

        case AstStmtKind::Return: {
            auto *stmt = static_cast<AstReturnStmt *>(stmt_ast);
            if (analyser.in_defer) {
                context()->reporter.report_error(stmt_ast->src_loc, "defer 内不能使用 return");
            }

            if (stmt->expr != NULL) {
                resolve_expr(stmt->expr, analyser);
            }
        } break;

        case AstStmtKind::Block: {
            // 作为statement的block, 只是单纯的花括号, 没有设计如if/for那样的控制流语义

            resolve_block(static_cast<AstBlockStmt *>(stmt_ast), analyser, true);
        } break;

        case AstStmtKind::Break: {
            if (analyser.in_defer && analyser.defer_loop_depth == 0) {
                context()->reporter.report_error(stmt_ast->src_loc, "defer 内不能使用 break");
            }

            if (get_upper_scope_with_type(
                    &*analyser.current_scope, ScopeType::LoopBlock, ScopeType::Function
                )
                == NULL) {
                context()->reporter.report_error(
                    stmt_ast->src_loc, "break statement not within loop"
                );
            }
        } break;
        case AstStmtKind::Continue: {
            if (analyser.in_defer && analyser.defer_loop_depth == 0) {
                context()->reporter.report_error(stmt_ast->src_loc, "defer 内不能使用 continue");
            }

            if (get_upper_scope_with_type(
                    &*analyser.current_scope, ScopeType::LoopBlock, ScopeType::Function
                )
                == NULL) {
                context()->reporter.report_error(
                    stmt_ast->src_loc, "continue statement not within loop"
                );
            }
        } break;

        case AstStmtKind::Expr: {
            auto *expr = static_cast<AstExprStmt *>(stmt_ast)->expr;
            if (expr->kind == AstExprKind::FunctionCall || expr->kind == AstExprKind::If) {
                resolve_expr(expr, analyser);
            } else {
                context()->reporter.report_error(stmt_ast->src_loc, "invalid statement");
            }
        } break;

        case AstStmtKind::Defer: {
            resolve_defer_stmt(static_cast<AstDeferStmt *>(stmt_ast), analyser);
        } break;

        default: {
            context()->reporter.report_error(stmt_ast->src_loc, "invalid statement");
        } break;
    }
}

void resolve_defer_stmt(AstDeferStmt *stmt_ast, Analyser analyser) {
    AstStmt *defered_stmt_ast = stmt_ast->statement;

    if (defered_stmt_ast->kind == AstStmtKind::Defer) {
        context()->reporter.report_error("defer不能够直接嵌套defer, 虽然可以实现, 但是不好");
    }

    analyser.in_defer = true;
    analyser.defer_loop_depth = 0; // 进入新的 defer，循环深度从 0 重新计
    resolve_local_stmt(defered_stmt_ast, analyser);

    return;
}

void resolve_var_decl(AstVariableDecl *var_decl_ast, Analyser analyser) {
    auto& names = var_decl_ast->bindings;
    ASSERT(names.count > 0);

    // 无类型标注且显式不初始化（---）→ 类型无法推断, 非法
    if (var_decl_ast->no_zero_init && var_decl_ast->type_ast == NULL) {
        context()->reporter.report_error(
            var_decl_ast->src_loc, "无类型声明的变量不能使用 '---'（无法推断类型）"
        );
        return;
    }

    resolve_expr(var_decl_ast->type_ast, analyser);

    if (var_decl_ast->expr != NULL) {
        resolve_expr(var_decl_ast->expr, analyser);
    }

    FOR(names) {
        GlobalStringIndex name = it.name;

        SymbolInfoRef existing = find_symbol_ref_curr(analyser.current_scope, name);
        if (existing != SymbolInfoRef::INVALID_REF) {
            context()->reporter.report_error(
                var_decl_ast->src_loc,
                "symbol '{}' already declared in the same scope",
                get_global_string(name)
            );
            break;
        }

        SymbolInfoRef shadowed = find_symbol_ref_until_global(analyser.current_scope, name);
        if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
            context()->reporter.report_error(
                var_decl_ast->src_loc, "symbol '{}' cannot be shadowed", get_global_string(name)
            );
            break;
        }

        const auto info = make_symbol(name, analyser.curr_ast_file, var_decl_ast);
        const auto symbol_ref = add_symbol_to_scope(&*analyser.current_scope, name, info);
        names[it_index].symbol = symbol_ref;
    }
}

void resolve_if_expr(
    AstIfExpr *expr_ast, std::function<void(AstExpr *, Analyser)> body, Analyser analyser
) {
    resolve_expr(expr_ast->condition, analyser);

    body(expr_ast->then_expr, analyser);
    body(expr_ast->else_expr, analyser);

    return;
}

void resolve_expr(AstExpr *expr_ast, Analyser analyser) {
    if (expr_ast == NULL) {
        return;
    }

    RecursionGuard depth_guard;
    if (depth_guard.exceeded) {
        return;
    }

    switch (expr_ast->kind) {
        case AstExprKind::Function: {
            resolve_function_decl(static_cast<AstFunctionExpr *>(expr_ast), analyser);
        } break;

        case AstExprKind::Struct: {
            resolve_struct_decl(static_cast<AstStructExpr *>(expr_ast), analyser);
        } break;

        case AstExprKind::Enum: {
            resolve_enum_decl(static_cast<AstEnumExpr *>(expr_ast), analyser);
        } break;

        case AstExprKind::Union: {
            resolve_union_decl(static_cast<AstUnionExpr *>(expr_ast), analyser);
        } break;

        case AstExprKind::If: {
            resolve_if_expr(
                static_cast<AstIfExpr *>(expr_ast),
                [](AstExpr *branch_expr, Analyser analyser) {
                    resolve_expr(branch_expr, analyser);
                },
                analyser
            );
        } break;

        default: {
            resolve_expr2(expr_ast, analyser);
        } break;
    }
}

void resolve_expr2(AstExpr *expr_ast, Analyser analyser) {
    if (expr_ast == NULL) {
        return;
    }

    switch (expr_ast->kind) {
        case AstExprKind::Ident: {
            resolve_ident(static_cast<AstIdentExpr *>(expr_ast), analyser);
        } break;
        case AstExprKind::FunctionCall: {
            auto *expr = static_cast<AstFunctionCallExpr *>(expr_ast);
            // 检查函数标识符符号是否存在
            resolve_expr(expr->callee, analyser);

            FOR(expr->args) {
                resolve_expr(it, analyser);
            }
        } break;

        case AstExprKind::Binary: {
            auto *expr = static_cast<AstBinaryExpr *>(expr_ast);
            // 操作数也可能是匿名函数，统一走 resolve_expr。
            resolve_expr(expr->left, analyser);
            resolve_expr(expr->right, analyser);

        } break;

        case AstExprKind::Unary: {
            auto *expr = static_cast<AstUnaryExpr *>(expr_ast);
            resolve_expr(expr->operand, analyser);
        } break;

        case AstExprKind::If: {
            resolve_if_expr(
                static_cast<AstIfExpr *>(expr_ast),
                [](AstExpr *branch_expr, Analyser analyser) {
                    resolve_expr(branch_expr, analyser);
                },
                analyser
            );
        } break;

        case AstExprKind::Cast: {
            auto *expr = static_cast<AstCastExpr *>(expr_ast);
            resolve_expr(expr->expr, analyser);
            resolve_expr(expr->target_type_ast, analyser);
        } break;

        case AstExprKind::Constant: {
        } break;

        case AstExprKind::StructInit: {
            auto *expr = static_cast<AstStructInitExpr *>(expr_ast);
            resolve_expr(expr->type_ast, analyser);

            FOR(expr->fields) {
                resolve_expr(it.expr, analyser);
            }
        } break;

        case AstExprKind::FieldAccess: {
            resolve_field_access(static_cast<AstFieldAccessExpr *>(expr_ast), analyser);
        } break;

        case AstExprKind::ArrayInit: {
            auto *expr = static_cast<AstArrayInitExpr *>(expr_ast);
            if (expr->elements.count <= 0) {
                context()->reporter.report_error(
                    expr_ast->src_loc, "数组初始化必须至少有一个元素, 不能为空, 不然没意义"
                );
            }

            FOR(expr->elements) {
                resolve_expr(it, analyser);
            }
        } break;

        case AstExprKind::Index: {
            auto *expr = static_cast<AstIndexExpr *>(expr_ast);
            resolve_expr(expr->base, analyser);
            resolve_expr(expr->index_expr, analyser);
        } break;

        case AstExprKind::StringLiteral: {
        } break;

        case AstExprKind::PointerType: {
            auto *expr = static_cast<AstPointerTypeExpr *>(expr_ast);
            resolve_expr(expr->pointed_type_ast, analyser);
        } break;

        // TODO: 统一类型和表达式的解析, 类型也是表达式
        case AstExprKind::ArrayType: {
            auto *expr = static_cast<AstArrayTypeExpr *>(expr_ast);
            resolve_expr(expr->element_type_ast, analyser);
            resolve_expr(expr->count_expr, analyser);
        } break;

        case AstExprKind::SliceType: {
            auto *expr = static_cast<AstSliceTypeExpr *>(expr_ast);
            resolve_expr(expr->element_type_ast, analyser);
        } break;

        case AstExprKind::AnonStructType: {
            auto *expr = static_cast<AstAnonStructTypeExpr *>(expr_ast);
            FOR(expr->field_types) {
                resolve_expr(it, analyser);
            }
        } break;

        case AstExprKind::FunctionType: {
            auto *expr = static_cast<AstFunctionTypeExpr *>(expr_ast);
            FOR(expr->param_types) {
                resolve_expr(it, analyser);
            }

            resolve_expr(expr->return_type_ast, analyser);
        } break;

        case AstExprKind::TypeParam: {
            context()->reporter.report_error(
                expr_ast->src_loc, "type variable declaration is only allowed in function parameter"
            );
        } break;

        case AstExprKind::Bad: {
        } break;

        default: {
            DEBUG_LOG("unhandled expr type: {}", static_cast<int>(expr_ast->kind));

            UNREACHABLE();
        } break;
    }
}

void resolve_ident(AstIdentExpr *ident_ast, Analyser analyser) {
    GlobalStringIndex ident_str = ident_ast->name;
    SymbolInfoRef ref = find_symbol_ref_until_global(analyser.current_scope, ident_str);

    if (ref == SymbolInfoRef::INVALID_REF) {
        context()->reporter.report_error(
            ident_ast->src_loc, "undefined symbol '{}'", get_global_string(ident_str)
        );
    }

    ident_ast->symbol = ref;

    return;
}

void resolve_field_access(AstFieldAccessExpr *field_access_ast, Analyser analyser) {
    AstExpr *parent_ast = field_access_ast->parent;
    GlobalStringIndex field_name = field_access_ast->field_name;

    resolve_expr(parent_ast, analyser);

    // 字段合法性在类型检查/解释器阶段处理。
}

bool may_fall_through(AstStmt *ast) {
    switch (ast->kind) {
        case AstStmtKind::Return:
            return false;
            break;
        case AstStmtKind::Break:
            return true;
            break;
        case AstStmtKind::Continue:
            return false;
            break;
        case AstStmtKind::Block: {
            FOR(static_cast<AstBlockStmt *>(ast)->statements) {
                if (!may_fall_through(it)) {
                    return false;
                }
            }

            return true;
        } break;
        case AstStmtKind::If: {
            AstBlockStmt *then_block = static_cast<AstIfStmt *>(ast)->then_block;
            AstBlockStmt *else_block = static_cast<AstIfStmt *>(ast)->else_block;

            if (else_block == NULL) {
                return true;
            }

            return may_fall_through(then_block) || may_fall_through(else_block);
        } break;

        case AstStmtKind::For:
            // 所有循环都可能零次执行或经 break 提前退出
            return true;
        default:
            break;
    }

    return true;
}

Analyser make_analyser(AstFile *curr_ast_file) {
    Analyser analyser = {};
    analyser.current_scope = curr_ast_file->file_scope;
    analyser.curr_ast_file = curr_ast_file;

    return analyser;
}

Analyser new_scope(
    Analyser old_state,
    ScopeType type,
    const Ast *related_ast,
    std::optional<ScopeRef> parent_scope
) {
    ScopeRef new_scope = alloc_scope(
        &context()->all_scopes,
        parent_scope.has_value() ? parent_scope.value() : old_state.current_scope,
        type,
        permanent_allocator(),
        related_ast
    );

    Analyser new_state = old_state;
    new_state.current_scope = new_scope;

    return new_state;
}
