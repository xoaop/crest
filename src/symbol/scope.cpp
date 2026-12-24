#include "scope.hpp"
#include "cir_builder.hpp"
#include "type.hpp"

#include "context.hpp"

#include "print.hpp"

struct Ast;

SymbolInfo& Scope::operator[](GlobalStringIndex name) {
    SymbolInfo *info = find_symbol_until_global(this, name);
    ASSERT(info != nullptr);
    return *info;
}

ScopeIterator Scope::begin() const {
    return ScopeIterator{symbols.symbols.begin()};
}

ScopeIterator::ScopeEntry ScopeIterator::operator*() const {
    return ScopeEntry{outer->key, *outer->value};
}

ScopeIterator Scope::end() const {
    return ScopeIterator{symbols.symbols.end()};
}

Scope make_scope(ScopeRef parent, ScopeType type, xpAllocator allocator) {
    Scope sc = {};
    sc.scope_type = type;
    sc.parent = parent;
    sc.symbols = make_symbol_table(allocator);
    sc.kid_scopes = make_array<ScopeRef>(allocator);
    sc.ast_to_scope = xp_hash_map_make<Ast *, ScopeRef>(allocator);
    sc.children = make_array<ScopeRef>(allocator);
    return sc;
}

ScopeRef alloc_scope(
    Array<Scope> *all_scopes, ScopeRef parent, ScopeType type, xpAllocator allocator, Ast *owner_ast
) {
    all_scopes->push_back(make_scope(parent, type, allocator));
    ScopeRef self{all_scopes->count - 1};

    if (parent != ScopeRef::INVALID_REF) {
        add_sub_scope(&(*all_scopes)[parent.index], self, owner_ast);
    }
    return self;
}

void add_sub_scope(Scope *parent, ScopeRef child, Ast *owner_ast) {
    if (owner_ast != nullptr) {
        xp_hash_map_insert(&parent->ast_to_scope, owner_ast, child);
    }

    parent->children.push_back(child);
}

Scope *get_upper_scope_with_type(Scope *scope, ScopeType type, std::optional<ScopeType> stop_at) {
    Scope *upper = scope;
    while (upper != NULL) {
        if (upper->scope_type == type) {
            return upper;
        }
        if (stop_at.has_value() && upper->scope_type == stop_at.value()) {
            break;
        }

        ScopeRef parent = upper->parent;
        upper = (parent == ScopeRef::INVALID_REF) ? NULL : &*parent;
    }

    return NULL;
}

SymbolInfoRef add_symbol_to_scope(Scope *scope, GlobalStringIndex symbol_ident, SymbolInfo info) {
    info.scope = ScopeRef{(isize)(scope - context()->all_scopes.data)};
    SymbolInfoRef ref{context()->all_symbols.emplace(info)};
    add_symbol(&scope->symbols, symbol_ident, ref);
    return ref;
}

SymbolInfoRef add_symbol_to_scope(Scope *scope, SymbolInfo info) {
    GlobalStringIndex name = info.name;
    return add_symbol_to_scope(scope, name, info);
}

static SymbolInfo *resolve_symbol_ref(SymbolInfoRef *ref) {
    return ref != nullptr ? ref->operator->() : nullptr;
}

SymbolInfo *find_symbol_curr(Scope *scope, GlobalStringIndex symbol_ident) {
    ASSERT(scope != NULL);

    return resolve_symbol_ref(find_symbol(&scope->symbols, symbol_ident));
}

SymbolInfo *find_symbol_until(
    ScopeType top_scope_type, Scope *scope, GlobalStringIndex symbol_ident
) {
    ASSERT(scope != NULL);

    Scope *curr = scope;
    while (curr != NULL) {
        SymbolInfo *info = find_symbol_curr(curr, symbol_ident);
        if (info != NULL) {
            return info;
        }
        for (auto&& injected : curr->kid_scopes) {
            info = find_symbol_curr(&*injected, symbol_ident);
            if (info != NULL) {
                return info;
            }
        }

        if (curr->scope_type == top_scope_type) {
            break;
        }

        ScopeRef parent = curr->parent;
        curr = (parent == ScopeRef::INVALID_REF) ? NULL : &*parent;
    }

    return NULL;
}

SymbolInfo *find_symbol_until_global(Scope *scope, GlobalStringIndex symbol_ident) {
    return find_symbol_until(ScopeType::Global, scope, symbol_ident);
}

SymbolInfoRef find_symbol_ref_until(
    ScopeType top_scope_type, ScopeRef scope, GlobalStringIndex symbol_ident
) {
    ScopeRef curr = scope;
    while (curr != ScopeRef::INVALID_REF) {
        Scope& s = *curr;
        SymbolInfoRef *info = find_symbol(&s.symbols, symbol_ident);
        if (info != nullptr) {
            return *info;
        }
        for (auto&& injected : s.kid_scopes) {
            info = find_symbol(&(*injected).symbols, symbol_ident);
            if (info != nullptr) {
                return *info;
            }
        }
        if (s.scope_type == top_scope_type) {
            break;
        }
        curr = s.parent;
    }
    return SymbolInfoRef::INVALID_REF;
}

SymbolInfoRef find_symbol_ref_until_global(ScopeRef scope, GlobalStringIndex symbol_ident) {
    return find_symbol_ref_until(ScopeType::Global, scope, symbol_ident);
}

SymbolInfoRef find_symbol_ref_curr(ScopeRef scope, GlobalStringIndex symbol_ident) {
    Scope& s = *scope;
    SymbolInfoRef *info = find_symbol(&s.symbols, symbol_ident);
    if (info != nullptr) {
        return *info;
    }
    return SymbolInfoRef::INVALID_REF;
}

SymbolInfo *find_symbol_curr_spec_v(
    Scope *scope, GlobalStringIndex symbol_ident, TypeKind type_kind
) {
    ASSERT(scope != NULL);

    SymbolInfo *info = find_symbol_curr(scope, symbol_ident);

    if (info == NULL) {
        return NULL;
    }

    if (info->result().type()->kind != type_kind) {
        return NULL;
    }

    return info;
}

SymbolInfo *find_symbol_until_spec_v(
    ScopeType top_scope_type, Scope *scope, GlobalStringIndex symbol_ident, TypeKind type_kind
) {
    ASSERT(scope != NULL);

    SymbolInfo *info = find_symbol_until(top_scope_type, scope, symbol_ident);

    if (info == NULL) {
        return NULL;
    }

    if (info->result().type()->kind != type_kind) {
        return NULL;
    }

    return info;
}

ScopeRef try_enter_scope(Scope *parent, Ast *ast_for_child_scope) {
    ASSERT(parent != NULL && ast_for_child_scope != NULL);

    ScopeRef *child_scope = xp_hash_map_get(parent->ast_to_scope, ast_for_child_scope);
    if (child_scope != nullptr) {
        return *child_scope;
    }

    return ScopeRef::INVALID_REF;
}

ScopeRef try_exit_scope(Scope *current) {
    ASSERT(current != NULL);
    return current->parent;
}

void print_scope_tree(Scope *scope, int indent) {
#ifndef NDEBUG
    if (!scope)
        return;

    auto print_indent = [](int n) {
        for (int i = 0; i < n; i++)
            print_err("  ");
    };

    print_indent(indent);
    println_err("{}", *scope);

    for (ScopeRef sub_scope : scope->children) {
        print_scope_tree(&*sub_scope, indent + 1);
    }
#endif
}
