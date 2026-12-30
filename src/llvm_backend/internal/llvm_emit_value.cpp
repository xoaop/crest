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

LLVMValueRef LLVMGenerator::gen_ir_cast(
    LLVMBasicBlockRef bb, TypeRef from_type, TypeRef to_type, LLVMValueRef value
) {
    auto cast_value = [&](LLVMOpcode op, LLVMValueRef v, LLVMTypeRef to, const char *name) {
        if (bb != nullptr) {
            return emit_cast(unit.builder, bb, op, v, to, name);
        }
        return emit_const_cast(unit.builder, op, v, to, name);
    };
    auto cmp_value = [&](LLVMIntPredicate pred, LLVMValueRef l, LLVMValueRef r, const char *name) {
        if (bb != nullptr) {
            return emit_icmp(unit.builder, bb, pred, l, r, name);
        }
        return emit_const_icmp(unit.builder, pred, l, r, name);
    };

    if (is_array_type(from_type) && is_slice_struct_type(to_type)) {
        return gen_array_value_to_slice_cast(
            bb, get_ptr_of_llvm_value(bb, value, false, from_type), from_type
        );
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
            return cast_value(LLVMFPExt, value, get_llvm_type_from_type(to_type), "fpexttmp");
        } else if (long_to_short) {
            // 截断
            return cast_value(LLVMFPTrunc, value, get_llvm_type_from_type(to_type), "fptrunctmp");
        } else if (same_size) {
            // 相等，直接返回
            return value;
        }
    }

    if (is_integer_or_untyped_type(from_type) && is_float_or_untyped_type(to_type)) {
        // 整数到浮点数的转换
        if (is_signed_type(from_type)) {
            // 有符号整数到浮点数
            return cast_value(LLVMSIToFP, value, get_llvm_type_from_type(to_type), "sitofptmp");
        } else {
            // 无符号整数到浮点数
            return cast_value(LLVMUIToFP, value, get_llvm_type_from_type(to_type), "uitofptmp");
        }
    }

    if (is_float_or_untyped_type(from_type) && is_integer_or_untyped_type(to_type)) {
        // 浮点数到整数的转换
        if (is_signed_type(to_type)) {
            // 浮点数到有符号整数
            return cast_value(LLVMFPToSI, value, get_llvm_type_from_type(to_type), "fptositmp");
        } else {
            // 浮点数到无符号整数
            return cast_value(LLVMFPToUI, value, get_llvm_type_from_type(to_type), "fptouitmp");
        }
    }

    // 整数
    if (is_integer_or_untyped_type(from_type) && is_integer_or_untyped_type(to_type)) {
        if (short_to_long) {
            // 扩展
            if (is_signed_type(from_type)) {
                // 有符号扩展
                return cast_value(LLVMSExt, value, get_llvm_type_from_type(to_type), "sexttmp");
            } else {
                // 无符号扩展
                return cast_value(LLVMZExt, value, get_llvm_type_from_type(to_type), "zexttmp");
            }

        } else if (long_to_short) {
            // 截断
            return cast_value(LLVMTrunc, value, get_llvm_type_from_type(to_type), "trunctmp");
        } else if (same_size) {
            // 相等，直接返回
            return value;
        }
    }

    // bool ← integer: 非零即真（与编译期 exec_cast 一致）。语言层面已禁止该转换，
    // 这里保持语义一致，避免将来放开时运行期与编译期走叉。
    if (to_type == easy_type(Type_bool) && is_integer_or_untyped_type(from_type)) {
        LLVMValueRef zero = LLVMConstNull(LLVMTypeOf(value));
        return cmp_value(LLVMIntNE, value, zero, "boolneztmp");
    }
    if (from_type == easy_type(Type_bool) && is_integer_or_untyped_type(to_type)) {
        return cast_value(LLVMZExt, value, get_llvm_type_from_type(to_type), "boolzexttmp");
    }
    if (from_type == easy_type(Type_bool) && to_type == easy_type(Type_bool)) {
        return value;
    }

    UNREACHABLE();

    return nullptr;
}

// GEP 会符号扩展窄下标。先按源类型的符号扩展到指针宽度，再进行偏移运算。
LLVMValueRef LLVMGenerator::gen_ir_index(LLVMBasicBlockRef bb, TypeRef type, LLVMValueRef index) {
    return gen_ir_cast(bb, type, easy_type(Type_isize), index);
}

