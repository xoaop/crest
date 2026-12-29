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

Array<xpString> gen_ir(lcir::Module& module, LLVMIRGenerateConfig config, xpString source_path) {
    Array<xpString> obj_paths = make_array<xpString>(permanent_allocator());

    // extern_C 用裸符号名：同名必须在生成前对齐 ABI 签名（要等 init_llvm 之后才能算 plan）
    check_extern_c_symbols(module);
    if (context()->reporter.error_count > 0) {
        return obj_paths;
    }

    LLVMGenerator gen;
    gen.init(stage_allocator());
    defer(gen.deinit());

    if (auto object = gen.gen_ir_module(module, config, source_path)) {
        obj_paths.push_back(*object);
    }

    return obj_paths;
}
