#include "internal/llvm_emit_ops.hpp"

#include "internal/llvm_global.hpp"

#include "print.hpp"

static void position(LLVMBuilderRef b, LLVMBasicBlockRef bb) {
    ASSERT(b != nullptr && "emit: builder is null");
    ASSERT(bb != nullptr && "emit: basic block is null");
    ASSERT(LLVMGetBasicBlockTerminator(bb) == nullptr && "emit: block already has a terminator");
    LLVMPositionBuilderAtEnd(b, bb);
}

LLVMValueRef emit_load(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMTypeRef type, LLVMValueRef ptr, const char *name
) {
    position(b, bb);
    return LLVMBuildLoad2(b, type, ptr, name);
}

LLVMValueRef emit_store(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef val, LLVMValueRef ptr
) {
    position(b, bb);
    return LLVMBuildStore(b, val, ptr);
}

void emit_zero_alloca(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef slot) {
    position(b, bb);
    const auto bytes = LLVMABISizeOfType(g_llvm_session.target_data, LLVMGetAllocatedType(slot));
    auto zero = LLVMConstInt(LLVMInt8TypeInContext(g_llvm_session.ctx), 0, false);
    auto size = LLVMConstInt(LLVMInt64TypeInContext(g_llvm_session.ctx), bytes, false);
    LLVMBuildMemSet(b, slot, zero, size, LLVMGetAlignment(slot));
}

LLVMValueRef emit_gep(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    LLVMValueRef *indices,
    unsigned n,
    const char *name
) {
    position(b, bb);
    return LLVMBuildGEP2(b, type, ptr, indices, n, name);
}

LLVMValueRef emit_inbounds_gep(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    LLVMValueRef *indices,
    unsigned n,
    const char *name
) {
    position(b, bb);
    return LLVMBuildInBoundsGEP2(b, type, ptr, indices, n, name);
}

LLVMValueRef emit_struct_gep(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    unsigned idx,
    const char *name
) {
    position(b, bb);
    return LLVMBuildStructGEP2(b, type, ptr, idx, name);
}

LLVMValueRef emit_insert_value(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMValueRef agg,
    LLVMValueRef val,
    unsigned idx,
    const char *name
) {
    position(b, bb);
    return LLVMBuildInsertValue(b, agg, val, idx, name);
}

LLVMValueRef emit_extract_value(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef agg, unsigned idx, const char *name
) {
    position(b, bb);
    return LLVMBuildExtractValue(b, agg, idx, name);
}

LLVMValueRef emit_binop(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMOpcode op,
    LLVMValueRef l,
    LLVMValueRef r,
    const char *name
) {
    position(b, bb);
    return LLVMBuildBinOp(b, op, l, r, name);
}

LLVMValueRef emit_neg(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef v, const char *name) {
    position(b, bb);
    return LLVMBuildNeg(b, v, name);
}

LLVMValueRef emit_fneg(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef v, const char *name) {
    position(b, bb);
    return LLVMBuildFNeg(b, v, name);
}

LLVMValueRef emit_not(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef v, const char *name) {
    position(b, bb);
    return LLVMBuildNot(b, v, name);
}

LLVMValueRef emit_cast(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMOpcode op,
    LLVMValueRef v,
    LLVMTypeRef to,
    const char *name
) {
    position(b, bb);
    return LLVMBuildCast(b, op, v, to, name);
}

LLVMValueRef emit_icmp(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMIntPredicate pred,
    LLVMValueRef l,
    LLVMValueRef r,
    const char *name
) {
    position(b, bb);
    return LLVMBuildICmp(b, pred, l, r, name);
}

LLVMValueRef emit_fcmp(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMRealPredicate pred,
    LLVMValueRef l,
    LLVMValueRef r,
    const char *name
) {
    position(b, bb);
    return LLVMBuildFCmp(b, pred, l, r, name);
}

LLVMValueRef emit_call(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef fn_type,
    LLVMValueRef callee,
    LLVMValueRef *args,
    unsigned n,
    const char *name
) {
    ASSERT_MSG(args != nullptr || n == 0, "emit_call: null args with non-zero count");
    position(b, bb);
    return LLVMBuildCall2(b, fn_type, callee, args, n, name);
}

LLVMValueRef emit_br(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMBasicBlockRef target) {
    position(b, bb);
    return LLVMBuildBr(b, target);
}

LLVMValueRef emit_cond_br(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMValueRef cond,
    LLVMBasicBlockRef true_bb,
    LLVMBasicBlockRef false_bb
) {
    position(b, bb);
    return LLVMBuildCondBr(b, cond, true_bb, false_bb);
}

LLVMValueRef emit_ret(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef val) {
    position(b, bb);
    return LLVMBuildRet(b, val);
}

LLVMValueRef emit_ret_void(LLVMBuilderRef b, LLVMBasicBlockRef bb) {
    position(b, bb);
    return LLVMBuildRetVoid(b);
}

LLVMValueRef emit_unreachable(LLVMBuilderRef b, LLVMBasicBlockRef bb) {
    position(b, bb);
    return LLVMBuildUnreachable(b);
}

void emit_any_comdat(LLVMModuleRef module, LLVMValueRef fn) {
    size_t name_len = 0;
    LLVMComdatRef comdat = LLVMGetOrInsertComdat(module, LLVMGetValueName2(fn, &name_len));
    LLVMSetComdatSelectionKind(comdat, LLVMAnyComdatSelectionKind);
    LLVMSetComdat(fn, comdat);
}

LLVMValueRef emit_const_cast(
    LLVMBuilderRef b, LLVMOpcode op, LLVMValueRef v, LLVMTypeRef to, const char *name
) {
    ASSERT(LLVMIsConstant(v) && "emit_const_cast: operand must be a constant");
    return LLVMBuildCast(b, op, v, to, name);
}

LLVMValueRef emit_const_icmp(
    LLVMBuilderRef b, LLVMIntPredicate pred, LLVMValueRef l, LLVMValueRef r, const char *name
) {
    ASSERT(LLVMIsConstant(l) && LLVMIsConstant(r) && "emit_const_icmp: operands must be constants");
    return LLVMBuildICmp(b, pred, l, r, name);
}

LLVMValueRef emit_alloca_before_last_inst_which_is_br(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, const char *var_name, LLVMTypeRef type, unsigned align
) {
    ASSERT(b != nullptr && "emit_alloca: builder is null");
    ASSERT(bb != nullptr && "emit_alloca: target block is null");
    LLVMPositionBuilderAtEnd(b, bb);

    LLVMValueRef last_instr = LLVMGetLastInstruction(bb);
    if (last_instr && LLVMIsABranchInst(last_instr)) {
        LLVMPositionBuilderBefore(b, last_instr);
    }

    ASSERT(type != nullptr);
    LLVMValueRef alloca = LLVMBuildAlloca(b, type, var_name);
    LLVMSetAlignment(
        alloca,
        align != 0 ? align
                   : static_cast<unsigned>(LLVMABIAlignmentOfType(g_llvm_session.target_data, type))
    );

    return alloca;
}

LLVMValueRef emit_br_when_no_br(LLVMBuilderRef b, LLVMBasicBlockRef from, LLVMBasicBlockRef to) {
    ASSERT(b != nullptr && from != nullptr && to != nullptr);
    LLVMPositionBuilderAtEnd(b, from);
    if (LLVMGetBasicBlockTerminator(from) == nullptr) {
        return LLVMBuildBr(b, to);
    }
    return nullptr;
}
