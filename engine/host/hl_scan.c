// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen, RECRUN2) The slot scan 0x80364080 (the graphics recording job's particle-state reader, docs/native-engine/gfx-record-job.md):
   it walks a table of slots, locks each slot's guest mutex, reads the slot's count (an int32 at +44), and when the count is not above
   zero unlocks and goes on. About 0.3 ms of every frame of the serial recording job, on the frame's critical path, was the host's
   lookup of those mutexes (obj, mutex_lock: a cache miss on each of the table's scattered mutexes), spent on slots that have nothing.
   A lift hook (nx2/hl_gates.py HL_SCAN_HOOK) before the lock calls hl_scan_skip: it reads the count once, without the lock (a 32-bit
   load, acquire), and when it is not above zero says so; the loop then goes on at the place after the unlock, with the registers the
   unlock leaves dead.
   Why it is the same function: the locked read of a count the other threads change under the same mutex returns the value before or
   after their critical section; the peek returns one of the same two. It reads nothing else and writes nothing, so the empty slot's
   iteration is the same either way. The mutex's own state (owner, the object the host makes at the first lock) is not touched by a
   skipped lock: the next real lock makes it. Under contention the peek can see the count a writer has not yet given up, where the
   locked read would have waited for the writer: the scan then reaches that slot one pass later, as it would have had it come first.
   HL_SCAN_PEEK=0: off (the lifted code locks every slot); 1 (default): on; 2: check, the hook does the lock and the unlock itself
   around a second read and counts the cases in which the unlocked read and the locked one differ in being above zero, and never skips
   (the lifted code goes on as it was); a line in the log every 2 M calls. */
#include "hl_host.h"
#include "hl_guest.h"
#include <stdio.h>
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

HL_SCAN_HOOK(80364080, "859ed2c614c8a3fa,dc4d2c661d57ff1b");

volatile int hl_scan_on = 1;
static int scan_mode = 1;
static volatile LONG64 st_calls, st_empty, st_full, st_e2f, st_f2e;

__attribute__((constructor)) static void hl_scan_switches(void) {
    // (RECRUN2) HL_SCAN_PEEK=0|1|2: the slot scan 0x80364080 skips an empty slot without locking its mutex (1, default; 0 off); 2: check mode, counts the cases in which the unlocked read and the locked one disagree and skips none
    const char *e = getenv("HL_SCAN_PEEK");
    if (e && e[0]) scan_mode = atoi(e);
    hl_scan_on = scan_mode != 0;
}

static void scan_report(void) {
    hos_log("hl scan check: %lld slots seen, %lld empty by the unlocked read, %lld not; the locked read differed: %lld empty->full, %lld full->empty",
            (long long)st_calls, (long long)st_empty, (long long)st_full, (long long)st_e2f, (long long)st_f2e);
}

int hl_scan_skip(Ctx *c) {
    const uint64_t slot = c->x[23];
    if (!hl_game_ok(slot + 44, 4)) return 0;
    volatile uint32_t *cnt = (volatile uint32_t *)A64_PTR(slot + 44);
    const int32_t peek = (int32_t)__atomic_load_n(cnt, __ATOMIC_ACQUIRE);
    if (scan_mode != 2) return peek <= 0;
    /* check: the lock, the read under it and the unlock, then the answer 0 (the lifted code does all of it again, as it was) */
    A64Fn lock = a64_lookup(0x851047f0ULL), unlock = a64_lookup(0x851048a0ULL);
    if (!lock || !unlock) return 0;
    const uint64_t x0 = c->x[0], x30 = c->x[30];
    c->x[0] = slot;
    lock(c);
    const int32_t held = (int32_t)__atomic_load_n(cnt, __ATOMIC_ACQUIRE);
    c->x[0] = slot;
    unlock(c);
    c->x[0] = x0, c->x[30] = x30;
    const LONG64 n = InterlockedIncrement64(&st_calls);
    if (peek <= 0) InterlockedIncrement64(&st_empty); else InterlockedIncrement64(&st_full);
    if (peek <= 0 && held > 0) InterlockedIncrement64(&st_e2f);
    if (peek > 0 && held <= 0) InterlockedIncrement64(&st_f2e);
    if ((n & ((1 << 21) - 1)) == 0) scan_report();
    return 0;
}
