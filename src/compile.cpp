#include "compile.hpp"

#include "common.hpp"
#include "cir_builder.hpp"
#include "cir_interpreter.hpp"
#include "context.hpp"
#include "path.hpp"

#include "ast_file.hpp"
#include "ast_visit.hpp"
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
        context()->reporter.report_error("源文件不存在: {}", (const char *) path);
        return nullptr;
    }

    auto text = file_to_string_utf8((const char *) path, permanent_allocator());

    xpString code_str = xp_make_string(permanent_allocator(), "");
    if (text.is_none()) {
        context()->reporter.report_error("源文件不是合法 UTF-8: {}", (const char *) path);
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
        std::string builtin_dir((const char *) builtin_dir_u8.c_str());
        Array<xpString> builtin_files =
            scan_crest_files(builtin_dir.c_str(), permanent_allocator());
        if (builtin_files.count == 0) {
            context()->reporter.report_error("找不到 builtin 源文件目录: {}", builtin_dir);
            return false;
        }
        for (xpString path : builtin_files) {
            AstFile *builtin_file = tokenize_and_parse_file(path);
            builtin_file->is_builtin = true;
        }
    }

    xpString main_path_str = xp_make_string(permanent_allocator(), main_path);
    if (!is_existing_file(main_path_str)) {
        context()->reporter.report_error("主源文件不存在: {}", main_path);
        return false;
    }
    tokenize_and_parse_file(main_path_str);

    // 先收集所有 import，把对应源文件加载进 ast_files，得到完整源文件集合
    Array<GlobalStringIndex> import_paths = make_array<GlobalStringIndex>(permanent_allocator());
    isize parsed_import_count = 0;

    auto collect_import_path = [&](Ast *node) -> AstVisit {
        if (node->type == AstType_Import) {
            import_paths.push_back(node->Import.path);
        }
        return AstVisit::Continue;
    };

    for (isize i = 0; i < context()->ast_files.count; i++) {
        AstFile *ast_file = context()->ast_files[i];
        FOR(ast_file->top_levels) {
            visit_ast(it, collect_import_path);
        }

        while (parsed_import_count < import_paths.count) {
            tokenize_and_parse_file(get_global_string(import_paths[parsed_import_count++]));
        }
    }

    resolve_program();
    xp_arena_allocator_clear(stage_allocator());

    if (context()->reporter.error_count > 0) {
        return false;
    }

    CIRBuilder::build_cir_program();
    xp_arena_allocator_clear(stage_allocator());

    if (context()->cir_dump) {
        dump_cir_package(&*get_cir_package());
    }

    analyze_program(stage_allocator());
    xp_arena_allocator_clear(stage_allocator());

    if (context()->reporter.error_count > 0) {
        return false;
    }

    return true;
}
