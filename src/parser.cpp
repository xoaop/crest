
#include "parser.hpp"

#include "common.hpp"
#include "path.hpp"

#include "context.hpp"
#include "type_check.hpp"
#include <functional>

struct Parser {
    isize curr_token_index;
    Array<Token> tokens;
    Array<Ast *> top_levels;
    SourceCode *src_code;

    // ! State
    struct {
        bool is_parsing_param_list = false;
        bool is_encountered = false;
        Ast *type_var_ast = nullptr;
    } type_var_info;
};

struct ParsedParams {
    Array<Ast *> params; // 位置参数为裸 type AST，命名参数为 ParamDecl
    bool is_named;
    bool must_be_c_fn;
    Token rb;

    std::optional<Array<Ast *>> type_var_asts_opt; // 泛型参数类型, 如果有的话
    Array<isize> type_var_param_indices;           // 与 type_var_asts_opt 等长:
                                         // 各类型变量首次出现在第几个参数上
};

struct FunctionTail {
    Ast *return_type_ast; // '-> ?' 时为 nullptr
    bool infer_return_type;
    bool is_extern_c;
    bool is_builtin;
    Token last_token; // 尾部最右消费的 token（? / 类型 / extern_C / #builtin）
};

void report_unexpected(Parser *p, const char *expected_string);
void report_unexpected(Parser *p, Token token, const char *expected_string);
void report_unexpected(Parser *p, TokenType expected);
void report_unexpected(Parser *p, Token token, TokenType expected);

bool reach_end(Parser *p);
Token curr_token(Parser *p);
Token next_token(Parser *p);
void advance_token(Parser *p);
void advance_token(Parser *p, isize count);
Token peek_token(Parser *p, isize offset);
bool is_curr_token_type_list_such_as(
    Parser *p, std::initializer_list<TokenType> token_type_list, isize *matched_count = nullptr
);
Token expect(Parser *p, TokenType type);
xpPair<Token, bool> expect2(Parser *p, TokenType type);
Token expect_assert(Parser *p, TokenType type);

void advance_to_next_top_level(Parser *p);

ParsedParams parse_param_list(Parser *p);
bool parse_function_tail(Parser *p, FunctionTail *out);
Ast *parse_function_decl(
    Parser *p, Token lb, ParsedParams pre, FunctionTail tail, bool is_comptime_func
);
Ast *parse_function_type(Parser *p, Token lb, ParsedParams pre, FunctionTail tail);

Ast *parse_block(Parser *p);

Ast *parse_if(Parser *p);
Ast *parse_for(Parser *p);

Ast *parse_if_tail(Parser *p, Token if_token, Ast *condition);

Ast *parse_comptime_if(Parser *p, bool is_after_else = false);

// 一元/后缀表达式内部操作数的优先级：比所有二元运算符都高
#define UNARY_OP_PRECEDENCE 114514

Ast *parse_unary_expr_or_neg_num(Parser *p, Token op_token);
Ast *parse_expr_factor(Parser *p, bool allow_struct_init = true);
Ast *parse_expr(Parser *p, isize min_prec = 0, bool allow_struct_init = true);

Ast *parse_constant(Parser *p, bool negative = false);
void parse_integer(const char *str, TypeKind type_kind, Ast *a);
void parse_float(const char *str, TypeKind type_kind, Ast *a);

Ast *parse_array_init_expr(Parser *p);

Ast *parse_type(Parser *p);

Ast *parse_ident(Parser *p);
Ast *parse_single_ident_or_field_access_with_pure_ident(Parser *p);

Ast *parse_stmt(Parser *p);

Ast *parse_var_decl(Parser *p);

Ast *parse_const_decl(Parser *p);

Ast *parse_import(Parser *p, bool at_file_top_level);

static GlobalStringIndex resolve_import_path(xpString raw_path) {
    xpAutoArenaRestore temp_arena_restore{temp_allocator()};
    xpString package_file = get_global_string(context()->known_global_strings.package_cst);
    xpString last_path = raw_path;

    for (xpString base : context()->package_search_paths) {
        xpString candidate = concat_path(base, raw_path, temp_allocator());
        last_path = candidate;
        if (is_existing_file(candidate)) {
            return get_or_insert_global_string(candidate);
        }
        if (is_existing_directory(candidate)) {
            xpString package_path = concat_path(candidate, package_file, temp_allocator());
            if (is_existing_file(package_path)) {
                return get_or_insert_global_string(package_path);
            }
            last_path = package_path;
        }
    }

    return get_or_insert_global_string(last_path);
}

static bool is_import(Parser *p) {
    return is_curr_token_type_list_such_as(p, {TokenType::Hash, TokenType::KW_import});
}

static bool is_named_import(Parser *p) {
    return is_curr_token_type_list_such_as(
        p, {TokenType::Ident, TokenType::DoubleColon, TokenType::Hash, TokenType::KW_import}
    );
}

Parser parser_make(Array<Token> tokens) {
    Parser p;
    p.curr_token_index = 0;
    p.tokens = tokens;
    p.top_levels = make_array<Ast *>(ast_allocator());
    p.src_code = nullptr;
    return p;
}

Array<Ast *> parse(Array<Token> tokens, SourceCode *src_code) {
    Parser p = parser_make(tokens);
    p.src_code = src_code;

    for (;;) {
        if (reach_end(&p)) {
            break;
        }

        if (curr_token(&p).type == TokenType::Semicolon) { // 可选/多余的 ;（含空语句）
            advance_token(&p);
            continue;
        }

        Ast *top_level = nullptr;

        // #under_is_file_scope：它下面的顶层声明落文件作用域
        isize matched_count = 0;
        if (is_curr_token_type_list_such_as(&p, {TokenType::Hash, TokenType::Ident}, &matched_count)
            && next_token(&p).token_str == context()->known_global_strings.under_is_file_scope) {
            const auto hash_token = curr_token(&p);
            const auto name_token = next_token(&p);

            advance_token(&p, matched_count);

            // 留个标记节点，analyser 靠它数重复、定下面的声明落哪
            top_level = ast_alloc(
                AstType_UnderIsFileScope, hash_token, merge(hash_token.src_loc, name_token.src_loc)
            );
        } else if (is_import(&p) || is_named_import(&p)) {
            top_level = parse_import(&p, true);
        } else {
            top_level = parse_stmt(&p);
        }

        p.top_levels.push_back(top_level);
    }

    if (context()->ast_dump) {
        print_ast(p.top_levels);
    }

    return p.top_levels;
}

Ast *parse_type(Parser *p) {
    return parse_expr(p, 0);
}

Ast *parse_import(Parser *p, bool at_file_top_level) {
    Token first = curr_token(p);
    GlobalStringIndex name = GLOBAL_STRING_NONE;
    if (first.type == TokenType::Ident) {
        name = first.token_str;
        advance_token(p);
        expect(p, TokenType::DoubleColon);
    }
    expect(p, TokenType::Hash);
    Token import_token = expect(p, TokenType::KW_import);

    auto path_succ = expect2(p, TokenType::StringLiteral);
    if (!at_file_top_level) {
        context()->reporter.report_error(first.src_loc, "#import 只能出现在文件顶层");
        return ast_alloc(AstType_BadDecl, import_token);
    }
    if (!path_succ.second) {
        return ast_alloc(AstType_BadDecl, import_token);
    }

    xpString raw_with_quotes = context()->global_strings.strings[path_succ.first.token_str];
    xpString raw_path = xp_make_string_count(
        ast_allocator(), raw_with_quotes + 1, xp_string_count(raw_with_quotes) - 2
    ); // 去掉前后的引号

    if (!is_valid_utf8(raw_path)) {
        context()->reporter.report_error(path_succ.first.src_loc, "import 路径不是合法 UTF-8");
        return ast_alloc(AstType_BadDecl, import_token);
    }

    Ast *a = ast_alloc(AstType_Import, import_token, merge(first.src_loc, path_succ.first.src_loc));
    a->Import.name = name;
    a->Import.path = resolve_import_path(raw_path);

    return a;
}

