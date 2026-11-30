// Copyright (C) 2026 Sacrappy

/* (HeyListen) Function wraps: the registry's interface (host/hl_wrap.c has the rule, nx2/hl_gates.py HL_WRAP_HOOK the lift side). */
#ifndef HL_WRAP_H
#define HL_WRAP_H
#include "hos.h"

/* What a callback sees of one call of a wrapped function. The lifted head keeps it on the stack as uint64_t[HL_WRAP_WORDS]. */
typedef struct HlWrapCall {
    uint64_t addr;         /* the wrapped function's address */
    uint64_t arg[8];       /* x0-x7 at its entry (before may change them) */
    uint64_t result;       /* x0 at its return (after may change it); 0 in before */
    void *user;            /* what the module registered */
    void *entry;           /* (the registry's) */
    uint64_t scratch[2];   /* the module's, from before to after of this call */
} HlWrapCall;
#define HL_WRAP_WORDS 16
typedef char hl_wrap_call_fits[sizeof(HlWrapCall) <= HL_WRAP_WORDS * 8 ? 1 : -1];

typedef void (*HlWrapFn)(Ctx *c, HlWrapCall *call);

extern volatile int hl_wrap_active;   /* 1 once anything registered: what the lifted head tests */

/* 1 when registered; 0 when the address is not in main, the table is full, both callbacks are NULL or the address is taken */
int hl_wrap_register(uint64_t addr, HlWrapFn before, HlWrapFn after, void *user);
int hl_wrap_enter(Ctx *c, uint64_t addr, uint64_t *w);   /* the lifted head's calls */
void hl_wrap_leave(Ctx *c, uint64_t *w);
uint64_t hl_wrap_calls(uint64_t addr);                  /* how many calls of that function were wrapped */
#endif
