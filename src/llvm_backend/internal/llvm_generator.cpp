#include "internal/llvm_global.hpp"

#include "internal/llvm_basic_block_mapper.hpp"
#include "internal/llvm_generator.hpp"
#include "internal/llvm_abi.hpp"

#include "llvm_generate_ir.hpp"

#include "context.hpp"

#include "path.hpp"
#include "utf8.hpp"

#include "print.hpp"
#include "error_msg.hpp"

#include "scope.hpp"

#include "lcir.hpp"
#include "llvm-c/Core.h"

LLVMBasicBlockMapper *LLVMGenerator::mapper(CIRBlockRef blk) {
    auto arr = xp_hash_map_get(block_to_bbs, blk);
    if (!arr || arr->count == 0) {
        return nullptr;
    }
    // 返回最新添加的 mapper（对应当前 LLVM 函数）
    return &arr->back();
}

LLVMBasicBlockMapper& LLVMGenerator::get_or_create_mapper(CIRBlockRef blk, bool create_exit) {
    auto *m = mapper(blk);

    // mapper() 返回最新 mapper；若属于当前函数则复用，否则在末尾追加一份新的
    if (m && m->owner_func == curr_state.curr_function) {
        return *m;
    }

    LLVMBasicBlockMapper new_mapper(stage_allocator(), curr_state.curr_function, create_exit);
    auto *arr = xp_hash_map_get(block_to_bbs, blk);
    if (!arr) {
        auto new_arr = make_array<LLVMBasicBlockMapper>(permanent_allocator());
        new_arr.push_back(new_mapper);
        xp_hash_map_insert(&block_to_bbs, blk, new_arr);
        return xp_hash_map_get(block_to_bbs, blk)->back();
    }
    arr->push_back(new_mapper);
    return arr->back();
}

LLVMBasicBlockRef LLVMGenerator::curr_bb() {
    return mapper(curr_blk)->last_frag_blk();
}

void LLVMGenerator::Set_Curr_Inst_Pos_At_End_Of_Basic_Block(LLVMBasicBlockRef blk) {
    LLVMPositionBuilderAtEnd(unit.builder, blk);
}

void LLVMGenerator::Set_Curr_Inst_Pos_Before(LLVMValueRef inst) {
    // 插到某条指令前（insert_alloca 用）
    LLVMPositionBuilderBefore(unit.builder, inst);
}

LLVMValueRef LLVMGenerator::insert_alloca_before_last_inst_which_is_br(
    LLVMBasicBlockRef target_block, const char *var_name, LLVMTypeRef type, unsigned align
) {
    LLVMBasicBlockRef curr_block = curr_bb();

    Set_Curr_Inst_Pos_At_End_Of_Basic_Block(target_block);

    // 如果有末尾指令且还是分支指令，就把 builder 定位到它前面，保证新 alloca 在分支指令前面
    LLVMValueRef last_instr = LLVMGetLastInstruction(target_block);
    if (last_instr && LLVMIsABranchInst(last_instr)) {
        Set_Curr_Inst_Pos_Before(last_instr);
    }

    DEBUG_TRACE("BuildAlloca: var={}, type_kind={}", var_name, (int)LLVMGetTypeKind(type));
    ASSERT(type != nullptr);
    LLVMValueRef alloca = LLVMBuildAlloca(unit.builder, type, var_name);
    LLVMSetAlignment(
        alloca,
        align != 0 ? align
                   : static_cast<unsigned>(LLVMABIAlignmentOfType(g_llvm_session.target_data, type))
    );
    DEBUG_TRACE("BuildAlloca OK");

    Set_Curr_Inst_Pos_At_End_Of_Basic_Block(curr_block);

    return alloca;
}

void LLVMGenerator::llvm_build_br_when_no_br(LLVMBasicBlockRef from, LLVMBasicBlockRef to) {
    Set_Curr_Inst_Pos_At_End_Of_Basic_Block(from);
    if (!LLVMGetBasicBlockTerminator(from)) {
        LLVMBuildBr(unit.builder, to);
    } else {
        DEBUG_TRACE("llvm_build_br_when_no_br: from block already has terminator, skip build br");
    }
    Set_Curr_Inst_Pos_At_End_Of_Basic_Block(curr_bb());
}
