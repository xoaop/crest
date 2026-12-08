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

void LLVMGenerator::gen_ir_binary_expr(CIRInstructionRef inst) {
    // 如果结果已经在编译期求值得到了, 就不用生成指令了
    if (result_ctx.result_of(inst).state == CIRResultState::WholeValue) {
        return;
    }

    auto binary_info = result_ctx.pkg()->inst(inst).info<CIROperator::Binary>();

    TokenType op = binary_info.op;
    CIRInstructionRef left_inst = binary_info.left_inst;
    CIRInstructionRef right_inst = binary_info.right_inst;

    LLVMValueRef left = get_llvm_val_from_inst_ref(left_inst);
    LLVMValueRef right = get_llvm_val_from_inst_ref(right_inst);

    TypeRef left_type = result_ctx.result_of(left_inst).actual_type();
    TypeRef right_type = result_ctx.result_of(right_inst).actual_type();

    LLVMValueRef result;

    switch (op) {
        case TokenType::Add: { // +
            if (is_float_type(left_type)) {
                result = LLVMBuildFAdd(unit.builder, left, right, "addtmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                LLVMValueRef pointer_val = is_pointer_type(left_type) ? left : right;
                LLVMValueRef index_val = is_pointer_type(left_type) ? right : left;
                TypeRef pointer_type = is_pointer_type(left_type) ? left_type : right_type;

                LLVMValueRef indices[] = {index_val};
                result = LLVMBuildGEP2(
                    unit.builder,
                    get_llvm_type_from_type(pointer_type->pointed_type),
                    pointer_val,
                    indices,
                    1,
                    "ptraddtmp"
                );
            } else {
                result = LLVMBuildAdd(unit.builder, left, right, "addtmp");
            }
        } break;
        case TokenType::Minus: { // -
            if (is_float_type(left_type)) {
                result = LLVMBuildFSub(unit.builder, left, right, "subtmp");
            } else if (is_pointer_type(left_type) && is_pointer_type(right_type)) {
                TypeRef pointed_type = left_type->pointed_type;
                LLVMTypeRef int_type = LLVMInt64TypeInContext(g_llvm_session.ctx);
                LLVMValueRef left_int =
                    LLVMBuildPtrToInt(unit.builder, left, int_type, "ptrtointtmp");
                LLVMValueRef right_int =
                    LLVMBuildPtrToInt(unit.builder, right, int_type, "ptrtointtmp");
                LLVMValueRef byte_diff =
                    LLVMBuildSub(unit.builder, left_int, right_int, "ptrdiffbytetmp");
                const int elem_size_bytes = size_of_type(pointed_type);
                if (elem_size_bytes == 0) {
                    // 空聚合体没有元素大小，差值无意义，给 0 避免除零
                    result = LLVMConstInt(int_type, 0, false);
                } else {
                    result = LLVMBuildSDiv(
                        unit.builder,
                        byte_diff,
                        LLVMConstInt(int_type, elem_size_bytes, false),
                        "ptrdiffdivtmp"
                    );
                }
            } else if (is_pointer_type(left_type)) {
                LLVMValueRef neg_index = LLVMBuildNeg(unit.builder, right, "negtmp");
                LLVMValueRef indices[] = {neg_index};
                result = LLVMBuildGEP2(
                    unit.builder,
                    get_llvm_type_from_type(left_type->pointed_type),
                    left,
                    indices,
                    1,
                    "ptrsubtmp"
                );
            } else {
                result = LLVMBuildSub(unit.builder, left, right, "subtmp");
            }
        } break;
        case TokenType::Star: { // *
            if (is_float_type(left_type)) {
                result = LLVMBuildFMul(unit.builder, left, right, "multmp");
            } else {
                result = LLVMBuildMul(unit.builder, left, right, "multmp");
            }
        } break;
        case TokenType::ForwardSlash: { // /
            if (is_float_type(left_type)) {
                result = LLVMBuildFDiv(unit.builder, left, right, "divtmp");
            } else if (is_signed_type(left_type)) {
                result = LLVMBuildSDiv(unit.builder, left, right, "divtmp");
            } else {
                result = LLVMBuildUDiv(unit.builder, left, right, "divtmp");
            }
        } break;
        case TokenType::Percent: { // %
            if (is_float_type(left_type)) {
                ASSERT(0); // 浮点数不支持取模运算
            }

            if (is_signed_type(left_type)) {
                result = LLVMBuildSRem(unit.builder, left, right, "modtmp");
            } else {
                result = LLVMBuildURem(unit.builder, left, right, "modtmp");
            }
        } break;
        case TokenType::GreaterThan: { // >
            if (is_float_type(left_type)) {
                result = LLVMBuildFCmp(unit.builder, LLVMRealOGT, left, right, "gttmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntUGT, left, right, "gttmp");
            } else if (is_signed_type(left_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntSGT, left, right, "gttmp");
            } else {
                result = LLVMBuildICmp(unit.builder, LLVMIntUGT, left, right, "gttmp");
            }
        } break;
        case TokenType::GreaterEqual: { // >=
            if (is_float_type(left_type)) {
                result = LLVMBuildFCmp(unit.builder, LLVMRealOGE, left, right, "getmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntUGE, left, right, "getmp");
            } else if (is_signed_type(left_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntSGE, left, right, "getmp");
            } else {
                result = LLVMBuildICmp(unit.builder, LLVMIntUGE, left, right, "getmp");
            }
        } break;
        case TokenType::LessThan: { // <
            if (is_float_type(left_type)) {
                result = LLVMBuildFCmp(unit.builder, LLVMRealOLT, left, right, "lttmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntULT, left, right, "lttmp");
            } else if (is_signed_type(left_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntSLT, left, right, "lttmp");
            } else {
                result = LLVMBuildICmp(unit.builder, LLVMIntULT, left, right, "lttmp");
            }
        } break;
        case TokenType::LessEqual: { // <=
            if (is_float_type(left_type)) {
                result = LLVMBuildFCmp(unit.builder, LLVMRealOLE, left, right, "letmp");
            } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntULE, left, right, "letmp");
            } else if (is_signed_type(left_type)) {
                result = LLVMBuildICmp(unit.builder, LLVMIntSLE, left, right, "letmp");
            } else {
                result = LLVMBuildICmp(unit.builder, LLVMIntULE, left, right, "letmp");
            }
        } break;
        case TokenType::DoubleEqual: { // ==
            result = compare_two_values(left, right, left_type, false);
        } break;
        case TokenType::ExclamationEqual: { // !=
            result = compare_two_values(left, right, left_type, true);
        } break;
        case TokenType::DoubleAnd: { // &&
            result = LLVMBuildAnd(unit.builder, left, right, "andtmp");
        } break;
        case TokenType::DoubleOr: { // ||
            result = LLVMBuildOr(unit.builder, left, right, "ortmp");
        } break;
        case TokenType::Pipe: { // |
            result = LLVMBuildOr(unit.builder, left, right, "bortmp");
        } break;
        case TokenType::And: { // & (二元)
            result = LLVMBuildAnd(unit.builder, left, right, "bandtmp");
        } break;
        case TokenType::Caret: { // ^ (二元)
            result = LLVMBuildXor(unit.builder, left, right, "bxortmp");
        } break;
        case TokenType::ShiftLeft: { // <<
            result = LLVMBuildShl(unit.builder, left, right, "shltmp");
        } break;
        case TokenType::ShiftRight: { // >>
            // 有符号用算术右移，无符号用逻辑右移
            if (is_signed_type(left_type)) {
                result = LLVMBuildAShr(unit.builder, left, right, "ashrtmp");
            } else {
                result = LLVMBuildLShr(unit.builder, left, right, "lshrtmp");
            }
        } break;

        default: {
            UNREACHABLE();
        } break;
    }

    save_llvm_val_of_inst(inst, result);
}

void LLVMGenerator::gen_ir_unary(CIRInstructionRef inst) {
    // 如果结果已经在编译期求值得到了, 就不用生成指令了
    if (result_ctx.result_of(inst).state == CIRResultState::WholeValue) {
        return;
    }

    auto unary_info = result_ctx.pkg()->inst(inst).info<CIROperator::Unary>();

    auto op = unary_info.op;
    LLVMValueRef operand = get_llvm_val_from_inst_ref(unary_info.operand_inst);
    TypeRef operand_type = result_ctx.result_of(unary_info.operand_inst).actual_type();
    LLVMTypeRef llvm_operand_type = get_llvm_type_from_type(operand_type);

    LLVMValueRef result;

    // 一元表达式（如负号）
    if (op == TokenType::Minus) {
        if (is_float_type(operand_type)) {
            LLVMValueRef zero = LLVMConstReal(llvm_operand_type, 0.0);
            result = LLVMBuildFSub(unit.builder, zero, operand, "fnegtmp");
        } else {
            result = LLVMBuildNeg(unit.builder, operand, "negtmp");
        }
    } else if (op == TokenType::Exclamation) {
        if (is_float_type(operand_type)) {
            DEBUG_PANIC("不支持对浮点数使用逻辑非运算符");
        }

        result = LLVMBuildNot(unit.builder, operand, "nottmp");
    } else if (op == TokenType::Tilde) {
        if (is_float_type(operand_type)) {
            DEBUG_PANIC("不支持对浮点数使用按位取反运算符");
        }

        result = LLVMBuildNot(unit.builder, operand, "bnottmp");
    }

    save_llvm_val_of_inst(inst, result);
}