LLVMValueRef LLVMGenerator::resize_int_value(LLVMValueRef value, LLVMTypeRef to_type) {
    LLVMValueRef val = value;
    LLVMTypeRef from_type = LLVMTypeOf(value);
    if (from_type != to_type) {
        ASSERT(
            LLVMGetTypeKind(from_type) == LLVMIntegerTypeKind
            && LLVMGetTypeKind(to_type) == LLVMIntegerTypeKind
        );
        if (LLVMGetIntTypeWidth(from_type) < LLVMGetIntTypeWidth(to_type)) {
            val = LLVMBuildZExt(unit.builder, value, to_type, "memvaltmp");
        } else {
            val = LLVMBuildTrunc(unit.builder, value, to_type, "valtmp");
        }
    }
    return val;
}

LLVMValueRef LLVMGenerator::to_memory_value(LLVMValueRef value) {
    return resize_int_value(value, get_llvm_memory_type_from_type(LLVMTypeOf(value)));
}

LLVMValueRef LLVMGenerator::from_memory_value(LLVMValueRef value, LLVMTypeRef logical_type) {
    return resize_int_value(value, logical_type);
}

LLVMValueRef LLVMGenerator::gen_ir_load_value(
    LLVMBasicBlockRef bb, LLVMValueRef ptr, TypeRef type, const char *name
) {
    LLVMTypeRef logical_type = get_llvm_type_from_type(type);
    LLVMValueRef loaded =
        emit_load(unit.builder, bb, get_llvm_memory_type_from_type(logical_type), ptr, name);
    return from_memory_value(loaded, logical_type);
}

LLVMValueRef LLVMGenerator::gen_ir_store_value(
    LLVMBasicBlockRef bb, LLVMValueRef ptr, TypeRef type, LLVMValueRef value
) {
    LLVMPositionBuilderAtEnd(unit.builder, bb);
    value = to_memory_value(value);
    return emit_store(unit.builder, bb, value, ptr);
}

LLVMValueRef LLVMGenerator::gen_array_value_to_slice_cast(
    LLVMBasicBlockRef bb, LLVMValueRef array_value_ptr, TypeRef array_value_type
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
        emit_gep(unit.builder, bb, array_type, array_value_ptr, indices, 2, "arraydataptrtmp");
    slice_struct_value = emit_insert_value(
        unit.builder,
        bb,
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

    slice_struct_value = emit_insert_value(
        unit.builder,
        bb,
        slice_struct_value,
        count_value,
        llvm_struct_field_index(slice_struct_type, 1),
        "insertslicecounttmp"
    );

    return slice_struct_value;
}

// 处理 == 和 != 操作符的比较逻辑
LLVMValueRef LLVMGenerator::compare_two_values(
    LLVMBasicBlockRef bb, LLVMValueRef left, LLVMValueRef right, TypeRef type, bool is_not_equal
) {
    // 复杂类型（结构体/数组）逐成员比较；对 array 直接 icmp 是非法 IR
    if (is_struct_type(type) || is_array_type(type)) {
        const isize member_count = is_struct_type(type)
            ? type->struct_info.struct_fields.count
            : (isize)type->array_info.count;

        LLVMValueRef result = nullptr;
        for (isize i = 0; i < member_count; i++) {
            TypeRef member_type = is_struct_type(type)
                ? type->struct_info.struct_fields[i].type
                : type->array_info.element_type;

            const unsigned member_index = is_struct_type(type)
                ? llvm_struct_field_index(get_llvm_type_from_type(type), i)
                : (unsigned)i;

            LLVMValueRef left_field =
                emit_extract_value(unit.builder, bb, left, member_index, "leftextracttmp");
            LLVMValueRef right_field =
                emit_extract_value(unit.builder, bb, right, member_index, "rightextracttmp");
            left_field = from_memory_value(left_field, get_llvm_type_from_type(member_type));
            right_field = from_memory_value(right_field, get_llvm_type_from_type(member_type));

            LLVMValueRef field_cmp =
                compare_two_values(bb, left_field, right_field, member_type, false);

            if (result == nullptr) {
                result = field_cmp;
            } else {
                result = emit_binop(unit.builder, bb, LLVMAnd, result, field_cmp, "andeqtmp");
            }
        }

        // 空复杂类型视为相等
        if (result == nullptr) {
            result = LLVMConstInt(LLVMInt1TypeInContext(g_llvm_session.ctx), 1, false);
        }

        if (is_not_equal) {
            result = emit_not(unit.builder, bb, result, "noteqtmp");
        }

        return result;
    } else if (is_float_type(type)) {
        if (is_not_equal) {
            return emit_fcmp(unit.builder, bb, LLVMRealUNE, left, right, "noteqtmp");
        }
        return emit_fcmp(unit.builder, bb, LLVMRealOEQ, left, right, "eqtmp");
    } else {
        // 整数、指针、枚举等类型的比较

        if (is_not_equal) {
            return emit_icmp(unit.builder, bb, LLVMIntNE, left, right, "noteqtmp");
        }
        return emit_icmp(unit.builder, bb, LLVMIntEQ, left, right, "eqtmp");
    }
}

LLVMValueRef LLVMGenerator::get_ptr_of_llvm_value(
    LLVMBasicBlockRef bb, LLVMValueRef value, bool allow_alloc_value_to_get_ptr, TypeRef value_type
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
        ASSERT(bb != nullptr && "get_ptr_of_llvm_value: temp alloca needs a block");
        ASSERT(value_type != nullptr && "get_ptr_of_llvm_value: temp alloca needs value_type");
        unsigned align = static_cast<unsigned>(type_align_of(value_type));
        LLVMValueRef temp_alloca = emit_alloca_before_last_inst_which_is_br(
            unit.builder,
            curr_func_state.entry,
            "temp",
            get_llvm_memory_type_from_type(get_llvm_type_from_type(value_type)),
            align
        );
        gen_ir_store_value(bb, temp_alloca, value_type, value);
        return temp_alloca;
    } else {
        ASSERT(
            0
            && "Compiler Internal Error: Cannot get pointer of value, and not allowed to alloc value to get pointer"
        );
    }

    return nullptr;
}

