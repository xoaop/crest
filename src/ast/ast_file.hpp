#pragma once

#include "ast.hpp"

#include "scope.hpp"

#include "source_code.hpp"

// Ast文件定义 - 同时也是单文件级编译单元
struct AstFile {
    Array<AstStmt *> top_levels;
    ScopeRef public_file_scope;
    ScopeRef file_scope;
    bool is_builtin = false;

    SourceCode source_code;
};

AstFile make_ast_file(Array<AstStmt *> top_levels, SourceCode src_code);
