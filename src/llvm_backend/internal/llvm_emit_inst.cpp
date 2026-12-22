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

void LLVMGenerator::gen_ir_inst(CIRInstructionRef ref, LLVMBasicBlockMapper& blk) {
    debug_curr_gen_ref = ref;

    if (ref.is_block()) {
        UNREACHABLE();
    }

    const auto& inst = get_cir_package(pkg)->inst(ref);
    DEBUG_TRACE("gen_ir_inst ref=%{} op={}, loc= {}", ref, to_string(inst.op), inst.src_loc);

    auto op = inst.op;

    // BlockRef 要进块（块内自行决定运行时/编译期）；其余指令编译期已求值的跳过
    if (op != CIROperator::BlockRef
        && curr_func_state.ctx.result_of(ref).state == CIRResultState::WholeValue) {
        return;
    }

    switch (inst.op) {
        // 函数发射改由 gen_ir_package 两趟消费 lcir 工作表；体遍历里撞到嵌套 FunctionDecl 不再处理
        case CIROperator::FunctionDecl: {
        } break;

        case CIROperator::BlockRef: {
            auto child_blk = inst.info<CIROperator::BlockRef>().block_ref;
            // comptime 子块无运行时代码，跳过；运行时子块正常生成
            if (!get_cir_package(pkg)->block(child_blk).is_comptime) {
                gen_ir_block_in_func_block(ref, blk, true);
            }
        } break;

        // 编译期指令，不生成IR
        case CIROperator::ConstDecl:
        case CIROperator::GetOrInitUnion:
        case CIROperator::FinishUnion:
        case CIROperator::PointerType:
        case CIROperator::ArrayType:
        case CIROperator::SliceType:
        case CIROperator::AnonStructType:
        case CIROperator::TypeAscribe:
        case CIROperator::DetermineType:
        case CIROperator::DestructureCheck:
        case CIROperator::GetOrInitStruct:
        case CIROperator::StructField:
        case CIROperator::FinishStruct:
        case CIROperator::EnumDeclInit:
        case CIROperator::FieldTypeOfStruct:
        case CIROperator::FuncParamType:
        case CIROperator::TypeOfInstResult:
        case CIROperator::InstantiateFunc:
        case CIROperator::PublishReturnValue:
        case CIROperator::FuncType:
        case CIROperator::ImportPackage: {
        } break;

        // 不需要生成IR
        case CIROperator::ConstantValue:
        case CIROperator::StringLiteral:
            break;
        // 这些是运行时指令, 可能需要生成IR
        case CIROperator::StructInit: {
            auto& info = inst.info<CIROperator::StructInit>();
            TypeRef struct_type =
                info.struct_type_inst != INVALID_INST
                    ? curr_func_state.ctx.result_of(info.struct_type_inst).actual_val().type_val()
                    : curr_func_state.ctx.result_of(ref).actual_type();
            LLVMTypeRef llvm_struct_type = get_llvm_type_from_type(struct_type);

            // 没写的字段保持 0
            LLVMValueRef struct_val = LLVMConstNull(llvm_struct_type);

            FOR(info.field_init_insts) {
                auto field_inst = it;
                const isize written_index = it_index;

                LLVMValueRef field_val = get_llvm_val_of_inst(field_inst);

                unsigned field_index = (unsigned)written_index;
                if (info.field_names.count > 0
                    && info.field_names[written_index] != GLOBAL_STRING_NONE) {
                    const isize index =
                        struct_field_index(struct_type, info.field_names[written_index]);
                    ASSERT(index >= 0);
                    field_index = (unsigned)index;
                }

                const unsigned element_index =
                    llvm_struct_field_index(llvm_struct_type, (isize)field_index);

                TypeRef field_type = struct_type->struct_info.struct_fields[field_index].type;
                TypeRef value_type = curr_func_state.ctx.result_of(field_inst).actual_type();
                if (value_type && is_array_type(value_type) && is_slice_struct_type(field_type)) {
                    field_val =
                        gen_ir_cast(blk.last_frag_blk(), value_type, field_type, field_val);
                }

                struct_val = emit_insert_value(
                    unit.builder,
                    blk.last_frag_blk(),
                    struct_val,
                    field_val,
                    element_index,
                    "insertfieldtmp"
                );
            }
            save_llvm_val_of_inst(ref, struct_val);
        } break;
        case CIROperator::ArrayInit: {
            auto& info = inst.info<CIROperator::ArrayInit>();
            TypeRef array_type = curr_func_state.ctx.result_of(ref).actual_type();
            LLVMTypeRef llvm_array_type = get_llvm_type_from_type(array_type);
            LLVMValueRef array_val = LLVMGetUndef(llvm_array_type);

            FOR(info.element_insts) {
                LLVMValueRef elem_val = get_llvm_val_of_inst(it);
                array_val = emit_insert_value(
                    unit.builder,
                    blk.last_frag_blk(),
                    array_val,
                    elem_val,
                    (unsigned)it_index,
                    "insertelemtmp"
                );
            }
            save_llvm_val_of_inst(ref, array_val);
        } break;

        case CIROperator::VariableDecl: {
            gen_ir_variable_decl(ref, inst, blk);
        } break;

        case CIROperator::Binary: {
            gen_ir_binary_expr(ref, blk);
        } break;

        case CIROperator::Unary: {
            gen_ir_unary(ref, blk);
        } break;

        case CIROperator::AddrOf: {
            auto info = inst.info<CIROperator::AddrOf>();
            LLVMValueRef operand = get_llvm_val_of_inst(info.lval_inst);

            LLVMValueRef result = get_ptr_of_llvm_value(blk.last_frag_blk(), operand);
            save_llvm_val_of_inst(ref, result);
        } break;

        case CIROperator::FieldAccess: {
            auto& info = inst.info<CIROperator::FieldAccess>();

            LLVMValueRef parent_val = get_llvm_val_of_inst(info.parent_inst);
            auto& parent_res = curr_func_state.ctx.result_of(info.parent_inst);
            TypeRef logical_type = parent_res.type();
            bool is_lval = parent_res.value_kind == CIRValueKind::LValue;

            // ① LValue → load 一层得到逻辑值（union/struct 共用）
            // 但 struct/union 左值本身就是聚合体的地址，直接用于字段寻址，
            // 避免把整个结构体按值 load 出来（大结构体在 -O0 后端会爆炸）
            bool aggregate_lval_addr =
                is_lval && (is_struct_type(logical_type) || is_union_type(logical_type));
            if (is_lval && !aggregate_lval_addr) {
                parent_val = emit_load(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(logical_type),
                    parent_val,
                    "loadtmp"
                );
            }

            // union 值成员访问：取地址 → bitcast 成字段类型指针 → load（所有成员 offset 0）
            if (is_union_type(logical_type)
                || (is_pointer_type(logical_type) && is_union_type(logical_type->pointed_type))) {
                TypeRef union_type =
                    is_union_type(logical_type) ? logical_type : logical_type->pointed_type;

                TypeRef field_type = union_field_type(union_type, info.field_name);
                ASSERT(field_type != nullptr);

                // 指针或左值地址直接使用；非左值聚合值才需要落临时 alloca 取地址
                LLVMValueRef addr =
                    (is_pointer_type(logical_type) || aggregate_lval_addr)
                        ? parent_val
                        : get_ptr_of_llvm_value(blk.last_frag_blk(), parent_val, true);
                LLVMValueRef typed_ptr = emit_cast(
                    unit.builder,
                    blk.last_frag_blk(),
                    LLVMBitCast,
                    addr,
                    LLVMPointerType(get_llvm_type_from_type(field_type), 0),
                    "unionfieldptrtmp"
                );
                LLVMValueRef field_val = emit_load(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(field_type),
                    typed_ptr,
                    "unionfieldtmp"
                );
                save_llvm_val_of_inst(ref, field_val);
                break;
            }

            // ② 如果逻辑类型是 *StructType → 得到指向结构体的指针
            TypeRef struct_type = nullptr;
            LLVMValueRef struct_ptr = nullptr;
            if (is_pointer_type(logical_type) && is_struct_type(logical_type->pointed_type)) {
                struct_type = logical_type->pointed_type;
                struct_ptr = parent_val;
            } else {
                struct_type = logical_type;
                if (aggregate_lval_addr) {
                    struct_ptr = parent_val;
                }
            }
            ASSERT(struct_type != nullptr && is_struct_type(struct_type));

            isize field_idx = -1;
            if (info.field_name == GLOBAL_STRING_NONE) {
                // get_field：下标在分析期已定为编译期常量
                field_idx = static_cast<isize>(
                    curr_func_state.ctx.result_of(info.field_index_inst).actual_val().integer_val()
                );
            } else {
                FOR(struct_type->struct_info.struct_fields) {
                    if (it.name == info.field_name) {
                        field_idx = it_index;
                        break;
                    }
                }
            }
            ASSERT(field_idx != -1);

            LLVMValueRef field_val = nullptr;
            if (struct_ptr != nullptr) {
                LLVMValueRef field_ptr = emit_struct_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(struct_type),
                    struct_ptr,
                    llvm_struct_field_index(get_llvm_type_from_type(struct_type), field_idx),
                    "fieldptrtmp"
                );
                TypeRef field_type = struct_type->struct_info.struct_fields[field_idx].type;
                field_val = emit_load(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(field_type),
                    field_ptr,
                    "fieldtmp"
                );
            } else {
                field_val = emit_extract_value(
                    unit.builder,
                    blk.last_frag_blk(),
                    parent_val,
                    llvm_struct_field_index(get_llvm_type_from_type(struct_type), field_idx),
                    "fieldtmp"
                );
            }
            save_llvm_val_of_inst(ref, field_val);
        } break;

        case CIROperator::FieldPtr: {
            auto& info = inst.info<CIROperator::FieldPtr>();
            LLVMValueRef struct_ptr = get_llvm_val_of_inst(info.parent_inst);
            auto& parent_res = curr_func_state.ctx.result_of(info.parent_inst);
            TypeRef actual_type = parent_res.actual_type();
            bool is_lval = parent_res.value_kind == CIRValueKind::LValue;

            // ① LValue 的逻辑类型是指针：槽里装的是指针本身，先 load 出来
            TypeRef logical_type = parent_res.type();
            if (is_lval && is_pointer_type(logical_type)) {
                struct_ptr = emit_load(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(logical_type),
                    struct_ptr,
                    "loadptr"
                );
                is_lval = false;
                actual_type = logical_type;
            }

            // ② union 分支：bitcast 指针（所有成员 offset 0）
            if ((is_pointer_type(actual_type) && is_union_type(actual_type->pointed_type))
                || (is_lval && is_union_type(actual_type))) {
                TypeRef union_type =
                    (is_pointer_type(actual_type) && is_union_type(actual_type->pointed_type))
                        ? actual_type->pointed_type
                        : actual_type;

                TypeRef field_type = union_field_type(union_type, info.field_name);
                ASSERT(field_type != nullptr);

                LLVMValueRef field_ptr = emit_cast(
                    unit.builder,
                    blk.last_frag_blk(),
                    LLVMBitCast,
                    struct_ptr,
                    LLVMPointerType(get_llvm_type_from_type(field_type), 0),
                    "unionfieldptrtmp"
                );
                save_llvm_val_of_inst(ref, field_ptr);
                break;
            }

            // ② 确定结构体类型并 GEP
            TypeRef struct_type = nullptr;
            if (is_pointer_type(actual_type) && is_struct_type(actual_type->pointed_type)) {
                struct_type = actual_type->pointed_type;
            } else if (is_lval && is_struct_type(actual_type)) {
                // LValue 但 actual_type 不是指针（actual_type 未按 *T 规范），
                // LLVM 值隐含是指向 actual_type 的指针
                struct_type = actual_type;
            }
            ASSERT(struct_type != nullptr);

            isize field_idx = -1;
            FOR(struct_type->struct_info.struct_fields) {
                if (it.name == info.field_name) {
                    field_idx = it_index;
                    break;
                }
            }
            ASSERT(field_idx != -1);

            LLVMValueRef field_ptr = emit_struct_gep(
                unit.builder,
                blk.last_frag_blk(),
                get_llvm_type_from_type(struct_type),
                struct_ptr,
                llvm_struct_field_index(get_llvm_type_from_type(struct_type), field_idx),
                "fieldptrtmp"
            );
            save_llvm_val_of_inst(ref, field_ptr);
        } break;

        case CIROperator::Index: {
            auto& info = inst.info<CIROperator::Index>();
            LLVMValueRef array_val = get_llvm_val_of_inst(info.array_inst);
            LLVMValueRef index_val = get_llvm_val_of_inst(info.index_inst);
            // LValue 操作数的 actual_type 是指针（*[]u8），类型分派用逻辑类型 type()
            TypeRef array_type = curr_func_state.ctx.result_of(info.array_inst).type();

            LLVMValueRef indices[2] = {nullptr};
            LLVMValueRef elem_ptr = nullptr;
            bool array_is_ptr = LLVMGetTypeKind(LLVMTypeOf(array_val)) == LLVMPointerTypeKind;

            if (is_array_type(array_type)) {
                LLVMValueRef array_ptr =
                    array_is_ptr ? array_val
                                 : get_ptr_of_llvm_value(blk.last_frag_blk(), array_val, true);
                indices[0] = LLVMConstInt(LLVMInt32TypeInContext(g_llvm_session.ctx), 0, 0);
                indices[1] = index_val;
                elem_ptr = emit_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(array_type),
                    array_ptr,
                    indices,
                    2,
                    "arrayelemptrtmp"
                );
            } else if (is_slice_struct_type(array_type)) {
                LLVMValueRef slice_val = array_is_ptr ? emit_load(
                                                            unit.builder,
                                                            blk.last_frag_blk(),
                                                            get_llvm_type_from_type(array_type),
                                                            array_val,
                                                            "loadslicetmp"
                                                        )
                                                      : array_val;
                LLVMValueRef data_raw = emit_extract_value(
                    unit.builder,
                    blk.last_frag_blk(),
                    slice_val,
                    llvm_struct_field_index(get_llvm_type_from_type(array_type), 0),
                    "slicedataptrtmp"
                );
                TypeRef data_ptr_type = array_type->struct_info.struct_fields[0].type;
                LLVMTypeRef data_ptr_llvm_type = get_llvm_type_from_type(data_ptr_type);
                LLVMValueRef data_typed_ptr = emit_cast(
                    unit.builder,
                    blk.last_frag_blk(),
                    LLVMBitCast,
                    data_raw,
                    data_ptr_llvm_type,
                    "slicedatatypedptrtmp"
                );
                indices[0] = index_val;
                elem_ptr = emit_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(data_ptr_type->pointed_type),
                    data_typed_ptr,
                    indices,
                    1,
                    "sliceelemptrtmp"
                );
            } else {
                UNREACHABLE();
            }

            TypeRef val_type = curr_func_state.ctx.result_of(ref).actual_type();
            LLVMValueRef loaded = emit_load(
                unit.builder,
                blk.last_frag_blk(),
                get_llvm_type_from_type(val_type),
                elem_ptr,
                "loadindextmp"
            );
            save_llvm_val_of_inst(ref, loaded);
        } break;

        case CIROperator::IndexPtr: {
            auto& info = inst.info<CIROperator::IndexPtr>();
            LLVMValueRef array_val = get_llvm_val_of_inst(info.array_inst);
            LLVMValueRef index_val = get_llvm_val_of_inst(info.index_inst);
            // LValue 操作数的 actual_type 是指针（*[]u8），类型分派用逻辑类型 type()
            TypeRef array_type = curr_func_state.ctx.result_of(info.array_inst).type();

            LLVMValueRef indices[2] = {nullptr};
            LLVMValueRef elem_ptr = nullptr;
            bool array_is_ptr = LLVMGetTypeKind(LLVMTypeOf(array_val)) == LLVMPointerTypeKind;

            if (is_array_type(array_type)) {
                LLVMValueRef array_ptr =
                    array_is_ptr ? array_val
                                 : get_ptr_of_llvm_value(blk.last_frag_blk(), array_val, true);
                indices[0] = LLVMConstInt(LLVMInt32TypeInContext(g_llvm_session.ctx), 0, 0);
                indices[1] = index_val;
                elem_ptr = emit_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(array_type),
                    array_ptr,
                    indices,
                    2,
                    "arrayelemptrtmp"
                );
            } else if (is_slice_struct_type(array_type)) {
                LLVMValueRef slice_val = array_is_ptr ? emit_load(
                                                            unit.builder,
                                                            blk.last_frag_blk(),
                                                            get_llvm_type_from_type(array_type),
                                                            array_val,
                                                            "loadslicetmp"
                                                        )
                                                      : array_val;
                LLVMValueRef data_raw = emit_extract_value(
                    unit.builder,
                    blk.last_frag_blk(),
                    slice_val,
                    llvm_struct_field_index(get_llvm_type_from_type(array_type), 0),
                    "slicedataptrtmp"
                );
                TypeRef data_ptr_type = array_type->struct_info.struct_fields[0].type;
                LLVMTypeRef data_ptr_llvm_type = get_llvm_type_from_type(data_ptr_type);
                LLVMValueRef data_typed_ptr = emit_cast(
                    unit.builder,
                    blk.last_frag_blk(),
                    LLVMBitCast,
                    data_raw,
                    data_ptr_llvm_type,
                    "slicedatatypedptrtmp"
                );
                indices[0] = index_val;
                elem_ptr = emit_gep(
                    unit.builder,
                    blk.last_frag_blk(),
                    get_llvm_type_from_type(data_ptr_type->pointed_type),
                    data_typed_ptr,
                    indices,
                    1,
                    "sliceelemptrtmp"
                );
            } else {
                UNREACHABLE();
            }

            save_llvm_val_of_inst(ref, elem_ptr);
        } break;

        case CIROperator::Call: {
            auto& info = inst.info<CIROperator::Call>();
            gen_ir_inst_call(info, ref, blk);
        } break;

        case CIROperator::Cast: {
            if (curr_func_state.ctx.result_of(ref).state == CIRResultState::WholeValue) {
                return;
            }

            auto& info = inst.info<CIROperator::Cast>();

            LLVMValueRef expr_val = get_llvm_val_of_inst(info.expr_inst);
            TypeRef from_type = curr_func_state.ctx.result_of(info.expr_inst).actual_type();

            // TODO: 可以直接获取result.actual_type()也行, 不用现在那么麻烦
            TypeRef to_type =
                curr_func_state.ctx.result_of(info.target_type_inst).actual_val().type_val();

            LLVMValueRef result = gen_ir_cast(blk.last_frag_blk(), from_type, to_type, expr_val);
            save_llvm_val_of_inst(ref, result);
        } break;

        case CIROperator::CondBr: {
            auto& info = inst.info<CIROperator::CondBr>();

            // @todo: hack
            // 短路 &&/|| 且 cond 编译期已知：死分支不生成（与分析端跳过一致），
            // 直接无条件跳活分支，活分支的带值 break 由 result_blk 汇合。
            if (info.is_short_circuit
                && curr_func_state.ctx.result_of(info.condition_inst).state
                       == CIRResultState::WholeValue) {
                bool cond =
                    curr_func_state.ctx.result_of(info.condition_inst).actual_val().bool_val();

                CIRBlockRef live_blk = cond ? info.true_block : info.false_block;
                ASSERT(live_blk != INVALID_BLOCK);

                gen_ir_block_in_func_block(
                    CIRInstructionRef{live_blk, get_cir_package(pkg)}, blk, false
                );
                auto *live_mapper = mapper(live_blk);
                emit_br(unit.builder, blk.last_frag_blk(), live_mapper->first_frag_blk());

                auto& parent_mapper = blk;
                auto merge_bb = parent_mapper.add_frag_blk("condbr.merge");
                emit_br_when_no_br(unit.builder, live_mapper->exit_blk(), merge_bb);

                break;
            }

            LLVMValueRef cond_val = get_llvm_val_of_inst(info.condition_inst);

            // then/else 是独立 Block（各占一个 slot），自身接线由 connect_to_parent=false 处理
            // 用单参构造（inst_index = INVALID_INST_INDEX
            // 的"块级引用"），gen_ir_block_in_func_block 据此跳过 inst 解引用
            gen_ir_block_in_func_block(
                CIRInstructionRef{info.true_block, get_cir_package(pkg)}, blk, false
            );
            gen_ir_block_in_func_block(
                CIRInstructionRef{info.false_block, get_cir_package(pkg)}, blk, false
            );

            auto *true_mapper = mapper(info.true_block);
            auto *false_mapper = mapper(info.false_block);

            LLVMBasicBlockRef true_bb = true_mapper->first_frag_blk();
            LLVMBasicBlockRef false_bb = false_mapper->first_frag_blk();

            emit_cond_br(unit.builder, blk.last_frag_blk(), cond_val, true_bb, false_bb);

            auto& parent_mapper = blk;
            auto merge_bb = parent_mapper.add_frag_blk("condbr.merge");

            LLVMBasicBlockRef true_exit = true_mapper->exit_blk();
            emit_br_when_no_br(unit.builder, true_exit, merge_bb);

            LLVMBasicBlockRef false_exit = false_mapper->exit_blk();
            emit_br_when_no_br(unit.builder, false_exit, merge_bb);
        } break;

        case CIROperator::IfExpr: {
            auto& info = inst.info<CIROperator::IfExpr>();

            // cond 编译期已知：只生成活臂（死臂没有结果），IfExpr 值透传活臂块的值
            if (curr_func_state.ctx.result_of(info.condition_inst).state
                == CIRResultState::WholeValue) {
                bool cond =
                    curr_func_state.ctx.result_of(info.condition_inst).actual_val().bool_val();

                CIRBlockRef live_blk = cond ? info.true_block : info.false_block;
                ASSERT(live_blk != INVALID_BLOCK);

                gen_ir_block_in_func_block(
                    CIRInstructionRef{live_blk, get_cir_package(pkg)}, blk, false
                );
                auto *live_mapper = mapper(live_blk);
                emit_br(unit.builder, blk.last_frag_blk(), live_mapper->first_frag_blk());

                auto& parent_mapper = blk;
                auto merge_bb = parent_mapper.add_frag_blk("ifexpr.merge");
                emit_br_when_no_br(unit.builder, live_mapper->exit_blk(), merge_bb);

                // 活臂块的值 = 它的带值 break（存在块句柄）；void if 表达式不透传
                if (curr_func_state.ctx.result_of(ref).actual_type()->kind != Type_void) {
                    save_llvm_val_of_inst(
                        ref, get_llvm_val_of_inst(CIRInstructionRef{live_blk, get_cir_package(pkg)})
                    );
                }
                break;
            }

            LLVMValueRef cond_val = get_llvm_val_of_inst(info.condition_inst);

            // 两臂是独立 Block，自身接线由 connect_to_parent=false 处理
            gen_ir_block_in_func_block(
                CIRInstructionRef{info.true_block, get_cir_package(pkg)}, blk, false
            );
            gen_ir_block_in_func_block(
                CIRInstructionRef{info.false_block, get_cir_package(pkg)}, blk, false
            );

            auto *true_mapper = mapper(info.true_block);
            auto *false_mapper = mapper(info.false_block);

            emit_cond_br(
                unit.builder,
                blk.last_frag_blk(),
                cond_val,
                true_mapper->first_frag_blk(),
                false_mapper->first_frag_blk()
            );

            auto& parent_mapper = blk;
            auto merge_bb = parent_mapper.add_frag_blk("ifexpr.merge");

            LLVMBasicBlockRef true_exit = true_mapper->exit_blk();
            LLVMBasicBlockRef false_exit = false_mapper->exit_blk();

            // 两臂写同一个入口槽，merge 处 load；不手工建 φ，mem2reg 需要时会自动插。
            // 臂值存在臂块句柄上（gen_ir_block_in_func_block 收尾时 save）。void if 表达式不建槽。
            if (curr_func_state.ctx.result_of(ref).actual_type()->kind != Type_void) {
                LLVMValueRef true_val =
                    get_llvm_val_of_inst(CIRInstructionRef{info.true_block, get_cir_package(pkg)});
                LLVMValueRef false_val =
                    get_llvm_val_of_inst(CIRInstructionRef{info.false_block, get_cir_package(pkg)});
                LLVMTypeRef val_type = LLVMTypeOf(true_val);
                LLVMValueRef slot = emit_alloca_before_last_inst_which_is_br(
                    unit.builder, curr_func_state.entry, "ifexpr.slot", val_type
                );

                emit_store(unit.builder, true_exit, true_val, slot);
                emit_br_when_no_br(unit.builder, true_exit, merge_bb);

                emit_store(unit.builder, false_exit, false_val, slot);
                emit_br_when_no_br(unit.builder, false_exit, merge_bb);

                save_llvm_val_of_inst(
                    ref, emit_load(unit.builder, merge_bb, val_type, slot, "ifexpr_val")
                );
            } else {
                emit_br_when_no_br(unit.builder, true_exit, merge_bb);
                emit_br_when_no_br(unit.builder, false_exit, merge_bb);
            }
        } break;

        case CIROperator::Break: {
            const auto& br_info = inst.info<CIROperator::Break>();
            gen_ir_inst_break(br_info, br_info.info_for_backend.is_return_break, blk);
        } break;

        case CIROperator::LoadLValToRVal: {
            auto& info = inst.info<CIROperator::LoadLValToRVal>();
            LLVMValueRef ptr = get_llvm_val_of_inst(info.ptr_inst);

            const auto& load_result = curr_func_state.ctx.result_of(ref);
            const TypeRef val_type = load_result.actual_type();
            const LLVMValueRef loaded = emit_load(
                unit.builder, blk.last_frag_blk(), get_llvm_type_from_type(val_type), ptr, "loadtmp"
            );
            save_llvm_val_of_inst(ref, loaded);
        } break;

        case CIROperator::Deref: {
            auto& info = inst.info<CIROperator::Deref>();
            LLVMValueRef ptr = get_llvm_val_of_inst(info.operand_inst);
            const auto& result = curr_func_state.ctx.result_of(info.operand_inst);
            const TypeRef pointed_type = result.actual_type()->pointed_type;

            // 函数指针：opaque pointer 下函数值即指针本身，解引用不 load（函数类型 unsized，load
            // 不了）
            if (is_function_type(pointed_type)) {
                save_llvm_val_of_inst(ref, ptr);
                break;
            }

            // 从 alloca 加载完整的指针值（*T），作为 Store 的目标地址
            const LLVMValueRef addr = emit_load(
                unit.builder,
                blk.last_frag_blk(),
                get_llvm_type_from_type(pointed_type),
                ptr,
                "derefptr"
            );
            save_llvm_val_of_inst(ref, addr);
        } break;

        case CIROperator::Store: {
            auto& info = inst.info<CIROperator::Store>();

            // 泛型运行时调用：comptime 结果是 type value，实际运行时值由 LLVM 单态化提供
            auto& val_result = curr_func_state.ctx.result_of(info.value_inst);
            if (val_result.state == CIRResultState::WholeValue) {
                Value v = val_result.actual_val();
                if (v.type == type_type()) {
                    break; // 跳过 comptime Store，由单态化生成
                }
            }

            LLVMValueRef ptr = get_llvm_val_of_inst(info.var_inst);
            LLVMValueRef val = get_llvm_val_of_inst(info.value_inst);

            TypeRef from_type = curr_func_state.ctx.result_of(info.value_inst).actual_type();
            TypeRef to_type = curr_func_state.ctx.result_of(info.var_inst).actual_type();

            // TODO: 统一数组→切片隐式转换的调用点
            if (from_type && to_type && is_array_type(from_type) && is_slice_struct_type(to_type)) {
                val = gen_ir_cast(blk.last_frag_blk(), from_type, to_type, val);
            }

            emit_store(unit.builder, blk.last_frag_blk(), val, ptr);
        } break;

        case CIROperator::IdentRef: {
            auto sym = inst.info<CIROperator::IdentRef>().symbol;

            LLVMValueRef alloca = look_up_local_vals(&syms, sym);
            if (alloca == nullptr && sym != SymbolInfoRef::INVALID_REF) {
                // 全局变量：声明指令的 LLVM 值就是全局指针
                LLVMValueRef *global_val = xp_hash_map_get(inst_llvm_vals, sym->val_as_inst_key());
                if (global_val != nullptr) {
                    alloca = *global_val;
                }
            }
            ASSERT(alloca != nullptr);

            save_llvm_val_of_inst(ref, alloca);
        } break;

        case CIROperator::IdentVal: {
            auto sym_ref = inst.info<CIROperator::IdentVal>().symbol;
            SymbolInfo& sym = *sym_ref;

            auto r = sym.result();
            if (r.state >= CIRResultState::OnlyType && is_function_type(r.type())) {
                LLVMValueRef func_val = look_up_local_vals(&syms, sym_ref);
                ASSERT(func_val != nullptr);
                save_llvm_val_of_inst(ref, func_val);
            }
        } break;
    }
}

