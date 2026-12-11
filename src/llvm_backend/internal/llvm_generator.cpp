#include "internal/llvm_generator.hpp"

#include "internal/llvm_basic_block_mapper.hpp"
#include "internal/llvm_global.hpp"

#include "array.hpp"
#include "common.hpp"

//
// Init
//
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
    this->curr_func_state = {nullptr, nullptr};
    syms = IRSymbolTable{.local_vals = xp_hash_map_make<SymbolInfoRef, LLVMValueRef>(allocator)};
    inst_llvm_vals = xp_hash_map_make<CIRInstResultRef, LLVMValueRef>(allocator);
    block_to_bbs = xp_hash_map_make<CIRBlockRef, Array<LLVMBasicBlockMapper>>(allocator);
    string_globals = xp_hash_map_make<ValueRef, LLVMValueRef>(allocator);
}

void LLVMGenerator::deinit() {
    // 全局会话（ctx/target_machine/target_data）生命周期到进程结束，不在这里释放
    LLVMDisposeBuilder(unit.builder);
    LLVMDisposeModule(unit.module);

    xp_hash_map_free(block_to_bbs);
}

//
// Helper for LLVMBasicBlockMapper
//
LLVMBasicBlockMapper *LLVMGenerator::mapper(CIRBlockRef blk) {
    auto arr = xp_hash_map_get(block_to_bbs, blk);
    if (!arr || arr->count == 0) {
        return nullptr;
    }
    // 返回最新添加的 mapper（对应当前 LLVM 函数）
    return &arr->back();
}

void LLVMGenerator::set_curr_func_state(LLVMFuncState state) {
    curr_func_state = state;
}

LLVMBasicBlockMapper& LLVMGenerator::get_or_create_mapper(
    CIRBlockRef blk, LLVMValueRef func, bool create_exit
) {
    auto *m = mapper(blk);

    // mapper() 返回最新 mapper；若属于当前函数则复用，否则在末尾追加一份新的
    if (m && m->owner_func == func) {
        return *m;
    }

    LLVMBasicBlockMapper new_mapper(stage_allocator(), func, create_exit);
    auto *arr = xp_hash_map_get(block_to_bbs, blk);
    if (!arr) {
        auto new_arr = make_array<LLVMBasicBlockMapper>(permanent_allocator());
        new_arr.push_back(new_mapper);
        xp_hash_map_insert(&block_to_bbs, blk, new_arr);
        return xp_hash_map_get(block_to_bbs, blk)->back();
    }
    arr->push_back(new_mapper);
    return arr->back();
}
