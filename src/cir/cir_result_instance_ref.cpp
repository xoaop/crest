#include "cir_result_instance_ref.hpp"

#include "cir_package.hpp"
#include "context.hpp"

CIRResultInstance *CIRResultInstanceRef::operator->() const {
    ASSERT(index >= 0);
    ASSERT(index < context()->cir_package.result_instances.count);

    return &context()->cir_package.result_instances[index];
}
