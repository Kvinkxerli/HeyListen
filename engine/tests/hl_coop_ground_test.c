// Copyright (C) 2026 Sacrappy

/* The ground for co-op modules over a fake guest: the call bridge (host/hl_guest.h) and the function-wrap registry
   (host/hl_wrap.c, with the head nx2/hl_gates.py puts in a lifted function; tests/test_coop_ground.py builds this file with
   copies of those two sources, the fake hos.h / hl_host.h in this test's folder, and the hooked function text in
   wrapped_fn.inc). Run with HL_WRAP_TEST=1 in the environment for the proof's mode, without for the plain one. */
#include "hos.h"
#include "hl_guest.h"
#include "hl_wrap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t hos_heap_size = 0x10000;
static uint8_t *heap, *mainmem;
int marks;
uint64_t mark_a, mark_n;
static char logbuf[4096];

uint8_t *fake_ptr(uint64_t a) {
    if (a >= HOS_HEAP_BASE) return heap + (a - HOS_HEAP_BASE);
    return mainmem + (a - 0x80020000ULL);
}
void hos_log(const char *fmt, ...) {
    va_list ap;
    char line[400];
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    strncat(logbuf, line, sizeof logbuf - strlen(logbuf) - 2);
    strcat(logbuf, "\n");
}

int hos_mem_region(uint64_t a, uint64_t n) { return a >= 0x2000000000ULL && n && a + n > a && a + n <= 0x2000001000ULL; }   /* (one fake address region) */
void hl_gate_declared(unsigned long long guest) { (void)guest; }   /* (the hooks' constructors) */
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* ---- fake guest functions the bridge calls ---- */
static int ran;
static uint64_t seen_sp, seen_x[8];
static void fn_adds(Ctx *c) {   /* x0 = x0 + x1 + x2; clobbers x19 and x30 and the stack pointer, as a guest function may */
    ran++;
    seen_sp = c->x[31];
    for (int i = 0; i < 8; i++) seen_x[i] = c->x[i];
    c->x[0] = c->x[0] + c->x[1] + c->x[2];
    c->x[19] = 0xdead;
    c->x[30] = 0xbeef;
    c->x[31] -= 64;
}
#define FN_ADDS 0x80100000ULL
A64Fn a64_lookup(uint64_t fn) { return fn == FN_ADDS ? fn_adds : NULL; }

/* ---- the wrapped function: the hooked text (wrapped_fn.inc is the head the lift writes plus a stand-in body) ---- */
static int body_runs, getter_mode;
#define wrapped f_800219e0
void f_800219e0(Ctx *__restrict A64_NOESC c);
#include "wrapped_fn.inc"

static uint64_t before_calls, after_calls, last_arg0, last_result;
static void my_before(Ctx *c, HlWrapCall *call) {
    before_calls++;
    last_arg0 = call->arg[0];
    CHECK(call->addr == 0x800219e0ULL && call->arg[0] == c->x[0] && call->result == 0);
    if (call->arg[3] == 77) call->arg[0] += 1000;   /* (a before may change the arguments) */
    call->scratch[1] = call->arg[0] * 2;
}
static void my_after(Ctx *c, HlWrapCall *call) {
    after_calls++;
    last_result = call->result;
    CHECK(call->result == c->x[0]);
    CHECK(call->scratch[1] == call->arg[0] * 2);   /* (what before left reaches after) */
    if (call->arg[3] == 88) call->result += 5;      /* (an after may change the result) */
}

