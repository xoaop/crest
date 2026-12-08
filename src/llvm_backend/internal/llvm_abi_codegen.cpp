// C ABI 边界在 LLVM IR 层的降级。
//
// llvm_abi.cpp 管“规则”：平台分类、签名计划、参数属性，纯计算、不生成 IR。
// 本文件管“落地”：按 plan 在源码形状与 ABI 形状之间搬运参数和返回值。
//
//   定义点（callee）：gen_ir_param_value_by_abi / gen_ir_ret_by_abi
//   调用点（caller）：gen_ir_sret_slot_by_abi / gen_ir_call_args_by_abi / gen_ir_call_result_by_abi
//   公共搬运：gen_ir_aggregate_address / gen_ir_aggregate_value / gen_ir_load_chunks /
//   gen_ir_store_chunks
//
// 只有 extern_C 边界用到这些；Crest 内部调用两边自洽，不受影响。

#include "internal/llvm_generator.hpp"
#include "internal/llvm_abi.hpp"

#include "context.hpp"
#include "llvm_generate_ir.hpp"

#include "llvm-c/Core.h"

// ── 聚合体在内存与 IR 值之间的搬运 ──────────────────────────────────────

// 把聚合实参落成内存地址。
// 实参在 LLVM 里可能是内存地址（局部变量、Deref 等），也可能是聚合值
// （常量 struct 走 LLVMConstNamedStruct）。C ABI 降级需要按字节读块或传指针，
// 所以先统一成地址——clang 也是这么做的。
LLVMValueRef LLVMGenerator::gen_ir_aggregate_address(LLVMValueRef val, TypeRef source_type) {
    if (LLVMGetTypeKind(LLVMTypeOf(val)) == LLVMPointerTypeKind) {
        return val;
    }

    LLVMTypeRef t = LLVMTypeOf(val);

    LLVMValueRef addr = insert_alloca_before_last_inst_which_is_br(
        curr_state.entry, "abitmp", t, static_cast<unsigned>(type_align_of(source_type))
    );
    LLVMBuildStore(unit.builder, val, addr);

    return addr;
}

// 反过来：地址 / 聚合值统一成聚合值（值原样返回，地址才 load）
LLVMValueRef LLVMGenerator::gen_ir_aggregate_value(LLVMValueRef val, LLVMTypeRef agg_type) {
    if (LLVMGetTypeKind(LLVMTypeOf(val)) == LLVMPointerTypeKind) {
        return LLVMBuildLoad2(unit.builder, agg_type, val, "abiload");
    }

    return val;
}

// 寄存器类聚合体在内存和 IR 参数/返回值之间按 8 字节块转换。
// 块内偏移按 k*8 写死，聚合字段仍按语言布局分类。
// 对齐显式按 1 写，避免后端从 GEP 推出高于实际布局的假设。
LLVMValueRef LLVMGenerator::gen_ir_chunk_address(LLVMValueRef base, int k) {
    LLVMTypeRef i8_t = LLVMInt8TypeInContext(g_llvm_session.ctx);
    LLVMTypeRef i64_t = LLVMInt64TypeInContext(g_llvm_session.ctx);

    LLVMValueRef off = LLVMConstInt(i64_t, (u64)(k * 8), 0);

    return LLVMBuildInBoundsGEP2(unit.builder, i8_t, base, &off, 1, "abiptr");
}

Array<LLVMValueRef>
LLVMGenerator::gen_ir_load_chunks(LLVMValueRef base, LLVMTypeRef const *types, int n) {
    auto out = make_array_capacity<LLVMValueRef>(stage_allocator(), n);

    for (int k = 0; k < n; k++) {
        LLVMValueRef chunk =
            LLVMBuildLoad2(unit.builder, types[k], gen_ir_chunk_address(base, k), "abichunk");
        LLVMSetAlignment(chunk, 1);

        out.push_back(chunk);
    }

    return out;
}

void LLVMGenerator::gen_ir_store_chunks(LLVMValueRef base, LLVMValueRef const *vals, int n) {
    for (int k = 0; k < n; k++) {
        LLVMValueRef st = LLVMBuildStore(unit.builder, vals[k], gen_ir_chunk_address(base, k));
        LLVMSetAlignment(st, 1);
    }
}

// ── 定义点 ─────────────────────────────────────────────────────────────