Ast *parse_enum_decl(Parser *p) {
    auto name_succ = expect2(p, TokenType::KW_enum);

    Ast *type = nullptr;
    if (curr_token(p).type != TokenType::LeftCurlyBracket) {
        type = parse_type(p);
    }

    expect(p, TokenType::LeftCurlyBracket);

    Array<Ast *> fields = make_array<Ast *>(ast_allocator());
    while (!reach_end(p)) {
        if (curr_token(p).type == TokenType::RightCurlyBracket) {
            break;
        }

        Token curr = curr_token(p);
        Token next = next_token(p);

        Ast *field = nullptr;
        if (curr.type == TokenType::Ident && next.type == TokenType::DoubleColon) {
            field = parse_const_decl(p);
        } else {
            // TODO: 错误恢复

            field = parse_ident(p);
        }

        fields.push_back(field);
        expect(p, TokenType::Semicolon);
    }

    expect(p, TokenType::RightCurlyBracket);

    Ast *a = ast_alloc(AstType_EnumDecl, name_succ.first);
    a->EnumDecl.type_ast = type;
    a->EnumDecl.fields = fields;
    a->src_loc = merge(name_succ.first.src_loc, curr_token(p).src_loc);

    return a;
}

Ast *parse_union_decl(Parser *p) {
    auto name_succ = expect2(p, TokenType::KW_union);

    expect(p, TokenType::LeftCurlyBracket);

    Array<Ast *> field_types = make_array<Ast *>(ast_allocator());
    while (!reach_end(p)) {
        if (curr_token(p).type == TokenType::RightCurlyBracket) {
            break;
        }

        Token field_name_token = expect(p, TokenType::Ident);
        expect(p, TokenType::Colon);
        Ast *type_ast = parse_type(p);

        // TODO: 换掉StructField这个名字, 因为它现在不仅仅用于struct了,
        // union的字段也复用了这个AST节点, 但是StructField这个名字又不太合适, 先暂时这样吧
        Ast *field_ast = ast_alloc(AstType_StructField, field_name_token);
        field_ast->StructField.name = field_name_token.token_str;
        field_ast->StructField.type_ast = type_ast;
        field_ast->src_loc = merge(field_name_token.src_loc, type_ast->src_loc);
        field_types.push_back(field_ast);

        expect(p, TokenType::Semicolon);
    }

    Token rcb = expect(p, TokenType::RightCurlyBracket);

    Ast *a = ast_alloc(AstType_UnionDecl, name_succ.first);
    a->UnionDecl.fields = field_types;
    a->src_loc = merge(name_succ.first.src_loc, rcb.src_loc);

    return a;
}

Ast *parse_struct_decl(Parser *p) {
    auto name_succ = expect2(p, TokenType::KW_struct);

    Ast *align_ast = nullptr;
    if (curr_token(p).type == TokenType::Hash) {
        expect(p, TokenType::Hash);
        Token directive = expect(p, TokenType::Ident);
        if (directive.token_str != context()->known_global_strings.align) {
            context()->reporter.report_error(directive.src_loc, "struct 只支持 #align 指令");
        }
        expect(p, TokenType::LeftBracket);
        align_ast = parse_expr(p, 0);
        expect(p, TokenType::RightBracket);
    }

    expect(p, TokenType::LeftCurlyBracket);

    // 位置式（匿名）结构体：字段只有类型，没有名字
    const bool is_named = curr_token(p).type == TokenType::Ident
        && (next_token(p).type == TokenType::Colon || next_token(p).type == TokenType::DoubleColon);
    if (!is_named && curr_token(p).type != TokenType::RightCurlyBracket) {
        if (align_ast != nullptr) {
            context()->reporter.report_error(align_ast->src_loc, "位置式结构体不支持 #align");
        }

        Array<Ast *> field_types = make_array<Ast *>(ast_allocator());
        while (!reach_end(p) && curr_token(p).type != TokenType::RightCurlyBracket) {
            field_types.push_back(parse_type(p));
            if (curr_token(p).type != TokenType::RightCurlyBracket) {
                expect(p, TokenType::Comma);
            }
        }
        Token rcb = expect(p, TokenType::RightCurlyBracket);

        Ast *a = ast_alloc(AstType_AnonStructType, name_succ.first);
        a->AnonStructType.field_types = field_types;
        a->src_loc = merge(name_succ.first.src_loc, rcb.src_loc);

        return a;
    }

    Array<Ast *> field_types = make_array<Ast *>(ast_allocator());
    Array<Ast *> const_decls = make_array<Ast *>(ast_allocator());
    while (!reach_end(p)) {
        if (curr_token(p).type == TokenType::RightCurlyBracket) {
            break;
        }

        if (is_curr_token_type_list_such_as(p, {TokenType::Ident, TokenType::DoubleColon})) {
            Ast *const_decl = parse_const_decl(p);
            const_decls.push_back(const_decl);
            expect(p, TokenType::Semicolon);
            continue;
        }

        Token field_name_token = expect(p, TokenType::Ident);
        expect(p, TokenType::Colon);
        Ast *type_ast = parse_type(p);

        Ast *field_ast = ast_alloc(AstType_StructField, field_name_token);
        field_ast->StructField.name = field_name_token.token_str;
        field_ast->StructField.type_ast = type_ast;
        field_ast->src_loc = merge(field_name_token.src_loc, type_ast->src_loc);
        field_types.push_back(field_ast);

        expect(p, TokenType::Semicolon);
    }

    Token rcb = expect(p, TokenType::RightCurlyBracket);

    Ast *a = ast_alloc(AstType_StructDeclValue, name_succ.first);
    a->StructDeclValue.fields = field_types;
    a->StructDeclValue.const_decls = const_decls;
    a->StructDeclValue.align_ast = align_ast;
    a->src_loc = merge(name_succ.first.src_loc, rcb.src_loc);

    return a;
}

ParsedParams parse_param_list(Parser *p) {
    ParsedParams out = {};
    out.params = make_array<Ast *>(ast_allocator());
    out.type_var_asts_opt = std::nullopt;
    out.type_var_param_indices = make_array<isize>(ast_allocator());

    if (curr_token(p).type != TokenType::RightBracket
        && curr_token(p).type != TokenType::ThreeDots) {
        if (is_curr_token_type_list_such_as(p, {TokenType::Ident, TokenType::Colon})) {
            out.is_named = true;
        }
    }

    // TODO: 状态机不好
    p->type_var_info.is_parsing_param_list = true;
    defer(p->type_var_info.is_parsing_param_list = false);

    while (!reach_end(p) && curr_token(p).type != TokenType::RightBracket) {
        if (curr_token(p).type == TokenType::ThreeDots) {
            Token dots = expect(p, TokenType::ThreeDots);
            Ast *param = ast_alloc(AstType_ParamDecl, dots);
            param->ParamDecl.name = dots.token_str;
            param->ParamDecl.type_ast = nullptr;
            param->ParamDecl.is_var_arg = true;
            out.params.push_back(param);
            out.must_be_c_fn = true;
            break;
        }

        if (out.is_named) {
            Token name = expect(p, TokenType::Ident);
            expect(p, TokenType::Colon);
            Ast *type_ast = parse_type(p);

            // !NOTE: 这里一定得消费掉 type_var_info.is_encountered, 否则把状态带到后面
            // 所以说为什么状态机不好, 这里的逻辑很容易出错
            if (p->type_var_info.is_encountered) {
                auto& type_var_info = p->type_var_info;

                if (!out.type_var_asts_opt) {
                    out.type_var_asts_opt = make_array<Ast *>(ast_allocator());
                }

                out.type_var_asts_opt->push_back(type_var_info.type_var_ast);
                out.type_var_param_indices.push_back(out.params.count);

                // ! Clean State
                type_var_info.is_encountered = false;
                type_var_info.type_var_ast = nullptr;
            }

            Ast *param = ast_alloc(AstType_ParamDecl, name);
            param->ParamDecl.name = name.token_str;
            param->ParamDecl.type_ast = type_ast;
            param->src_loc = merge(name.src_loc, type_ast->src_loc);
            out.params.push_back(param);
        } else {
            out.params.push_back(parse_type(p));
        }

        if (curr_token(p).type != TokenType::RightBracket) {
            expect(p, TokenType::Comma);
        }
    }

    out.rb = expect(p, TokenType::RightBracket);
    return out;
}

