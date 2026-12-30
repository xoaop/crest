#pragma once

// 内部实现头文件：LLVM 后端的结构体/类定义。
// 仅供 src/llvm_backend/ 下的 .cpp 使用，其他模块不要 include。

#include "llvm_generate_ir.hpp"

#include <optional>

#include "xoaop.h"
#include "array.hpp"
#include "type.hpp"
#include "cir_instruction_ref.hpp"
#include "cir_inst.hpp"
#include "cir_package.hpp"
#include "lcir.hpp"

#include "llvm_global.hpp"
#include "llvm_abi.hpp"
#include "llvm_basic_block_mapper.hpp"

struct SymbolInfo;
struct Value;
struct CIRPackage;

struct IRSymbolTable {
    xpHashMap<SymbolInfoRef, LLVMValueRef> local_vals;
};

LLVMValueRef look_up_local_vals(IRSymbolTable *ir_syms, SymbolInfoRef symbol_ref);
LLVMValueRef *add_local_val(IRSymbolTable *ir_syms, SymbolInfoRef symbol_ref, LLVMValueRef val);

// 逻辑字段号 -> LLVM 结构体实际字段号（语言布局可能插入 padding 数组字段）
unsigned llvm_struct_field_index(LLVMTypeRef struct_type, isize source_index);

struct LLVMFuncState {
    LLVMValueRef curr_function;
    LLVMBasicBlockRef entry;
    std::optional<ABIFunctionPlan> c_abi_def;
    CIRFunctionDeclInfo func_info;
    CIRResultContext ctx;
};

// 逐单元 LLVM 句柄：每个 package 一个 module + 绑定它的 builder
struct LLVMModuleState {
    LLVMModuleRef module;
    LLVMBuilderRef builder;
};

// LLVM IR 生成器, 保存生成一个Module所需的状态
// 目前一个Module就代表一个package
struct LLVMGenerator {
    void init(xpAllocator allocator);
    void deinit();

    // ── C ABI 降级（实现见 llvm_abi_codegen.cpp）──
    // 规则与签名计划在 llvm_abi.cpp；这里只按 plan 生成 IR。
    // 定义点
    LLVMValueRef gen_ir_param_value_by_abi(
        LLVMBasicBlockRef bb, const ABIFunctionPlan& plan, unsigned slot
    );
    void gen_ir_ret_by_abi(
        LLVMBasicBlockRef bb, const ABIFunctionPlan& plan, LLVMValueRef ret_val
    ); // 按 plan 生成 sret / 分块返回
    // 调用点
    LLVMValueRef gen_ir_sret_slot_by_abi(LLVMBasicBlockRef bb, const ABIFunctionPlan& plan);
    Array<LLVMValueRef> gen_ir_call_args_by_abi(
        LLVMBasicBlockRef bb,
        const ABIFunctionPlan& plan,
        const ABIParamPlan& pp,
        LLVMValueRef arg_val
    );
    LLVMValueRef gen_ir_call_result_by_abi(
        LLVMBasicBlockRef bb,
        const ABIFunctionPlan& plan,
        LLVMValueRef call_result,
        LLVMValueRef sret_slot
    );
    // 复杂类型在内存与 IR 值之间的搬运
    LLVMValueRef gen_ir_put_complex_val_into_addr_if_no_addr(
        LLVMBasicBlockRef bb, LLVMValueRef val, TypeRef source_type
    );
    LLVMValueRef gen_ir_pull_complex_val_in_addr_out_if_is_addr_or_do_nothing(
        LLVMBasicBlockRef bb, LLVMValueRef val, TypeRef value_type
    );
    LLVMValueRef gen_ir_chunk_address(LLVMBasicBlockRef bb, LLVMValueRef base, int k);
    Array<LLVMValueRef> gen_ir_load_chunks(
        LLVMBasicBlockRef bb, LLVMValueRef base, LLVMTypeRef const *types, int n
    );
    void gen_ir_store_chunks(
        LLVMBasicBlockRef bb, LLVMValueRef base, LLVMValueRef const *vals, int n
    );

