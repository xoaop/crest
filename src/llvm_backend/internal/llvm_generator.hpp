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
struct Package;
struct Value;
struct CIRPackage;

struct IRSymbolTable {
    xpHashMap<SymbolInfoRef, LLVMValueRef> local_vals;
};

LLVMValueRef look_up_local_vals(IRSymbolTable *ir_syms, SymbolInfoRef symbol_ref);
LLVMValueRef *add_local_val(IRSymbolTable *ir_syms, SymbolInfoRef symbol_ref, LLVMValueRef val);

// 逻辑字段号 -> LLVM 结构体实际字段号（语言布局可能插入 padding 数组字段）
unsigned llvm_struct_field_index(LLVMTypeRef struct_type, isize source_index);

struct LLVMState {
    LLVMValueRef curr_function;
    LLVMBasicBlockRef entry;
};

// 逐单元 LLVM 句柄：每个 package 一个 module + 绑定它的 builder
struct LLVMModuleState {
    LLVMModuleRef module;
    LLVMBuilderRef builder;
};

// LLVM IR 生成器, 保存生成一个Module所需的状态
// 目前一个Module就代表一个package
struct LLVMGenerator {
    void init(PackageRef pkg, xpAllocator allocator);
    void deinit();

    LLVMValueRef insert_alloca_before_last_inst_which_is_br(
        LLVMBasicBlockRef target_block, const char *var_name, LLVMTypeRef type, unsigned align = 0
    );

    // ── C ABI 降级（实现见 llvm_abi_codegen.cpp）──
    // 规则与签名计划在 llvm_abi.cpp；这里只按 plan 生成 IR。
    // 定义点
    LLVMValueRef gen_ir_param_value_by_abi(
        const ABIFunctionPlan& plan, unsigned slot
    ); // ABI 形状的 IR 参数 → 源码参数值
    void gen_ir_ret_by_abi(
        const ABIFunctionPlan& plan, LLVMValueRef ret_val
    ); // 按 plan 生成 sret / 分块返回
    // 调用点
    LLVMValueRef gen_ir_sret_slot_by_abi(const ABIFunctionPlan& plan);
    Array<LLVMValueRef> gen_ir_call_args_by_abi(
        const ABIFunctionPlan& plan, const ABIParamPlan& pp, LLVMValueRef arg_val
    );
    LLVMValueRef gen_ir_call_result_by_abi(
        const ABIFunctionPlan& plan, LLVMValueRef call_result, LLVMValueRef sret_slot
    );
    // 聚合体在内存与 IR 值之间的搬运
    LLVMValueRef gen_ir_aggregate_address(LLVMValueRef val, TypeRef source_type);
    LLVMValueRef gen_ir_aggregate_value(LLVMValueRef val, LLVMTypeRef agg_type);
    LLVMValueRef gen_ir_chunk_address(LLVMValueRef base, int k);
    Array<LLVMValueRef> gen_ir_load_chunks(LLVMValueRef base, LLVMTypeRef const *types, int n);
    void gen_ir_store_chunks(LLVMValueRef base, LLVMValueRef const *vals, int n);

    void gen_func_body_walk(
        CIRInstResultRef key, LLVMValueRef llvm_func
    ); // 体遍历核心（不含上下文切换/COMDAT）

    void gen_ir_inst_call(const CIRCallInfo& info, const CIRInstructionRef call_inst);
    void gen_ir_inst_break(const CIRBreakInfo& info, bool is_return);
    void gen_ir_inst(CIRInstructionRef ref);
    void gen_ir_block_in_func_block(CIRInstructionRef blk_ref_inst, bool connect_to_parent = false);
    void gen_ir_loop(
        LLVMBasicBlockRef last_bb,
        LLVMBasicBlockRef first_bb,
        LLVMBasicBlockMapper& blk_mapper,
        CIRBlockRef parent_blk_ref
    ); // 循环收尾接线（回边 + break 目标 → 父 merge）
    void gen_ir_variable_decl(CIRInstructionRef ref, const CIRInstruction& inst);
    void gen_ir_binary_expr(CIRInstructionRef inst);
    void gen_ir_unary(CIRInstructionRef inst);
    void llvm_build_br_when_no_br(LLVMBasicBlockRef from, LLVMBasicBlockRef to);
    xpString gen_ir_package(const lcir::Module& mod, LLVMIRGenerateConfig config);

    // LLVMValueRef gen_ir_string_struct_value(xpString str);

    LLVMValueRef gen_ir_cast(TypeRef from_type, TypeRef to_type, LLVMValueRef value);
    LLVMValueRef
    gen_array_value_to_slice_cast(LLVMValueRef array_value_ptr, TypeRef array_value_type);

    LLVMValueRef get_ptr_of_llvm_value(
        LLVMValueRef value, bool allow_alloc_value_to_get_ptr = false, TypeRef value_type = nullptr
    );
    LLVMValueRef
    gen_llvm_val_by_value(const Value& value, std::optional<TypeRef> expected_type = std::nullopt);
    LLVMValueRef gen_llvm_string_global(const char *chars, isize len);

    LLVMValueRef get_llvm_val_from_inst_ref(CIRInstructionRef ref);
    void save_llvm_val_of_inst(CIRInstructionRef ref, LLVMValueRef llvm_val);

    LLVMValueRef
    compare_two_values(LLVMValueRef left, LLVMValueRef right, TypeRef type, bool is_not_equal);

    LLVMBasicBlockMapper *mapper(CIRBlockRef blk);
    LLVMBasicBlockMapper& get_or_create_mapper(CIRBlockRef blk, bool create_exit = true);

    LLVMBasicBlockRef curr_bb();

    // 所有改 builder 位置都走这里（唯一入口；Set_ 前缀 = 有副作用）
    void Set_Curr_Inst_Pos_At_End_Of_Basic_Block(LLVMBasicBlockRef blk);
    void Set_Curr_Inst_Pos_Before(LLVMValueRef inst);

  public:
    LLVMModuleState unit; // 逐单元 LLVM 句柄（module + builder）

    PackageRef pkg;

    IRSymbolTable syms;

    CIRFunctionDeclInfo curr_func_info;

    // 当前正在生成的函数若是 extern_C 定义：入口参数与出口返回按这份 plan 拼装
    std::optional<ABIFunctionPlan> curr_c_abi_def;

    xpHashMap<CIRInstResultRef, LLVMValueRef> inst_vals;

    xpHashMap<CIRBlockRef, Array<LLVMBasicBlockMapper>> block_to_bbs;
    xpHashMap<ValueRef, LLVMValueRef> string_globals; // 字面量字节的槽 → @str_N

    LLVMState curr_state;

    CIRBlockRef curr_blk = INVALID_BLOCK;

    CIRResultContext result_ctx;
    CIRInstructionRef debug_curr_gen_ref = INVALID_INST;
};
