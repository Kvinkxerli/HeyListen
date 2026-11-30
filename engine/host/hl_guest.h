// Copyright (C) 2026 Sacrappy

/* (HeyListen) The call bridge: what host code (an option's module, a co-op module) uses to work in the game's world from a game
   thread. Header only (static inline), so that a test compiles it alone over a fake guest (tests/hl_guest_test.c); it needs
   from the including file: Ctx, A64Fn, a64_lookup, HOS_HEAP_BASE, hos_heap_size, A64_PTR, A64_MARK and hos_mem_region (hos.h and the a64 runtime).

   hl_game_ok(a, n)       the range [a, a+n) lies in the heap, in one address region above it (hos_mem_region) or in main: the guest memory. A read of
                           anything else (an address a guess made, a range a window's end cuts) is a host fault, so every pointer
                           host code is not sure of goes through this first.
   hl_game_read(a, p, n)  copy n bytes out of the guest; 0 (and *p left alone) when the range is not ok.
   hl_game_write(a, p, n) copy n bytes in, and mark the pages the GPU mirror watches (A64_MARK, as every lifted store does: a
                           write the GPU would not see is a stale picture); 0 when the range is not ok. Not for the guest stack
                           (nothing marks there, and nothing reads it on the GPU).
   hl_game_call(...)      call the game's function at an address in main (a64_lookup) from host code: the whole Ctx saved, up to
                           eight arguments in x0-x7, the stack pointer set to `sp` (below the live stack: the caller picks a place
                           the game is not using, 16-aligned), the callee run, x0 handed back, the Ctx restored. 0 when the address
                           is not in main or the lift has no function there (nothing was run). */
#ifndef HL_GUEST_H
#define HL_GUEST_H
#include <stdint.h>
#include <string.h>

#define HL_GUEST_MAIN_LO 0x80020000ULL
#define HL_GUEST_MAIN_HI 0x85020000ULL
#define HL_GUEST_ARGS 8

extern uint64_t hos_heap_size;
extern int hos_mem_region(uint64_t addr, uint64_t size);   /* (hos_mem.c: inside one address region above the heap) */

static inline int hl_game_in_main(uint64_t a) { return a >= HL_GUEST_MAIN_LO && a < HL_GUEST_MAIN_HI; }

static inline int hl_game_ok(uint64_t a, uint64_t n) {
    if (!n) return 0;
    if (a >= HOS_HEAP_BASE) {
        if (a < HOS_HEAP_BASE + hos_heap_size) return n <= HOS_HEAP_BASE + hos_heap_size - a;
        return hos_mem_region(a, n);   /* (the address regions above the heap: stacks, pools, the game's own mappings) */
    }
    return a >= HL_GUEST_MAIN_LO && a < HL_GUEST_MAIN_HI && n <= HL_GUEST_MAIN_HI - a;
}

static inline int hl_game_read(uint64_t a, void *p, uint64_t n) {
    if (!hl_game_ok(a, n)) return 0;
    memcpy(p, A64_PTR(a), (size_t)n);
    return 1;
}

static inline int hl_game_write(uint64_t a, const void *p, uint64_t n) {
    if (!hl_game_ok(a, n)) return 0;
    memcpy(A64_PTR(a), p, (size_t)n);
    A64_MARK(a, n);
    return 1;
}

static inline int hl_game_call(Ctx *c, uint64_t fn, uint64_t sp, const uint64_t *args, unsigned nargs, uint64_t *ret) {
    if (!hl_game_in_main(fn) || nargs > HL_GUEST_ARGS) return 0;
    A64Fn f = a64_lookup(fn);
    if (!f) return 0;
    const Ctx saved = *c;
    c->x[31] = sp;
    for (unsigned i = 0; i < nargs; i++) c->x[i] = args[i];
    f(c);
    if (ret) *ret = c->x[0];
    *c = saved;
    return 1;
}
#endif
