#pragma once

#include "analyser.hpp"

// 将 builtin 源文件与主源文件纳入同一个全局编译单元，完成解析/分析/CIR/编译期求值
bool compile_program(const char *main_path);

struct Interpreter;

// 按需分析一个符号：解析声明 → 建 CIR → 压单指令帧跑完。true=可读结果，false=循环依赖
bool analyze_symbol(Interpreter& interp, SymbolInfoRef sym_ref);