bool parse_function_tail(Parser *p, FunctionTail *out) {
    if (curr_token(p).type != TokenType::Arrow) {
        return false;
    }
    advance_token(p);

    out->return_type_ast = nullptr;
    out->infer_return_type = false;
    if (curr_token(p).type == TokenType::Question) {
        out->infer_return_type = true;
        advance_token(p);
    } else {
        out->return_type_ast = parse_type(p);
    }

    out->is_extern_c = false;
    if (curr_token(p).type == TokenType::KW_extern_C) {
        out->is_extern_c = true;
        advance_token(p);
    }

    out->is_builtin = false;
    isize matched_count = 0;
    if (is_curr_token_type_list_such_as(p, {TokenType::Hash, TokenType::Ident}, &matched_count)) {
        Token directive_token = next_token(p);
        if (directive_token.token_str == context()->known_global_strings.builtin) {
            advance_token(p, matched_count);
            out->is_builtin = true;
        } else {
            context()->reporter.report_error(
                directive_token.src_loc,
                "unknown directive '{}', expected 'builtin'",
                get_global_string(directive_token.token_str)
            );
        }
    }

    out->last_token = p->tokens[p->curr_token_index - 1];
    return true;
}

Ast *parse_function_decl(
    Parser *p, Token lb, ParsedParams pre, FunctionTail tail, bool is_comptime_func
) {
    if (tail.infer_return_type && tail.is_extern_c) {
        context()->reporter.report_error(
            pre.rb.src_loc, "extern \"C\" function cannot use '-> ?' to infer return type"
        );
        Ast *a = ast_alloc(AstType_BadExpr, pre.rb);
        a->src_loc = pre.rb.src_loc;
        return a;
    }

    if (!pre.is_named) {
        for (auto&& it : pre.params) {
            if (it->type != AstType_ParamDecl) {
                Ast *pd = ast_alloc(AstType_ParamDecl, pre.rb);
                pd->ParamDecl.name = context()->known_global_strings.empty;
                pd->ParamDecl.type_ast = it;
                pd->ParamDecl.is_var_arg = false;
                pd->src_loc = it->src_loc;
                it = pd;
            }
        }
    }

    Ast *body = nullptr;
    SourceLocation loc;
    // extern "C" 只标记 ABI 边界，不再等同于“没有函数体”：
    // 后面紧跟 '{' 就是带体的定义，否则是纯声明（libc 那一批）。
    if (tail.is_builtin
        || (tail.is_extern_c && curr_token(p).type != TokenType::LeftCurlyBracket)) {
        loc = merge(lb.src_loc, tail.last_token.src_loc);
    } else {
        body = parse_block(p);
        body->Block.is_function_body = true;
        loc = merge(lb.src_loc, body->src_loc);
    }

    Ast *a = ast_alloc(AstType_FunctionDeclValue, pre.rb, loc);
    a->FunctionDeclValue.params = pre.params;
    a->FunctionDeclValue.block = body;
    a->FunctionDeclValue.return_type_ast = tail.return_type_ast;
    a->FunctionDeclValue.is_extern_c = tail.is_extern_c;
    a->FunctionDeclValue.is_builtin = tail.is_builtin;
    a->FunctionDeclValue.infer_return_type = tail.infer_return_type;
    a->FunctionDeclValue.is_comptime = is_comptime_func;

    // TODO: 丑
    a->FunctionDeclValue.has_generic_param_type = false;
    a->FunctionDeclValue.type_var_asts = {};
    a->FunctionDeclValue.type_var_param_indices = {};
    if (pre.type_var_asts_opt) {
        a->FunctionDeclValue.has_generic_param_type = true;
        a->FunctionDeclValue.type_var_asts = pre.type_var_asts_opt.value();
        a->FunctionDeclValue.type_var_param_indices = pre.type_var_param_indices;
    }

    return a;
}

Ast *parse_function_type(Parser *p, Token lb, ParsedParams pre, FunctionTail tail) {
    if (tail.infer_return_type) {
        context()->reporter.report_error(
            pre.rb.src_loc, "pure function type cannot use '-> ?' to infer return type"
        );
        Ast *a = ast_alloc(AstType_BadExpr, pre.rb);
        a->src_loc = pre.rb.src_loc;
        return a;
    }

    Array<Ast *> param_types = make_array<Ast *>(ast_allocator());
    if (pre.is_named) {
        FOR(pre.params) {
            param_types.push_back(it->ParamDecl.type_ast);
        }
    } else {
        param_types = pre.params;
    }

    Ast *a = ast_alloc(AstType_FunctionType, lb);
    a->FunctionType.param_types = param_types;
    a->FunctionType.return_type_ast = tail.return_type_ast;
    a->FunctionType.is_extern_c = tail.is_extern_c;
    a->src_loc = merge(lb.src_loc, tail.return_type_ast->src_loc);
    return a;
}

Ast *parse_assignment_or_expr(Parser *p) {
    Ast *left = parse_expr(p, 0);

    if (curr_token(p).type == TokenType::Equal) {
        Token equal_token = expect(p, TokenType::Equal);
        Ast *right = parse_expr(p, 0);

        Ast *a = ast_alloc(AstType_Assignment, left->token);
        a->Assignment.left_var_expr = left;
        a->Assignment.right_expr = right;
        a->src_loc = merge(left->src_loc, right->src_loc);

        return a;
    } else {
        return left;
    }
}

Ast *parse_const_decl(Parser *p) {
    Token name_token;
    auto name_succ = expect2(p, TokenType::Ident);
    name_token = name_succ.first;

    // 有类型注解的常量声明
    Ast *type_ast = nullptr;
    if (curr_token(p).type == TokenType::Colon) {
        expect(p, TokenType::Colon);
        type_ast = parse_type(p);
    }

    expect(p, TokenType::DoubleColon);

    Ast *value_ast = nullptr;

    // `name :: #builtin`：内建标记（非值），仅 builtin 源文件合法（在分析期校验）
    bool is_builtin = false;
    isize matched_count = 0;
    if (is_curr_token_type_list_such_as(p, {TokenType::Hash, TokenType::Ident}, &matched_count)
        && next_token(p).token_str == context()->known_global_strings.builtin) {
        advance_token(p, matched_count);
        is_builtin = true;
    } else {
        value_ast = parse_expr(p, 0);
    }

    Ast *const_decl = ast_alloc(AstType_ConstDecl, name_token);
    const_decl->ConstDecl.name = name_token.token_str;
    const_decl->ConstDecl.type_ast = type_ast;
    const_decl->ConstDecl.value_ast = value_ast;
    const_decl->ConstDecl.is_builtin = is_builtin;
    const_decl->src_loc =
        is_builtin ? name_token.src_loc : merge(name_token.src_loc, value_ast->src_loc);

    return const_decl;
}

Ast *parse_var_decl(Parser *p) {
    Token name_token;
    auto name_succ = expect2(p, TokenType::Ident);
    name_token = name_succ.first;

    // TEMP: 集中检查匿名结构体解包, 为了不扩大改动, 接受提前return
    auto var_names = make_array<GlobalStringIndex>(ast_allocator());
    var_names.push_back(name_token.token_str);
    while (curr_token(p).type == TokenType::Comma) {
        advance_token(p);
        Token extra_name = expect(p, TokenType::Ident);
        var_names.push_back(extra_name.token_str);
    }
    if (var_names.count > 1 && curr_token(p).type != TokenType::ColonEqual) {
        Token bad = curr_token(p);
        context()->reporter.report_error(bad.src_loc, "变量声明多个名字时只支持 ':='");
        advance_token(p);
        return ast_alloc(AstType_BadStmt, name_token);
    }

    Ast *a = nullptr;
    Token curr = curr_token(p);
    switch (curr.type) {
        case TokenType::ColonEqual: {
            // VariableDecl without type annotation

            expect(p, TokenType::ColonEqual);

            a = ast_alloc(AstType_VariableDecl, name_token);

            a->VariableDecl.var_names = var_names;

            Token curr = curr_token(p);
            if (curr.type == TokenType::TripleMinus) {
                // 无初始化

                Token tm = expect(p, TokenType::TripleMinus);

                a->VariableDecl.no_zero_init = true;

                a->src_loc = merge(a->token.src_loc, tm.src_loc);
            } else {
                // 有初始化表达式

                a->VariableDecl.no_zero_init = false;
                a->VariableDecl.expr = parse_expr(p, 0);

                a->src_loc = merge(a->token.src_loc, a->VariableDecl.expr->src_loc);
            }

            a->VariableDecl.type_ast = nullptr;
        } break;

        case TokenType::Colon: {
            // VariableDecl with type annotation

            expect(p, Colon);

            a = ast_alloc(AstType_VariableDecl, name_token);

            a->VariableDecl.var_names = var_names;

            a->VariableDecl.type_ast = parse_type(p);

            Token curr = curr_token(p);
            if (curr.type == TokenType::Equal) {
                expect(p, TokenType::Equal);

                Token curr = curr_token(p);
                if (curr.type == TokenType::TripleMinus) {
                    // 无初始化

                    Token tm = expect(p, TokenType::TripleMinus);

                    a->VariableDecl.no_zero_init = true;
                    a->VariableDecl.expr = nullptr;

                    a->src_loc = merge(a->token.src_loc, tm.src_loc);
                } else {
                    // 有初始化表达式

                    a->VariableDecl.no_zero_init = false;
                    a->VariableDecl.expr = parse_expr(p, 0);

                    a->src_loc = merge(a->token.src_loc, a->VariableDecl.expr->src_loc);
                }

            } else {
                // 零初始化

                a->VariableDecl.no_zero_init = false;
                a->VariableDecl.expr = nullptr;

                a->src_loc = merge(a->token.src_loc, a->VariableDecl.type_ast->src_loc);
            }

        } break;

        default: {
            UNREACHABLE();
        } break;
    }

    return a;
}