int main(int argc, char **argv) {
    const int test_mode = argc > 1 && !strcmp(argv[1], "proof");
    getter_mode = test_mode;
    heap = calloc(1, 0x10000);
    mainmem = calloc(1, 0x5000000);
    CHECK(heap && mainmem);
    Ctx c;
    memset(&c, 0, sizeof c);

    /* the bridge: ranges */
    CHECK(hl_game_ok(HOS_HEAP_BASE, 8) && hl_game_ok(HOS_HEAP_BASE + 0x10000 - 8, 8));
    CHECK(!hl_game_ok(HOS_HEAP_BASE + 0x10000 - 7, 8));                    /* (the end cuts it) */
    CHECK(!hl_game_ok(HOS_HEAP_BASE + 0x10000, 1) && !hl_game_ok(HOS_HEAP_BASE, 0));
    CHECK(!hl_game_ok(~0ULL - 3, 8));                                      /* (a range that wraps the address space) */
    CHECK(hl_game_ok(0x80020000ULL, 4) && hl_game_ok(0x85020000ULL - 4, 4));
    CHECK(!hl_game_ok(0x85020000ULL - 3, 4) && !hl_game_ok(0x8001fffcULL, 8) && !hl_game_ok(0x85020000ULL, 1));
    CHECK(hl_game_ok(0x2000000000ULL, 0x1000) && hl_game_ok(0x2000000ff8ULL, 8) && !hl_game_ok(0x2000000ff9ULL, 8) && !hl_game_ok(0x2000001000ULL, 1));   /* (a region above the heap) */
    CHECK(!hl_game_ok(0x1000, 4) && !hl_game_ok(0x90000000ULL, 4));       /* (neither the heap nor main) */
    CHECK(hl_game_ok(HOS_HEAP_BASE + 8, 0x10000 - 8) && !hl_game_ok(HOS_HEAP_BASE + 8, 0x10000));   /* (a length that cannot fit) */

    /* the bridge: read and write; a write marks, a refused one marks and touches nothing */
    uint32_t v = 0x11223344, got = 0;
    CHECK(hl_game_write(HOS_HEAP_BASE + 0x20, &v, 4) && marks == 1 && mark_a == HOS_HEAP_BASE + 0x20 && mark_n == 4);
    CHECK(hl_game_read(HOS_HEAP_BASE + 0x20, &got, 4) && got == v);
    got = 7;
    CHECK(!hl_game_read(0x1234, &got, 4) && got == 7);                     /* (left alone) */
    CHECK(!hl_game_write(0x1234, &v, 4) && marks == 1);
    CHECK(!hl_game_write(HOS_HEAP_BASE + 0x10000 - 2, &v, 4) && marks == 1 && heap[0x10000 - 2] == 0);
    CHECK(hl_game_write(0x80020000ULL, &v, 4) && mainmem[0] == 0x44 && marks == 2);

    /* the bridge: a call */
    c.x[19] = 1, c.x[30] = 2, c.x[31] = 0x3000, c.x[5] = 55;
    const uint64_t args[3] = {10, 20, 30};
    uint64_t ret = 0;
    CHECK(hl_game_call(&c, FN_ADDS, 0x2000, args, 3, &ret) && ret == 60 && ran == 1);
    CHECK(seen_sp == 0x2000 && seen_x[0] == 10 && seen_x[1] == 20 && seen_x[2] == 30 && seen_x[5] == 55);
    CHECK(c.x[19] == 1 && c.x[30] == 2 && c.x[31] == 0x3000 && c.x[0] == 0 && c.x[5] == 55);   /* (the Ctx as it was) */
    CHECK(hl_game_call(&c, FN_ADDS, 0x2000, args, 3, NULL) && ran == 2);                     /* (no result wanted) */
    CHECK(!hl_game_call(&c, 0x80100010ULL, 0x2000, args, 3, &ret) && ran == 2);              /* (no function there) */
    CHECK(!hl_game_call(&c, 0x1000, 0x2000, args, 3, &ret) && !hl_game_call(&c, 0x85020000ULL, 0x2000, args, 3, &ret));
    CHECK(!hl_game_call(&c, FN_ADDS, 0x2000, args, 9, &ret) && ran == 2);                    /* (more than eight arguments) */
    CHECK(hl_game_call(&c, FN_ADDS, 0x2000, args, 0, &ret) && ran == 3 && seen_x[5] == 55);   /* (no argument: the registers as they were) */

    /* the wraps: nothing registered (or the proof's registration, by HL_WRAP_TEST) */
    memset(&c, 0, sizeof c);
    if (!test_mode) {
        CHECK(hl_wrap_active == 0);
        c.x[0] = 1;
        wrapped(&c);
        CHECK(c.x[0] == 2 && hl_wrap_calls(0x800219e0ULL) == 0 && body_runs == 1);   /* (the body as it was, no callback) */
        CHECK(!hl_wrap_register(0x1000, my_before, my_after, NULL));                  /* (not in main) */
        CHECK(!hl_wrap_register(0x800219e0ULL, NULL, NULL, NULL));                    /* (nothing to run) */
        CHECK(hl_wrap_active == 0);
        CHECK(hl_wrap_register(0x800219e0ULL, my_before, my_after, NULL) && hl_wrap_active == 1);
        CHECK(!hl_wrap_register(0x800219e0ULL, my_before, my_after, NULL));           /* (one module an address) */
        for (uint64_t a = 0; a < 20; a++) hl_wrap_register(0x80300000ULL + a * 16, my_before, NULL, NULL);
        CHECK(hl_wrap_calls(0x80300000ULL + 15 * 16) == 0 && !hl_wrap_register(0x80400000ULL, my_before, NULL, NULL));   /* (full: 16) */

        body_runs = 0;
        c.x[0] = 5, c.x[1] = 0, c.x[3] = 0;
        wrapped(&c);
        CHECK(c.x[0] == 6 && body_runs == 1 && before_calls == 1 && after_calls == 1 && last_arg0 == 5 && last_result == 6);
        CHECK(hl_wrap_calls(0x800219e0ULL) == 1);
        c.x[0] = 5, c.x[3] = 77;   /* before changes the argument: the body sees it */
        wrapped(&c);
        CHECK(c.x[0] == 1006 && body_runs == 2 && last_result == 1006);
        c.x[0] = 5, c.x[3] = 88;   /* after changes the result: the caller sees it */
        wrapped(&c);
        CHECK(c.x[0] == 11 && last_result == 6);
        /* a recursive call of the game is wrapped too (the head's flag is spent by the second entry only) */
        before_calls = after_calls = 0, body_runs = 0;
        c.x[0] = 0, c.x[1] = 2, c.x[3] = 0;   /* (x1 more nested calls) */
        wrapped(&c);
        CHECK(body_runs == 3 && before_calls == 3 && after_calls == 3 && c.x[0] == 3);
        CHECK(hl_wrap_calls(0x800219e0ULL) == 6);
    } else {
        CHECK(hl_wrap_active == 1);   /* (HL_WRAP_TEST=1: the proof registered itself from its constructor) */
        /* an object whose u32 at +8 is 4242: the proof's after compares the result with its own read of that word */
        const uint32_t word = 4242;
        hl_game_write(HOS_HEAP_BASE + 0x108, &word, 4);
        for (int i = 0; i < 100; i++) {
            c.x[0] = HOS_HEAP_BASE + 0x100;
            wrapped(&c);
            CHECK(c.x[0] == 4242 + 0);   /* (the stand-in body returns x0 + 8's word: unchanged by the wrap) */
        }
        c.x[0] = 0x1234;   /* (an object pointer outside the guest: counted as unreadable, the result untouched) */
        wrapped(&c);
        CHECK(hl_wrap_calls(0x800219e0ULL) == 101);
        CHECK(strstr(logbuf, "wrap test: f_800219e0 called 1 times, result differs from a direct read 0 times, 0 unreadable"));
        CHECK(strstr(logbuf, "called 64 times, result differs from a direct read 0 times, 0 unreadable"));
    }
    if (fails) {
        printf("%d checks failed\n", fails);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
