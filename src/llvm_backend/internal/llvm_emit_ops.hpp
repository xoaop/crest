#pragma once

#include "llvm-c/Core.h"

LLVMValueRef emit_load(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    const char *name = ""
);
LLVMValueRef emit_store(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef val, LLVMValueRef ptr);
void emit_zero_alloca(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef slot);
LLVMValueRef emit_gep(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    LLVMValueRef *indices,
    unsigned n,
    const char *name = ""
);
LLVMValueRef emit_inbounds_gep(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    LLVMValueRef *indices,
    unsigned n,
    const char *name = ""
);
LLVMValueRef emit_struct_gep(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef type,
    LLVMValueRef ptr,
    unsigned idx,
    const char *name = ""
);
LLVMValueRef emit_insert_value(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMValueRef agg,
    LLVMValueRef val,
    unsigned idx,
    const char *name = ""
);
LLVMValueRef emit_extract_value(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef agg, unsigned idx, const char *name = ""
);
LLVMValueRef emit_binop(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMOpcode op,
    LLVMValueRef l,
    LLVMValueRef r,
    const char *name = ""
);
LLVMValueRef emit_neg(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef v, const char *name = ""
);
LLVMValueRef emit_fneg(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef v, const char *name = ""
);
LLVMValueRef emit_not(
    LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef v, const char *name = ""
);
LLVMValueRef emit_cast(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMOpcode op,
    LLVMValueRef v,
    LLVMTypeRef to,
    const char *name = ""
);
LLVMValueRef emit_icmp(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMIntPredicate pred,
    LLVMValueRef l,
    LLVMValueRef r,
    const char *name = ""
);
LLVMValueRef emit_fcmp(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMRealPredicate pred,
    LLVMValueRef l,
    LLVMValueRef r,
    const char *name = ""
);
LLVMValueRef emit_call(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMTypeRef fn_type,
    LLVMValueRef callee,
    LLVMValueRef *args,
    unsigned n,
    const char *name = ""
);
LLVMValueRef emit_br(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMBasicBlockRef target);
LLVMValueRef emit_cond_br(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    LLVMValueRef cond,
    LLVMBasicBlockRef true_bb,
    LLVMBasicBlockRef false_bb
);
LLVMValueRef emit_ret(LLVMBuilderRef b, LLVMBasicBlockRef bb, LLVMValueRef val);
LLVMValueRef emit_ret_void(LLVMBuilderRef b, LLVMBasicBlockRef bb);
LLVMValueRef emit_unreachable(LLVMBuilderRef b, LLVMBasicBlockRef bb);
void emit_any_comdat(LLVMModuleRef module, LLVMValueRef fn);
LLVMValueRef emit_alloca_before_last_inst_which_is_br(
    LLVMBuilderRef b,
    LLVMBasicBlockRef bb,
    const char *var_name,
    LLVMTypeRef type,
    unsigned align = 0
);
LLVMValueRef emit_br_when_no_br(LLVMBuilderRef b, LLVMBasicBlockRef from, LLVMBasicBlockRef to);

LLVMValueRef emit_const_cast(
    LLVMBuilderRef b, LLVMOpcode op, LLVMValueRef v, LLVMTypeRef to, const char *name = ""
);
LLVMValueRef emit_const_icmp(
    LLVMBuilderRef b, LLVMIntPredicate pred, LLVMValueRef l, LLVMValueRef r, const char *name = ""
);
