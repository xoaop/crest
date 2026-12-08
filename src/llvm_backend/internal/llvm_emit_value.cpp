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

LLVMValueRef LLVMGenerator::gen_ir_cast(TypeRef from_type, TypeRef to_type, LLVMValueRef value) {
    // TODO: 统一数组→切片隐式转换的调用点
    if (is_array_type(from_type) && is_slice_struct_type(to_type)) {
        return gen_array_value_to_slice_cast(get_ptr_of_llvm_value(value), from_type);
    }

    // 相等, 直接返回
    if (from_type == to_type) {
        return value;
    }

    if (is_pointer_type(from_type) && is_pointer_type(to_type)) {
        // 指针类型之间的转换, 不用转化, 直接返回
        return value;
    }

    if (is_enum_type(from_type) && is_integer_type(to_type)) {
        // 枚举到整数的转换, 直接返回, 因为枚举在LLVM IR中就是整数
        return value;
    }

    // 下面是整数,浮点数之间的转换
    bool short_to_long = size_of_type(from_type) < size_of_type(to_type);
    bool long_to_short = size_of_type(from_type) > size_of_type(to_type);
    bool same_size = size_of_type(from_type) == size_of_type(to_type);

    if (is_float_or_untyped_type(from_type) && is_float_or_untyped_type(to_type)) {
        // 浮点数之间的转换
        if (short_to_long) {
            // 扩展
            return LLVMBuildFPExt(
                unit.builder, value, get_llvm_type_from_type(to_type), "fpexttmp"
            );
        } else if (long_to_short) {
            // 截断
            return LLVMBuildFPTrunc(
                unit.builder, value, get_llvm_type_from_type(to_type), "fptrunctmp"
            );
        } else if (same_size) {
            // 相等，直接返回
            return value;
        }
    }

    if (is_integer_or_untyped_type(from_type) && is_float_or_untyped_type(to_type)) {
        // 整数到浮点数的转换
        if (is_signed_type(from_type)) {
            // 有符号整数到浮点数
            return LLVMBuildSIToFP(
                unit.builder, value, get_llvm_type_from_type(to_type), "sitofptmp"
            );
        } else {
            // 无符号整数到浮点数
            return LLVMBuildUIToFP(
                unit.builder, value, get_llvm_type_from_type(to_type), "uitofptmp"
            );
        }
    }

    if (is_float_or_untyped_type(from_type) && is_integer_or_untyped_type(to_type)) {
        // 浮点数到整数的转换
        if (is_signed_type(to_type)) {
            // 浮点数到有符号整数
            return LLVMBuildFPToSI(
                unit.builder, value, get_llvm_type_from_type(to_type), "fptositmp"
            );
        } else {
            // 浮点数到无符号整数
            return LLVMBuildFPToUI(
                unit.builder, value, get_llvm_type_from_type(to_type), "fptouitmp"
            );
        }
    }

    // 整数
    if (is_integer_or_untyped_type(from_type) && is_integer_or_untyped_type(to_type)) {
        if (short_to_long) {
            // 扩展
            if (is_signed_type(from_type)) {
                // 有符号扩展
                return LLVMBuildSExt(
                    unit.builder, value, get_llvm_type_from_type(to_type), "sexttmp"
                );
            } else {
                // 无符号扩展
                return LLVMBuildZExt(
                    unit.builder, value, get_llvm_type_from_type(to_type), "zexttmp"
                );
            }

        } else if (long_to_short) {
            // 截断
            return LLVMBuildTrunc(
                unit.builder, value, get_llvm_type_from_type(to_type), "trunctmp"
            );
        } else if (same_size) {
            // 相等，直接返回
            return value;
        }
    }

    // bool ← integer: 非零即真（与编译期 exec_cast 一致）。语言层面已禁止该转换，
    // 这里保持语义一致，避免将来放开时运行期与编译期走叉。
    if (to_type == easy_type(Type_bool) && is_integer_or_untyped_type(from_type)) {
        LLVMValueRef zero = LLVMConstNull(LLVMTypeOf(value));
        return LLVMBuildICmp(unit.builder, LLVMIntNE, value, zero, "boolneztmp");
    }
    if (from_type == easy_type(Type_bool) && is_integer_or_untyped_type(to_type)) {
        return LLVMBuildZExt(unit.builder, value, get_llvm_type_from_type(to_type), "boolzexttmp");
    }
    if (from_type == easy_type(Type_bool) && to_type == easy_type(Type_bool)) {
        return value;
    }

    UNREACHABLE();

    return nullptr;
}

