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

void LLVMGenerator::gen_func_body_walk(CIRInstResultRef key, LLVMValueRef llvm_func) {
    const auto& func_inst = key.inst_ref.pkg->inst(key.inst_ref);
    auto& fd = func_inst.info<CIROperator::FunctionDecl>();

    add_local_val(&syms, fd.symbol, llvm_func);

    curr_state.curr_function = llvm_func;
    save_llvm_val_of_inst(key.inst_ref, llvm_func);
    CIRBlockRef body_blk_ref = fd.body_inst.block_ref; // body_inst 是裸块句柄 {blk,-1}，直取块号
    auto& body_mapper = get_or_create_mapper(body_blk_ref, false);
    LLVMBasicBlockRef entry = body_mapper.add_frag_blk("entry");
    body_mapper.create_exit();
    Set_Curr_Inst_Pos_At_End_Of_Basic_Block(entry);

    curr_state = {llvm_func, entry};
    curr_func_info = fd;

    // extern_C 定义：签名在 IR 里是 C ABI 形状，入口参数与出口返回需要同一份 plan
    curr_c_abi_def.reset();
    if (fd.is_extern_c) {
        TypeRef sig =
            key.inst_ref.pkg->result_of(key.inst_ref, key.result_instance).actual_val().type;

        curr_c_abi_def = make_c_abi_plan(sig, current_abi(context()->target.os));
    }

    curr_blk = body_blk_ref;
    gen_ir_block_in_func_block(fd.body_inst, true);

    {
        auto *mapper_ptr = mapper(body_blk_ref);
        LLVMBasicBlockRef merge_bb = mapper_ptr->last_frag_blk();
        Set_Curr_Inst_Pos_At_End_Of_Basic_Block(merge_bb);
        if (!LLVMGetBasicBlockTerminator(merge_bb)) {
            LLVMBuildUnreachable(unit.builder);
        }
    }
}
