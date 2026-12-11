#include "internal/llvm_global.hpp"

#include "internal/llvm_basic_block_mapper.hpp"
#include "internal/llvm_generator.hpp"
#include "internal/llvm_emit_ops.hpp"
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

void LLVMGenerator::gen_ir_block_in_func_block(
    CIRInstructionRef blk_ref_inst, LLVMBasicBlockMapper& parent_blk, bool connect_to_parent
) {
    // blk_ref_inst：引用子块的 BlockRef 指令；或 CondBr 分支块入口 {blk, INVALID_INST_INDEX}
    CIRBlockRef blk_ref = blk_ref_inst.block_ref;
    if (blk_ref_inst.inst_index >= 0) {
        const auto& ref_inst = get_cir_package(pkg)->inst(blk_ref_inst);
        if (ref_inst.op == CIROperator::BlockRef) {
            blk_ref = ref_inst.info<CIROperator::BlockRef>().block_ref;
        }
    }

    auto& block_info = get_cir_package(pkg)->block(blk_ref);
    bool is_loop = block_info.is_loop;

    auto& blk_mapper = get_or_create_mapper(blk_ref, curr_func_state.curr_function);

    LLVMBasicBlockRef parent_bb = nullptr;
    if (connect_to_parent || is_loop) {
        parent_bb = parent_blk.last_frag_blk();
    }

    auto first_bb = blk_mapper.add_frag_blk(is_loop ? "loop" : "block");

    if (parent_bb != nullptr)
        emit_br_when_no_br(unit.builder, parent_bb, first_bb);

    for (auto ref : block_info) {
        gen_ir_inst(ref, blk_mapper);
    }

    if (is_loop) {
        gen_ir_loop(blk_mapper, parent_blk);
        return;
    }

    // 带值 break 汇合：所有带值 break 都把值 store 进本块的入口槽，出口统一 load。
    // 这里不手工建 φ；需要 SSA 时由 mem2reg 提升并自动插入 φ。
    // - 函数返回的带值 break 由 info_for_backend.is_return_break 标记，在 Break
    // 分支里单独生成为 ret，不会写槽；
    // - comptime 值块（const 初始化/类型表达式等）不生成 LLVM IR，也不会有槽；
    // - 该分支还负责把块结果值 save 到 blk_ref_inst：漏掉的话后续读块值的指令
    // 会在 get_llvm_val_of_inst 里走到 UNREACHABLE()。
    // last_bb 是死代码；没有终结指令时补 unreachable，避免掉进 exit 读到空槽。
    if (blk_mapper.result_slot != nullptr) {
        LLVMBasicBlockRef last_bb = blk_mapper.last_frag_blk();
        if (!LLVMGetBasicBlockTerminator(last_bb)) {
            emit_unreachable(unit.builder, last_bb);
        }
        LLVMValueRef blk_val = emit_load(
            unit.builder,
            blk_mapper.exit_blk(),
            blk_mapper.result_type,
            blk_mapper.result_slot,
            "break_val"
        );
        save_llvm_val_of_inst(blk_ref_inst, blk_val);
    }

    emit_br_when_no_br(unit.builder, blk_mapper.last_frag_blk(), blk_mapper.exit_blk());

    if (connect_to_parent) {
        auto merge_bb = parent_blk.add_frag_blk("block.merge");
        emit_br_when_no_br(unit.builder, blk_mapper.exit_blk(), merge_bb);
    }
}

// 循环收尾接线：回边到循环头 + exit_blk（break/条件假出口）→ 父.merge 一步到位
void LLVMGenerator::gen_ir_loop(
    LLVMBasicBlockMapper& blk_mapper, LLVMBasicBlockMapper& parent_mapper
) {
    emit_br_when_no_br(unit.builder, blk_mapper.last_frag_blk(), blk_mapper.first_frag_blk());

    // exit_blk（break 目标）→ 父.merge
    auto loop_merge = parent_mapper.add_frag_blk("loop.merge");
    emit_br_when_no_br(unit.builder, blk_mapper.exit_blk(), loop_merge);
}
