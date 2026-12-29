#pragma once

#include <functional>

#include "xoaop.h"

struct Scope;

struct ScopeRef {
    static const ScopeRef INVALID_REF;

    // index 0 = 占位（ScopeRef::INVALID_REF）：结构体零初始化天然落到无效 ref。
    // 真实 scope 从索引 1 起（all_scopes[0] 是哑元素），见 main.cpp 的初始化。
    isize index = 0;

    constexpr ScopeRef() = default;
    explicit constexpr ScopeRef(isize idx)
        : index(idx) {
    }

    Scope *operator->() const;
    Scope& operator*() const {
        return *operator->();
    }

    bool operator==(const ScopeRef& other) const {
        return index == other.index;
    }
};

template <> struct std::hash<ScopeRef> {
    usize operator()(const ScopeRef& r) const {
        return (usize)(u64)r.index;
    }
};

inline const ScopeRef ScopeRef::INVALID_REF{};