// 入口：extern_C 定义的形参在 IR 里是 ABI 形状——sret 占首位、聚合拆成 1~2 块、
// 按值传的大聚合是一个指针。这里按 plan 拼回源码参数的值，调用方再存进参数 alloca。
LLVMValueRef LLVMGenerator::gen_ir_param_value_by_abi(const ABIFunctionPlan& plan, unsigned slot) {
    // IR 参数下标 = sret 占位 + 前面各形参占的 LLVM 参数个数（源码下标 ≠ IR 下标）
    unsigned idx = plan.sret ? 1 : 0;
    for (unsigned i = 0; i < slot && i < (unsigned)plan.params.count; i++) {
        idx += (unsigned)plan.params[i].ntypes;
    }

    ASSERT(slot < (unsigned)plan.params.count);
    const ABIParamPlan& pp = plan.params[slot];

    switch (pp.kind) {
        case ABIParamPlan::Kind::Scalar:
            return LLVMGetParam(curr_state.curr_function, idx);

        case ABIParamPlan::Kind::ByValPtr: {
            // 指针传参：SysV 的 byval 由后端复制，MS x64 拿的就是调用方的副本，直接读出值
            LLVMValueRef ptr = LLVMGetParam(curr_state.curr_function, idx);

            return LLVMBuildLoad2(
                unit.builder, get_llvm_type_from_type(pp.source_type), ptr, "abiparam"
            );
        }

        case ABIParamPlan::Kind::Aggregate: {
            // 寄存器类聚合体散成块：写回内存再整体读出
            LLVMTypeRef agg_t = get_llvm_type_from_type(pp.source_type);
            LLVMValueRef tmp = insert_alloca_before_last_inst_which_is_br(
                curr_state.entry,
                "abiparam",
                agg_t,
                static_cast<unsigned>(type_align_of(pp.source_type))
            );

            LLVMValueRef chunks[2] = {nullptr, nullptr};
            for (int k = 0; k < pp.ntypes; k++) {
                chunks[k] = LLVMGetParam(curr_state.curr_function, idx + (unsigned)k);
            }

            gen_ir_store_chunks(tmp, chunks, pp.ntypes);

            return LLVMBuildLoad2(unit.builder, agg_t, tmp, "abiparam");
        }
    }

    UNREACHABLE();
    return nullptr;
}

// 出口：extern_C 定义的返回。sret 写进隐藏指针后 ret void；
// 寄存器类聚合体拆块返回；空聚合体按 void。
void LLVMGenerator::gen_ir_ret_by_abi(const ABIFunctionPlan& plan, LLVMValueRef ret_val) {
    if (ret_val == nullptr) {
        LLVMBuildRetVoid(unit.builder);
        return;
    }

    LLVMTypeRef agg_t = get_llvm_type_from_type(plan.ret_type);

    if (plan.sret) {
        // 隐藏出参排在首位：调用方给的缓冲就是返回值落点
        LLVMValueRef sret_ptr = LLVMGetParam(curr_state.curr_function, 0);
        LLVMValueRef st =
            LLVMBuildStore(unit.builder, gen_ir_aggregate_value(ret_val, agg_t), sret_ptr);
        LLVMSetAlignment(st, (unsigned)type_align_of(plan.ret_type));

        LLVMBuildRetVoid(unit.builder);
        return;
    }

    if (plan.ret_chunks > 0) {
        // 寄存器类聚合体：从内存逐块读出，打包成 fn_type 的返回类型
        Array<LLVMValueRef> chunks = gen_ir_load_chunks(
            gen_ir_aggregate_address(ret_val, plan.ret_type), plan.ret_chunk_types, plan.ret_chunks
        );

        if (plan.ret_chunks == 1) {
            LLVMBuildRet(unit.builder, chunks[0]);
        } else {
            LLVMTypeRef chunk_types[2] = {plan.ret_chunk_types[0], plan.ret_chunk_types[1]};
            LLVMTypeRef pair_t = LLVMStructTypeInContext(g_llvm_session.ctx, chunk_types, 2, 0);

            LLVMValueRef pair = LLVMGetUndef(pair_t);
            pair = LLVMBuildInsertValue(unit.builder, pair, chunks[0], 0, "abiret");
            pair = LLVMBuildInsertValue(unit.builder, pair, chunks[1], 1, "abiret");

            LLVMBuildRet(unit.builder, pair);
        }
        return;
    }

    // void / 空聚合体（C 无法表达零大小返回）
    if (plan.ret_type->kind == Type_void
        || ((is_struct_type(plan.ret_type) || is_union_type(plan.ret_type))
            && type_size_of(plan.ret_type) == 0)) {
        LLVMBuildRetVoid(unit.builder);
        return;
    }

    LLVMBuildRet(unit.builder, ret_val);
}

