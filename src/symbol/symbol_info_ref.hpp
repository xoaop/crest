#pragma once

#include <functional>

#include "xoaop.h"
#include "slot_map.hpp"

struct SymbolInfo;

struct SymbolInfoRef {
    static const SymbolInfoRef INVALID_REF;

    SlotIndex slot = SlotIndex{};

    SymbolInfo *operator->() const;
    SymbolInfo& operator*() const;

    bool operator==(const SymbolInfoRef& other) const {
        return slot == other.slot;
    }
};

template <> struct std::hash<SymbolInfoRef> {
    usize operator()(const SymbolInfoRef& r) const {
        return std::hash<SlotIndex>{}(r.slot);
    }
};

inline const SymbolInfoRef SymbolInfoRef::INVALID_REF{};
