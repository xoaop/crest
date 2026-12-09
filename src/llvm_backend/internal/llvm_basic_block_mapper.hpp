#pragma once

#include "xoaop.h"
#include "array.hpp"
#include "llvm_global.hpp"

struct LLVMBasicBlockMapper {
    LLVMBasicBlockMapper() = default;
    LLVMBasicBlockMapper(
        xpAllocator allocator, LLVMValueRef curr_func, bool create_exit_block = true
    );

    LLVMBasicBlockRef add_frag_blk(const char *name);
    LLVMBasicBlockRef first_frag_blk();
    LLVMBasicBlockRef last_frag_blk();
    LLVMBasicBlockRef exit_blk();
    void create_exit();
    LLVMBasicBlockRef frag_at(isize i);
    isize frag_count();

    LLVMValueRef owner_func; // 该 mapper 所属的 LLVM 函数

    // 带值 break 的结果槽：所有带值 break 写同一个入口块槽，出口统一 load。
    LLVMValueRef result_slot = nullptr;
    LLVMTypeRef result_type = nullptr;

private:
    Array<LLVMBasicBlockRef> fragments;
    LLVMBasicBlockRef exit_block = nullptr;
};
