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

xpString LLVMGenerator::gen_ir_package(const lcir::Module& mod, LLVMIRGenerateConfig config) {
    // 两趟消费传入的 lcir::Module 工作表（interp 已填）：
    // phase1 声明所有函数（含 in-pkg 互调的前向声明），phase2 生成体。

    // phase 0：顶层变量（文件作用域，internal linkage）
    for (const auto& entry : mod.globals) {
        const auto& gd = entry.value;

        TypeRef var_type = gd.decl_result->type();
        LLVMValueRef g = LLVMAddGlobal(unit.module, get_llvm_type_from_type(var_type), gd.raw_name);
        LLVMSetLinkage(g, LLVMInternalLinkage);
        LLVMSetAlignment(g, static_cast<unsigned>(type_align_of(var_type)));

        Value init_val = gd.init_result->actual_val();
        init_val.set_type(var_type);
        LLVMSetInitializer(g, gen_llvm_val_by_value(init_val, var_type));

        xp_hash_map_insert(&inst_vals, gd.decl_result, g);
    }

    // phase 1：声明
    for (const auto& entry : mod.functions) {
        const auto& fd = entry.value;
        CIRInstResultRef fk = fd.decl_result;

        if (xp_hash_map_get(inst_vals, fk) != nullptr) {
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

        LLVMValueRef f = LLVMAddFunction(unit.module, fd.raw_name, fn_type);

        // 文件作用域下的 extern_C 定义：符号不出包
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

        xp_hash_map_insert(&inst_vals, fk, f);
    }

    // phase 2：生成体
    for (const auto& entry : mod.functions) {
        const auto& fd = entry.value;

        if (fd.linkage == lcir::FunctionDecl::Linkage::PureDeclaration) {
            continue;
        }

        CIRInstResultRef fk = fd.decl_result;
        LLVMValueRef f = *xp_hash_map_get(inst_vals, fk);

        lcir::within_instance(result_ctx, fd, [&]() {
            gen_func_body_walk(fk, f);
        });

        if (fd.linkage == lcir::FunctionDecl::Linkage::MergableDefinition) {
            size_t comdat_name_len = 0;
            LLVMComdatRef comdat =
                LLVMGetOrInsertComdat(unit.module, LLVMGetValueName2(f, &comdat_name_len));
            LLVMSetComdatSelectionKind(comdat, LLVMAnyComdatSelectionKind);
            LLVMSetComdat(f, comdat);
        }
    }

    //
    // 生成目标文件
    //

    // 输出 .ll 文件
    char *error = nullptr;
    const std::filesystem::path pkg_path(as_u8(get_global_string(pkg->path)));
    std::string file_name = (const char *)pkg_path.generic_u8string().c_str();
    // 单文件包 path 带扩展名(.cst), 输出文件名不带后缀
    if (pkg_path.has_extension()) {
        file_name = (const char *)pkg_path.stem().generic_u8string().c_str();
    }
    std::replace(file_name.begin(), file_name.end(), '/', '_');
    std::replace(file_name.begin(), file_name.end(), ':', '_');

    const std::filesystem::path& output_path = context()->output_path;

    const std::filesystem::path obj_file_path = output_path / (file_name + ".o");
    const std::filesystem::path ll_file_path = output_path / (file_name + ".ll");
    const std::string ll_file_path_utf8 = (const char *)ll_file_path.generic_u8string().c_str();

    if (LLVMPrintModuleToFile(unit.module, ll_file_path_utf8.c_str(), &error)) {
        err("Error writing .ll file [{}]: {}", ll_file_path_utf8, error);
        LLVMDisposeMessage(error);
    }

    if (LLVMVerifyModule(unit.module, LLVMReturnStatusAction, &error)) {
        context()->reporter.report_error("LLVM module verification failed: {}", error);
        LLVMDisposeMessage(error);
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
    }

    // 确保目标文件夹存在
    std::filesystem::create_directories(output_path);

    // 生成.o文件
    const std::string obj_file_path_utf8 = (const char *)obj_file_path.generic_u8string().c_str();
    if (LLVMTargetMachineEmitToFile(
            g_llvm_session.target_machine,
            unit.module,
            obj_file_path_utf8.c_str(),
            LLVMObjectFile,
            &error
        )) {
        err("Error writing object file [{}]: {}", obj_file_path_utf8, error);
        LLVMDisposeMessage(error);
    }

    return xp_make_string(
        permanent_allocator(), (const char *)obj_file_path.generic_u8string().c_str()
    );
}

void LLVMGenerator::init(PackageRef pkg_ref, xpAllocator allocator) {
    Package *pkg = &*pkg_ref;
    // 全局会话（ctx/target_machine/target_data）由 init_llvm() 创建一次，这里只建逐单元部分
    unit.module =
        LLVMModuleCreateWithNameInContext(get_global_string(pkg->path), g_llvm_session.ctx);
    unit.builder = LLVMCreateBuilderInContext(g_llvm_session.ctx);

    // 模块级 triple / data layout
    char *mod_triple = LLVMGetTargetMachineTriple(g_llvm_session.target_machine);
    LLVMSetTarget(unit.module, mod_triple);
    LLVMDisposeMessage(mod_triple);

    char *mod_datalayout = LLVMCopyStringRepOfTargetData(g_llvm_session.target_data);
    LLVMSetDataLayout(unit.module, mod_datalayout);
    LLVMDisposeMessage(mod_datalayout);

    this->pkg = pkg_ref;
    result_ctx = CIRResultContext::create(get_cir_package(pkg_ref));
    this->curr_state = {nullptr, nullptr};
    curr_blk = INVALID_BLOCK;
    syms = IRSymbolTable{.local_vals = xp_hash_map_make<SymbolInfoRef, LLVMValueRef>(allocator)};
    inst_vals = xp_hash_map_make<CIRInstResultRef, LLVMValueRef>(allocator);
    block_to_bbs = xp_hash_map_make<CIRBlockRef, Array<LLVMBasicBlockMapper>>(allocator);
    string_globals = xp_hash_map_make<ValueRef, LLVMValueRef>(allocator);
}

void LLVMGenerator::deinit() {
    // 全局会话（ctx/target_machine/target_data）生命周期到进程结束，不在这里释放
    LLVMDisposeBuilder(unit.builder);
    LLVMDisposeModule(unit.module);

    xp_hash_map_free(block_to_bbs);
}