// ── 调用点 ─────────────────────────────────────────────────────────────

// sret：聚合返回走隐藏出参，调用方分配缓冲，调用时作为首参传入
LLVMValueRef LLVMGenerator::gen_ir_sret_slot_by_abi(const ABIFunctionPlan& plan) {
    if (!plan.sret) {
        return nullptr;
    }

    return insert_alloca_before_last_inst_which_is_br(
        curr_state.entry,
        "sret",
        get_llvm_type_from_type(plan.ret_type),
        static_cast<unsigned>(type_align_of(plan.ret_type))
    );
}

// 把一个源码实参降级成对应的 ABI 实参：标量 1 个值，聚合 1~2 个块，大聚合 1 个指针
Array<LLVMValueRef> LLVMGenerator::gen_ir_call_args_by_abi(
    const ABIFunctionPlan& plan, const ABIParamPlan& pp, LLVMValueRef arg_val
) {
    auto out = make_array_capacity<LLVMValueRef>(stage_allocator(), 2);

    switch (pp.kind) {
        case ABIParamPlan::Kind::Scalar:
            out.push_back(arg_val);
            break;

        case ABIParamPlan::Kind::ByValPtr: {
            // 聚合体走内存：SysV 带 byval（后端负责复制），MS 是裸指针
            LLVMValueRef addr = gen_ir_aggregate_address(arg_val, pp.source_type);

            if (plan.abi == ABIKind::MSX64) {
                // MS x64：被调方可以改写参数内存，调用方必须先复制一份
                LLVMTypeRef agg_t = get_llvm_type_from_type(pp.source_type);
                const unsigned copy_align = pp.align < 16 ? 16 : pp.align;
                LLVMValueRef copy = insert_alloca_before_last_inst_which_is_br(
                    curr_state.entry, "abicopy", agg_t, copy_align
                );

                LLVMBuildStore(unit.builder, gen_ir_aggregate_value(addr, agg_t), copy);
                addr = copy;
            }

            out.push_back(addr);
        } break;

        case ABIParamPlan::Kind::Aggregate: {
            // 寄存器类聚合体：按 8 字节块从内存读出
            Array<LLVMValueRef> chunks = gen_ir_load_chunks(
                gen_ir_aggregate_address(arg_val, pp.source_type), pp.types, pp.ntypes
            );

            FOR(chunks) out.push_back(it);
        } break;
    }

    return out;
}

// 调用收尾：把 LLVMBuildCall 的结果还原成源码返回值。
// sret_slot 是调用前分配的隐藏缓冲（无 sret 时为 nullptr）。
LLVMValueRef LLVMGenerator::gen_ir_call_result_by_abi(
    const ABIFunctionPlan& plan, LLVMValueRef call_result, LLVMValueRef sret_slot
) {
    if (sret_slot != nullptr) {
        // sret：函数本身返回 void，从缓冲把聚合值读出来当结果
        return LLVMBuildLoad2(
            unit.builder, get_llvm_type_from_type(plan.ret_type), sret_slot, "sretval"
        );
    }

    if (plan.ret_chunks > 0) {
        // 寄存器类聚合体返回：把返回的块写回聚合体再整体读出
        LLVMValueRef tmp = insert_alloca_before_last_inst_which_is_br(
            curr_state.entry,
            "abiret",
            get_llvm_type_from_type(plan.ret_type),
            static_cast<unsigned>(type_align_of(plan.ret_type))
        );

        LLVMValueRef vals[2] = {nullptr, nullptr};
        for (int k = 0; k < plan.ret_chunks; k++) {
            vals[k] =
                plan.ret_chunks == 1
                    ? call_result
                    : LLVMBuildExtractValue(unit.builder, call_result, (unsigned)k, "abichunk");
        }

        gen_ir_store_chunks(tmp, vals, plan.ret_chunks);

        return LLVMBuildLoad2(unit.builder, get_llvm_type_from_type(plan.ret_type), tmp, "abiagg");
    }

    if ((is_struct_type(plan.ret_type) || is_union_type(plan.ret_type))
        && type_size_of(plan.ret_type) == 0) {
        // 空聚合体：C 无法表达，按无返回值处理
        return LLVMGetUndef(get_llvm_type_from_type(plan.ret_type));
    }

    return call_result;
}

