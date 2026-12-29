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

std::optional<xpString> LLVMGenerator::gen_ir_module(
    const lcir::Module& mod, LLVMIRGenerateConfig config, xpString source_path
) {
    // 消费传入的 lcir::Module 工作表（interp 已填）：
    // phase0 顶层变量，phase1 声明所有函数（含 in-pkg 互调的前向声明），phase2 生成体。

    // phase 0：顶层变量（文件作用域，internal linkage）
    for (const auto& entry : mod.globals) {
        const auto& gd = entry.value;

        TypeRef var_type = gd.decl_result->type();
        LLVMValueRef g = LLVMAddGlobal(
            unit.module,
            get_llvm_memory_type_from_type(get_llvm_type_from_type(var_type)),
            gd.raw_name
        );
        LLVMSetLinkage(g, LLVMInternalLinkage);
        LLVMSetAlignment(g, static_cast<unsigned>(type_align_of(var_type)));

        if (gd.init_result == CIRInstResultRef::INVALID_REF) {
            // 无初值：零初始化（常量零，LLVM 会落进 .bss）
            LLVMSetInitializer(g, LLVMConstNull(LLVMGlobalGetValueType(g)));
        } else {
            Value init_val = gd.init_result->actual_val();
            LLVMValueRef init_llvm = gen_llvm_val_by_value(init_val, var_type);
            init_llvm = to_memory_value(init_llvm);
            LLVMSetInitializer(g, init_llvm);
        }

        xp_hash_map_insert(&inst_llvm_vals, gd.decl_result, g);
    }

    // phase 1：声明
    for (const auto& entry : mod.functions) {
        const auto& fd = entry.value;
        CIRInstResultRef fk = fd.decl_result;

        if (xp_hash_map_get(inst_llvm_vals, fk) != nullptr) {
            continue;
        }

        const auto& fdecl = fk.inst_ref.pkg->inst(fk.inst_ref).info<CIROperator::FunctionDecl>();
        TypeRef sig = fk.inst_ref.pkg->result_of(fk.inst_ref, fk.result_instance).actual_val().type;

        ABIFunctionPlan abi_plan;
        LLVMTypeRef fn_type = nullptr;
        if (fdecl.is_extern_c) {
            abi_plan = make_c_abi_plan(sig, current_abi(context()->target.os));
            fn_type = abi_plan.fn_type;
        } else {
            fn_type = get_llvm_type_from_type(sig);
        }

        // extern_C 用裸符号名：同一 C 符号的声明/定义必须落到同一个 LLVM function，
        // 否则 LLVMAddFunction 会把后加入的那个自动改名成 name.1。
        // 文件作用域内部链接的 extern_C 定义是各自独立的符号，不参与按名复用。
        LLVMValueRef f = nullptr;
        if (fdecl.is_extern_c && fd.linkage != lcir::FunctionDecl::Linkage::InternalDefinition) {
            f = LLVMGetNamedFunction(unit.module, fd.raw_name);
            if (f != nullptr && LLVMGetLinkage(f) == LLVMInternalLinkage) {
                f = nullptr;
            }
        }
        if (f == nullptr) {
            f = LLVMAddFunction(unit.module, fd.raw_name, fn_type);
        }

        // 文件作用域下的 extern_C 定义：符号按内部链接
        if (fd.linkage == lcir::FunctionDecl::Linkage::InternalDefinition) {
            LLVMSetLinkage(f, LLVMInternalLinkage);
        }

        // 共享库：Windows 的 DLL 默认不导出符号，extern_C 定义要显式 dllexport
        if (config.export_dll_symbols && fdecl.is_extern_c
            && fd.linkage != lcir::FunctionDecl::Linkage::PureDeclaration
            && fd.linkage != lcir::FunctionDecl::Linkage::InternalDefinition) {
            LLVMSetDLLStorageClass(f, LLVMDLLExportStorageClass);
        }

        if (fdecl.is_extern_c) {
            apply_c_abi_attrs(f, abi_plan, false);
        }

        xp_hash_map_insert(&inst_llvm_vals, fk, f);
    }

    // phase 2：生成体
    for (const auto& entry : mod.functions) {
        const auto& fd = entry.value;

        if (fd.linkage == lcir::FunctionDecl::Linkage::PureDeclaration) {
            continue;
        }

        CIRInstResultRef fk = fd.decl_result;
        LLVMValueRef f = *xp_hash_map_get(inst_llvm_vals, fk);

        gen_func_body_walk(fk, f);

        if (fd.linkage == lcir::FunctionDecl::Linkage::MergableDefinition) {
            emit_any_comdat(unit.module, f);
        }
    }

    //
    // 生成目标文件
    //

    // 输出 .ll 文件
    const std::filesystem::path pkg_path(as_u8(source_path));
    std::string file_name = (const char *)pkg_path.generic_u8string().c_str();
    // 源文件 path 带扩展名(.cst), 输出文件名不带后缀
    if (pkg_path.has_extension()) {
        file_name = (const char *)pkg_path.stem().generic_u8string().c_str();
    }
    std::replace(file_name.begin(), file_name.end(), '/', '_');
    std::replace(file_name.begin(), file_name.end(), ':', '_');

    const std::filesystem::path& output_path = context()->output_path;

    const std::filesystem::path obj_file_path = output_path / (file_name + ".o");
    const std::filesystem::path ll_file_path = output_path / (file_name + ".ll");
    const std::string ll_file_path_utf8 = (const char *)ll_file_path.generic_u8string().c_str();

    auto& reporter = context()->reporter;
    if (reporter.has_error()) {
        return std::nullopt;
    }
    char *write_error = nullptr;
    if (LLVMPrintModuleToFile(unit.module, ll_file_path_utf8.c_str(), &write_error)) {
        reporter.report_error("Error writing .ll file [{}]: {}", ll_file_path_utf8, write_error);
        LLVMDisposeMessage(write_error);
        return std::nullopt;
    }

    char *verify_message = nullptr;
    const bool invalid = LLVMVerifyModule(unit.module, LLVMReturnStatusAction, &verify_message);
    if (invalid) {
        reporter.report_error("LLVM module verification failed: {}", verify_message);
    }
    if (verify_message != nullptr) {
        LLVMDisposeMessage(verify_message);
    }
    if (invalid) {
        return std::nullopt;
    }

    // 优化
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    defer(LLVMDisposePassBuilderOptions(options));

    // 选择优化级别
    char const *passes = nullptr;
    switch (config.optimization_level) {
        case LLVMIROptimizationLevel::O0:
            passes = "default<O0>";
            break;
        case LLVMIROptimizationLevel::O1:
            passes = "default<O1>";
            break;
        case LLVMIROptimizationLevel::O2:
            passes = "default<O2>";
            break;
        case LLVMIROptimizationLevel::O3:
            passes = "default<O3>";
            break;
        case LLVMIROptimizationLevel::Os:
            passes = "default<Os>";
            break;
        case LLVMIROptimizationLevel::Oz:
            passes = "default<Oz>";
            break;
    }

    // 运行优化
    if (LLVMErrorRef pass_error =
            LLVMRunPasses(unit.module, passes, g_llvm_session.target_machine, options)) {
        char *pass_error_msg = LLVMGetErrorMessage(pass_error);
        context()->reporter.report_error(
            "LLVM pass pipeline '{}' failed: {}", passes, pass_error_msg
        );
        LLVMDisposeErrorMessage(pass_error_msg);
        return std::nullopt;
    }

    // 独占临时目录，避免生成失败时截断已有对象文件，或与并发构建共用临时文件。
    const std::string obj_file_path_utf8 = (const char *)obj_file_path.generic_u8string().c_str();
    std::error_code ec;
    std::filesystem::path temp_dir;
    for (unsigned i = 0;; ++i) {
        temp_dir = obj_file_path;
        temp_dir += ".tmp-" + std::to_string(i);
        if (std::filesystem::create_directory(temp_dir, ec)) {
            break;
        }
        if (ec) {
            reporter.report_error("Cannot stage object [{}]: {}", obj_file_path_utf8, ec.message());
            return std::nullopt;
        }
    }
    const auto temp_obj = temp_dir / "output.o";
    defer(std::filesystem::remove(temp_dir, ec));
    defer(std::filesystem::remove(temp_obj, ec));
    const std::string temp_path = (const char *)temp_obj.generic_u8string().c_str();
    char *object_error = nullptr;
    if (LLVMTargetMachineEmitToFile(
            g_llvm_session.target_machine,
            unit.module,
            temp_path.c_str(),
            LLVMObjectFile,
            &object_error
        )) {
        reporter.report_error("Error writing object file [{}]: {}", obj_file_path_utf8, object_error);
        LLVMDisposeMessage(object_error);
        return std::nullopt;
    }

    std::filesystem::rename(temp_obj, obj_file_path, ec);
    if (ec) {
        reporter.report_error("Error writing object file [{}]: {}", obj_file_path_utf8, ec.message());
        return std::nullopt;
    }
    return xp_make_string(permanent_allocator(), obj_file_path_utf8.c_str());
}