LLVMValueRef LLVMGenerator::get_llvm_val_of_inst(CIRInstructionRef ref, LLVMBasicBlockRef bb) {
    DEBUG_TRACE(
        "get_llvm_val_of_inst ENTER: ref={} pkg={} call_inst={} gen_ref={}",
        ref,
        (void *)&context()->cir_package,
        curr_func_state.ctx.call_instance().index,
        debug_curr_gen_ref
    );

    const auto result = curr_func_state.ctx.result_of(ref);
    CIRInstResultRef key = CIRInstResultRef::init(ref, curr_func_state.ctx.call_instance());
    LLVMValueRef val = nullptr;
    if (result.state == CIRResultState::WholeValue && is_function_type(result.actual_val().type)) {
        // 函数按自己的 func_key 寻址，其余值按引用点寻址。
        LLVMValueRef *existing =
            xp_hash_map_get(inst_llvm_vals, result.actual_val().func_val().func_key);
        ASSERT(existing != nullptr);
        val = *existing;
    } else if (LLVMValueRef *cached = xp_hash_map_get(inst_llvm_vals, key)) {
        val = *cached;
    } else if (result.state == CIRResultState::WholeValue) {
        val = gen_llvm_val_by_value(result.actual_val());
        save_llvm_val_of_inst(ref, val);
    } else if (curr_func_state.ctx.call_instance() != CIRResultInstanceRef::INVALID_REF) {
        CIRInstResultRef null_key = CIRInstResultRef::init(ref);
        if (LLVMValueRef *null_cached = xp_hash_map_get(inst_llvm_vals, null_key)) {
            val = *null_cached;
        }
    }

    if (val == nullptr) {
        DEBUG_TRACE(
            "get_llvm_val_of_inst UNREACHABLE: ref={} state={} call_instance={} curr_gen_ref={}",
            ref,
            (int)result.state,
            curr_func_state.ctx.call_instance().index,
            debug_curr_gen_ref
        );
        UNREACHABLE();
    }

    // 缓存只存原值，隐式转换在使用该值的基本块内生成。
    if (result.implicit_type.has_value()) {
        val = gen_ir_cast(bb, result.actual_type(), result.implicit_type.value(), val);
    }
    return val;
}

void LLVMGenerator::save_llvm_val_of_inst(CIRInstructionRef ref, LLVMValueRef llvm_val) {
    CIRInstResultRef key = CIRInstResultRef::init(ref, curr_func_state.ctx.call_instance());
    DEBUG_TRACE(
        "save_llvm_val_of_inst: ref={} pkg={} call_inst={}",
        ref,
        (void *)&context()->cir_package,
        curr_func_state.ctx.call_instance().index
    );
    xp_hash_map_insert(&inst_llvm_vals, key, llvm_val);
    // 同时以 null call_instance 保存，使不同调用上下文均能命中缓存
    if (curr_func_state.ctx.call_instance() != CIRResultInstanceRef::INVALID_REF) {
        CIRInstResultRef null_key = CIRInstResultRef::init(ref);
        xp_hash_map_insert(&inst_llvm_vals, null_key, llvm_val);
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
