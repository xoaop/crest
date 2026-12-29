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

void LLVMGenerator::gen_ir_binary_expr(CIRInstructionRef inst, LLVMBasicBlockMapper& blk) {
    // 如果结果已经在编译期求值得到了, 就不用生成指令了
    if (curr_func_state.ctx.result_of(inst).state == CIRResultState::WholeValue) {
        return;
    }

    auto binary_info = context()->cir_package.inst(inst).info<CIROperator::Binary>();

    TokenType op = binary_info.op;
    CIRInstructionRef left_inst = binary_info.left_inst;
    CIRInstructionRef right_inst = binary_info.right_inst;

    LLVMValueRef left = get_llvm_val_of_inst(left_inst);
    LLVMValueRef right = get_llvm_val_of_inst(right_inst);

    TypeRef left_type = curr_func_state.ctx.result_of(left_inst).actual_type();
    TypeRef right_type = curr_func_state.ctx.result_of(right_inst).actual_type();

    LLVMValueRef result;

    switch (op) {
        case TokenType::Add: { // +
            if (is_float_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMFAdd, left, right, "addtmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                LLVMValueRef pointer_val = is_pointer_type(left_type) ? left : right;
                LLVMValueRef index_val = is_pointer_type(left_type)
                    ? gen_ir_index(blk.last_frag_blk(), right_type, right)
                    : gen_ir_index(blk.last_frag_blk(), left_type, left);
                TypeRef pointer_type = is_pointer_type(left_type) ? left_type : right_type;

                LLVMValueRef indices[] = {index_val};
                result = emit_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_memory_type_from_type(
                        get_llvm_type_from_type(pointer_type->pointed_type)
                    ),
                    pointer_val,
                    indices,
                    1,
                    "ptraddtmp"
                );
            } else {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMAdd, left, right, "addtmp");
            }
        } break;
        case TokenType::Minus: { // -
            if (is_float_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMFSub, left, right, "subtmp");
            } else if (is_pointer_type(left_type) && is_pointer_type(right_type)) {
                TypeRef pointed_type = left_type->pointed_type;
                LLVMTypeRef int_type = LLVMInt64TypeInContext(g_llvm_session.ctx);
                LLVMValueRef left_int = emit_cast(
                    unit.builder, blk.last_frag_blk(), LLVMPtrToInt, left, int_type, "ptrtointtmp"
                );
                LLVMValueRef right_int = emit_cast(
                    unit.builder, blk.last_frag_blk(), LLVMPtrToInt, right, int_type, "ptrtointtmp"
                );
                LLVMValueRef byte_diff = emit_binop(
                    unit.builder,
                    blk.last_frag_blk(),
                    LLVMSub,
                    left_int,
                    right_int,
                    "ptrdiffbytetmp"
                );
                const int elem_size_bytes = size_of_type(pointed_type);
                if (elem_size_bytes == 0) {
                    // 空复杂类型没有元素大小，差值无意义，给 0 避免除零
                    result = LLVMConstInt(int_type, 0, false);
                } else {
                    result = emit_binop(
                        unit.builder,
                        blk.last_frag_blk(),
                        LLVMSDiv,
                        byte_diff,
                        LLVMConstInt(int_type, elem_size_bytes, false),
                        "ptrdiffdivtmp"
                    );
                }
            } else if (is_pointer_type(left_type)) {
                LLVMValueRef index = gen_ir_index(blk.last_frag_blk(), right_type, right);
                LLVMValueRef neg_index =
                    emit_neg(unit.builder, blk.last_frag_blk(), index, "negtmp");
                LLVMValueRef indices[] = {neg_index};
                result = emit_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_memory_type_from_type(
                        get_llvm_type_from_type(left_type->pointed_type)
                    ),
                    left,
                    indices,
                    1,
                    "ptrsubtmp"
                );
            } else {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMSub, left, right, "subtmp");
            }
        } break;
        case TokenType::Star: { // *
            if (is_float_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMFMul, left, right, "multmp");
            } else {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMMul, left, right, "multmp");
            }
        } break;
        case TokenType::ForwardSlash: { // /
            if (is_float_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMFDiv, left, right, "divtmp");
            } else if (is_signed_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMSDiv, left, right, "divtmp");
            } else {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMUDiv, left, right, "divtmp");
            }
        } break;
        case TokenType::Percent: { // %
            if (is_float_type(left_type)) {
                ASSERT(0); // 浮点数不支持取模运算
            }

            if (is_signed_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMSRem, left, right, "modtmp");
            } else {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMURem, left, right, "modtmp");
            }
        } break;
        case TokenType::GreaterThan: { // >
            if (is_float_type(left_type)) {
                result =
                    emit_fcmp(unit.builder, blk.last_frag_blk(), LLVMRealOGT, left, right, "gttmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntUGT, left, right, "gttmp");
            } else if (is_signed_type(left_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntSGT, left, right, "gttmp");
            } else {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntUGT, left, right, "gttmp");
            }
        } break;
        case TokenType::GreaterEqual: { // >=
            if (is_float_type(left_type)) {
                result =
                    emit_fcmp(unit.builder, blk.last_frag_blk(), LLVMRealOGE, left, right, "getmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntUGE, left, right, "getmp");
            } else if (is_signed_type(left_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntSGE, left, right, "getmp");
            } else {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntUGE, left, right, "getmp");
            }
        } break;
        case TokenType::LessThan: { // <
            if (is_float_type(left_type)) {
                result =
                    emit_fcmp(unit.builder, blk.last_frag_blk(), LLVMRealOLT, left, right, "lttmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntULT, left, right, "lttmp");
            } else if (is_signed_type(left_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntSLT, left, right, "lttmp");
            } else {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntULT, left, right, "lttmp");
            }
        } break;
        case TokenType::LessEqual: { // <=
            if (is_float_type(left_type)) {
                result =
                    emit_fcmp(unit.builder, blk.last_frag_blk(), LLVMRealOLE, left, right, "letmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntULE, left, right, "letmp");
            } else if (is_signed_type(left_type)) {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntSLE, left, right, "letmp");
            } else {
                result =
                    emit_icmp(unit.builder, blk.last_frag_blk(), LLVMIntULE, left, right, "letmp");
            }
        } break;
        case TokenType::DoubleEqual: { // ==
            result = compare_two_values(blk.last_frag_blk(), left, right, left_type, false);
        } break;
        case TokenType::ExclamationEqual: { // !=
            result = compare_two_values(blk.last_frag_blk(), left, right, left_type, true);
        } break;
        case TokenType::DoubleAnd: { // &&
            result = emit_binop(unit.builder, blk.last_frag_blk(), LLVMAnd, left, right, "andtmp");
        } break;
        case TokenType::DoubleOr: { // ||
            result = emit_binop(unit.builder, blk.last_frag_blk(), LLVMOr, left, right, "ortmp");
        } break;
        case TokenType::Pipe: { // |
            result = emit_binop(unit.builder, blk.last_frag_blk(), LLVMOr, left, right, "bortmp");
        } break;
        case TokenType::And: { // & (二元)
            result = emit_binop(unit.builder, blk.last_frag_blk(), LLVMAnd, left, right, "bandtmp");
        } break;
        case TokenType::Caret: { // ^ (二元)
            result = emit_binop(unit.builder, blk.last_frag_blk(), LLVMXor, left, right, "bxortmp");
        } break;
        case TokenType::ShiftLeft: { // <<
            result = emit_binop(unit.builder, blk.last_frag_blk(), LLVMShl, left, right, "shltmp");
        } break;
        case TokenType::ShiftRight: { // >>
            // 有符号用算术右移，无符号用逻辑右移
            if (is_signed_type(left_type)) {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMAShr, left, right, "ashrtmp");
            } else {
                result =
                    emit_binop(unit.builder, blk.last_frag_blk(), LLVMLShr, left, right, "lshrtmp");
            }
        } break;

        default: {
            UNREACHABLE();
        } break;
    }

    save_llvm_val_of_inst(inst, result);
}

