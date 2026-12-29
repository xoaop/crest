#include "lcir.hpp"

#include "symbol.hpp"
#include "cir_inst.hpp"
#include "context.hpp"

namespace lcir {

static xpHashMap<CIRInstResultRef, xpString>& name_cache() {
    static xpHashMap<CIRInstResultRef, xpString> map =
        xp_hash_map_make<CIRInstResultRef, xpString>(permanent_allocator());
    return map;
}

xpString mangle_name(
    CIRInstResultRef key, std::optional<xpString> base_name_opt, bool is_extern_c
) {
    auto& map = name_cache();

    return map.get_or_insert(key, [&] {
        xpString base_name = base_name_opt.value_or([] {
            static isize anon_counter = 0;
            xpString name = xp_make_string(permanent_allocator(), "__anon_");
            xp_string_append(&name, xp_isize_to_string(anon_counter++, permanent_allocator()));
            return name;
        }());

        if (base_name == get_global_string(context()->known_global_strings.main) || is_extern_c) {
            return base_name;
        }

        // 非 extern_C：发内部唯一名（块+指令坐标），不参与宿主链接命名空间，
        // 避免与 libc 同名符号（free/sin/...）相撞。名字可读性不重要，唯一即可。
        xpString uniq = xp_make_string(permanent_allocator(), "__crest$");
        xp_string_append(&uniq, xp_isize_to_string(key.inst_ref.block_ref, permanent_allocator()));
        xp_string_append(&uniq, xp_make_string(permanent_allocator(), "_"));
        xp_string_append(&uniq, xp_isize_to_string(key.inst_ref.inst_index, permanent_allocator()));

        if (key.result_instance != CIRResultInstanceRef::INVALID_REF) {
            xp_string_append(&uniq, xp_make_string(permanent_allocator(), "$"));
            xp_string_append(
                &uniq, xp_isize_to_string(key.result_instance.index, permanent_allocator())
            );
        }

        return uniq;
    });
}

}; // namespace lcir