void LLVMGenerator::gen_ir_inst_call(
    const CIRCallInfo& info, const CIRInstructionRef ref, LLVMBasicBlockMapper& blk
) {
    // 纯编译期函数没有运行时符号，调用已在分析期求值，不生成
    auto& called_res = curr_func_state.ctx.result_of(info.called_thing);
    if (called_res.state == CIRResultState::WholeValue
        && is_function_type(called_res.actual_val().type)) {
        if (called_res.actual_val()
                .func_val()
                .func_key.inst()
                .info<CIROperator::FunctionDecl>()
                .is_comptime) {
            return;
        }
    }

    TypeRef called_type = called_res.actual_type();
    TypeRef func_type = is_pointer_type(called_type) ? called_type->pointed_type : called_type;
    ASSERT(is_function_type(func_type));

    // extern_C 被调方走 C ABI（>8 字节复杂类型按指针传、sret 返回）。
    // 标记挂在函数类型上：具名调用和经指针调用用同一条判据。
    const bool callee_is_extern_c = func_type->function_info.is_extern_c;

    ABIFunctionPlan abi_plan;
    LLVMTypeRef fn_type = nullptr;

    if (callee_is_extern_c) {
        abi_plan = make_c_abi_plan(func_type, current_abi(context()->target.os));
        fn_type = abi_plan.fn_type;
    } else {
        fn_type = get_llvm_type_from_type(func_type);
    }

    LLVMValueRef callee = get_llvm_val_of_inst(info.called_thing);

    // sret：复杂类型返回走隐藏出参，调用方分配缓冲，指针作为首参传进去
    LLVMValueRef sret_slot =
        callee_is_extern_c ? gen_ir_sret_slot_by_abi(blk.last_frag_blk(), abi_plan) : nullptr;

    Array<LLVMValueRef> args =
        make_array_capacity<LLVMValueRef>(stage_allocator(), info.arg_insts.count + 2);
    if (sret_slot != nullptr) {
        args.push_back(sret_slot);
    }

    FOR(info.arg_insts) {
        LLVMValueRef arg_val = get_llvm_val_of_inst(it);

        TypeRef arg_type = curr_func_state.ctx.result_of(it).actual_type();
        TypeRef param_type = it_index < func_type->function_info.param_types.count
                                 ? func_type->function_info.param_types[it_index]
                                 : nullptr;

        // TODO: 统一数组→切片隐式转换的调用点
        if (is_array_type(arg_type) && is_slice_struct_type(param_type)) {
            arg_val = gen_ir_cast(blk.last_frag_blk(), arg_type, param_type, arg_val);
        }

        if (is_var_arg_function(func_type) && it_index >= get_fixed_param_count(func_type)) {
            if (arg_type == easy_type(Type_f32)) {
                arg_val = gen_ir_cast(blk.last_frag_blk(), arg_type, easy_type(Type_f64), arg_val);
            } else if (
                arg_type == easy_type(Type_i8) || arg_type == easy_type(Type_u8)
                || arg_type == easy_type(Type_i16) || arg_type == easy_type(Type_u16)
                || arg_type == easy_type(Type_bool)
            ) {
                arg_val = gen_ir_cast(blk.last_frag_blk(), arg_type, easy_type(Type_i32), arg_val);
            }
            args.push_back(arg_val);
        } else if (callee_is_extern_c && it_index < abi_plan.params.count) {
            Array<LLVMValueRef> abi_args = gen_ir_call_args_by_abi(
                blk.last_frag_blk(), abi_plan, abi_plan.params[it_index], arg_val
            );
            FOR(abi_args) args.push_back(it);
        } else {
            args.push_back(arg_val);
        }
    }

    TypeRef return_type = curr_func_state.ctx.result_of(ref).actual_type();
    // 返回 void 的调用不能带名字（LLVM 会校验失败）
    char const *name = "";
    if (LLVMGetTypeKind(LLVMGetReturnType(fn_type)) != LLVMVoidTypeKind) {
        name = (return_type && return_type->kind == Type_void) ? "" : "calltmp";
    }
    LLVMValueRef result = emit_call(
        unit.builder, blk.last_frag_blk(), fn_type, callee, args.data, (unsigned)args.count, name
    );

    if (callee_is_extern_c) {
        apply_c_abi_attrs(result, abi_plan, true);
        result = gen_ir_call_result_by_abi(blk.last_frag_blk(), abi_plan, result, sret_slot);
    }

    save_llvm_val_of_inst(ref, result);
}

