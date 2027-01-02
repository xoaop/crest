#include "scope.hpp"
#include "cir_builder.hpp"
#include "type.hpp"

#include "common.hpp"
#include "context.hpp"

#include "print.hpp"

struct Ast;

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
    sc.ast_to_scope = xp_hash_map_make<const Ast *, ScopeRef>(allocator);
    sc.children = make_array<ScopeRef>(allocator);
    return sc;
}

ScopeRef alloc_scope(
    Array<Scope> *all_scopes,
    ScopeRef parent,
    ScopeType type,
    xpAllocator allocator,
    const Ast *owner_ast
) {
    all_scopes->push_back(make_scope(parent, type, allocator));
    ScopeRef self{all_scopes->count - 1};

    if (parent != ScopeRef::INVALID_REF) {
        add_sub_scope(&(*all_scopes)[parent.index], self, owner_ast);
    }
    return self;
}

void add_sub_scope(Scope *parent, ScopeRef child, const Ast *owner_ast) {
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

SymbolInfoRef find_symbol_ref_until(
    ScopeType top_scope_type, ScopeRef scope, GlobalStringIndex symbol_ident
) {
    xpAutoArenaRestore temp_arena_restore{temp_allocator()};
    xpHashSet<ScopeRef> visited = xp_hash_set_make<ScopeRef>(temp_allocator());
    Array<ScopeRef> queue = make_array<ScopeRef>(temp_allocator());
    auto mark_visited = [&](ScopeRef s) {
        if (xp_hash_set_find(&visited, s)) {
            return false;
        }
        xp_hash_set_insert(&visited, s);
        return true;
    };

    ScopeRef curr = scope;
    while (curr != ScopeRef::INVALID_REF) {
        if (mark_visited(curr)) {
            if (SymbolInfoRef *info = find_symbol(&curr->symbols, symbol_ident)) {
                return *info;
            }

            queue.count = 0;
            FOR(curr->kid_scopes) {
                if (mark_visited(it)) {
                    queue.push_back(it);
                }
            }

            for (isize i = 0; i < queue.count; i++) {
                ScopeRef queued = queue[i];
                if (SymbolInfoRef *info = find_symbol(&queued->symbols, symbol_ident)) {
                    return *info;
                }
                FOR(queued->kid_scopes) {
                    if (mark_visited(it)) {
                        queue.push_back(it);
                    }
                }
            }
        }

        if (curr->scope_type == top_scope_type) {
            break;
        }
        curr = curr->parent;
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

ScopeRef try_enter_scope(Scope *parent, const Ast *ast_for_child_scope) {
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
