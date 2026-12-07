#pragma once

#include "xoaop.h"
#include "array.hpp"

#include "ast.hpp"
#include "scope.hpp"
#include "symbol_info_ref.hpp"


struct Package;
struct AstFile;



void resolve_package(PackageRef pkg);


// 注册基础类型符号
void init_global_symbols();

// 按需解析一条符号的声明（解释器遇到尚未解析的 const 时回调）
void resolve_symbol_decl(SymbolInfoRef symbol);
