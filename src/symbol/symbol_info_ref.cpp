#include "symbol_info_ref.hpp"

#include "context.hpp"

SymbolInfo *SymbolInfoRef::operator->() const {
    ASSERT(slot.is_valid());
    return &context()->all_symbols[slot];
}

SymbolInfo& SymbolInfoRef::operator*() const {
    return *operator->();
}