    void gen_func_body_walk(
        CIRInstResultRef key, LLVMValueRef llvm_func
    ); // 体遍历核心（不含上下文切换/COMDAT）

    void gen_ir_inst_call(
        const CIRCallInfo& info, const CIRInstructionRef call_inst, LLVMBasicBlockMapper& blk
    );
    void gen_ir_inst_break(const CIRBreakInfo& info, bool is_return, LLVMBasicBlockMapper& blk);
    void gen_ir_inst(CIRInstructionRef ref, LLVMBasicBlockMapper& blk);
    void gen_ir_block_in_func_block(
        CIRInstructionRef blk_ref_inst, LLVMBasicBlockMapper& parent_blk, bool connect_to_parent
    );
    void gen_ir_loop(LLVMBasicBlockMapper& blk_mapper, LLVMBasicBlockMapper& parent_mapper);
    void gen_ir_variable_decl(
        CIRInstructionRef ref, const CIRInstruction& inst, LLVMBasicBlockMapper& blk
    );
    void gen_ir_binary_expr(CIRInstructionRef inst, LLVMBasicBlockMapper& blk);
    void gen_ir_unary(CIRInstructionRef inst, LLVMBasicBlockMapper& blk);
    std::optional<xpString> gen_ir_module(
        const lcir::Module& mod, LLVMIRGenerateConfig config, xpString source_path
    );

    LLVMValueRef gen_ir_cast(
        LLVMBasicBlockRef bb, TypeRef from_type, TypeRef to_type, LLVMValueRef value
    );
    LLVMValueRef gen_ir_index(LLVMBasicBlockRef bb, TypeRef type, LLVMValueRef index);
    LLVMValueRef gen_array_value_to_slice_cast(
        LLVMBasicBlockRef bb, LLVMValueRef array_value_ptr, TypeRef array_value_type
    );
    LLVMValueRef resize_int_value(LLVMValueRef value, LLVMTypeRef to_type);
    LLVMValueRef to_memory_value(LLVMValueRef value);
    LLVMValueRef from_memory_value(LLVMValueRef value, LLVMTypeRef logical_type);
    LLVMValueRef gen_ir_load_value(
        LLVMBasicBlockRef bb, LLVMValueRef ptr, TypeRef type, const char *name
    );
    LLVMValueRef gen_ir_store_value(
        LLVMBasicBlockRef bb, LLVMValueRef ptr, TypeRef type, LLVMValueRef value
    );

    LLVMValueRef get_ptr_of_llvm_value(
        LLVMBasicBlockRef bb,
        LLVMValueRef value,
        bool allow_alloc_value_to_get_ptr = false,
        TypeRef value_type = nullptr
    );
    LLVMValueRef gen_llvm_val_by_value(
        const Value& value, std::optional<TypeRef> expected_type = std::nullopt
    );
    LLVMValueRef gen_llvm_string_global(const char *chars, isize len);

    LLVMValueRef get_llvm_val_of_inst(CIRInstructionRef ref, LLVMBasicBlockRef bb);
    void save_llvm_val_of_inst(CIRInstructionRef ref, LLVMValueRef llvm_val);

    LLVMValueRef compare_two_values(
        LLVMBasicBlockRef bb, LLVMValueRef left, LLVMValueRef right, TypeRef type, bool is_not_equal
    );

    LLVMBasicBlockMapper *mapper(CIRBlockRef blk);
    LLVMBasicBlockMapper& get_or_create_mapper(
        CIRBlockRef blk, LLVMValueRef func, bool create_exit = true
    );
    void set_curr_func_state(LLVMFuncState state);

public:
    LLVMModuleState unit; // 逐单元 LLVM 句柄（module + builder）
    IRSymbolTable syms;
    xpHashMap<CIRInstResultRef, LLVMValueRef> inst_llvm_vals;
    xpHashMap<CIRBlockRef, Array<LLVMBasicBlockMapper>> block_to_bbs;
    xpHashMap<ValueRef, LLVMValueRef> string_globals; // 字面量字节的槽 → @str_N

    LLVMFuncState curr_func_state;

    // Debug
    CIRInstructionRef debug_curr_gen_ref = INVALID_INST;
};
