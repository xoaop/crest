

/*
 * 一些约定:  AstType_Ident 和 AstType_FieldAccess
 * 的ast_symbol会在resolve阶段被绑定到对应的SymbolInfo, 其他类型的ast的ast_symbol保持为NULL
 */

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
    Ast *related_ast,
    std::optional<ScopeRef> parent_scope = std::nullopt
);

//
// decls
//

void collect_top_level_symbols_in_program();
void collect_top_level_symbols_in_file(AstFile *ast_file);
void collect_var_decl_symbol(Ast *var_decl_ast, Analyser analyser, bool under_file_scope);
static std::optional<SymbolInfoRef> add_decl_symbol(
    Ast *decl_ast, GlobalStringIndex name, ScopeRef target_scope, AstFile *file, bool no_shadow
);
static std::optional<SymbolInfoRef> collect_const_decl_symbol(
    Ast *const_decl_ast, ScopeRef target_scope, AstFile *file
);
static bool shadow_blocked(ScopeRef target_scope, SourceLocation loc, GlobalStringIndex name);

void resolve_top_levels();
void resolve_ast_file(AstFile *ast_file, Analyser analyser);
void resolve_top_level_comptime_if();
static bool comptime_if_condition_ready(Ast *expr, Analyser analyser, bool report_error);
void resolve_comptime_if_bodies(Ast *ast, Analyser analyser);
void resolve_top_stmt(Ast *ast, Analyser analyser);
void resolve_fn_param_list(Array<Ast *>, Analyser);
void resolve_function_decl(Ast *ast, Analyser analyser);
void resolve_import_decl(Ast *import_ast, Analyser analyser);
void resolve_struct_decl(Ast *decl, Analyser analyser);
void resolve_enum_decl(Ast *decl, Analyser analyser);
void resolve_union_decl(Ast *decl, Analyser analyser);

void resolve_var_decl(Ast *var_decl_ast, Analyser analyser);
void resolve_local_stmt(Ast *stmt_ast, Analyser analyser);
void resolve_defer_stmt(Ast *stmt_ast, Analyser analyser);
void resolve_expr(Ast *expr_ast, Analyser analyser);
void resolve_expr2(Ast *expr_ast, Analyser analyser);
void resolve_block(Ast *ast, Analyser analyser, bool need_new_scope);

void resolve_const_decl(Ast *ast, Analyser analyser);
void resolve_const_decl_body(Ast *const_decl_ast, Analyser analyser, SymbolInfoRef symbol_ref);
void resolve_const_decl_local(
    Ast *const_decl_ast, Analyser analyser, TypeRef target_type = nullptr
);
static bool is_named_decl_value(Ast *a);
void resolve_top_level_var_decl(Ast *ast, Analyser analyser);
void resolve_ident(Ast *ident_ast, Analyser analyser);
void resolve_field_access(Ast *field_access_ast, Analyser analyser);
bool may_fall_through(Ast *ast);