Ast *parse_stmt(Parser *p) {
    if (is_import(p) || is_named_import(p)) {
        return parse_import(p, false);
    }

    Token curr = curr_token(p);
    Token next = next_token(p);

    Ast *a = nullptr;
    switch (curr.type) {
        case TokenType::KW_if:
            a = parse_if(p);
            break;

        case TokenType::KW_for:
            a = parse_for(p);
            break;

        case TokenType::LeftCurlyBracket:
            a = parse_block(p);
            break;

        case TokenType::KW_return:
            a = ast_alloc(AstType_ReturnStmt, curr);
            advance_token(p);

            if (curr_token(p).type != TokenType::Semicolon) {
                a->ReturnStmt.expr = parse_expr(p, 0);
                a->src_loc = merge(a->token.src_loc, a->ReturnStmt.expr->src_loc);
            } else {
                a->ReturnStmt.expr = nullptr;
                a->src_loc = a->token.src_loc;
            }

            break;

        case TokenType::KW_break:
            a = ast_alloc(AstType_Break);
            a->token = expect(p, TokenType::KW_break);
            a->src_loc = a->token.src_loc;
            break;

        case TokenType::KW_continue:
            a = ast_alloc(AstType_Continue);
            a->token = expect(p, TokenType::KW_continue);
            a->src_loc = a->token.src_loc;
            break;

        case TokenType::Ident:
            if (next.type == TokenType::ColonEqual || next.type == TokenType::Colon
                || next.type == TokenType::Comma) {
                a = parse_var_decl(p);

            } else if (next.type == TokenType::DoubleColon) {
                a = parse_const_decl(p);
            } else {
                a = parse_assignment_or_expr(p);
            }
            break;

        case TokenType::Hash:
            if (next.type == TokenType::KW_if) {
                a = parse_comptime_if(p);
            } else {
                a = parse_assignment_or_expr(p);
            }

            break;

        case TokenType::KW_defer:
            a = ast_alloc(AstType_DeferStmt);
            a->token = expect(p, TokenType::KW_defer);

            a->DeferStmt.defered_statement = parse_stmt(p);
            a->src_loc = merge(a->token.src_loc, a->DeferStmt.defered_statement->src_loc);

            break;

        default:
            a = parse_assignment_or_expr(p);
            break;
    }

    return a;
}

Ast *parse_block(Parser *p) {
    Ast *a = ast_alloc(AstType_Block, expect(p, TokenType::LeftCurlyBracket));
    auto stmts = make_array<Ast *>(ast_allocator());

    while (curr_token(p).type != TokenType::RightCurlyBracket && !reach_end(p)) {
        if (curr_token(p).type == TokenType::Semicolon) { // 可选/多余的 ;（含空语句）
            advance_token(p);
            continue;
        }
        stmts.push_back(parse_stmt(p));
    }
    a->Block.statements = stmts;
    a->Block.is_function_body = false; // NOTE: 默认不是函数体, 函数部分需要单独设置

    Token rcb = expect(p, TokenType::RightCurlyBracket);

    a->src_loc = merge(a->token.src_loc, rcb.src_loc);

    return a;
}

Ast *parse_if(Parser *p) {
    Token if_token = expect(p, TokenType::KW_if);

    Ast *condition = parse_expr(p, 0);

    // if ... then ... else ... 是表达式，if ... { } 是语句
    if (curr_token(p).type == TokenType::KW_then) {
        return parse_if_tail(p, if_token, condition);
    }

    Ast *a = ast_alloc(AstType_IfStmt, if_token);

    a->IfStmt.condition = condition;
    a->IfStmt.then_block = parse_block(p);

    a->IfStmt.else_block = nullptr;
    if (curr_token(p).type == TokenType::KW_else) {
        expect(p, TokenType::KW_else);
        if (curr_token(p).type == TokenType::KW_if) {
            a->IfStmt.else_block = ast_alloc(
                AstType_Block, curr_token(p)
            ); // 虚拟的Block节点, 只是为了else if的情况, 让else
               // if的条件和then块都成为这个Block节点的子节点, 这样就能统一else if和else的处理了
            a->IfStmt.else_block->Block.statements = make_array<Ast *>(ast_allocator());
            a->IfStmt.else_block->Block.statements.push_back(parse_if(p));

            a->IfStmt.else_block->src_loc = a->IfStmt.else_block->Block.statements[0]->src_loc;
        } else {
            a->IfStmt.else_block = parse_block(p);
        }
    }

    if (a->IfStmt.else_block != nullptr) {
        a->src_loc = merge(a->token.src_loc, a->IfStmt.else_block->src_loc);
    } else {
        a->src_loc = merge(a->token.src_loc, a->IfStmt.then_block->src_loc);
    }

    return a;
}

Ast *parse_comptime_if(Parser *p, bool is_after_else) {
    const auto& first_token = curr_token(p);

    if (!is_after_else) {
        expect(p, TokenType::Hash);
    }
    expect(p, TokenType::KW_if);

    auto a = ast_make(AstType_ComptimeIf);

    auto *cond_ast = parse_expr(p);
    auto *then_block = parse_block(p);

    Ast *else_block = nullptr;
    if (curr_token(p).type == TokenType::KW_else) {
        expect(p, TokenType::KW_else);
        if (curr_token(p).type == TokenType::KW_if) {
            else_block = ast_alloc(
                AstType_Block, curr_token(p)
            ); // 虚拟的Block节点, 只是为了else if的情况, 让else
               // if的条件和then块都成为这个Block节点的子节点, 这样就能统一else if和else的处理了
            else_block->Block.statements = make_array<Ast *>(ast_allocator());
            else_block->Block.statements.push_back(parse_comptime_if(p, true));

            else_block->src_loc = else_block->Block.statements[0]->src_loc;
        } else {
            else_block = parse_block(p);
        }
    }

    const auto loc =
        merge(first_token.src_loc, else_block ? else_block->src_loc : then_block->src_loc);

    a.ComptimeIf.condition = cond_ast;
    a.ComptimeIf.true_branch = then_block;
    a.ComptimeIf.false_branch = else_block;
    a.src_loc = loc;

    auto *ast = ast_alloc(AstType_ComptimeIf);
    *ast = a;

    return ast;
}

// if / condition 已消费，接着 then / else 两臂
Ast *parse_if_tail(Parser *p, Token if_token, Ast *condition) {
    Ast *a = ast_alloc(AstType_IfExpr, if_token);

    a->IfExpr.condition = condition;

    expect(p, TokenType::KW_then);
    a->IfExpr.then_expr = parse_expr(p, 0);

    expect(p, TokenType::KW_else);
    a->IfExpr.else_expr = parse_expr(p, 0);

    a->src_loc = merge(a->token.src_loc, a->IfExpr.else_expr->src_loc);

    return a;
}