// TODO: 统一数组→切片隐式转换的调用点
LLVMValueRef LLVMGenerator::gen_array_value_to_slice_cast(
    LLVMValueRef array_value_ptr, TypeRef array_value_type
) {
    LLVMTypeRef array_type = get_llvm_type_from_type(array_value_type);
    LLVMTypeRef slice_struct_type =
        get_llvm_type_from_type(slice_type_as_struct(array_value_type->array_info.element_type));

    LLVMValueRef slice_struct_value = LLVMGetUndef(slice_struct_type);

    LLVMValueRef indices[2] = {
        LLVMConstInt(LLVMInt32TypeInContext(g_llvm_session.ctx), 0, 0),
        LLVMConstInt(LLVMInt32TypeInContext(g_llvm_session.ctx), 0, 0)
    };
    // 设置数据指针
    LLVMValueRef data_ptr =
        LLVMBuildGEP2(unit.builder, array_type, array_value_ptr, indices, 2, "arraydataptrtmp");
    slice_struct_value = LLVMBuildInsertValue(
        unit.builder,
        slice_struct_value,
        data_ptr,
        llvm_struct_field_index(slice_struct_type, 0),
        "insertsliceptrtmp"
    );

    // 设置count
    // TODO i64 换成 isize
    LLVMValueRef count_value = LLVMConstInt(
        LLVMInt64TypeInContext(g_llvm_session.ctx), array_value_type->array_info.count, 0
    );

    slice_struct_value = LLVMBuildInsertValue(
        unit.builder,
        slice_struct_value,
        count_value,
        llvm_struct_field_index(slice_struct_type, 1),
        "insertslicecounttmp"
    );

    return slice_struct_value;
}

// 处理 == 和 != 操作符的比较逻辑
LLVMValueRef LLVMGenerator::compare_two_values(
    LLVMValueRef left, LLVMValueRef right, TypeRef type, bool is_not_equal
) {
    // 聚合类型（结构体/数组）逐成员比较；对 array 直接 icmp 是非法 IR
    if (is_struct_type(type) || is_array_type(type)) {
        const isize member_count = is_struct_type(type) ? type->struct_info.struct_fields.count
                                                        : (isize)type->array_info.count;

        LLVMValueRef result = nullptr;
        for (isize i = 0; i < member_count; i++) {
            TypeRef member_type = is_struct_type(type) ? type->struct_info.struct_fields[i].type
                                                       : type->array_info.element_type;

            const unsigned member_index =
                is_struct_type(type) ? llvm_struct_field_index(get_llvm_type_from_type(type), i)
                                     : (unsigned)i;

            LLVMValueRef left_field =
                LLVMBuildExtractValue(unit.builder, left, member_index, "leftextracttmp");
            LLVMValueRef right_field =
                LLVMBuildExtractValue(unit.builder, right, member_index, "rightextracttmp");

            LLVMValueRef field_cmp =
                compare_two_values(left_field, right_field, member_type, false);

            if (result == nullptr) {
                result = field_cmp;
            } else {
                result = LLVMBuildAnd(unit.builder, result, field_cmp, "andeqtmp");
            }
        }

        // 空聚合体视为相等
        if (result == nullptr) {
            result = LLVMConstInt(LLVMInt1Type(), 1, false);
        }

        if (is_not_equal) {
            result = LLVMBuildNot(unit.builder, result, "noteqtmp");
        }

        return result;
    } else if (is_float_type(type)) {
        if (is_not_equal) {
            return LLVMBuildFCmp(unit.builder, LLVMRealUNE, left, right, "noteqtmp");
        }
        return LLVMBuildFCmp(unit.builder, LLVMRealOEQ, left, right, "eqtmp");
    } else {
        // 整数、指针、枚举等类型的比较

        if (is_not_equal) {
            return LLVMBuildICmp(unit.builder, LLVMIntNE, left, right, "noteqtmp");
        }
        return LLVMBuildICmp(unit.builder, LLVMIntEQ, left, right, "eqtmp");
    }
}

