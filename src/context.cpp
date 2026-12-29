#include "context.hpp"

static Context global_context;

Context *context() {
    return &global_context;
}

const CIRInstruction& inst(CIRInstructionRef ref) {
    ASSERT(ref.pkg != nullptr);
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