Ast *parse_for(Parser *p) {
    Ast *a = ast_alloc(AstType_ForStmt);
    a->token = expect(p, TokenType::KW_for);

    // 1. Infinite loop: for { ... }
    if (curr_token(p).type == TokenType::LeftCurlyBracket) {
        a->ForStmt.body = parse_block(p);
        a->src_loc = merge(a->token.src_loc, a->ForStmt.body->src_loc);
        return a;
    }

    // 2. Check for for-in pattern using peek: [*] Ident (: | , | in)
    bool is_for_in = false;
    bool is_ptr_iter = false;
    bool has_index = false;
    isize offset = 0;

    if (peek_token(p, offset).type == TokenType::Star) {
        is_ptr_iter = true;
        offset++;
    }

    auto t0 = peek_token(p, offset).type;
    if (t0 == TokenType::Ident) {
        auto t1 = peek_token(p, offset + 1).type;
        if (t1 == TokenType::Colon || t1 == TokenType::KW_in) {
            is_for_in = true;
        } else if (t1 == TokenType::Comma) {
            auto t2 = peek_token(p, offset + 2).type;
            if (t2 == TokenType::Ident) {
                has_index = true;
                auto t3 = peek_token(p, offset + 3).type;
                if (t3 == TokenType::Colon || t3 == TokenType::KW_in) {
                    is_for_in = true;
                }
            }
        }
    }

    if (is_for_in) {
        a->ForStmt.iter_by_ptr = is_ptr_iter;

        if (is_ptr_iter) {
            expect(p, TokenType::Star);
        }
        Token item_tok = expect(p, TokenType::Ident);

        Ast *var_decl = ast_alloc(AstType_VariableDecl, item_tok);
        var_decl->VariableDecl.var_names = make_array<GlobalStringIndex>(ast_allocator());
        var_decl->VariableDecl.var_names.push_back(item_tok.token_str);
        var_decl->VariableDecl.expr = nullptr;
        var_decl->VariableDecl.no_zero_init = false;

        if (curr_token(p).type == TokenType::Colon) {
            advance_token(p);
            var_decl->VariableDecl.type_ast = parse_type(p);
        }

        a->ForStmt.iter_var = var_decl;

        if (has_index) {
            expect(p, TokenType::Comma);
            Token idx_tok = expect(p, TokenType::Ident);
            Ast *idx_decl = ast_alloc(AstType_VariableDecl, idx_tok);
            idx_decl->VariableDecl.var_names = make_array<GlobalStringIndex>(ast_allocator());
            idx_decl->VariableDecl.var_names.push_back(idx_tok.token_str);
            idx_decl->VariableDecl.expr = nullptr;
            idx_decl->VariableDecl.no_zero_init = false;

            if (curr_token(p).type == TokenType::Colon) {
                advance_token(p);
                idx_decl->VariableDecl.type_ast = parse_type(p);
            }

            a->ForStmt.index_var = idx_decl;
        }

        expect(p, TokenType::KW_in);

        a->ForStmt.iterable = parse_expr(p, 0);
        if (curr_token(p).type == TokenType::DotDot) {
            advance_token(p);
            a->ForStmt.iterable_end = parse_expr(p, 0);
        }

        var_decl->src_loc = merge(
            item_tok.src_loc,
            a->ForStmt.iterable_end
                ? a->ForStmt.iterable_end->src_loc
                : a->ForStmt.iterable->src_loc
        );

    } else {
        a->ForStmt.condition = parse_expr(p, 0);
    }

    a->ForStmt.body = parse_block(p);
    a->src_loc = merge(a->token.src_loc, a->ForStmt.body->src_loc);
    return a;
}

Ast *parse_string_literal(Parser *p) {
    ASSERT(curr_token(p).type == TokenType::StringLiteral);

    Token str_token = expect(p, TokenType::StringLiteral);

    xpString raw_str_with_quotes = context()->global_strings.strings[str_token.token_str];
    const isize raw_str_length = xp_string_count(raw_str_with_quotes);
    ASSERT(raw_str_with_quotes[0] == '"' && raw_str_with_quotes[raw_str_length - 1] == '"');

    isize raw_str_count = raw_str_length - 2; // 去掉前后的引号
    char *iter = raw_str_with_quotes + 1;     // 跳过开头的引号

    xpString parsed_str = xp_make_string(ast_allocator(), ""); // 先创建一个空字符串,
                                                               // 后面逐个字符追加

    isize curr_index = 0;
    while (curr_index < raw_str_count) {
        if (iter[curr_index] == '\\') {
            // 处理转义字符

            curr_index += 1; // 跳过反斜杠

            if (curr_index >= raw_str_count) {
                context()->reporter.report(
                    ErrorLevel::Error,
                    str_token.src_loc,
                    "invalid escape sequence in string literal: unexpected end of string after backslash"
                );
                break;
            }

            switch (iter[curr_index]) {
                case 'n':
                    xp_string_append_char(&parsed_str, '\n');
                    curr_index += 1;
                    break;
                case 't':
                    xp_string_append_char(&parsed_str, '\t');
                    curr_index += 1;
                    break;
                case 'r':
                    xp_string_append_char(&parsed_str, '\r');
                    curr_index += 1;
                    break;
                case '\\':
                    xp_string_append_char(&parsed_str, '\\');
                    curr_index += 1;
                    break;
                case '"':
                    xp_string_append_char(&parsed_str, '"');
                    curr_index += 1;
                    break;
                case '\'':
                    xp_string_append_char(&parsed_str, '\'');
                    curr_index += 1;
                    break;
                case 'a':
                    xp_string_append_char(&parsed_str, '\a');
                    curr_index += 1;
                    break;
                case 'b':
                    xp_string_append_char(&parsed_str, '\b');
                    curr_index += 1;
                    break;
                case 'f':
                    xp_string_append_char(&parsed_str, '\f');
                    curr_index += 1;
                    break;
                case 'v':
                    xp_string_append_char(&parsed_str, '\v');
                    curr_index += 1;
                    break;

                case '0':
                case '1':
                case '2':
                case '3':
                case '4':
                case '5':
                case '6':
                case '7': {
                    // 八进制转义, 最多三位八进制数

                    u32 value = 0;
                    isize count = 0;

                    while (curr_index < raw_str_count && count < 3) {
                        char curr_char = iter[curr_index];

                        if (curr_char >= '0' && curr_char <= '7') {
                            value = value * 8 + (curr_char - '0');
                            curr_index += 1;
                            count += 1;
                        } else {
                            break;
                        }
                    }

                    xp_string_append_char(&parsed_str, cast(char) value);
                } break;

                case 'x': {
                    // 十进制
                    u32 value = 0;
                    bool has_digits = false;

                    curr_index += 1; // 跳过 'x'

                    while (curr_index < raw_str_count) {
                        char curr_char = iter[curr_index];
                        int digit = -1;

                        if (curr_char >= '0' && curr_char <= '9') {
                            digit = curr_char - '0';
                        } else if (curr_char >= 'a' && curr_char <= 'f') {
                            digit = curr_char - 'a' + 10;
                        } else if (curr_char >= 'A' && curr_char <= 'F') {
                            digit = curr_char - 'A' + 10;
                        } else {
                            break;
                        }

                        if (digit != -1) {
                            value = (value << 4) | digit;
                            has_digits = true;
                            curr_index += 1;
                        } else {
                            break;
                        }
                    }

                    if (!has_digits) {
                        context()->reporter.report(
                            ErrorLevel::Error,
                            str_token.src_loc,
                            "invalid escape sequence in string literal: \\x must be followed by at least one hexadecimal digit"
                        );
                    } else {
                        xp_string_append_char(&parsed_str, cast(char) value);
                    }
                } break;

                default:
                    context()->reporter.report(
                        ErrorLevel::Error,
                        SourceLocation(
                            *p->src_code, Span{str_token.src_loc.span.start + 1 + curr_index, 1}
                        ),
                        "invalid escape sequence in string literal: unrecognized escape character"
                    );
            }

        } else {
            // 非转义字符, 直接追加

            xp_string_append_char(&parsed_str, iter[curr_index]);
            curr_index += 1;
        }
    }

    if (curr_index == raw_str_count) {
        // 代表解析成功

        Ast *a = ast_alloc(AstType_StringLiteralExpr, str_token, str_token.src_loc);
        a->StringLiteralExpr.str = get_or_insert_global_string(parsed_str);
        return a;
    } else {
        // 代表解析失败, 已经报告了错误, 这里返回一个BadExpr占位符就行了
        UNREACHABLE();
    }

    return nullptr;
}

