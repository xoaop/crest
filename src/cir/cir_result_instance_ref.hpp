#pragma once

#include <functional>

#include "xoaop.h"

struct CIRResultInstance;

struct CIRResultInstanceRef {
    static const CIRResultInstanceRef INVALID_REF;

    isize index = -1;

    CIRResultInstance *operator->() const;

    bool operator==(const CIRResultInstanceRef& other) const {
        return index == other.index;
    }
};

template <> struct std::hash<CIRResultInstanceRef> {
    usize operator()(const CIRResultInstanceRef& r) const {
        return static_cast<usize>(r.index);
    }
};

inline const CIRResultInstanceRef CIRResultInstanceRef::INVALID_REF{};