LLVMValueRef LLVMGenerator::get_ptr_of_llvm_value(
    LLVMValueRef value, bool allow_alloc_value_to_get_ptr, TypeRef value_type
) {
    if (LLVMIsALoadInst(value)) {
        // 如果是load指令, 直接返回被加载的地址

        return LLVMGetOperand(value, 0);
    } else if (LLVMIsAAllocaInst(value)) {
        // 如果是alloca指令, 直接返回
        return value;
    } else if (LLVMIsAGlobalVariable(value)) {
        // 如果是全局变量, 直接返回
        return value;
    } else if (LLVMGetTypeKind(LLVMTypeOf(value)) == LLVMPointerTypeKind) {
        // 如果已经是GEP等运算产生的指针值, 直接返回
        return value;
    }

    // 否则, 需要先把值存到内存中, 再返回地址
    if (allow_alloc_value_to_get_ptr) {
        LLVMTypeRef value_type_llvm = LLVMTypeOf(value);
        unsigned align =
            value_type != nullptr ? static_cast<unsigned>(type_align_of(value_type)) : 0;
        LLVMValueRef temp_alloca = insert_alloca_before_last_inst_which_is_br(
            curr_state.entry, "temp", value_type_llvm, align
        );
        LLVMBuildStore(unit.builder, value, temp_alloca);
        return temp_alloca;
    } else {
        ASSERT(
            0
            && "Compiler Internal Error: Cannot get pointer of value, and not allowed to alloc value to get pointer"
        );
    }

    return nullptr;
}

LLVMValueRef LLVMGenerator::get_llvm_val_from_inst_ref(CIRInstructionRef ref) {
    DEBUG_TRACE(
        "get_llvm_val_from_inst_ref ENTER: ref={} pkg={} call_inst={} gen_ref={}",
        ref,
        (void *)&*result_ctx.pkg(),
        result_ctx.call_instance().index,
        debug_curr_gen_ref
    );

    auto result = result_ctx.result_of(ref);

    // 函数值按函数自己的 func_key 寻址（引用点各异、函数唯一）；phase1 已声明，必命中
    if (result.state == CIRResultState::WholeValue && is_function_type(result.actual_val().type)) {
        LLVMValueRef *existing =
            xp_hash_map_get(inst_vals, result.actual_val().func_val().func_key);
        ASSERT(existing != nullptr);
        return *existing;
    }

    // 其余按引用点的 key 寻址（每条指令的 LLVM 值各存各的）
    CIRInstResultRef key = CIRInstResultRef::init(ref, result_ctx.call_instance());
    if (LLVMValueRef *val = xp_hash_map_get(inst_vals, key)) {
        return *val;
    }

    // 常量：现造 LLVM 常量并缓存到引用点 key
    if (result.state == CIRResultState::WholeValue) {
        Value v = result.actual_val();
        LLVMValueRef llvm_val = gen_llvm_val_by_value(v);
        save_llvm_val_of_inst(ref, llvm_val);
        return llvm_val;
    }

    // 引用点 key 未命中 → 尝试 null call_instance
    if (result_ctx.call_instance() != CIRResultInstanceRef::INVALID_REF) {
        CIRInstResultRef null_key = CIRInstResultRef::init(ref);
        if (LLVMValueRef *null_cached = xp_hash_map_get(inst_vals, null_key)) {
            return *null_cached;
        }
    }

    DEBUG_TRACE(
        "get_llvm_val_from_inst_ref UNREACHABLE: ref={} state={} call_instance={} curr_gen_ref={}",
        ref,
        (int)result.state,
        result_ctx.call_instance().index,
        debug_curr_gen_ref
    );
    UNREACHABLE();
    return nullptr;
}

void LLVMGenerator::save_llvm_val_of_inst(CIRInstructionRef ref, LLVMValueRef llvm_val) {
    CIRInstResultRef key = CIRInstResultRef::init(ref, result_ctx.call_instance());
    DEBUG_TRACE(
        "save_llvm_val_of_inst: ref={} pkg={} call_inst={}",
        ref,
        (void *)&*result_ctx.pkg(),
        result_ctx.call_instance().index
    );
    xp_hash_map_insert(&inst_vals, key, llvm_val);
    // 同时以 null call_instance 保存，使不同调用上下文均能命中缓存
    if (result_ctx.call_instance() != CIRResultInstanceRef::INVALID_REF) {
        CIRInstResultRef null_key = CIRInstResultRef::init(ref);
        xp_hash_map_insert(&inst_vals, null_key, llvm_val);
    }
}

LLVMValueRef look_up_local_vals(IRSymbolTable *ir_syms, SymbolInfoRef symbol_ref) {
    LLVMValueRef *val = xp_hash_map_get(ir_syms->local_vals, symbol_ref);
    if (val != nullptr) {
        return *val;
    }
    return nullptr;
}

LLVMValueRef *add_local_val(IRSymbolTable *ir_syms, SymbolInfoRef symbol_ref, LLVMValueRef val) {
    return xp_hash_map_insert(&ir_syms->local_vals, symbol_ref, val);
}
