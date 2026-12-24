#include "context.hpp"

static Context global_context;

Context *context() {
    return &global_context;
}

CIRPackageRef get_cir_package() {
    if (context()->cir_package == CIRPackageRef::INVALID_REF) {
        CIRPackage cir = make_cir_package(permanent_allocator());

        CIRPackageRef ref{context()->all_cir_packages.insert(cir)};

        CIRPackage& created = context()->all_cir_packages[ref.key];
        created.self_ref = ref;
        created.top_blk = created.create_block(true, true, false, false);

        context()->cir_package = ref;
    }

    return context()->cir_package;
}

const CIRInstruction& inst(CIRInstructionRef ref) {
    ASSERT(ref.pkg != CIRPackageRef::INVALID_REF);
    return ref.pkg->inst(ref);
}

GlobalStringIndex get_or_insert_global_string(const char *str) {
    return get_or_insert_global_string(context()->global_strings, str, permanent_allocator());
}

GlobalStringIndex get_or_insert_global_string(const char *str, size_t count) {
    return get_or_insert_global_string(
        context()->global_strings, str, count, permanent_allocator()
    );
}

GlobalStringIndex get_or_insert_global_string(const xpString& str) {
    return get_or_insert_global_string(context()->global_strings, str, permanent_allocator());
}

const xpString get_global_string(GlobalStringIndex index) {
    return get_global_string(context()->global_strings, index);
}
