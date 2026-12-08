#pragma once

#include <initializer_list>
#include <optional>

#include "array.hpp"
#include "value.hpp"

#include "cir_instruction_ref.hpp"
#include "cir_package_ref.hpp"
#include "cir_result_instance.hpp"

struct CIRPackage;

struct CIRResultContext {
    static CIRResultContext create(CIRPackageRef pkg);

    CIRPackageRef pkg() const;
    void set_pkg(CIRPackageRef new_pkg);
    void enter_call(FuncCallKey key, CIRResultInstanceRef parent);
    void enter_call_instance(CIRResultInstanceRef instance);
    void exit_call();
    bool in_call() const;
    CIRResultInstanceRef call_instance() const;

    const FuncCallKey& call_key() const;

    CIRInstResult& result_of(CIRInstructionRef ref) const;
    const CIRInstResult *result_ptr_of(CIRInstructionRef ref) const;
    const CIRInstResult *result_ptr_in_curr_instance_and_pkg(CIRInstructionRef ref) const;

    CIRResultState result_state(CIRInstructionRef ref) const;
    void set_result_state(CIRInstructionRef ref, CIRResultState state);

    std::optional<TypeRef> result_type_opt(CIRInstructionRef ref) const;
    std::optional<Value> result_value_opt(CIRInstructionRef ref) const;

    void set_result_type(CIRInstructionRef ref, TypeRef type);
    void set_result_value(CIRInstructionRef ref, Value val);
    void set_result_type_and_value(CIRInstructionRef ref, Value val);

    bool has_result_val(CIRInstructionRef ref) const;
    bool has_result_val_in_curr_instance_and_pkg(CIRInstructionRef ref) const;
    bool has_result_val(std::initializer_list<CIRInstructionRef> refs) const;
    bool has_result_val(const Array<CIRInstructionRef>& refs) const;
    bool has_result_type(CIRInstructionRef ref) const;

    bool has_error(CIRInstructionRef ref) const;
    bool has_error(std::initializer_list<CIRInstructionRef> refs) const;

    bool is_lvalue(CIRInstructionRef ref) const;
    void set_lvalue(CIRInstructionRef ref);

    bool should_eval_for_lazy_eval(std::initializer_list<CIRInstructionRef> refs) const;
    bool should_eval_for_lazy_eval(const Array<CIRInstructionRef>& refs) const;

  private:
    CIRPackageRef pkg_ref = CIRPackageRef::INVALID_REF;
    CIRResultInstanceRef instance_ref;
    std::optional<FuncCallKey> key_ref;
};