void LLVMGenerator::gen_func_body_walk(CIRInstResultRef key, LLVMValueRef llvm_func) {
    const auto& func_inst = key.inst_ref.pkg->inst(key.inst_ref);
    auto& fd = func_inst.info<CIROperator::FunctionDecl>();

    CIRBlockRef body_blk_ref = fd.body_inst.block_ref; // body_inst 是裸块句柄 {blk,-1}，直取块号
    auto& body_mapper = get_or_create_mapper(body_blk_ref, llvm_func, false);
    LLVMBasicBlockRef entry = body_mapper.add_frag_blk("entry");
    body_mapper.create_exit();

    // extern_C 定义：签名在 IR 里是 C ABI 形状，入口参数与出口返回需要同一份 plan
    std::optional<ABIFunctionPlan> c_abi;
    if (fd.is_extern_c) {
        TypeRef sig =
            key.inst_ref.pkg->result_of(key.inst_ref, key.result_instance).actual_val().type;

        c_abi = make_c_abi_plan(sig, current_abi(context()->target.os));
    }

    CIRResultContext func_ctx = CIRResultContext::create(&context()->cir_package);
    if (key.result_instance != CIRResultInstanceRef::INVALID_REF) {
        func_ctx.enter_call_instance(key.result_instance);
    }

    set_curr_func_state({llvm_func, entry, c_abi, fd, func_ctx});

    add_local_val(&syms, fd.symbol, llvm_func);
    save_llvm_val_of_inst(key.inst_ref, llvm_func);

    gen_ir_block_in_func_block(fd.body_inst, body_mapper, true);

    LLVMBasicBlockRef end_bb = body_mapper.last_frag_blk();
    if (!LLVMGetBasicBlockTerminator(end_bb)) {
        emit_unreachable(unit.builder, end_bb);
    }
}
