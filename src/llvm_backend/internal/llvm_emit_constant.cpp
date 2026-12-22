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

LLVMValueRef LLVMGenerator::gen_llvm_val_by_value(
    const Value& value, std::optional<TypeRef> expected_type
) {
    // TODO 其他类型的常量

    LLVMValueRef llvm_val = nullptr;
    switch (value.type->kind) {
        case Type_i8:
        case Type_u8:
        case Type_i16:
        case Type_u16:
        case Type_i32:
        case Type_u32:
        case Type_i64:
        case Type_u64:
        case Type_isize:
        case Type_usize:
            llvm_val = LLVMConstInt(
                get_llvm_type_from_type(value.type),
                cast(unsigned long long) value.integer_val(),
                is_signed_or_bool_type(value.type)
            );
            break;
        case Type_bool:
            llvm_val = LLVMConstInt(
                get_llvm_type_from_type(value.type),
                cast(unsigned long long) value.bool_val(),
                is_signed_or_bool_type(value.type)
            );
            break;
        case Type_f32:
        case Type_f64:
            llvm_val = LLVMConstReal(get_llvm_type_from_type(value.type), value.float_val());
            break;

        case Type_array: {
            Array<LLVMValueRef> element_values = make_array<LLVMValueRef>(stage_allocator());
            TypeRef elem_type = value.type->array_info.element_type;

            Array<Value> elem_vals = value.array_element_values();
            for (auto&& it : elem_vals) {
                auto& val = it;
                element_values.push_back(to_memory_value(gen_llvm_val_by_value(val)));
            }

            llvm_val = LLVMConstArray2(
                get_llvm_memory_type_from_type(get_llvm_type_from_type(elem_type)),
                element_values.data,
                element_values.count
            );
        } break;

        case Type_struct: {
            if (is_struct_type(value.type)) {
                LLVMTypeRef struct_type = get_llvm_type_from_type(value.type);
                const unsigned element_count = LLVMCountStructElementTypes(struct_type);
                Array<LLVMValueRef> element_values = make_array_capacity<LLVMValueRef>(
                    stage_allocator(), static_cast<isize>(element_count)
                );
                FOR_0_TO(static_cast<isize>(element_count)) {
                    element_values.push_back(nullptr);
                }

                Array<Value> field_vals = value.struct_fields_val();
                ASSERT(field_vals.count == value.type->struct_info.struct_fields.count);
                FOR(field_vals) {
                    const unsigned element_index = llvm_struct_field_index(struct_type, it_index);
                    ASSERT(element_index < element_count);
                    TypeRef field_type = value.type->struct_info.struct_fields[it_index].type;
                    element_values[element_index] = to_memory_value(gen_llvm_val_by_value(it));
                }

                FOR_0_TO(static_cast<isize>(element_count)) {
                    if (element_values[it] == nullptr) {
                        element_values[it] = LLVMConstNull(
                            LLVMStructGetTypeAtIndex(struct_type, static_cast<unsigned>(it))
                        );
                    }
                }

                llvm_val = LLVMConstNamedStruct(struct_type, element_values.data, element_count);
            } else {
                UNREACHABLE();
            }

        } break;

        case Type_pointer: {
            if (value.is_null) {
                llvm_val = LLVMConstNull(get_llvm_type_from_type(value.type));
                break;
            }

            // TODO: HARDCODE, 这里的情况只处理字符串, 别的类型数据不能处理
            // 非空 comptime 指针：目标是字面量字节的 [N]u8 槽（末尾补 0），逐元素读到 0 建全局
            if (value.actual_type() == ActualValueType::Pointer) {
                Pointer ptr = value.pointer_val();

                if (ptr.slot != nullptr && ptr.slot->actual_type() == ActualValueType::Array) {
                    if (LLVMValueRef *cached = xp_hash_map_get(string_globals, ptr.slot);
                        cached != nullptr) {
                        llvm_val = *cached;
                        break;
                    }

                    Array<char> chars = make_array<char>(stage_allocator());
                    for (isize i = 0;; i++) {
                        const auto elem = ptr.slot->element_ref(i);
                        if (elem == nullptr || elem->integer_val() == 0) {
                            break;
                        }
                        chars.push_back(cast(char) elem->integer_val());
                    }
                    auto str_val = gen_llvm_string_global(chars.data, chars.count);
                    xp_hash_map_insert(&string_globals, ptr.slot, str_val);
                    llvm_val = str_val;
                    break;
                }
            }

            UNREACHABLE();
        } break;

        case Type_enum: {
            TypeRef actual_elem_type = value.type->enum_info.element_type;
            Value actual_elem_val = make_value(actual_elem_type);
            actual_elem_val.integer_val(value.integer_val());
            llvm_val = gen_llvm_val_by_value(actual_elem_val);
        } break;

        default: {
            // TODO 其他类型的常量
            UNREACHABLE();
        } break;
    }

    if (expected_type.has_value()) {
        return gen_ir_cast(nullptr, value.type, expected_type.value(), llvm_val);
    } else {
        return llvm_val;
    }
}

// 字符串字面量放独立的私有常量全局，返回首元素指针（全局 initializer 必须是常量表达式）
LLVMValueRef LLVMGenerator::gen_llvm_string_global(const char *chars, isize len) {
    LLVMContextRef ctx = g_llvm_session.ctx;
    LLVMTypeRef arr_type = LLVMArrayType2(LLVMInt8TypeInContext(ctx), len + 1);

    LLVMValueRef arr = LLVMAddGlobal(unit.module, arr_type, "strptr");
    LLVMSetLinkage(arr, LLVMPrivateLinkage);
    LLVMSetGlobalConstant(arr, 1);
    LLVMSetUnnamedAddress(arr, LLVMGlobalUnnamedAddr);
    LLVMSetInitializer(arr, LLVMConstStringInContext2(ctx, chars, cast(size_t) len, false));

    LLVMValueRef indices[2] = {
        LLVMConstInt(LLVMInt64TypeInContext(ctx), 0, false),
        LLVMConstInt(LLVMInt64TypeInContext(ctx), 0, false),
    };

    return LLVMConstInBoundsGEP2(arr_type, arr, indices, 2);
}
