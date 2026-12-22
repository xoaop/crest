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

LLVMTypeRef get_llvm_type_from_type(TypeRef type) {
    switch (type->kind) {
        case Type_void:
            return LLVMVoidTypeInContext(g_llvm_session.ctx);
        case Type_i8:
        case Type_u8:
            return LLVMInt8TypeInContext(g_llvm_session.ctx);
        case Type_i16:
        case Type_u16:
            return LLVMInt16TypeInContext(g_llvm_session.ctx);
        case Type_i32:
        case Type_u32:
            return LLVMInt32TypeInContext(g_llvm_session.ctx);
        case Type_i64:
        case Type_u64:
            return LLVMInt64TypeInContext(g_llvm_session.ctx);
        case Type_bool:
            return LLVMInt1TypeInContext(g_llvm_session.ctx);
        case Type_f32:
            return LLVMFloatTypeInContext(g_llvm_session.ctx);
        case Type_f64:
            return LLVMDoubleTypeInContext(g_llvm_session.ctx);

        case Type_isize:
        case Type_usize:
            return LLVMIntPtrTypeForASInContext(g_llvm_session.ctx, g_llvm_session.target_data, 0);

        case Type_pointer: {
            LLVMTypeRef pointed_type =
                get_llvm_memory_type_from_type(get_llvm_type_from_type(type->pointed_type));
            return LLVMPointerType(pointed_type, 0);
        }
        case Type_struct: {
            TypeHashKey& key = type->struct_info.hash_key;

            // 如果已经存在该结构体类型, 直接返回
            LLVMTypeRef *existing_struct_type = xp_hash_map_get(g_llvm_session.struct_types, key);
            if (existing_struct_type != nullptr) {
                return *existing_struct_type;
            }

            // TODO: 规范
            auto name_maybe = type->struct_info.hash_key.name;
            xpString name = name_maybe.has_value()
                                ? get_global_string(name_maybe.value())
                                : xp_make_string(stage_allocator(), "anonymous_struct");

            LLVMTypeRef struct_ty = LLVMStructCreateNamed(
                g_llvm_session.ctx, xp_string_to_c_style(name, stage_allocator())
            );

            // 先登记不透明类型: 自引用字段（*Node）需要在建体前能找到它
            xp_hash_map_insert(&g_llvm_session.struct_types, key, struct_ty);

            // 按语言布局（type_size_of / field_offset_in_struct）显式排布：
            // 显式 @align 与字段间 padding 都由这里体现，字段访问经 llvm_struct_field_index 映射
            Array<LLVMTypeRef> field_types = make_array_capacity<LLVMTypeRef>(
                stage_allocator(), type->struct_info.struct_fields.count * 2 + 1
            );
            Array<unsigned> field_indices = make_array_capacity<unsigned>(
                permanent_allocator(), type->struct_info.struct_fields.count
            );

            LLVMTypeRef i8_type = LLVMInt8TypeInContext(g_llvm_session.ctx);
            isize emitted_size = 0;
            FOR(type->struct_info.struct_fields) {
                const TypeRef field_type = it.type;
                const isize field_offset = field_offset_in_struct(type, it_index);
                ASSERT(field_offset >= emitted_size);
                if (field_offset > emitted_size) {
                    field_types.push_back(
                        LLVMArrayType2(i8_type, static_cast<u64>(field_offset - emitted_size))
                    );
                    emitted_size = field_offset;
                }

                field_indices.push_back(static_cast<unsigned>(field_types.count));
                field_types.push_back(
                    get_llvm_memory_type_from_type(get_llvm_type_from_type(field_type))
                );
                emitted_size += type_size_of(field_type);
            }

            const isize struct_size = type_size_of(type);
            ASSERT(struct_size >= emitted_size);
            if (struct_size > emitted_size) {
                field_types.push_back(
                    LLVMArrayType2(i8_type, static_cast<u64>(struct_size - emitted_size))
                );
            }

            // 递归构建字段类型可能触发扩容，旧槽位指针会失效：重新按键取
            LLVMTypeRef *cached = xp_hash_map_get(g_llvm_session.struct_types, key);
            ASSERT(cached != nullptr);
            LLVMStructSetBody(
                *cached, field_types.data, static_cast<unsigned>(field_types.count), 0
            );
            xp_hash_map_insert(&g_llvm_session.struct_field_indices, *cached, field_indices);

            return *cached;
        }
        case Type_union: {
            TypeHashKey& key = type->union_info.hash_key;

            LLVMTypeRef *existing_union_type = xp_hash_map_get(g_llvm_session.union_types, key);
            if (existing_union_type != nullptr) {
                return *existing_union_type;
            }

            auto name_maybe = type->union_info.hash_key.name;
            xpString name = name_maybe.has_value()
                                ? get_global_string(name_maybe.value())
                                : xp_make_string(stage_allocator(), "anonymous_union");

            LLVMTypeRef struct_ty = LLVMStructCreateNamed(
                g_llvm_session.ctx, xp_string_to_c_style(name, stage_allocator())
            );
            LLVMTypeRef *union_type =
                xp_hash_map_insert(&g_llvm_session.union_types, key, struct_ty);

            // 体为 { T_align, [pad x i8] }：size = round_up(maxsize, maxalign)，align =
            // maxalign，运行期布局
            ScopeRef scope = type->union_info.union_scope;
            if (scope->symbols.symbols.count == 0) {
                // 空 union：退化空 struct
                LLVMStructSetBody(*union_type, nullptr, 0, 0);
                return *union_type;
            }

            // 对齐值复用 type_align_of（不再重复扫字段），这里只找对齐最大的成员类型
            isize max_align = type_align_of(type);

            // 找到对齐值最大的成员, 以此为结构体成员, 让llvm推对齐
            TypeRef align_member = nullptr;
            for (const auto& entry : *scope) {
                TypeRef ft = union_field_type(type, entry.value.name);
                if (type_align_of(ft) == max_align) {
                    align_member = ft;
                    break;
                }
            }
            ASSERT(align_member != nullptr);

            const isize union_size = type_size_of(type);
            const isize max_align_member_size = type_size_of(align_member);
            const isize pad = union_size - max_align_member_size;

            LLVMTypeRef body[2] = {
                get_llvm_memory_type_from_type(get_llvm_type_from_type(align_member)),
                LLVMArrayType2(LLVMInt8TypeInContext(g_llvm_session.ctx), pad),
            };
            LLVMStructSetBody(*union_type, body, 2, 0);

            return *union_type;
        }

        case Type_enum: {
            // 直接获取原始类型的LLVM类型, 因为枚举类型在LLVM IR中就是一个整数类型

            TypeRef actual_elem_type = type->enum_info.element_type;
            return get_llvm_type_from_type(actual_elem_type);
        }

        case Type_array: {
            LLVMTypeRef element_type = get_llvm_memory_type_from_type(
                get_llvm_type_from_type(type->array_info.element_type)
            );
            return LLVMArrayType2(element_type, type->array_info.count);
        }

        case Type_function: {
            Array<LLVMTypeRef> params = make_array_capacity<LLVMTypeRef>(
                stage_allocator(), type->function_info.param_types.count
            );

            isize fix_param_count =
                type->function_info.param_types.count - (is_var_arg_function(type) ? 1 : 0);
            for (isize i = 0; i < fix_param_count; i++) {
                params.push_back(get_llvm_type_from_type(type->function_info.param_types[i]));
            }

            LLVMTypeRef func_type = LLVMFunctionType(
                get_llvm_type_from_type(type->function_info.return_type),
                params.data,
                fix_param_count,
                is_var_arg_function(type) ? 1 : 0
            );
            return func_type;
        } break;

        default:
            DEBUG_TRACE("get_llvm_type_from_type UNREACHABLE: type kind={}", (int)type->kind);
            UNREACHABLE();
    }

    return nullptr;
}

LLVMTypeRef get_llvm_memory_type_from_type(LLVMTypeRef type) {
    if (type == LLVMInt1TypeInContext(g_llvm_session.ctx)) {
        return LLVMInt8TypeInContext(g_llvm_session.ctx);
    }
    return type;
}

int size_of_type(TypeRef type) {
    if (type->kind == Type_void) {
        return 0;
    }
    return (int)LLVMStoreSizeOfType(
        g_llvm_session.target_data, get_llvm_memory_type_from_type(get_llvm_type_from_type(type))
    );
}

unsigned llvm_struct_field_index(LLVMTypeRef struct_type, isize source_index) {
    auto *indices = xp_hash_map_get(g_llvm_session.struct_field_indices, struct_type);
    ASSERT(indices != nullptr);
    ASSERT(source_index >= 0 && source_index < indices->count);
    return (*indices)[source_index];
}
