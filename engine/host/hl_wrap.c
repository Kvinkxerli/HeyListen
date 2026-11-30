// Copyright (C) 2026 Sacrappy

/* (HeyListen) Function wraps: host code run before and after a WHOLE game function, the function itself unchanged. The lift side
   is nx2/hl_gates.py HL_WRAP_HOOK(<address>, "<hash>[,<hash>]"): at the head of the lifted function a short test of
   hl_wrap_active (one load and a branch, 0 until something registers), then, when a module registered for that address, a call
   of the registry's hl_wrap_enter, the function's own body (the head calls itself once, with a flag that sends the second entry
   past the hook: a recursive call of the game is wrapped too), and hl_wrap_leave.

   A module registers with hl_wrap_register(address, before, after, user) once, from a constructor or its own start, before the
   game runs (the table is read without a lock afterwards). The callbacks run on the game thread that called the function, with
   the thread's Ctx and one HlWrapCall: before sees addr, the arguments x0-x7 (it may change them: they are put back into the
   Ctx for the body), after sees the same arguments and result = x0 (it may change that: it is put back); the Ctx is there for
   the rest (vector registers: the float result is c->vreg[0]). A callback must not call the wrapped function through the lift
   without care: hl_game_call of the same address is wrapped again (a depth of one is safe, the registry does not guard it).
   The wrap changes no game state itself. Several modules on one address: a second registration is refused (logged).

   HL_WRAP_TEST=1 registers the proof on one harmless function: f_800219e0, an object's u32 at +8 (a getter, called all the time).
   Before reads the u32 itself through the bridge, after checks the game's result is the same and counts the calls and the
   differences; a line every 2^k calls and the totals, so a run's log shows the wrap applied. Off by default: no registration,
   hl_wrap_active stays 0, the hook costs the one test. A lifted text that does not hash as recorded gets no hook at all (the lift
   says so); the test then logs "no calls" after 20 s of play. */
#include "hl_host.h"
#include "hl_wrap.h"
#include "hl_guest.h"
#include <stdlib.h>
#include <string.h>

#define HL_WRAP_TEST_ADDR 0x800219e0ULL
HL_WRAP_HOOK(800219e0, "a6b7c32ecf1b6575");   /* the proof's function: an object's u32 at +8 (HL_WRAP_TEST) */

volatile int hl_wrap_active;

#define HL_WRAP_MAX 16
typedef struct { uint64_t addr; HlWrapFn before, after; void *user; volatile uint64_t calls; } HlWrapEntry;
static HlWrapEntry wraps[HL_WRAP_MAX];
static int wrap_count;

int hl_wrap_register(uint64_t addr, HlWrapFn before, HlWrapFn after, void *user) {
    if (!hl_game_in_main(addr) || wrap_count >= HL_WRAP_MAX || (!before && !after)) return 0;
    for (int i = 0; i < wrap_count; i++)
        if (wraps[i].addr == addr) return 0;   /* (one module an address) */
    wraps[wrap_count].addr = addr, wraps[wrap_count].before = before, wraps[wrap_count].after = after;
    wraps[wrap_count].user = user;
    wrap_count++;
    hl_wrap_active = 1;
    return 1;
}

/* the lifted head's call: 1 when a module wants this call (its before has run, `w` is filled), 0 when not */
int hl_wrap_enter(Ctx *c, uint64_t addr, uint64_t *w) {
    HlWrapEntry *e = NULL;
    for (int i = 0; i < wrap_count; i++)
        if (wraps[i].addr == addr) { e = &wraps[i]; break; }
    if (!e) return 0;
    HlWrapCall *call = (HlWrapCall *)w;
    memset(call, 0, sizeof *call);
    call->addr = addr;
    call->entry = e;
    call->user = e->user;
    for (int i = 0; i < 8; i++) call->arg[i] = c->x[i];
    __atomic_fetch_add(&e->calls, 1, __ATOMIC_RELAXED);
    if (e->before) {
        e->before(c, call);
        for (int i = 0; i < 8; i++) c->x[i] = call->arg[i];
    }
    return 1;
}

void hl_wrap_leave(Ctx *c, uint64_t *w) {
    HlWrapCall *call = (HlWrapCall *)w;
    HlWrapEntry *e = (HlWrapEntry *)call->entry;
    call->result = c->x[0];
    if (e->after) {
        e->after(c, call);
        c->x[0] = call->result;
    }
}

uint64_t hl_wrap_calls(uint64_t addr) {
    for (int i = 0; i < wrap_count; i++)
        if (wraps[i].addr == addr) return __atomic_load_n(&wraps[i].calls, __ATOMIC_RELAXED);
    return 0;
}

/* ---- HL_WRAP_TEST: the proof ---- */
static volatile uint64_t test_checked, test_unreadable, test_diff;

static void test_before(Ctx *c, HlWrapCall *call) {
    uint32_t v;
    (void)c;
    call->scratch[0] = hl_game_read(call->arg[0] + 8, &v, 4) ? (1ULL << 32) | v : 0;   /* (bit 32: read ok) */
}

static void test_after(Ctx *c, HlWrapCall *call) {
    (void)c;
    const uint64_t n = __atomic_add_fetch(&test_checked, 1, __ATOMIC_RELAXED);
    if (!(call->scratch[0] >> 32)) __atomic_add_fetch(&test_unreadable, 1, __ATOMIC_RELAXED);
    else if ((uint32_t)call->scratch[0] != (uint32_t)call->result) __atomic_add_fetch(&test_diff, 1, __ATOMIC_RELAXED);
    if (n == 1 || (n & (n - 1)) == 0 || (n % 1000000) == 0)   /* (the 1st, then each power of two, then each million) */
        hos_log("wrap test: f_800219e0 called %llu times, result differs from a direct read %llu times, %llu unreadable",
                (unsigned long long)n, (unsigned long long)test_diff, (unsigned long long)test_unreadable);
}

__attribute__((constructor)) static void hl_wrap_test_init(void) {
    /* HL_WRAP_TEST=1 (off by default): the function-wrap proof. Wraps f_800219e0, a getter the game calls all the time, with a
       callback pair that counts the calls and checks the result against its own read of the same word; the log shows "wrap test:"
       lines. A development switch: it changes nothing the game computes. */
    const char *e = getenv("HL_WRAP_TEST");
    if (e && e[0] == '1' && !e[1]) hl_wrap_register(HL_WRAP_TEST_ADDR, test_before, test_after, NULL);
}