// Break 有两个目标：函数体块（= 函数出口）和其它块（块值 / 提前跳出）。
// 出口是 Break 的一种，CIR 里没有独立的 return 指令。

void LLVMGenerator::gen_ir_variable_decl(
    CIRInstructionRef ref, const CIRInstruction& inst, LLVMBasicBlockMapper& blk
) {
    ASSERT(inst.op == CIROperator::VariableDecl);

    // 1. 分配空间
    TypeRef var_type = curr_func_state.ctx.result_of(ref).actual_type();
    LLVMValueRef alloca = emit_alloca_before_last_inst_which_is_br(
        unit.builder,
        curr_func_state.entry,
        get_global_string(inst.info<CIROperator::VariableDecl>().name),
        get_llvm_type_from_type(var_type),
        static_cast<unsigned>(type_align_of(var_type))
    );
    // 2. 如果有初始值，生成初始值 IR 并存储

    if (inst.info<CIROperator::VariableDecl>().no_zero_init) {
        // 无初始化, 不做处理

        // 无事发生
    } else {
        // 零初始化

        LLVMTypeRef var_type =
            get_llvm_type_from_type(curr_func_state.ctx.result_of(ref).actual_type());
        LLVMValueRef zero_value = LLVMConstNull(var_type);
        emit_store(unit.builder, blk.last_frag_blk(), zero_value, alloca);
    }

    auto arg_slot_count = curr_func_state.func_info.arg_decl_insts.count;

    // 如果这是函数的参数 (slot >= 0), 则应把函数入参存入该 alloca 而不是保持零初始化。
    // Alloc_Var 在为函数参数分配时会给出 slot (0,1,2...)。此处尝试从当前函数中读取对应参数。
    if (inst.info<CIROperator::VariableDecl>().slot < arg_slot_count) {
        unsigned param_idx = (unsigned)inst.info<CIROperator::VariableDecl>().slot;

        // extern_C 定义：LLVM 参数是 ABI 形状（sret 占首位、复杂类型拆块、大复杂类型是指针），
        // 按 plan 拼回源码参数的值再存进 alloca
        LLVMValueRef param_val = nullptr;

        if (curr_func_state.c_abi_def) {
            param_val = gen_ir_param_value_by_abi(
                blk.last_frag_blk(), *curr_func_state.c_abi_def, param_idx
            );
        } else {
            // LLVMGetParam 在 C API 中按索引取得函数参数
            param_val = LLVMGetParam(curr_func_state.curr_function, param_idx);
        }

        emit_store(unit.builder, blk.last_frag_blk(), param_val, alloca);
    }

    add_local_val(&syms, inst.info<CIROperator::VariableDecl>().symbol, alloca);
    save_llvm_val_of_inst(ref, alloca);
}