// ── 跨包 extern_C 符号一致性 ────────────────────────────────────────────
//
// extern_C 用裸符号名，跨包同名就是同一个 C 符号。Crest 一次编译所有包，
// 所以在生成 IR 前统一检查：同名最多一个定义，ABI 签名必须兼容。
// 比的是 make_c_abi_plan 的结果而不是类型身份——C 的兼容性看布局，
// 两个包各自声明、布局相同的 struct 本来就是合法的。

struct ExternCSymbol {
    TypeRef type; // 只存类型：需要时重算 plan，避免持有跨包 arena 里的数组
    bool is_definition;
    PackageRef owner;
};

// LLVM 类型在 context 内唯一化，fn_type 指针相等即返回类型、参数类型与变参性都相同。
// 属性（sret / byval 由 kind 体现 / signext / zeroext / align）另外比。
static bool same_abi_signature(const ABIFunctionPlan& a, const ABIFunctionPlan& b) {
    if (a.fn_type != b.fn_type) {
        return false;
    }

    if (a.sret != b.sret || a.ret_signext != b.ret_signext || a.ret_zeroext != b.ret_zeroext) {
        return false;
    }
    if (a.sret && type_align_of(a.ret_type) != type_align_of(b.ret_type)) {
        return false;
    }

    if (a.params.count != b.params.count) {
        return false;
    }

    FOR(a.params) {
        const ABIParamPlan& pa = it;
        const ABIParamPlan& pb = b.params[it_index];

        if (pa.kind != pb.kind || pa.signext != pb.signext || pa.zeroext != pb.zeroext
            || pa.align != pb.align) {
            return false;
        }
    }

    return true;
}

// 一个 extern_C 声明/定义与同名记录比对；定义比声明更有代表性，后来的定义成为基准。
static void check_one_extern_c_symbol(
    xpHashMap<xpString, ExternCSymbol>& seen,
    const PackageRef pkg,
    CIRInstResultRef fk,
    const lcir::FunctionDecl& fd,
    ABIKind abi
) {
    auto& inst = fk.inst_ref.pkg->inst(fk.inst_ref);
    if (!inst.info<CIROperator::FunctionDecl>().is_extern_c) {
        return;
    }

    // 文件作用域下的定义是内部链接，包外看不到，不参与跨包比对
    if (fd.linkage == lcir::FunctionDecl::Linkage::InternalDefinition) {
        return;
    }

    TypeRef sig = fk.inst_ref.pkg->result_of(fk.inst_ref, fk.result_instance).actual_val().type;
    const bool is_definition = fd.linkage != lcir::FunctionDecl::Linkage::PureDeclaration;

    ExternCSymbol *prev = xp_hash_map_get(seen, fd.raw_name);
    if (prev == nullptr) {
        xp_hash_map_insert(&seen, fd.raw_name, ExternCSymbol{sig, is_definition, pkg});
        return;
    }

    if (!same_abi_signature(make_c_abi_plan(prev->type, abi), make_c_abi_plan(sig, abi))) {
        context()->reporter.report_error(
            inst.src_loc,
            "extern \"C\" 符号 '{}' 的 ABI 签名与另一处不一致：'{}' 与 '{}'",
            fd.raw_name,
            prev->type->name(),
            sig->name()
        );
    } else if (prev->is_definition && is_definition) {
        context()->reporter.report_error(
            inst.src_loc,
            "extern \"C\" 符号 '{}' 重复定义（另一处在包 '{}'）",
            fd.raw_name,
            get_global_string(prev->owner->path)
        );
    }

    if (is_definition) {
        prev->is_definition = true;
        prev->owner = pkg;
    }
}

void check_extern_c_symbols(const xpHashMap<PackageRef, lcir::Module>& modules) {
    const ABIKind abi = current_abi(context()->target.os);
    xpHashMap<xpString, ExternCSymbol> seen =
        xp_hash_map_make<xpString, ExternCSymbol>(permanent_allocator());

    for (const auto& mod_entry : modules) {
        const PackageRef pkg = mod_entry.key;

        for (const auto& fn_entry : mod_entry.value.functions) {
            // 调用方侧为跨包引用补的声明：fk 属于被调包，签名必然与 owner 一致
            if (fn_entry.key.inst_ref.pkg->package_ref != pkg) {
                continue;
            }

            check_one_extern_c_symbol(seen, pkg, fn_entry.key, fn_entry.value, abi);
        }
    }
}
