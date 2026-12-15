#pragma once

#include "xoaop.h"
#include "array.hpp"
#include "global_string.hpp"

typedef isize BytePos;

struct SourceCode {
    GlobalStringIndex file_path;
    xpString code_string;
    Array<BytePos> line_start_indices;
    isize line_offset; // 代码片段在原文件中的起始行偏移（0-indexed），正常文件为0
};

SourceCode make_source_code(
    GlobalStringIndex file_path, xpString code_string, Array<BytePos> line_start_indices
);
SourceCode make_source_code(
    GlobalStringIndex file_path, xpString code_string, xpAllocator allocator
);

xpPair<BytePos, BytePos> cal_line_column_idx(Array<BytePos> line_start_indices, BytePos byte_pos);
xpPair<BytePos, BytePos> cal_line_column_index_of_byte_pos(SourceCode src_code, BytePos byte_pos);

xpString get_line_str_of_pos(SourceCode code, BytePos pos, xpAllocator allocator);

bool is_same_src_code(const SourceCode *a, const SourceCode *b);