Ast *parse_expr_factor(Parser *p, bool allow_struct_init) {
    RecursionGuard depth_guard;
    if (depth_guard.exceeded) {
        Ast *bad = ast_alloc(AstType_BadExpr, curr_token(p));
        bad->src_loc = curr_token(p).src_loc;
        return bad;
    }

    Ast *a = nullptr;
    defer(ASSERT(a != nullptr));

    Token curr = curr_token(p);

    if (is_unary_op(curr.type)) {
        advance_token(p);
        a = parse_unary_expr_or_neg_num(p, curr);
    } else {
        switch (curr.type) {
            // 字面量
            case TokenType::Integer:
            case TokenType::Float:
            case TokenType::KW_true:
            case TokenType::KW_false:
                a = parse_constant(p);
                break;

            // 关键字常量
            case TokenType::KW_null: {
                a = ast_alloc(AstType_Constant);

                Value null_val = make_value(pointer_type(easy_type(Type_void)));
                null_val.is_null = true;

                a->Constant.value = null_val;

                a->token = expect(p, curr.type);
                a->src_loc = a->token.src_loc;

            } break;

            // (expr)
            // (params...) -> type
            // $(params...) -> type { ... }
            // $T
            case TokenType::LeftBracket:
            case TokenType::Dollar: {
                bool is_comptime_func = false;

                if (curr.type == TokenType::Dollar) {
                    expect(p, TokenType::Dollar);

                    auto curr_tk = curr_token(p);

                    // $(...) ... or $T
                    if (curr_tk.type == TokenType::LeftBracket) {
                        is_comptime_func = true;

                    } else if (curr_tk.type == TokenType::Ident) {
                        expect(p, TokenType::Ident);

                        a = ast_alloc(AstType_TypeVariableDeclInParam, curr_tk);
                        a->TypeVariableDeclInParam.name = curr_tk.token_str;
                        a->src_loc = merge(curr.src_loc, curr_tk.src_loc);

                        // TODO: 状态机不好
                        p->type_var_info.is_encountered = true;
                        p->type_var_info.type_var_ast = a;

                        break;
                    } else {
                        // @todo: 不太准
                        report_unexpected(p, "'(' after '$'");

                        a = ast_alloc(AstType_BadExpr, curr_tk);
                        break;
                    }
                }

                Token lb = expect(p, TokenType::LeftBracket);

                ParsedParams pre = parse_param_list(p);

                FunctionTail tail = {};
                bool has_arrow = parse_function_tail(p, &tail);

                if (!has_arrow) {
                    if (pre.params.count == 1 && !pre.must_be_c_fn && !pre.is_named) {
                        a = pre.params[0]; // (expr)
                    } else {
                        report_unexpected(p, "-> (function type) or single expression");
                        a = ast_alloc(AstType_BadExpr, pre.rb);
                        a->src_loc = pre.rb.src_loc;
                    }
                } else {
                    if (pre.must_be_c_fn && !tail.is_extern_c) {
                        context()->reporter.report_error(
                            merge(pre.rb.src_loc, tail.last_token.src_loc),
                            "functions with variable arguments must be declared as extern C"
                        );
                    }

                    if (tail.is_extern_c || tail.is_builtin
                        || curr_token(p).type == TokenType::LeftCurlyBracket) {
                        a = parse_function_decl(p, lb, pre, tail, is_comptime_func);
                    } else {
                        a = parse_function_type(p, lb, pre, tail);
                    }
                }
            } break;

            // 指针类型 / 数组类型 / 切片类型
            case TokenType::Star: {
                a = ast_alloc(AstType_PointerType, expect(p, TokenType::Star));
                Ast *pointed = parse_expr(p, 0, allow_struct_init);
                a->PointerType.pointed_type_ast = pointed;
                a->src_loc = merge(a->token.src_loc, pointed->src_loc);
            } break;

            case TokenType::LeftSquareBracket: {
                if (next_token(p).type == TokenType::RightSquareBracket) {
                    // Slice type
                    a = ast_alloc(AstType_SliceType, curr_token(p));
                    expect(p, TokenType::LeftSquareBracket);
                    expect(p, TokenType::RightSquareBracket);
                    Ast *elem = parse_expr(p, 0, false);
                    a->SliceType.element_type_ast = elem;
                    a->src_loc = merge(a->token.src_loc, elem->src_loc);
                } else {
                    // Array type
                    a = ast_alloc(AstType_ArrayType, expect(p, TokenType::LeftSquareBracket));
                    Ast *count = parse_expr(p, 0);
                    a->ArrayType.count_expr = count;
                    expect(p, TokenType::RightSquareBracket);
                    Ast *elem = parse_expr(p, 0, false);
                    a->ArrayType.element_type_ast = elem;
                    a->src_loc = merge(a->token.src_loc, elem->src_loc);
                }
            } break;

            case TokenType::Ident: {
                a = parse_ident(p);

            } break;

            case TokenType::KW_if: {
                Token if_token = curr_token(p);

                a = parse_if(p);
                if (a->type != AstType_IfExpr) {
                    context()->reporter.report_error(if_token.src_loc, "'if' 作表达式时缺 'then'");
                    a = ast_alloc(AstType_BadExpr, if_token);
                }
            } break;

            case TokenType::KW_cast:

                a = ast_alloc(AstType_Undefined);
                a->token = expect(p, TokenType::KW_cast);
                expect(p, TokenType::LeftBracket);

                a->type = AstType_CastExpr;

                a->CastExpr.target_type_ast = parse_type(p);

                expect(p, TokenType::RightBracket);
                a->CastExpr.expr = parse_expr(p, UNARY_OP_PRECEDENCE);

                a->src_loc = merge(a->token.src_loc, a->CastExpr.expr->src_loc);
                break;

            case TokenType::LeftCurlyBracket:
                // 数组字面量

                a = parse_array_init_expr(p);
                break;

            case TokenType::StringLiteral: {
                // 字符串字面量
                a = parse_string_literal(p);

            } break;

            case TokenType::KW_struct:
                a = parse_struct_decl(p);
                break;
            case TokenType::KW_enum:
                a = parse_enum_decl(p);
                break;
            case TokenType::KW_union:
                a = parse_union_decl(p);
                break;

            default:
                report_unexpected(p, "factor (literal, ident, (expr), etc.)");

                a = ast_alloc(AstType_BadExpr, curr_token(p));
                a->src_loc = curr_token(p).src_loc;

                advance_token(p);

                // ASSERT(0);
                break;
        }
    }

    return a;
}

// 一元表达式：负号紧邻数字字面量时合并为常量，保留带后缀类型的溢出检查（-128i8 合法）
Ast *parse_unary_expr_or_neg_num(Parser *p, Token op_token) {
    if (op_token.type == TokenType::Minus
        && (curr_token(p).type == TokenType::Integer || curr_token(p).type == TokenType::Float)) {
        return parse_constant(p, true);
    }

    Ast *a = ast_alloc(AstType_UnaryExpr, op_token);
    a->UnaryExpr.op = op_token.type;

    a->UnaryExpr.operand = parse_expr(p, UNARY_OP_PRECEDENCE);

    a->src_loc = merge(op_token.src_loc, a->UnaryExpr.operand->src_loc);
    return a;
}

isize precedence(TokenType op, bool is_unary_op = false) {
    isize prec = 13;

    switch (op) {
        case TokenType::Star:
        case TokenType::ForwardSlash:
        case TokenType::Percent:
            prec = 3;
            break;
        case TokenType::Add:
        case TokenType::Minus:
            prec = 4;
            break;
        case TokenType::GreaterThan:
        case TokenType::GreaterEqual:
        case TokenType::LessThan:
        case TokenType::LessEqual:
            prec = 6;
            break;
        case TokenType::ShiftLeft:
        case TokenType::ShiftRight:
            prec = 5;
            break;
        case TokenType::DoubleEqual:
        case TokenType::ExclamationEqual:
            prec = 7;
            break;
        case TokenType::And:
            prec = 8;
            break;
        case TokenType::Caret:
            prec = 9;
            break;
        case TokenType::Pipe:
            prec = 10;
            break;
        case TokenType::DoubleAnd:
            prec = 11;
            break;
        case TokenType::DoubleOr:
            prec = 12;
            break;
        default:
            ASSERT_MSG(0, "Unknown operator precedence for {}\n", token_strings[cast(i32) op]);
    }

    return 13 - prec;
}