void LLVMGenerator::gen_ir_inst_break(
    const CIRBreakInfo& info, bool is_return, LLVMBasicBlockMapper& blk
) {
    const auto target_block = info.break_block;
    const auto break_val_ref = info.break_value_inst;

    if (is_return) {
        // 出口：CIR 用 Break 表达，没有独立的 return 指令
        if (curr_func_state.c_abi_def) {
            LLVMValueRef ret_val =
                break_val_ref == INVALID_INST ? nullptr : get_llvm_val_of_inst(break_val_ref);

            gen_ir_ret_by_abi(blk.last_frag_blk(), *curr_func_state.c_abi_def, ret_val);
        } else if (break_val_ref != INVALID_INST) {
            emit_ret(unit.builder, blk.last_frag_blk(), get_llvm_val_of_inst(break_val_ref));
        } else {
            emit_ret_void(unit.builder, blk.last_frag_blk());
        }
    } else {
        // block break：跳转到 target_block 的 exit_blk
        // 句柄 {blk,-1}（if 表达式臂）直接取 block_ref；真实 BlockRef 指令才 deref
        auto target_blk_ref =
            (target_block.inst_index == INVALID_INST_INDEX)
                ? target_block.block_ref
                : get_cir_package(pkg)->inst(target_block).info<CIROperator::BlockRef>().block_ref;
        auto target_block_mapper = mapper(target_blk_ref);
        LLVMBasicBlockRef target_block_exit = target_block_mapper->exit_blk();

        // 带值 break：把值写进目标块的结果槽。槽在入口块，出口统一 load，不手工建 φ。
        if (break_val_ref != INVALID_INST
            && curr_func_state.ctx.result_of(target_block).state != CIRResultState::WholeValue) {
            LLVMValueRef v = get_llvm_val_of_inst(break_val_ref);
            if (target_block_mapper->result_slot == nullptr) {
                target_block_mapper->result_type = LLVMTypeOf(v);
                target_block_mapper->result_slot = emit_alloca_before_last_inst_which_is_br(
                    unit.builder,
                    curr_func_state.entry,
                    "break.slot",
                    target_block_mapper->result_type
                );
            }
            emit_store(unit.builder, blk.last_frag_blk(), v, target_block_mapper->result_slot);
        }
        emit_br(unit.builder, blk.last_frag_blk(), target_block_exit);
    }

    // 死代码隔离：br 后的指令不可达，创建新 fragment block 承接
    blk.add_frag_blk("after_break");
}
