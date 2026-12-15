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

Array<xpString> gen_ir_all_packages(
    xpHashMap<PackageRef, lcir::Module>& modules, LLVMIRGenerateConfig config
) {
    Array<xpString> obj_paths = make_array<xpString>(permanent_allocator());

    // extern_C 用裸符号名：跨包同名必须在生成前对齐 ABI 签名（要等 init_llvm 之后才能算 plan）
    check_extern_c_symbols(modules);
    if (context()->reporter.error_count > 0) {
        return obj_paths;
    }

    for (const auto& entry : modules) {
        const PackageRef pkg_ref = entry.key;
        const lcir::Module& module = entry.value;

        LLVMGenerator gen;
        gen.init(pkg_ref, stage_allocator());
        defer(gen.deinit());

        obj_paths.push_back(gen.gen_ir_package(module, config));
    }

    return obj_paths;
}