Ast *parse_expr(Parser *p, isize min_prec, bool allow_struct_init) {
    RecursionGuard depth_guard;
    if (depth_guard.exceeded) {
        Ast *bad = ast_alloc(AstType_BadExpr, curr_token(p));
        bad->src_loc = curr_token(p).src_loc;
        return bad;
    }

    // 解析 .{...}
    auto parse_struct_init = [&](Ast *type_ident) -> Ast * {
        Token dot_token = curr_token(p);

        Ast *a = ast_alloc(AstType_StructInitExpr, dot_token);
        a->StructInitExpr.struct_type_ident = type_ident;
        a->StructInitExpr.field_inits = make_array<Ast *>(ast_allocator());
        a->StructInitExpr.field_names = make_array<GlobalStringIndex>(ast_allocator());

        expect(p, TokenType::Dot);
        expect(p, TokenType::LeftCurlyBracket);

        for (;;) {
            if (reach_end(p) || curr_token(p).type == TokenType::RightCurlyBracket) {
                break;
            }

            GlobalStringIndex field_name = GLOBAL_STRING_NONE;
            isize matched_count = 0;
            if (is_curr_token_type_list_such_as(
                    p, {TokenType::Ident, TokenType::Equal}, &matched_count
                )) {
                field_name = curr_token(p).token_str;
                advance_token(p, matched_count);
            }

            Ast *field_init_expr = parse_expr(p, 0);
            a->StructInitExpr.field_inits.push_back(field_init_expr);
            a->StructInitExpr.field_names.push_back(field_name);

            if (curr_token(p).type != TokenType::RightCurlyBracket) {
                expect(p, TokenType::Comma);
            }
        }

        Token rcb = expect(p, TokenType::RightCurlyBracket);
        a->src_loc =
            merge(type_ident != nullptr ? type_ident->src_loc : dot_token.src_loc, rcb.src_loc);

        return a;
    };

    Ast *left = nullptr;
    if (is_curr_token_type_list_such_as(p, {TokenType::Dot, TokenType::LeftCurlyBracket})) {
        left = parse_struct_init(nullptr);
    } else {
        left = parse_expr_factor(p, allow_struct_init);
    }

    Token curr;

    // TODO 检查
    for (;;) {
        curr = curr_token(p);
        if (curr.type == TokenType::LeftSquareBracket) {
            // 下标访问表达式

            expect(p, TokenType::LeftSquareBracket);
            Ast *index_expr = parse_expr(p, 0);
            Token rsb = expect(p, TokenType::RightSquareBracket);

            Ast *new_left = ast_alloc(AstType_IndexExpr, curr);
            new_left->IndexExpr.array_var_expr = left;
            new_left->IndexExpr.index_expr = index_expr;
            new_left->src_loc = merge(left->src_loc, rsb.src_loc);

            left = new_left;

        } else if (curr.type == TokenType::LeftBracket) {
            // 函数调用表达式

            Ast *a = ast_alloc(AstType_FunctionCallExpr, curr);
            a->FunctionCallExpr.func_ident = left;
            expect(p, TokenType::LeftBracket);

            a->FunctionCallExpr.args = make_array<Ast *>(ast_allocator());
            for (;;) {
                if (reach_end(p) || curr_token(p).type == TokenType::RightBracket) {
                    break;
                }

                Ast *arg = parse_expr(p, 0);
                a->FunctionCallExpr.args.push_back(arg);

                if (curr_token(p).type != TokenType::RightBracket) {
                    expect(p, TokenType::Comma);
                }
            }
            Token rb = expect(p, TokenType::RightBracket);

            a->src_loc = merge(left->src_loc, rb.src_loc);

            left = a;
        } else if (curr.type == TokenType::Dot) {
            // 成员访问表达式 or  结构体初始化表达式

            Token next = next_token(p);

            if (next.type == TokenType::LeftCurlyBracket) {
                // 类型位置遇到 .{...}：属于外层（如 []T.{...}），不归元素类型
                if (!allow_struct_init) {
                    break;
                }

                // 结构体初始化表达式, 形如 Point.{1, 2} / Point.{x = 1}
                left = parse_struct_init(left);
            } else {
                // 成员访问表达式, 形如 a.b

                Ast *new_left = ast_alloc(AstType_FieldAccess, expect(p, TokenType::Dot));
                new_left->FieldAccess.parent = left;
                Token field_name_token = expect(p, TokenType::Ident);
                new_left->FieldAccess.field_name = field_name_token.token_str;

                new_left->src_loc = merge(left->src_loc, field_name_token.src_loc);

                left = new_left;
            }

        } else {
            break;
        }
    }

    for (;;) {
        curr = curr_token(p);

        if (is_binary_op(curr.type) && precedence(curr.type) > min_prec) {
            advance_token(p);
            Ast *right = parse_expr(p, precedence(curr.type));
            Ast *new_left = ast_alloc(AstType_BinaryExpr, curr);

            new_left->BinaryExpr.op = curr.type;
            new_left->BinaryExpr.left = left;
            new_left->BinaryExpr.right = right;
            new_left->src_loc = merge(left->src_loc, right->src_loc);

            left = new_left;

            left->token = curr;
        } else {
            break;
        }
    }

    return left;
}

Ast *parse_constant(Parser *p, bool negative) {
    Ast *a = ast_alloc(AstType_Constant);
    a->token = curr_token(p);

    Token curr = curr_token(p);

    if (curr.type == TokenType::Integer) {
        std::string num = static_cast<const char *>(get_global_string(curr.number_info.number_str));
        if (negative) {
            num.insert(0, "-");
        }
        parse_integer(num.c_str(), curr.number_info.type_kind_of_number, a);
        expect(p, TokenType::Integer);
    }

    if (curr.type == TokenType::Float) {
        std::string num = static_cast<const char *>(get_global_string(curr.number_info.number_str));
        if (negative) {
            num.insert(0, "-");
        }
        parse_float(num.c_str(), curr.number_info.type_kind_of_number, a);
        expect(p, TokenType::Float);
    }

    if (curr.type == TokenType::KW_true || curr.type == TokenType::KW_false) {
        a->type = AstType_Constant;

        Value value = make_value();
        value.bool_val(curr.type == TokenType::KW_true);
        value.set_type(easy_type(Type_bool));
        a->Constant.value = value;

        expect(p, curr.type);
    }

    a->src_loc = curr.src_loc;

    return a;
}

#include <errno.h>
#include <inttypes.h>

void parse_integer(const char *str, TypeKind type_kind, Ast *a) {
    ASSERT(str != nullptr && a != nullptr);

    bool has_minus = false;
    if (str[0] == '-') {
        has_minus = true;
        str++;
    }

    // 解析
    char *end = nullptr;
    errno = 0;
    i128 val = 0;
    if (str[0] == '0' && str[1] == 'b') {
        // C 的 strtoumax(base 0) 不认 0b 二进制前缀，手动 base 2
        val = strtoumax(str + 2, &end, 2);
    } else {
        val = strtoumax(str, &end, 0);
    }

    // 检查解析完成
    if (end == str) {
        UNREACHABLE();
    }

    // 检查溢出(字面量)
    if (errno == ERANGE) {
        context()->reporter.report(
            ErrorLevel::Error, a->token.src_loc, "integer literal '{}' is too large", str
        );
    }

    if (has_minus) {
        val = -val;
    }

    // TODO: 统一
    // 检查溢出(类型)
    if (type_kind != Type_Undefined) {
        if (check_integer_overflow(val, easy_type(type_kind))) {
            context()->reporter.report(
                ErrorLevel::Error,
                a->token.src_loc,
                "integer literal '{}' can't fit in type '{}'",
                str,
                get_global_string(get_type_kind_str(type_kind))
            );
        }
    }

    a->type = AstType_Constant;

    Value value = make_value();
    value.integer_val(val);
    if (type_kind != Type_Undefined) {
        value.set_type(easy_type(type_kind));
    } else {
        value.set_type(easy_type(Type_untyped_int));
    }
    a->Constant.value = value;
}

