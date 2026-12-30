// Copyright (C) 2026 Sacrappy

// HeyListen native engine: the C surface (hl/c/hl_b1c.h) over the kernels of NATIVE batch 1, group C.
#include "hl/c/hl_b1c.h"

#include "hl/math/Basis.h"

using namespace hl;

extern "C" int hl_b1c_basis(const void* in, void* out, unsigned n, int quat) {
    math::BasisArgs a;
    a.in = static_cast<const uint8_t*>(in);
    a.out = static_cast<uint8_t*>(out);
    a.count = n;
    a.quat = quat != 0;
    return math::basis_apply(a);
}
