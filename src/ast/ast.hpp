#pragma once

#include <memory>

#include "xoaop.h"
#include "tokenizer.hpp"
#include "array.hpp"

#include "type.hpp"

#include "symbol.hpp"
#include "symbol_info_ref.hpp"

#include "value.hpp"

struct Ast {
    SourceLocation src_loc;
};

struct AstDecl;
struct AstExpr;
struct AstStmt;

xpAllocator ast_allocator();

template <typename T> T *ast_alloc(const SourceLocation& src_loc) {
    auto *node = xp_alloc<T>(ast_allocator());
    xp_zero(node, sizeof(T));
    std::construct_at(node);
    node->src_loc = src_loc;
    return node;
}

bool is_binary_op(TokenType type);
bool is_unary_op(TokenType type);
bool is_add_sub_operator(TokenType t);
bool is_equal_compare_operator(TokenType t);
bool is_compare_operator(TokenType t);
bool is_operator_for_bool(TokenType t);
bool is_logic_operator(TokenType t);
bool is_bitwise_operator(TokenType t);
bool is_return_bool_operator(TokenType t);

void print_ast(Array<AstStmt *> a_arr);