void LLVMGenerator::gen_ir_unary(CIRInstructionRef inst, LLVMBasicBlockMapper& blk) {
    // 如果结果已经在编译期求值得到了, 就不用生成指令了
    if (curr_func_state.ctx.result_of(inst).state == CIRResultState::WholeValue) {
        return;
    }

    auto unary_info = context()->cir_package.inst(inst).info<CIROperator::Unary>();

    auto op = unary_info.op;
    LLVMValueRef operand = get_llvm_val_of_inst(unary_info.operand_inst);
    TypeRef operand_type = curr_func_state.ctx.result_of(unary_info.operand_inst).actual_type();
    LLVMTypeRef llvm_operand_type = get_llvm_type_from_type(operand_type);

    LLVMValueRef result;

    // 一元表达式（如负号）
    if (op == TokenType::Minus) {
        if (is_float_type(operand_type)) {
            LLVMValueRef zero = LLVMConstReal(llvm_operand_type, 0.0);
            result =
                emit_binop(unit.builder, blk.last_frag_blk(), LLVMFSub, zero, operand, "fnegtmp");
        } else {
            result = emit_neg(unit.builder, blk.last_frag_blk(), operand, "negtmp");
        }
    } else if (op == TokenType::Exclamation) {
        if (is_float_type(operand_type)) {
            DEBUG_PANIC("不支持对浮点数使用逻辑非运算符");
        }

        result = emit_not(unit.builder, blk.last_frag_blk(), operand, "nottmp");
    } else if (op == TokenType::Tilde) {
        if (is_float_type(operand_type)) {
            DEBUG_PANIC("不支持对浮点数使用按位取反运算符");
        }

        result = emit_not(unit.builder, blk.last_frag_blk(), operand, "bnottmp");
    }

    save_llvm_val_of_inst(inst, result);
}
