#include "compile.hpp"

#include "common.hpp"
#include "cir_builder.hpp"
#include "cir_interpreter.hpp"
#include "context.hpp"
#include "path.hpp"

#include "ast_file.hpp"
#include "file.hpp"
#include "parser.hpp"
#include "source_code.hpp"
#include "tokenizer.hpp"

#include <filesystem>

AstFile *tokenize_and_parse_file(xpString raw_path) {
    xpString path = normalize_path(raw_path, permanent_allocator());
    GlobalStringIndex path_idx = get_or_insert_global_string(path);

    for (AstFile *existing : context()->ast_files) {
        if (existing->source_code.file_path == path_idx) {
            return existing;
        }
    }

    if (!is_existing_file(path)) {
        context()->reporter.report_error("源文件不存在: {}", (const char *)path);
        return nullptr;
    }

    auto text = file_to_string_utf8((const char *)path, permanent_allocator());

    xpString code_str = xp_make_string(permanent_allocator(), "");
    if (text.is_none()) {
        context()->reporter.report_error("源文件不是合法 UTF-8: {}", (const char *)path);
    } else {
        code_str = text.unwrap();
    }

    SourceCode src_code = make_source_code(path_idx, code_str, permanent_allocator());
    context()->total_source_lines += src_code.line_start_indices.count;

    Array<Token> tokens = tokenize(&src_code);

    AstFile *stored = cast(AstFile *) xp_alloc(permanent_allocator(), sizeof(AstFile));
    *stored = make_ast_file(parse(tokens, &src_code), src_code);
    context()->ast_files.push_back(stored);

    return stored;
}

bool compile_program(const char *main_path) {
    context()->ast_files = make_array<AstFile *>(permanent_allocator());

    // builtin 源文件：作为当前唯一编译单元的一部分先加载
    {
        auto builtin_dir_u8 = (context()->compiler_path / "std" / "builtin").generic_u8string();
        std::string builtin_dir((const char *)builtin_dir_u8.c_str());
        Array<xpString> builtin_files =
            scan_crest_files(builtin_dir.c_str(), permanent_allocator());
        if (builtin_files.count == 0) {
            context()->reporter.report_error("找不到 builtin 源文件目录: {}", builtin_dir);
            return false;
        }
        for (xpString path : builtin_files) {
            AstFile *builtin_file = tokenize_and_parse_file(path);
            if (builtin_file == nullptr) {
                return false;
            }
            builtin_file->is_builtin = true;
        }
    }

    xpString main_path_str = xp_make_string(permanent_allocator(), main_path);
    if (!is_existing_file(main_path_str)) {
        context()->reporter.report_error("主源文件不存在: {}", main_path);
        return false;
    }
    tokenize_and_parse_file(main_path_str);

    // import 只允许出现在文件顶层。新加载的文件追加到 ast_files，按序继续扫描。
    for (isize i = 0; i < context()->ast_files.count; i++) {
        for (Ast *decl : context()->ast_files[i]->top_levels) {
            if (decl->type == AstType_Import) {
                tokenize_and_parse_file(get_global_string(decl->Import.path));
            }
        }
    }

    if (context()->reporter.error_count > 0) {
        return false;
    }

    resolve_program();
    xp_arena_allocator_clear(stage_allocator());

    if (context()->reporter.error_count > 0) {
        return false;
    }

    CIRBuilder::build_cir_program();
    xp_arena_allocator_clear(stage_allocator());

    if (context()->cir_dump) {
        dump_cir_package(&context()->cir_package);
    }

    analyze_program(stage_allocator());
    xp_arena_allocator_clear(stage_allocator());

    if (context()->reporter.error_count > 0) {
        return false;
    }

    return true;
}

bool analyze_symbol(Interpreter& interp, SymbolInfoRef sym) {
    if (sym->state == SymbolState::Unsolved) {
        // 声明还没解析：按需让 analyser 解析
        resolve_symbol_decl(sym);
        CIRBuilder::build_inst_for_symbol_decl(sym);
    }

    // 符号尚未绑定指令（其 CIR 未建/未分析）：无 CIR 可跑，放行走调用点的
    // "无可用结果"检查报错
    if (!sym->has_val()) {
        return true;
    }

    const auto sym_inst = sym->val_as_inst_key().inst_ref;
    const CIRInstResult *existing = interp.result_context().result_ptr_of(sym_inst);
    if (existing != nullptr && existing->state != CIRResultState::NothingYet) {
        return true;
    }

    if (sym->state == SymbolState::Solving) {
        // 循环依赖，让上层报错
        return false;
    }

    // 按需值落点分两路：
    // - 顶层具名类型（如跨文件 struct）：在根上下文求值，后续跨实例引用命中根槽，
    //   不重跑——重跑会按 unique_id 新造一个类型壳，两个同名类型判不等。
    // - struct 成员常量：依赖结构体的 creation_instance（含泛型参数），
    //   保持当前上下文求值，eval_member_const 自己切哨兵帧到 creation_instance。
    if (sym->scope->scope_type <= ScopeType::File) {
        interp.analyze_instruction_at(sym_inst, CIRResultContext::create(interp.pkg));
    } else {
        interp.analyze_instruction_at(sym_inst);
    }
    return true;
}
