#include "cir_result_context.hpp"

#include "cir_package.hpp"
#include "print.hpp"

CIRResultContext CIRResultContext::create(CIRPackageRef pkg) {
    CIRResultContext ctx;
    ctx.pkg_ref = pkg;
    return ctx;
}

CIRPackageRef CIRResultContext::pkg() const {
    return pkg_ref;
}

void CIRResultContext::set_pkg(CIRPackageRef new_pkg) {
    pkg_ref = new_pkg;
}

void CIRResultContext::enter_call(FuncCallKey key, CIRResultInstanceRef parent) {
    key_ref = key;
    instance_ref = pkg_ref->get_or_init_result_instance(key, parent);
}

void CIRResultContext::enter_call_instance(CIRResultInstanceRef instance) {
    key_ref = std::nullopt;
    instance_ref = instance;
}

void CIRResultContext::exit_call() {
    key_ref = std::nullopt;
    instance_ref = {};
}

bool CIRResultContext::in_call() const {
    return instance_ref != CIRResultInstanceRef::INVALID_REF;
}

CIRResultInstanceRef CIRResultContext::call_instance() const {
    return instance_ref;
}

const FuncCallKey& CIRResultContext::call_key() const {
    ASSERT(in_call());
    return key_ref.value();
}

CIRInstResult& CIRResultContext::result_of(CIRInstructionRef ref) const {
    if (instance_ref != CIRResultInstanceRef::INVALID_REF) {
        return pkg_ref->result_of(ref, instance_ref);
    }
    return pkg_ref->result_of(ref);
}

const CIRInstResult *CIRResultContext::result_ptr_of(CIRInstructionRef ref) const {
    return pkg_ref->find_result(ref, instance_ref);
}

const CIRInstResult *CIRResultContext::result_ptr_in_curr_instance_and_pkg(
    CIRInstructionRef ref
) const {
    return pkg_ref->find_result_in_curr_instance_and_pkg(ref, instance_ref);
}

CIRResultState CIRResultContext::result_state(CIRInstructionRef ref) const {
    if (const CIRInstResult *res = result_ptr_of(ref)) {
        return res->state;
    }
    return CIRResultState::NothingYet;
}

void CIRResultContext::set_result_state(CIRInstructionRef ref, CIRResultState state) {
    result_of(ref).state = state;
}

std::optional<TypeRef> CIRResultContext::result_type_opt(CIRInstructionRef ref) const {
    const CIRInstResult *res = result_ptr_of(ref);
    if (res != nullptr
        && (res->state == CIRResultState::OnlyType || res->state == CIRResultState::WholeValue
            || res->state == CIRResultState::InProgress)) {
        return res->type();
    }
    return std::nullopt;
}

std::optional<Value> CIRResultContext::result_value_opt(CIRInstructionRef ref) const {
    const CIRInstResult *res = result_ptr_of(ref);

    if (res == nullptr || res->state != CIRResultState::WholeValue) {
        DEBUG_TRACE(
            "result_value_opt: ref: {}, state: {}",
            ref,
            res ? (int)res->state : (int)CIRResultState::NothingYet
        );
        return std::nullopt;
    }

    return res->actual_val();
}

void CIRResultContext::set_result_type(CIRInstructionRef ref, TypeRef type) {
    ASSERT_MSG(type != nullptr, "cannot set result type to null");
    result_of(ref).set_type(type);
}

void CIRResultContext::set_result_value(CIRInstructionRef ref, Value val) {
    DEBUG_TRACE("set_result_value: ref: {}", ref);
    result_of(ref).set_val(val);
}

void CIRResultContext::set_result_type_and_value(CIRInstructionRef ref, Value val) {
    set_result_type(ref, val.type);
    set_result_value(ref, val);
}

bool CIRResultContext::has_result_val(CIRInstructionRef ref) const {
    return result_value_opt(ref).has_value();
}

bool CIRResultContext::has_result_val_in_curr_instance_and_pkg(CIRInstructionRef ref) const {
    const CIRInstResult *res = result_ptr_in_curr_instance_and_pkg(ref);
    return res != nullptr && res->state == CIRResultState::WholeValue;
}

bool CIRResultContext::has_result_val(std::initializer_list<CIRInstructionRef> refs) const {
    for (auto ref : refs) {
        if (!has_result_val(ref)) {
            return false;
        }
    }
    return true;
}

bool CIRResultContext::has_result_val(const Array<CIRInstructionRef>& refs) const {
    for (auto& ref : refs) {
        if (!has_result_val(ref)) {
            return false;
        }
    }
    return true;
}

bool CIRResultContext::has_result_type(CIRInstructionRef ref) const {
    return result_type_opt(ref).has_value();
}

bool CIRResultContext::has_error(CIRInstructionRef ref) const {
    const CIRInstResult *res = result_ptr_of(ref);
    return res != nullptr && res->state == CIRResultState::Error;
}

bool CIRResultContext::has_error(std::initializer_list<CIRInstructionRef> refs) const {
    for (auto ref : refs) {
        if (has_error(ref)) {
            return true;
        }
    }
    return false;
}

bool CIRResultContext::is_lvalue(CIRInstructionRef ref) const {
    return result_of(ref).value_kind == CIRValueKind::LValue;
}

void CIRResultContext::set_lvalue(CIRInstructionRef ref) {
    result_of(ref).value_kind = CIRValueKind::LValue;
}

bool CIRResultContext::should_eval_for_lazy_eval(
    std::initializer_list<CIRInstructionRef> refs
) const {
    for (auto& ref : refs) {
        if (!has_result_val(ref)) {
            return false;
        }
    }
    return true;
}

bool CIRResultContext::should_eval_for_lazy_eval(const Array<CIRInstructionRef>& refs) const {
    for (auto& ref : refs) {
        if (!has_result_val(ref)) {
            return false;
        }
    }
    return true;
}
