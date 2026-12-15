#pragma once

#include <optional>

#include "type.hpp"

bool check_explicit_type_cast(TypeRef casted_expr_type, TypeRef target_type);
bool check_implicit_type_cast(TypeRef casted_expr_type, TypeRef target_type);

// extern_C 签名约束（数组形参/返回值）：返回 true 表示合法；否则把原因写入 err_msg
bool check_extern_c_func(
    xpAllocator allocator, const Array<TypeRef>& param_types, TypeRef return_type, xpString& err_msg
);

std::optional<xpString> check_var_type(
    xpAllocator allocator, const Value& val, bool is_param = false
);
std::optional<xpString> check_const_type(xpAllocator allocator, TypeRef type);

bool check_untyped_int_to_type(i128 value, TypeRef target_type);
bool check_untyped_float_to_type(double value, TypeRef target_type);
bool check_untyped_to_type(Value& val, TypeRef target_type);

TypeRef get_compliable_integer_type(i128 value);
TypeRef get_compliable_float_type(double value);
TypeRef get_compliable_const_type(Value& val);

bool check_integer_overflow(i128 val, TypeRef type);
bool check_float_overflow(double val, TypeRef type);
bool is_val_overflow(const Value& val);

std::optional<TypeRef> default_certain_type_for_untyped_type_opt(TypeRef untyped_type);
TypeRef default_certain_type_for_untyped_type(TypeRef untyped_type);

bool determine_type(
    xpAllocator allocator,
    TypeRef determined_type,
    const std::optional<Value>& determined_val,
    std::optional<TypeRef> expected_type,
    TypeRef& out_type,
    std::optional<TypeRef>& out_implicit_to,
    std::optional<Value>& out_new_value,
    TypeRef& out_elem_retype,
    xpString& out_error
);
