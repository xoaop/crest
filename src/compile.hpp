#pragma once

#include "analyser.hpp"

// 将 builtin 源文件与主源文件纳入同一个全局编译单元，完成解析/分析/CIR/编译期求值
bool compile_program(const char *main_path);
