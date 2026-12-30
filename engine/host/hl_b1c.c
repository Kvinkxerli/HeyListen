// Copyright (C) 2026 Sacrappy

/* (HeyListen native engine) NATIVE batch 1, group C: hot game functions of the HOT40 list answered natively, bit for bit, each in
   a unit of its own beside hl_math.c's (this file keeps its own switches and counters, so the shared hl_math.c stays as it is).

   Units (names for HL_MATH_UNITS, as hl_math.c's):
     basis   0x814f9460  the frame builder over an array of 0x50-byte records (rotation matrix of a quaternion, or an orthonormal
                         frame from two vectors; hl/math/Basis.h), called directly: HL_GATE

   A call takes the native path only when the thread's guest FPCR has no bit but FZ set and the kernel finds every value
   ordinary (hl/math/Exact.h); otherwise ("declined") the translated function runs, as before.

     HL_MATH=0           nothing native (hl_math.c's switch, read here too)
     HL_MATH_UNITS=basis these units native (as hl_math.c's; "all" every unit); without it, the validated units
     HL_MATH_CHECK=1     the differential check: each call computes the native answer, puts the output back, runs the translated
                         function for real and compares every byte the call may write and the FPSR (counts and the first
                         mismatches to the log). The game gets the translated results only
     HL_MATH_TIME=1      each unit's gate up and every call timed whole, native or translated (a measurement)
     HL_B1C_BASIS=0|1    the one unit off / on (over the default; under HL_MATH_CHECK=1: checked)
   Counters every 10 s with the check (or HL_MATH_LOG=1), and at exit. */
#include "hl_host.h"
#include "hl/c/hl_b1c.h"
#include "hl_guest.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define FPCR_FZ (1ull << 24)
#define FPSR_IXC 0x10ull
enum { LOG_FIRST = 10 };
enum { BASIS, B1C_UNITS };

typedef struct {
    const char *name;
    const char *env;   /* (the unit's own switch) */
    uint64_t guest;
    int validated;
    volatile int *gate;
    A64Fn translated;
    int native_on, check_on;
    volatile LONG64 calls, answered, declined_fpcr, declined_overlap, declined_value, compared, mismatches, fpsr_differs, items;
    volatile LONG64 t_calls[2], t_ticks[2];   /* HL_MATH_TIME: [native, translated] */
    volatile LONG logged;
} B1Unit;

extern volatile int hl_gate_on_814f9460;
static B1Unit units[B1C_UNITS] = {
    /* (the frame builder, from the gate of 0x814f9460: timed_basis. Validated on the main PC (2026-12-05, build b1c2): the replay check compared
       246,760 calls on Market (156,181), Kakariko (48,400), Kokiri (41,548) and Field (631) with no mismatch and no FPSR difference; 14,900 ticks
       a call native against 62,400 translated (Market); HL_B1C_BASIS=0 or HL_MATH_UNITS without basis turns it off) */
    [BASIS] = {.name = "basis", .env = "HL_B1C_BASIS", .guest = 0x814f9460ULL, .validated = 1, .gate = &hl_gate_on_814f9460},
};

static int mode = 1, check, log_on, time_on;
static const char *chosen;
static volatile LONG started;   /* 0: not yet, 1: done, 2: being done */
static _Thread_local int bypass;   /* the check or the timer runs the translated function on this thread: its gate says 0 */

static int listed(const char *list, const char *name) {
    if (!strcmp(list, "all")) return 1;
    const size_t n = strlen(name);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ') p++;
        size_t k = 0;
        while (p[k] && p[k] != ',' && p[k] != ' ') k++;
        if (k == n && !_strnicmp(p, name, n)) return 1;
        p += k;
    }
    return 0;
}

static void b1c_report(int force);
static void b1c_report_at_exit(void) { b1c_report(1); }

/* (a constructor: the gates' switches must be up before the game's first call; the build and the lifted table are looked at once
   the game runs, in b1c_start()) */