void parse_float(const char *str, TypeKind type_kind, Ast *a) {
    ASSERT(str != nullptr && a != nullptr);

    // 解析
    char *end;
    errno = 0;
    double val = strtod(str, &end);

    // 检查解析完成
    if (end == str) {
        UNREACHABLE();
    }

    // 检查溢出(字面量)
    if (errno == ERANGE) {
        if (val == HUGE_VAL) {
            context()->reporter.report(
                ErrorLevel::Error, a->token.src_loc, "float literal '{}' is too large", str
            );
        } else if (val == -HUGE_VAL) {
            context()->reporter.report(
                ErrorLevel::Error, a->token.src_loc, "float literal '{}' is too small", str
            );
        }

        // underflow (如1e-400) -> 返回0.0, 不算溢出
    }

    // 拒绝 NaN 和 Inf
    if (!isfinite(val)) {
        context()->reporter.report(
            ErrorLevel::Error, a->token.src_loc, "float literal '{}' is not a finite number", str
        );
    }

    // TODO: 统一
    // 检查溢出(类型)
    if (type_kind != Type_Undefined) {
        if (check_float_overflow(val, easy_type(type_kind))) {
            context()->reporter.report(
                ErrorLevel::Error,
                a->token.src_loc,
                "float literal '{}' can't fit in type '{}'",
                str,
                get_global_string(get_type_kind_str(type_kind))
            );
        }
    }

    a->type = AstType_Constant;

    Value value = make_value();
    value.set_type(
        type_kind != Type_Undefined ? easy_type(type_kind) : easy_type(Type_untyped_float)
    );
    value.float_val(val);

    a->Constant.value = value;

    return;
}

Ast *parse_array_init_expr(Parser *p) {
    Ast *a = ast_alloc(AstType_ArrayInitExpr);
    a->ArrayInitExpr.elements = make_array<Ast *>(ast_allocator());

    a->token = expect(p, TokenType::LeftCurlyBracket);
    for (;;) {
        if (reach_end(p) || curr_token(p).type == TokenType::RightCurlyBracket) {
            break;
        }

        Ast *element_expr = parse_expr(p, 0);

        a->ArrayInitExpr.elements.push_back(element_expr);

        if (curr_token(p).type != TokenType::RightCurlyBracket) {
            expect(p, TokenType::Comma);
        }
    }

    Token rsb = expect(p, TokenType::RightCurlyBracket);

    a->src_loc = merge(a->token.src_loc, rsb.src_loc);

    return a;
}

Ast *parse_ident(Parser *p) {
    Ast *a = ast_alloc(AstType_Ident, expect(p, TokenType::Ident));
    a->Ident.name = a->token.token_str;
    a->src_loc = a->token.src_loc;
    return a;
}

Ast *parse_single_ident_or_field_access_with_pure_ident(Parser *p) {
    Ast *a = nullptr;

    a = parse_ident(p);

    while (curr_token(p).type == TokenType::Dot) {
        Token dot_t = expect(p, TokenType::Dot);

        auto field_token = expect2(p, TokenType::Ident);
        if (!field_token.second) {
            break;
        }

        Ast *new_a = ast_alloc(AstType_FieldAccess, dot_t);
        new_a->FieldAccess.parent = a;
        new_a->src_loc = merge(a->src_loc, field_token.first.src_loc);
        new_a->FieldAccess.field_name = field_token.first.token_str;
        a = new_a;
    }

    return a;
}

//  Utils
bool reach_end(Parser *p) {
    return p->tokens[p->curr_token_index].type == TokenType::EndOfTokens
        && p->curr_token_index >= p->tokens.count - 1;
}

Token curr_token(Parser *p) {
    return p->tokens[p->curr_token_index];
}

Token next_token(Parser *p) {
    ASSERT_MSG(p->curr_token_index < p->tokens.count - 1, "No next token, reached end of tokens\n");

    return p->tokens[p->curr_token_index + 1];
}

bool is_curr_token_type_list_such_as(
    Parser *p, std::initializer_list<TokenType> token_type_list, isize *matched_count
) {
    ASSERT(token_type_list.size() > 0);

    FOR(token_type_list) {
        if (it != peek_token(p, it_index).type) {
            if (matched_count != nullptr) {
                *matched_count = it_index;
            }
            return false;
        }
    }

    if (matched_count != nullptr) {
        *matched_count = cast(isize) token_type_list.size();
    }
    return true;
}

Token peek_token(Parser *p, isize offset) {
    if (p->curr_token_index + offset >= p->tokens.count) {
        return p->tokens[p->tokens.count - 1]; // EndOfTokens
    }

    return p->tokens[p->curr_token_index + offset];
}

void advance_token(Parser *p) {
    if (!reach_end(p)) {
        p->curr_token_index += 1;
    }
    return;
}

void advance_token(Parser *p, isize count) {
    FOR_0_TO(count) {
        advance_token(p);
    }
}

void report_unexpected(Parser *p, const char *expected_string) {
    report_unexpected(p, curr_token(p), expected_string);
}

void report_unexpected(Parser *p, Token token, const char *expected_string) {
    if (token.type == TokenType::EndOfTokens) {
        context()->reporter.report(
            ErrorLevel::Error,
            token.src_loc,
            "unexpected end of tokens, expected {}",
            expected_string
        );
    } else {
        context()->reporter.report(
            ErrorLevel::Error,
            token.src_loc,
            "unexpected token '{}', expected {}",
            get_global_string(token.token_str),
            expected_string
        );
    }
}

void report_unexpected(Parser *p, TokenType expected) {
    report_unexpected(p, curr_token(p), expected);
}

void report_unexpected(Parser *p, Token token, TokenType expected) {
    report_unexpected(p, token, token_strings[cast(i32) expected]);
}

Token expect(Parser *p, TokenType type) {
    Token curr = curr_token(p);

    if (curr.type != type) {
        report_unexpected(p, type);
    }
    // 无论如何都要前进, 否则错误恢复会陷入死循环
    advance_token(p);

    // 返回被期待的 token
    return curr;
}

xpPair<Token, bool> expect2(Parser *p, TokenType type) {
    Token curr = curr_token(p);

    // 无论如何都要前进, 否则错误恢复会陷入死循环
    advance_token(p);

    if (curr.type != type) {
        report_unexpected(p, curr, type);
        return xp_make_pair(curr, false);
    } else {
        return xp_make_pair(curr, true);
    }
}

Token expect_assert(Parser *p, TokenType type) {
    Token expected = expect(p, type);
    ASSERT_MSG(
        expected.type == type,
        "Expected token type {}, but got {}",
        token_strings[cast(i32) type],
        token_strings[cast(i32) expected.type]
    );
    return expected;
}

void advance_to_next_top_level(Parser *p) {
    for (;;) {
        if (reach_end(p)) {
            break;
        }

        Token curr = curr_token(p);

        // toplevel开头肯定得是Ident
        if (curr.type == TokenType::Ident) {
            Token next_1 = peek_token(p, 1);
            Token next_2 = peek_token(p, 2);

            // Ident后面接着 "::", 才可能是函数声明或者结构体声明
            if (next_1.type == TokenType::DoubleColon) {
                // 如果接着是 "(" 或者 "struct" 就说明是函数声明或者结构体声明, 否则就继续往下找
                // if(next_2.type == TokenType::LeftBracket || next_2.type == TokenType::KW_struct)
                // {
                break;
            }
        }

        // 或import
        if (curr.type == TokenType::KW_import) {
            break;
        }

        advance_token(p);
    }
}

void advance_to_next_stmt(Parser *p) {
    for (;;) {
        if (reach_end(p)) {
            break;
        }

        Token curr = curr_token(p);

        // 语句结尾肯定是分号或者右大括号
        if (curr.type == TokenType::Semicolon || curr.type == TokenType::RightCurlyBracket) {
            advance_token(p);
            break;
        }

        advance_token(p);
    }
}
