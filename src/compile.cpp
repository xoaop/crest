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

AstFile tokenize_and_parse_file(const char *path);

static void add_source_file(const char *path) {
    AstFile file = tokenize_and_parse_file(path);
    AstFile *stored = cast(AstFile *) xp_alloc(permanent_allocator(), sizeof(AstFile));
    *stored = file;
    context()->ast_files.push_back(stored);
}

AstFile tokenize_and_parse_file(const char *path) {
    auto text = file_to_string_utf8(path, permanent_allocator());

    xpString code_str = xp_make_string(permanent_allocator(), "");
    if (text.is_none()) {
        context()->reporter.report_error("源文件不是合法 UTF-8: {}", path);
    } else {
        code_str = text.unwrap();
    }

    SourceCode src_code =
        make_source_code(get_or_insert_global_string(path), code_str, permanent_allocator());
    context()->total_source_lines += src_code.line_start_indices.count;

    Array<Token> tokens = tokenize(&src_code);

    return make_ast_file(parse(tokens, &src_code), src_code);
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
            add_source_file((const char *) path);
        }
    }

    if (!is_existing_file(xp_make_string(permanent_allocator(), main_path))) {
        context()->reporter.report_error("主源文件不存在: {}", main_path);
        return false;
    }
    add_source_file(main_path);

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