__attribute__((constructor)) static void hl_b1c_switches(void) {
    const char *e = getenv("HL_MATH"), *k = getenv("HL_MATH_CHECK"), *t = getenv("HL_MATH_TIME");
    mode = e && e[0] ? atoi(e) : 1;
    check = k && atoi(k) == 1;
    time_on = t && atoi(t) == 1;
    log_on = check || getenv("HL_MATH_LOG") != NULL;
    chosen = getenv("HL_MATH_UNITS");
    if (chosen && !chosen[0]) chosen = NULL;
    for (int i = 0; i < B1C_UNITS; i++) {
        B1Unit *u = &units[i];
        u->check_on = check && (!chosen || listed(chosen, u->name));
        u->native_on = !check && mode != 0 && (chosen ? listed(chosen, u->name) : u->validated);
        const char *o = getenv(u->env);   /* (0: this unit off; 1: on, checked under HL_MATH_CHECK=1) */
        if (o && o[0]) {
            const int on = atoi(o) != 0;
            u->native_on = on && !check && mode != 0;
            u->check_on = on && check;
        }
        *u->gate = u->native_on || u->check_on || time_on;
    }
}

static void b1c_start(void) {
    for (;;) {
        const LONG s = started;
        if (s == 1) return;
        if (s == 0 && InterlockedCompareExchange(&started, 2, 0) == 0) break;
        Sleep(0);
    }
    const int supported = hl_supported_build();
    char line[256];
    int n = snprintf(line, sizeof line, "hl b1c:");
    for (int i = 0; i < B1C_UNITS; i++) {
        B1Unit *u = &units[i];
        if (!supported || !(u->translated = hl_translated(u->guest))) u->native_on = u->check_on = 0;
        *u->gate = u->native_on || u->check_on || (time_on && u->translated);
        n += snprintf(line + n, sizeof line - n, " %s %s;", u->name, u->check_on ? "checked" : u->native_on ? "native" : "off");
    }
    if (!supported) snprintf(line + n, sizeof line - n, " (not the build the native engine's addresses are of)");
    else snprintf(line + n, sizeof line - n, " (HL_MATH=%d%s%s)", mode, chosen ? ", units " : "", chosen ? chosen : "");
    hos_log("%s", line);
    started = 1;
}

static void hex(char *to, size_t cap, const uint8_t *p, size_t n) {
    size_t at = 0;
    for (size_t i = 0; i < n && at + 3 < cap; i++) at += snprintf(to + at, cap - at, "%s%02x", i && !(i & 3) ? " " : "", p[i]);
    to[at] = 0;
}

static void b1c_report(int force) {
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (!force && (now - was < 10000000000LL || InterlockedCompareExchange64(&last, now, was) != was)) return;
    for (int i = 0; i < B1C_UNITS; i++) {
        const B1Unit *u = &units[i];
        if (u->calls)
            hos_log("hl b1c: %s: calls %lld native %lld declined %lld (fpcr %lld, overlap %lld, value %lld) items %lld compared %lld mismatches %lld fpsr-differs %lld",
                    u->name, (long long)u->calls, (long long)u->answered, (long long)(u->declined_fpcr + u->declined_overlap + u->declined_value),
                    (long long)u->declined_fpcr, (long long)u->declined_overlap, (long long)u->declined_value, (long long)u->items,
                    (long long)u->compared, (long long)u->mismatches, (long long)u->fpsr_differs);
        if (u->t_calls[0] || u->t_calls[1])
            hos_log("hl b1c time: %s: native %lld calls, %.0f ticks a call; translated %lld calls, %.0f ticks a call", u->name,
                    (long long)u->t_calls[0], u->t_calls[0] ? (double)u->t_ticks[0] / u->t_calls[0] : 0.0, (long long)u->t_calls[1],
                    u->t_calls[1] ? (double)u->t_ticks[1] / u->t_calls[1] : 0.0);
    }
}

static void note_call(B1Unit *u) {
    InterlockedIncrement64(&u->calls);
    static volatile LONG once;
    if (!InterlockedExchange(&once, 1)) atexit(b1c_report_at_exit);
    b1c_report(0);
}

/* the translated function on this thread's context, its own gate bypassed */
static void run_translated(B1Unit *u, Ctx *c) {
    bypass = 1;
    u->translated(c);
    bypass = 0;
}

/* ---- basis: 0x814f9460 ----
   x0 the descriptor (+0: the guest address of the records, +0xa the 16-bit count, +0xc a flags byte: bits 1 and 2 choose the
   quaternion form), x1 the output records. The function writes the output records and leaves the scratch registers; the callee-saved
   ones it does not touch. The check: the output range is saved, the native answer made and kept, the output put back, the translation
   run, the two compared. */