CoroutineTask<void> resolve_comptime_if(
    CoroutineManager& manager,
    Ast *ast,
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
        Ast *top_level = it;

        // #under_is_file_scope 每个文件只能有一条；它下面的顶层声明落文件作用域
        if (top_level->type == AstType_UnderIsFileScope) {
            if (under_file_scope) {
                context()->reporter.report_error(
                    top_level->src_loc, "directive '#under_is_file_scope' repeated"
                );
            }
            under_file_scope = true;
            continue;
        }

        if (top_level->type == AstType_Import) {
            if (top_level->Import.name != GLOBAL_STRING_NONE) {
                ScopeRef target_scope =
                    under_file_scope ? ast_file->file_scope : ast_file->public_file_scope;
                add_decl_symbol(top_level, top_level->Import.name, target_scope, ast_file, false);
            } else {
                for (AstFile *imported_file : context()->ast_files) {
                    if (imported_file->source_code.file_path != top_level->Import.path) {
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

        switch (top_level->type) {
            case AstType_ConstDecl: {
                ScopeRef target_scope =
                    under_file_scope ? ast_file->file_scope : ast_file->public_file_scope;
                collect_const_decl_symbol(top_level, target_scope, ast_file);
            } break;

            case AstType_VariableDecl: {
                collect_var_decl_symbol(top_level, make_analyser(ast_file), under_file_scope);
            } break;

            default:
                continue;
        }
    }
}

void collect_var_decl_symbol(Ast *var_decl_ast, Analyser analyser, bool under_file_scope) {
    ASSERT(var_decl_ast->type == AstType_VariableDecl);

    // 顶层变量只允许文件作用域（文件外不可见，跨文件访问须显式提供函数）
    if (!under_file_scope) {
        context()->reporter.report_error(var_decl_ast->src_loc, "全局变量必须声明在文件作用域内");
        return;
    }

    auto& names = var_decl_ast->VariableDecl.var_names;
    ASSERT(names.count > 0);

    FOR(names) {
        GlobalStringIndex name = it;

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

        // TODO: 事实上没用, 因为多变量, 这是兼容
        if (it_index == 0) {
            var_decl_ast->set_ast_symbol(symbol_ref);
        }
    }
}

static std::optional<SymbolInfoRef> add_decl_symbol(
    Ast *decl_ast, GlobalStringIndex name, ScopeRef target_scope, AstFile *file, bool no_shadow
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
    decl_ast->set_ast_symbol(ref);
    return ref;
}

static std::optional<SymbolInfoRef> collect_const_decl_symbol(
    Ast *const_decl_ast, ScopeRef target_scope, AstFile *file
) {
    ASSERT(const_decl_ast->type == AstType_ConstDecl);
    return add_decl_symbol(
        const_decl_ast,
        const_decl_ast->ConstDecl.name,
        target_scope,
        file,
        const_decl_ast->ConstDecl.is_builtin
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
            if (ast->type == AstType_UnderIsFileScope) {
                analyser.under_file_scope = true;
                continue;
            }

            if (ast->type == AstType_ComptimeIf) {
                tasks.push_back(
                    resolve_comptime_if(manager, ast, analyser, &tasks, &report_errors)
                );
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
            if (ast->type == AstType_UnderIsFileScope) {
                analyser.under_file_scope = true;
                continue;
            }

            if (ast->type == AstType_ComptimeIf) {
                resolve_comptime_if_bodies(ast, analyser);
            }
        }
    }
}

CoroutineTask<void> resolve_comptime_if(
    CoroutineManager& manager,
    Ast *ast,
    Analyser analyser,
    Array<CoroutineTask<void>> *tasks,
    bool *report_errors
) {
    while (!comptime_if_condition_ready(ast->ComptimeIf.condition, analyser, *report_errors)) {
        if (*report_errors) {
            co_return;
        }
        co_await std::suspend_always{};
    }

    auto& ci = ast->ComptimeIf;
    resolve_expr(ci.condition, analyser);

    CIRBuildContext ctx = CIRBuildContext::init(
        stage_allocator(), analyser.current_scope, context()->cir_package.top_blk
    );
    defer(CIRBuildContext::free(ctx));

    CIRBlockRef blk = CIRBuilder::build_block_inst_for_expr(ctx, ci.condition, true, true);

    // 解释器自己的执行链：分配器不借用 CIRBuildContext（那是建 CIR 用的）
    Interpreter interp(ctx.allocator, EvalInstance::make(ctx.pkg, 0, ctx.allocator));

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

    Ast *live = ci.cond_value ? ci.true_branch : ci.false_branch;

    if (live != nullptr) {
        for (Ast *s : live->Block.statements) {
            if (s->type == AstType_ConstDecl) {
                ScopeRef target_scope = analyser.under_file_scope
                    ? analyser.current_scope
                    : analyser.curr_ast_file->public_file_scope;
                collect_const_decl_symbol(s, target_scope, analyser.curr_ast_file);
            } else if (s->type == AstType_VariableDecl) {
                collect_var_decl_symbol(s, analyser, analyser.under_file_scope);
            }
        }

        // 只做符号收集：活分支的函数体统一等到所有 #if 的符号都登记完再解析，
        // 否则跨文件引用会受协程调度顺序影响（先解析的文件看不到后注册的 #if 符号）。
        for (Ast *s : live->Block.statements) {
            if (s->type == AstType_ComptimeIf) {
                tasks->push_back(resolve_comptime_if(manager, s, analyser, tasks, report_errors));
            }
        }
    }

    co_return;
}

// 第二阶段：所有 #if 的活分支符号都已登记，再解析活分支里的函数体/嵌套 #if。
void resolve_comptime_if_bodies(Ast *ast, Analyser analyser) {
    auto& ci = ast->ComptimeIf;
    Ast *live = ci.cond_value ? ci.true_branch : ci.false_branch;
    if (live == nullptr) {
        return;
    }

    for (Ast *s : live->Block.statements) {
        if (s->type == AstType_ComptimeIf) {
            resolve_comptime_if_bodies(s, analyser);
        } else {
            resolve_top_stmt(s, analyser);
        }
    }
}

static bool comptime_if_condition_ready(Ast *expr, Analyser analyser, bool report_error) {
    bool ready = true;

    // 函数字面量的参数与函数体不参与就绪判断
    auto check_node = [&](Ast *node) -> AstVisit {
        if (node->type == AstType_FunctionDeclValue) {
            return AstVisit::SkipChildren;
        }

        if (node->type != AstType_Ident) {
            return AstVisit::Continue;
        }

        const auto name = node->Ident.name;
        const auto symbol = find_symbol_ref_until_global(analyser.current_scope, name);
        if (symbol == SymbolInfoRef::INVALID_REF) {
            if (report_error) {
                context()->reporter.report_error(
                    node->src_loc, "undefined symbol '{}'", get_global_string(name)
                );
            }
            ready = false;
            return AstVisit::Stop;
        }

        // 符号一旦出现即可：解析与求值交给解释器的按需路径（analyze_symbol）
        return AstVisit::Continue;
    };

    visit_ast(expr, check_node);
    return ready;
}

//
// Analyser
//

void resolve_ast_file(AstFile *ast_file, Analyser analyser) {
    analyser.curr_ast_file = ast_file;

    for (auto&& it : ast_file->top_levels) {
        Ast *top_level = it;

        if (top_level->type == AstType_UnderIsFileScope) {
            analyser.under_file_scope = true;
            continue;
        } else if (top_level->type == AstType_ComptimeIf) {
            continue;
        }

        resolve_top_stmt(top_level, analyser);
    }
}

void resolve_top_stmt(Ast *ast, Analyser analyser) {
    switch (ast->type) {
        case AstType_ConstDecl: {
            resolve_const_decl(ast, analyser);
        } break;

        case AstType_UnderIsFileScope: {
            // 指令标记，无内容
        } break;

        case AstType_Import: {
            if (ast->Import.name != GLOBAL_STRING_NONE) {
                resolve_import_decl(ast, analyser);
            }
        } break;

        case AstType_BadDecl: {
            // 解析阶段已报错，不再重复报非法顶层声明
        } break;

        case AstType_VariableDecl: {
            resolve_top_level_var_decl(ast, analyser);
        } break;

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
    if (info.ast == nullptr) {
        return;
    }

    const bool is_top_level = symbol->scope->scope_type <= ScopeType::File;
    const bool is_struct_const =
        symbol->scope->scope_type == ScopeType::StructBlock && info.ast->type == AstType_ConstDecl;
    if (!is_top_level && !is_struct_const) {
        return;
    }

    if (info.ast->type == AstType_Import) {
        resolve_import_decl(info.ast, make_analyser(info.file));
    } else if (info.ast->type == AstType_ConstDecl) {
        Analyser analyser = make_analyser(info.file);
        if (!is_top_level) {
            analyser.current_scope = symbol->scope;
        }
        resolve_const_decl(info.ast, analyser);
    } else if (info.ast->type == AstType_VariableDecl) {
        resolve_top_level_var_decl(info.ast, make_analyser(info.file));
    }
}

void resolve_top_level_var_decl(Ast *ast, Analyser analyser) {
    ASSERT(ast->type == AstType_VariableDecl);

    if (ast->VariableDecl.resolved) {
        return;
    }

    // 符号在 collect 阶段建好；没建上说明 collect 已经报过错
    if (ast->ast_symbol == SymbolInfoRef::INVALID_REF) {
        return;
    }

    // 全局变量无初始值即零初始化；'---' 表示不初始化，对全局变量无意义
    if (ast->VariableDecl.no_zero_init) {
        context()->reporter.report_error(
            ast->src_loc, "全局变量不能使用 '---'（无初始值即零初始化）"
        );
        return;
    }

    resolve_expr(ast->VariableDecl.type_ast, analyser);
    resolve_expr(ast->VariableDecl.expr, analyser);
    ast->VariableDecl.resolved = true;
}

void resolve_const_decl(Ast *ast, Analyser analyser) {
    if (ast->ConstDecl.resolved) {
        return;
    }

    // 符号在 collect 阶段建好，ref 已经记在 ast_symbol 上，不按名字重找（同名遮蔽会找错那条）。
    // 没建上说明 collect 已经报过错（重复定义 / 不可遮蔽），这里不再解析
    if (ast->ast_symbol == SymbolInfoRef::INVALID_REF) {
        return;
    }

    // #builtin：无值标记，仅 builtin 源文件顶层合法
    if (ast->ConstDecl.is_builtin) {
        bool at_top_level = analyser.current_scope->scope_type <= ScopeType::File;
        if (!at_top_level || !analyser.curr_ast_file->is_builtin) {
            context()->reporter.report_error(
                ast->src_loc, "内建（#builtin）只能在 builtin 源文件顶层声明"
            );
        }
        return;
    }

    resolve_const_decl_body(ast, analyser, ast->ast_symbol);
    ast->ConstDecl.resolved = true;
}

/*
    {
        import_in_local :: import "foo"; -> ERROR, import不能出现在函数体内
        function_decl_in_local :: () -> i32 {} -> OK,
        function_decl_in_local + 1 :: () -> i32 {} + 1 -> ERROR, 函数声明只能独立作为一个语句,
   不能作为表达式的一部分 expr :: 1 + 2 -> OK expr :: i32   -> OK
    }

*/
void resolve_const_decl_local(Ast *const_decl_ast, Analyser analyser, TypeRef target_type) {
    GlobalStringIndex const_ident = const_decl_ast->ConstDecl.name;

    if (const_decl_ast->ConstDecl.is_builtin) {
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
void resolve_const_decl_body(Ast *const_decl_ast, Analyser analyser, SymbolInfoRef symbol_ref) {
    ASSERT(symbol_ref != SymbolInfoRef::INVALID_REF);

    // #builtin 无值标记，只能在 builtin 源文件顶层声明；到这里说明是局部/非法位置
    if (const_decl_ast->ConstDecl.is_builtin) {
        context()->reporter.report_error(
            const_decl_ast->src_loc, "内建（#builtin）只能在 builtin 源文件顶层声明"
        );
        return;
    }

    Ast *val_ast = const_decl_ast->ConstDecl.value_ast;
    resolve_expr(val_ast, analyser);

    if (val_ast->type == AstType_IfExpr) {
        // 仅当臂是匿名声明字面量(函数/结构体/枚举/联合)时才用 const 名命名它；
        // 臂是标识符/调用等引用则不能覆盖其 ast_symbol
        auto& if_expr = val_ast->IfExpr;
        if (is_named_decl_value(if_expr.then_expr)) {
            if_expr.then_expr->set_ast_symbol(symbol_ref);
        }
        if (is_named_decl_value(if_expr.else_expr)) {
            if_expr.else_expr->set_ast_symbol(symbol_ref);
        }
    } else if (is_named_decl_value(val_ast)) {
        // 直接 Vec::struct{} / bar::func：值节点用 const 名命名
        val_ast->set_ast_symbol(symbol_ref);
    }

    const_decl_ast->set_ast_symbol(symbol_ref);
}

// 绑到 const 上时会用 const 名命名自身的匿名声明字面量（供 CIR/后端符号命名）
static bool is_named_decl_value(Ast *a) {
    return a->type == AstType_FunctionDeclValue || a->type == AstType_StructDeclValue
        || a->type == AstType_EnumDecl || a->type == AstType_UnionDecl;
}

void resolve_function_decl(Ast *decl, Analyser analyser) {
    ASSERT(decl->type == AstType_FunctionDeclValue);

    // // NOTE: 这是为了保证函数内定义的函数的父作用域不是函数, 而是外部,
    // 毕竟函数不能访问别的函数的变量等
    ScopeRef parent_scope = analyser.current_scope;

    Analyser new_sc = new_scope(analyser, ScopeType::Function, decl, parent_scope);
    new_sc.in_defer = false; // 函数体是新的控制流边界
    new_sc.defer_loop_depth = 0;

    resolve_fn_param_list(decl->FunctionDeclValue.params, new_sc);

    if (decl->FunctionDeclValue.return_type_ast != nullptr) {
        resolve_expr(decl->FunctionDeclValue.return_type_ast, new_sc);
    }

    if (decl->FunctionDeclValue.block != NULL) {
        resolve_block(decl->FunctionDeclValue.block, new_sc, true);

        if (may_fall_through(decl->FunctionDeclValue.block)) {
            context()->reporter.report_error(
                decl->FunctionDeclValue.block->src_loc,
                "function body may fall through without returning"
            );
        }
    }
}

void resolve_import_decl(Ast *import_ast, Analyser analyser) {
    ASSERT(import_ast->type == AstType_Import);

    if (try_enter_scope(&*analyser.current_scope, import_ast) != ScopeRef::INVALID_REF) {
        return;
    }

    Analyser struct_analyser = new_scope(analyser, ScopeType::StructBlock, import_ast);

    for (AstFile *imported_file : context()->ast_files) {
        if (imported_file->source_code.file_path != import_ast->Import.path) {
            continue;
        }
        if (imported_file->public_file_scope != ScopeRef::INVALID_REF) {
            struct_analyser.current_scope->kid_scopes.push_back(imported_file->public_file_scope);
        }
        break;
    }
}

void resolve_struct_decl(Ast *decl, Analyser analyser) {
    Ast *value_ast = decl;
    ASSERT(value_ast->type == AstType_StructDeclValue);

    if (value_ast->StructDeclValue.align_ast != nullptr) {
        resolve_expr(value_ast->StructDeclValue.align_ast, analyser);
    }

    Analyser struct_analyser = new_scope(analyser, ScopeType::StructBlock, value_ast);

    // 第一遍：先收集 struct 内所有 :: 常量声明符号，以支持前向引用与顺序无关
    for (Ast *const_decl : value_ast->StructDeclValue.const_decls) {
        collect_const_decl_symbol(
            const_decl, struct_analyser.current_scope, analyser.curr_ast_file
        );
    }

    // 第二遍：解析字段
    auto& struct_fields = value_ast->StructDeclValue.fields;
    for (Ast *field : struct_fields) {
        GlobalStringIndex field_name = field->StructField.name;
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

        resolve_expr(field->StructField.type_ast, struct_analyser);

        if (existing == SymbolInfoRef::INVALID_REF) {
            SymbolInfo field_symbol = make_symbol(field_name, analyser.curr_ast_file, field);
            add_symbol_to_scope(&*struct_analyser.current_scope, field_name, field_symbol);
        }
    }

    // 第三遍：解析 struct 内的 :: 常量声明
    for (Ast *const_decl : value_ast->StructDeclValue.const_decls) {
        resolve_const_decl(const_decl, struct_analyser);
    }
}

void resolve_union_decl(Ast *decl, Analyser analyser) {
    ASSERT(decl->type == AstType_UnionDecl);

    Analyser union_analyser = new_scope(analyser, ScopeType::UnionBlock, decl);

    for (Ast *field : decl->UnionDecl.fields) {
        SymbolInfoRef existing =
            find_symbol_ref_curr(union_analyser.current_scope, field->StructField.name);
        if (existing != SymbolInfoRef::INVALID_REF) {
            context()->reporter.report_error(
                field->src_loc,
                "duplicate union field '{}'",
                get_global_string(field->StructField.name)
            );
        }

        resolve_expr(field->StructField.type_ast, union_analyser);

        SymbolInfo field_symbol =
            make_symbol(field->StructField.name, analyser.curr_ast_file, field);
        add_symbol_to_scope(&*union_analyser.current_scope, field->StructField.name, field_symbol);
    }
}

void resolve_enum_decl(Ast *decl, Analyser analyser) {
    Ast *value_ast = decl;
    ASSERT(value_ast->type == AstType_EnumDecl);

    if (value_ast->EnumDecl.type_ast != nullptr) {
        resolve_expr(value_ast->EnumDecl.type_ast, analyser);
    }

    Analyser enum_analyser = new_scope(analyser, ScopeType::EnumBlock, value_ast);

    for (auto&& it : value_ast->EnumDecl.fields) {
        auto field = it;

        if (field->type == AstType_ConstDecl) {
            resolve_const_decl_local(field, enum_analyser);
        } else {
            GlobalStringIndex field_name = field->Ident.name;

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

void resolve_fn_param_list(Array<Ast *> params, Analyser analyser) {
    FOR(params) {
        Ast *param = it;

        ASSERT(param->type == AstType_ParamDecl);

        const auto existing = find_symbol_ref_curr(analyser.current_scope, param->ParamDecl.name);
        if (existing != SymbolInfoRef::INVALID_REF) {
            context()->reporter.report_error(
                param->src_loc,
                "duplicate parameter name '{}'",
                get_global_string(param->ParamDecl.name)
            );
        }

        if (param->ParamDecl.is_var_arg && it_index != params.count - 1) {
            context()->reporter.report_error(
                param->src_loc, "variadic parameter must be the last parameter"
            );
        }

        SymbolInfoRef shadowed =
            find_symbol_ref_until_global(analyser.current_scope, param->ParamDecl.name);
        if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
            context()->reporter.report_error(
                param->src_loc,
                "symbol '{}' cannot be shadowed",
                get_global_string(param->ParamDecl.name)
            );
            return;
        }

        const auto param_symbol = make_symbol(param->ParamDecl.name, analyser.curr_ast_file, param);
        param->set_ast_symbol(
            add_symbol_to_scope(&*analyser.current_scope, param->ParamDecl.name, param_symbol)
        );

        if (param->ParamDecl.is_var_arg) {
            return;
        }

        const auto type_ast = param->ParamDecl.type_ast;
        switch (type_ast->type) {
            case AstType_TypeVariableDeclInParam: {
                const auto& type_var_name = type_ast->TypeVariableDeclInParam.name;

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

                const auto info = make_symbol(type_var_name, analyser.curr_ast_file, type_ast);
                type_ast->set_ast_symbol(
                    add_symbol_to_scope(&*analyser.current_scope, type_var_name, info)
                );

            } break;

            default: {
                resolve_expr(type_ast, analyser);
            } break;
        }
    }
}

void resolve_fn_param(Ast *param_ast, Analyser analyser) {
    ASSERT(param_ast->type == AstType_ParamDecl);

    const auto existing = find_symbol_ref_curr(analyser.current_scope, param_ast->ParamDecl.name);
    if (existing != SymbolInfoRef::INVALID_REF) {
        context()->reporter.report_error(
            param_ast->src_loc,
            "duplicate parameter name '{}'",
            get_global_string(param_ast->ParamDecl.name)
        );
    }

    SymbolInfoRef shadowed =
        find_symbol_ref_until_global(analyser.current_scope, param_ast->ParamDecl.name);
    if (shadowed != SymbolInfoRef::INVALID_REF && shadowed->no_shadow) {
        context()->reporter.report_error(
            param_ast->src_loc,
            "symbol '{}' cannot be shadowed",
            get_global_string(param_ast->ParamDecl.name)
        );
        return;
    }

    const auto param_symbol =
        make_symbol(param_ast->ParamDecl.name, analyser.curr_ast_file, param_ast);
    param_ast->set_ast_symbol(
        add_symbol_to_scope(&*analyser.current_scope, param_ast->ParamDecl.name, param_symbol)
    );

    resolve_expr(param_ast->ParamDecl.type_ast, analyser);
    return;
}

void resolve_block(Ast *ast, Analyser analyser, bool need_new_scope) {
    if (ast->Block.is_function_body) {
        FOR(ast->Block.statements) {
            resolve_local_stmt(it, analyser);
        }
        return;
    }

    if (need_new_scope) {
        analyser = new_scope(analyser, ScopeType::Block, ast);
    }

    FOR(ast->Block.statements) {
        resolve_local_stmt(it, analyser);
    }
}

void resolve_local_stmt(Ast *stmt_ast, Analyser analyser) {
    switch (stmt_ast->type) {
        case AstType_VariableDecl: {
            resolve_var_decl(stmt_ast, analyser);
        } break;

        case AstType_Assignment: {
            resolve_expr(stmt_ast->Assignment.left_var_expr, analyser);
            resolve_expr(stmt_ast->Assignment.right_expr, analyser);
        } break;

        case AstType_IfStmt: {
            resolve_expr(stmt_ast->IfStmt.condition, analyser);

            resolve_block(stmt_ast->IfStmt.then_block, analyser, true);

            if (stmt_ast->IfStmt.else_block != NULL) {
                resolve_block(stmt_ast->IfStmt.else_block, analyser, true);
            }
        } break;

        case AstType_ForStmt: {
            Analyser for_scope = new_scope(analyser, ScopeType::LoopBlock, stmt_ast);

            if (stmt_ast->ForStmt.iter_var != NULL) {
                resolve_var_decl(stmt_ast->ForStmt.iter_var, for_scope);

                if (stmt_ast->ForStmt.index_var != NULL) {
                    resolve_var_decl(stmt_ast->ForStmt.index_var, for_scope);
                }

                if (stmt_ast->ForStmt.iterable != NULL) {
                    resolve_expr(stmt_ast->ForStmt.iterable, for_scope);
                }
                if (stmt_ast->ForStmt.iterable_end != NULL) {
                    resolve_expr(stmt_ast->ForStmt.iterable_end, for_scope);
                }
            }

            if (stmt_ast->ForStmt.condition != NULL) {
                resolve_expr(stmt_ast->ForStmt.condition, for_scope);
            }

            // defer 里可以写循环，循环内的 break/continue 是合法的
            if (analyser.in_defer) {
                for_scope.defer_loop_depth = analyser.defer_loop_depth + 1;
            }

            // 循环体是每轮新建的作用域：块级 defer 每轮退出时展开
            resolve_block(stmt_ast->ForStmt.body, for_scope, true);
        } break;

        case AstType_ReturnStmt: {
            if (analyser.in_defer) {
                context()->reporter.report_error(stmt_ast->src_loc, "defer 内不能使用 return");
            }

            if (stmt_ast->ReturnStmt.expr != NULL) {
                resolve_expr(stmt_ast->ReturnStmt.expr, analyser);
            }
        } break;

        case AstType_Block: {
            // 作为statement的block, 只是单纯的花括号, 没有设计如if/for那样的控制流语义

            resolve_block(stmt_ast, analyser, true);
        } break;

        case AstType_Break: {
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
        case AstType_Continue: {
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

        case AstType_FunctionCallExpr:
        case AstType_IfExpr: {
            resolve_expr(stmt_ast, analyser);
        } break;

        case AstType_ConstDecl: {
            resolve_const_decl_local(stmt_ast, analyser);
        } break;

        case AstType_DeferStmt: {
            resolve_defer_stmt(stmt_ast, analyser);
        } break;

        case AstType_BadDecl:
            break;

        default: {
            context()->reporter.report_error(stmt_ast->src_loc, "invalid statement");
        } break;
    }
}

void resolve_defer_stmt(Ast *stmt_ast, Analyser analyser) {
    Ast *defered_stmt_ast = stmt_ast->DeferStmt.defered_statement;

    if (defered_stmt_ast->type == AstType_DeferStmt) {
        context()->reporter.report_error("defer不能够直接嵌套defer, 虽然可以实现, 但是不好");
    }

    analyser.in_defer = true;
    analyser.defer_loop_depth = 0; // 进入新的 defer，循环深度从 0 重新计
    resolve_local_stmt(defered_stmt_ast, analyser);

    return;
}

void resolve_var_decl(Ast *var_decl_ast, Analyser analyser) {
    auto& names = var_decl_ast->VariableDecl.var_names;
    ASSERT(names.count > 0);

    // 无类型标注且显式不初始化（---）→ 类型无法推断, 非法
    if (var_decl_ast->VariableDecl.no_zero_init && var_decl_ast->VariableDecl.type_ast == NULL) {
        context()->reporter.report_error(
            var_decl_ast->src_loc, "无类型声明的变量不能使用 '---'（无法推断类型）"
        );
        return;
    }

    resolve_expr(var_decl_ast->VariableDecl.type_ast, analyser);

    if (var_decl_ast->VariableDecl.expr != NULL) {
        resolve_expr(var_decl_ast->VariableDecl.expr, analyser);
    }

    FOR(names) {
        GlobalStringIndex name = it;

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

        // TODO: 事实上没用, 因为多变量, 这是兼容
        if (it_index == 0) {
            var_decl_ast->set_ast_symbol(symbol_ref);
        }
    }
}

void resolve_if_expr(Ast *expr_ast, std::function<void(Ast *, Analyser)> body, Analyser analyser) {
    ASSERT(expr_ast->type == AstType_IfExpr);

    resolve_expr(expr_ast->IfExpr.condition, analyser);

    body(expr_ast->IfExpr.then_expr, analyser);
    body(expr_ast->IfExpr.else_expr, analyser);

    return;
}

void resolve_expr(Ast *expr_ast, Analyser analyser) {
    if (expr_ast == NULL) {
        return;
    }

    RecursionGuard depth_guard;
    if (depth_guard.exceeded) {
        return;
    }

    switch (expr_ast->type) {
        case AstType_FunctionDeclValue: {
            resolve_function_decl(expr_ast, analyser);
        } break;

        case AstType_StructDeclValue: {
            resolve_struct_decl(expr_ast, analyser);
        } break;

        case AstType_EnumDecl: {
            resolve_enum_decl(expr_ast, analyser);
        } break;

        case AstType_UnionDecl: {
            resolve_union_decl(expr_ast, analyser);
        } break;

        case AstType_IfExpr: {
            resolve_if_expr(
                expr_ast,
                [](Ast *branch_expr, Analyser analyser) {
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

void resolve_expr2(Ast *expr_ast, Analyser analyser) {
    if (expr_ast == NULL) {
        return;
    }

    switch (expr_ast->type) {
        case AstType_Ident: {
            resolve_ident(expr_ast, analyser);
        } break;
        case AstType_FunctionCallExpr: {
            // 检查函数标识符符号是否存在
            resolve_expr(expr_ast->FunctionCallExpr.func_ident, analyser);

            FOR(expr_ast->FunctionCallExpr.args) {
                resolve_expr(it, analyser);
            }

            if (expr_ast->FunctionCallExpr.func_ident->ast_symbol == SymbolInfoRef::INVALID_REF) {
                break; // 说明前面已经报过错了, 这里就不继续解析了
            }

        } break;

        case AstType_BinaryExpr: {
            // 操作数可能是声明节点（匿名函数字面量等），统一走 resolve_expr
            resolve_expr(expr_ast->BinaryExpr.left, analyser);
            resolve_expr(expr_ast->BinaryExpr.right, analyser);

        } break;

        case AstType_UnaryExpr: {
            resolve_expr(expr_ast->UnaryExpr.operand, analyser);
        } break;

        case AstType_IfExpr: {
            resolve_if_expr(
                expr_ast,
                [](Ast *branch_expr, Analyser analyser) {
                    resolve_expr(branch_expr, analyser);
                },
                analyser
            );
        } break;

        case AstType_CastExpr: {
            resolve_expr(expr_ast->CastExpr.expr, analyser);
            resolve_expr(expr_ast->CastExpr.target_type_ast, analyser);
        } break;

        case AstType_Constant: {
        } break;

        case AstType_StructInitExpr: {
            resolve_expr(expr_ast->StructInitExpr.struct_type_ident, analyser);

            FOR(expr_ast->StructInitExpr.field_inits) {
                resolve_expr(it, analyser);
            }
        } break;

        case AstType_FieldAccess: {
            resolve_field_access(expr_ast, analyser);
        } break;

        case AstType_ArrayInitExpr: {
            if (expr_ast->ArrayInitExpr.elements.count <= 0) {
                context()->reporter.report_error(
                    expr_ast->src_loc, "数组初始化必须至少有一个元素, 不能为空, 不然没意义"
                );
            }

            FOR(expr_ast->ArrayInitExpr.elements) {
                resolve_expr(it, analyser);
            }
        } break;

        case AstType_IndexExpr: {
            resolve_expr(expr_ast->IndexExpr.array_var_expr, analyser);
            resolve_expr(expr_ast->IndexExpr.index_expr, analyser);
        } break;

        case AstType_StringLiteralExpr: {
        } break;

        case AstType_EasyType: {
        } break;

        case AstType_PointerType: {
            resolve_expr(expr_ast->PointerType.pointed_type_ast, analyser);
        } break;

        // TODO: 统一类型和表达式的解析, 类型也是表达式
        case AstType_ArrayType: {
            resolve_expr(expr_ast->ArrayType.element_type_ast, analyser);
            resolve_expr(expr_ast->ArrayType.count_expr, analyser);
        } break;

        case AstType_SliceType: {
            resolve_expr(expr_ast->SliceType.element_type_ast, analyser);
        } break;

        case AstType_AnonStructType: {
            FOR(expr_ast->AnonStructType.field_types) {
                resolve_expr(it, analyser);
            }
        } break;

        case AstType_FunctionType: {
            FOR(expr_ast->FunctionType.param_types) {
                resolve_expr(it, analyser);
            }

            resolve_expr(expr_ast->FunctionType.return_type_ast, analyser);
        } break;

        case AstType_TypeVariableDeclInParam: {
            context()->reporter.report_error(
                expr_ast->src_loc, "type variable declaration is only allowed in function parameter"
            );
        } break;

        case AstType_BadExpr: {
        } break;

        case AstType_BadDecl: {
        } break;

        case AstType_Undefined: {
            UNREACHABLE();
        } break;

        default: {
            DEBUG_LOG("unhandled expr type: {}", ast_string(expr_ast->type));

            UNREACHABLE();
        } break;
    }
}

void resolve_ident(Ast *ident_ast, Analyser analyser) {
    GlobalStringIndex ident_str = ident_ast->Ident.name;
    SymbolInfoRef ref = find_symbol_ref_until_global(analyser.current_scope, ident_str);

    if (ref == SymbolInfoRef::INVALID_REF) {
        context()->reporter.report_error(
            ident_ast->src_loc, "undefined symbol '{}'", get_global_string(ident_str)
        );
    }

    ident_ast->set_ast_symbol(ref);

    return;
}

void resolve_field_access(Ast *field_access_ast, Analyser analyser) {
    Ast *parent_ast = field_access_ast->FieldAccess.parent;
    GlobalStringIndex field_name = field_access_ast->FieldAccess.field_name;

    resolve_expr(parent_ast, analyser);

    // @note: 如果父节点的符号解析失败, 那么这里就不再继续解析了, 否则会报错两次
    if (parent_ast->ast_symbol == SymbolInfoRef::INVALID_REF) {
        return;
    }

    // 非包字段访问目前只有结构体/枚举字段访问，合法性在类型检查/解释器阶段处理
    return;

    UNREACHABLE();
}

bool may_fall_through(Ast *ast) {
    switch (ast->type) {
        case AstType_ReturnStmt:
            return false;
            break;
        case AstType_Break:
            return true;
            break;
        case AstType_Continue:
            return false;
            break;
        case AstType_Block: {
            Ast *last_stmt = NULL;
            FOR(ast->Block.statements) {
                if (!may_fall_through(it)) {
                    return false;
                }
            }

            return true;
        } break;
        case AstType_IfStmt: {
            Ast *then_block = ast->IfStmt.then_block;
            Ast *else_block = ast->IfStmt.else_block;

            if (else_block == NULL) {
                return true;
            }

            return may_fall_through(then_block) || may_fall_through(else_block);
        } break;

        case AstType_ForStmt:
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
    Analyser old_state, ScopeType type, Ast *related_ast, std::optional<ScopeRef> parent_scope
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
