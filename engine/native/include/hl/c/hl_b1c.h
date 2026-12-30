// Copyright (C) 2026 Sacrappy

/* HeyListen native engine: the C surface of the NATIVE batch 1 group C kernels for the OS layer (engine/host/hl_b1c.c). Every
   pointer is a host pointer to the guest's memory. Each function returns 0 when it wrote everything it should, or a reason
   with nothing written (the OS layer then runs the translated code). */
#ifndef HL_C_B1C_H
#define HL_C_B1C_H

#ifdef __cplusplus
extern "C" {
#endif

/* 0x814f9460 (hl/math/Basis.h): n records of 0x50 bytes at in into n of 0x60 at out; quat: the flags byte's bits 1 and 2.
   0 done, 1 buffers overlap (or n is 0), 2 a value outside the exact rules */
int hl_b1c_basis(const void *in, void *out, unsigned n, int quat);

#ifdef __cplusplus
}
#endif

#endif