static int run_basis(B1Unit *u, Ctx *c) {
    if (bypass) return 0;
    if (started != 1) b1c_start();
    const uint8_t *desc = (const uint8_t *)GP(c->x[0]);
    const unsigned n = *(const uint16_t *)(desc + 0xa);
    if (log_on || u->check_on) note_call(u);
    if ((c->fpcr & ~FPCR_FZ) || !n) {
        InterlockedIncrement64(&u->declined_fpcr);
        return 0;
    }
    const int quat = (desc[0xc] & 6) != 0;
    const uint8_t *in = (const uint8_t *)GP(*(const uint64_t *)desc);
    uint8_t *out = (uint8_t *)GP(c->x[1]);
    const size_t bytes = 0x60 * (size_t)n;
    /* (the descriptor must stay out of the output: the guest rereads the count) */
    if ((const uint8_t *)desc + 0x10 > out && desc < out + bytes) {
        InterlockedIncrement64(&u->declined_overlap);
        return 0;
    }
    static _Thread_local uint8_t *snap, *mine;
    static _Thread_local size_t cap;
    if (u->check_on) {
        if (bytes > cap) {
            free(snap), free(mine);
            snap = (uint8_t *)malloc(bytes);
            mine = (uint8_t *)malloc(bytes);
            cap = snap && mine ? bytes : 0;
            if (!cap) return 0;
        }
        memcpy(snap, out, bytes);
    }
    const int why = hl_b1c_basis(in, out, n, quat);
    if (why) {
        InterlockedIncrement64(why == 1 ? &u->declined_overlap : &u->declined_value);
        return 0;
    }
    HOS_WRITTEN(out, bytes);
    InterlockedAdd64(&u->items, n);
    if (!u->check_on) {
        c->fpsr |= FPSR_IXC;
        if (log_on) InterlockedIncrement64(&u->answered);
        return 1;
    }
    memcpy(mine, out, bytes);
    memcpy(out, snap, bytes);
    const uint64_t fpsr = c->fpsr | FPSR_IXC;
    run_translated(u, c);
    InterlockedIncrement64(&u->compared);
    if ((c->fpsr | FPSR_IXC) != fpsr) InterlockedIncrement64(&u->fpsr_differs);
    if (memcmp(out, mine, bytes)) {
        InterlockedIncrement64(&u->mismatches);
        if (InterlockedIncrement(&u->logged) <= LOG_FIRST) {
            size_t k = 0;
            while (k < bytes && out[k] == mine[k]) k++;
            const size_t rec = k / 0x60, m = k & ~(size_t)15;
            char a[64], b[64], d[64];
            hex(a, sizeof a, out + m, 16);
            hex(b, sizeof b, mine + m, 16);
            hex(d, sizeof d, in + 0x50 * rec + 0x20, 16);
            hos_log("hl b1c: basis MISMATCH record %d of %d byte %#x, quat %d, fpcr %#llx: translated %s / native %s; input +0x20 %s", (int)rec, (int)n,
                    (int)(k % 0x60), quat, (unsigned long long)c->fpcr, a, b, d);
        }
    }
    return 1;
}

static int timed_basis(Ctx *c) {
    B1Unit *u = &units[BASIS];
    if (bypass) return 0;
    const int on = u->native_on || u->check_on;
    if (!time_on) return on ? run_basis(u, c) : 0;
    if (started != 1) b1c_start();
    const uint64_t t0 = __builtin_ia32_rdtsc();
    int side = 0;
    if (!(on && run_basis(u, c))) {
        side = 1;
        if (!u->translated) return 0;
        run_translated(u, c);
    }
    const uint64_t t1 = __builtin_ia32_rdtsc();
    InterlockedIncrement64(&u->t_calls[side]);
    InterlockedAdd64(&u->t_ticks[side], (LONG64)(t1 - t0));
    static volatile LONG64 last;
    const int64_t now = hos_now_ns(), was = last;
    if (now - was >= 10000000000LL && InterlockedCompareExchange64(&last, now, was) == was) b1c_report(1);
    return 1;
}
HL_GATE(814f9460, "022542934a8d1048") { return timed_basis(c); }
