// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
/* The store log and the "driven body already at its target" check (JOBS13, game-cpu.md "Fifteenth session").

   A CHECK build only: RX_STORE_LOG=1 at build time makes the store helpers of the lifted code call a64_slog_rec before each
   write (nx2/rtgen.py A64_STORE_LOG), and asks nx2/hl_gates.py for the gate below. A normal build has neither: this unit is
   empty there, the helpers are what they were and the lifted text has no line for the gate.

   HL_STORE_CHECK=1 (needs the check build): the physics driver's body update 0x804f5030(controller, owner) is run as
   translated, as always, but when the controller asks a driven update (flags +256 bit 7) and its target (three floats at +60)
   equals the owner's position (+0x8c, +0x9c, +0xac) bit for bit, the stores of the call are logged: (address, size, old, new).
   Afterwards every byte of the call whose last value is not its first (a net change) is classed by where it lies: the controller
   record, the owner record, the objects they point to (one more level), the call's own stack, the rest; and every store by
   whether it wrote the value that was there. The table is written to the game log every 10 s, cumulative.
   HL_STORE_CHECK_EVERY=<n>: log only one at-target call in n (default 1). Nothing the call writes is changed. */
#include "hl_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(A64_STORE_LOG)
#include <windows.h>

#define SL_CAP 16384
typedef struct { uint64_t a, old, nw; uint32_t n; } sl_ent;
_Thread_local uint32_t a64_slog_on;
static _Thread_local sl_ent *sl_buf;
static _Thread_local uint32_t sl_n, sl_over;

void a64_slog_rec(uint64_t a, uint32_t n, uint64_t v) {
    if (!sl_buf) sl_buf = (sl_ent *)malloc(sizeof(sl_ent) * SL_CAP);
    if (!sl_buf || sl_n >= SL_CAP) { sl_over++; return; }
    sl_ent *e = &sl_buf[sl_n++];
    e->a = a; e->n = n; e->old = 0; e->nw = n == 8 ? v : v & ((1ull << (8 * n)) - 1);
    memcpy(&e->old, GP(a), n);
}

/* ---- statistics (one process-wide table; the gate runs on the driver job's thread, twice a frame) ---- */
enum { CLS_380, CLS_80, CLS_OTHER, CLS_N };
static const char *const cls_name[CLS_N] = {"flags 0x380", "flags 0x80 alone", "other bit 7"};
typedef struct { char label[40]; uint32_t off; uint8_t cls, used; uint64_t stores, same, diff, net, calls, so, sn; } sl_row;
#define ROWS (1u << 16)
static sl_row *rows;
static volatile LONG lock_state;
static uint64_t calls_total[CLS_N], calls_logged[CLS_N], calls_owner_ne_x1[CLS_N], calls_zero_net[CLS_N], overflow_calls, logs_stores[CLS_N];
static uint64_t bytes_net[CLS_N], bytes_net_other[CLS_N];
static int check_on, every = 1;
static _Thread_local int bypass;
static A64Fn translated;
static volatile int64_t last_report;

typedef struct { uint64_t base, len; char label[40]; } sl_reg;
#define REGS 700
static _Thread_local sl_reg regs[REGS];
static _Thread_local int nregs;

static int reg_cmp(const void *x, const void *y) {
    const sl_reg *a = x, *b = y;
    return a->base < b->base ? -1 : a->base > b->base;
}
static int reg_overlaps(uint64_t base, uint64_t len) {
    for (int i = 0; i < nregs; i++)
        if (base < regs[i].base + regs[i].len && regs[i].base < base + len) return 1;
    return 0;
}
static void reg_add(uint64_t base, uint64_t len, const char *label) {
    if (nregs >= REGS || reg_overlaps(base, len)) return;
    regs[nregs].base = base; regs[nregs].len = len;
    snprintf(regs[nregs].label, sizeof regs[nregs].label, "%s", label);
    nregs++;
}
/* a guest word that looks like a pointer into the heap and whose first bytes are readable now */
static int plausible(uint64_t p) {
    return p >= 0x80000000ull && p < 0x8000000000ull && !(p & 7) && !IsBadReadPtr(GP(p), 0x100);
}
static void reg_discover(uint64_t base, uint32_t scan, const char *prefix, int depth) {
    for (uint32_t o = 0; o < scan; o += 8) {
        const uint64_t p = G64(base + o);
        if (!plausible(p)) continue;
        char lab[40];
        snprintf(lab, sizeof lab, "%s+%#x>", prefix, o);
        if (nregs >= REGS) return;
        if (!reg_overlaps(p, 0x100)) {
            reg_add(p, 0x400, lab);
            if (depth < 1 && nregs > 0 && regs[nregs - 1].base == p) reg_discover(p, 0x100, lab, depth + 1);
        }
    }
}
static sl_row *row_for(int cls, const char *label, uint32_t off) {
    uint32_t h = 2166136261u ^ (uint32_t)cls;
    for (const char *s = label; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    h = (h ^ off) * 16777619u;
    for (uint32_t k = 0; k < ROWS; k++) {
        sl_row *r = &rows[(h + k) & (ROWS - 1)];
        if (!r->used) {
            r->used = 1; r->cls = (uint8_t)cls; r->off = off;
            snprintf(r->label, sizeof r->label, "%s", label);
            return r;
        }
        if (r->cls == cls && r->off == off && !strcmp(r->label, label)) return r;
    }
    return NULL;
}
static void classify(uint64_t a, uint64_t sp, const char **label, uint32_t *off, char *tmp) {
    if (a < sp && a + 0x8000 >= sp) { *label = "stack (below entry sp)"; *off = 0; return; }
    int lo = 0, hi = nregs - 1, best = -1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (regs[mid].base <= a) { best = mid; lo = mid + 1; } else hi = mid - 1;
    }
    if (best >= 0 && a < regs[best].base + regs[best].len) { *label = regs[best].label; *off = (uint32_t)(a - regs[best].base); return; }
    snprintf(tmp, 40, "other %#llx", (unsigned long long)(a & ~0xffffull));
    *label = tmp; *off = (uint32_t)(a & 0xffff);
}
static void spin_lock(void) { while (InterlockedCompareExchange(&lock_state, 1, 0)) Sleep(0); }
static void spin_unlock(void) { InterlockedExchange(&lock_state, 0); }

static int cmp_rows(const void *x, const void *y) {
    const sl_row *a = *(sl_row *const *)x, *b = *(sl_row *const *)y;
    const int an = a->label[0] != 'o' || a->label[1] == 'w', bn = b->label[0] != 'o' || b->label[1] == 'w';   /* (named records first) */
    if (an != bn) return bn - an;
    if (a->net != b->net) return a->net < b->net ? 1 : -1;
    return a->stores < b->stores ? 1 : a->stores > b->stores ? -1 : 0;
}
static void report(void) {
    for (int c = 0; c < CLS_N; c++)
        if (calls_total[c])
            hos_log("hl storecheck: %s: %llu calls at target, %llu logged, %llu with no net change outside the stack, owner != x1 in %llu, "
                    "%llu stores, net-changed bytes %llu (outside named records %llu); log overflow calls %llu",
                    cls_name[c], (unsigned long long)calls_total[c], (unsigned long long)calls_logged[c],
                    (unsigned long long)calls_zero_net[c], (unsigned long long)calls_owner_ne_x1[c], (unsigned long long)logs_stores[c],
                    (unsigned long long)bytes_net[c], (unsigned long long)bytes_net_other[c], (unsigned long long)overflow_calls);
    sl_row **v = (sl_row **)malloc(sizeof(sl_row *) * ROWS);
    if (!v) return;
    for (int c = 0; c < CLS_N; c++) {
        size_t n = 0;
        for (uint32_t i = 0; i < ROWS; i++)
            if (rows[i].used && rows[i].cls == c && rows[i].label[0] != 's') v[n++] = &rows[i];
        qsort(v, n, sizeof *v, cmp_rows);
        for (size_t i = 0; i < n && i < 120; i++)
            hos_log("hl storecheck: %s: %s +%#x: %llu stores, %llu same value, %llu different, net-changed in %llu calls, last %#llx -> %#llx",
                    cls_name[c], v[i]->label, v[i]->off, (unsigned long long)v[i]->stores, (unsigned long long)v[i]->same,
                    (unsigned long long)v[i]->diff, (unsigned long long)v[i]->net, (unsigned long long)v[i]->so, (unsigned long long)v[i]->sn);
    }
    free(v);
}

typedef struct { uint64_t a; uint8_t first, last, used; } sl_byte;
#define BYTES (1u << 18)
static _Thread_local sl_byte *btab;
static _Thread_local uint32_t bused[SL_CAP * 8];

HL_CHECK_GATE(804f5030, "c502d681942b9169") {
    if (!check_on || bypass) return 0;
    const uint64_t ctrl = c->x[0];
    if (!ctrl) return 0;
    const uint64_t owner = G64(ctrl + 240);
    if (!owner || !plausible(owner & ~7ull)) return 0;
    const uint64_t flags = G64(ctrl + 256);
    if (!(flags & 0x80)) return 0;
    if (G32(ctrl + 60) != G32(owner + 0x8c) || G32(ctrl + 64) != G32(owner + 0x9c) || G32(ctrl + 68) != G32(owner + 0xac)) return 0;
    const int cls = (flags & 0x380) == 0x380 ? CLS_380 : (flags & 0x380) == 0x80 ? CLS_80 : CLS_OTHER;
    static volatile LONG seen;
    if (!translated) translated = hl_translated(0x804f5030ULL);
    if (!translated) return 0;
    const LONG k = InterlockedIncrement(&seen);
    if (every > 1 && k % every) return 0;
    if (!btab) btab = (sl_byte *)calloc(BYTES, sizeof(sl_byte));
    if (!btab) return 0;
    const uint64_t sp = c->x[31], x1 = c->x[1];
    /* the records the call may write, looked at before it runs */
    nregs = 0;
    reg_add(ctrl, 0x400, "ctrl");
    reg_add(owner, 0x400, "owner");
    reg_discover(ctrl, 0x200, "ctrl", 0);
    reg_discover(owner, 0x400, "owner", 0);
    qsort(regs, nregs, sizeof regs[0], reg_cmp);
    sl_n = 0; sl_over = 0;
    bypass = 1;
    a64_slog_on = 1;
    translated(c);
    a64_slog_on = 0;
    bypass = 0;
    /* net change per byte: the first old value against the last new one */
    uint32_t nused = 0;
    for (uint32_t i = 0; i < sl_n; i++)
        for (uint32_t j = 0; j < sl_buf[i].n; j++) {
            const uint64_t a = sl_buf[i].a + j;
            uint32_t h = (uint32_t)((a * 0x9E3779B97F4A7C15ull) >> 40) & (BYTES - 1);
            while (btab[h].used && btab[h].a != a) h = (h + 1) & (BYTES - 1);
            const uint8_t o = (uint8_t)(sl_buf[i].old >> (8 * j)), nb = (uint8_t)(sl_buf[i].nw >> (8 * j));
            if (!btab[h].used) { btab[h].used = 1; btab[h].a = a; btab[h].first = o; bused[nused++] = h; }
            btab[h].last = nb;
        }
    spin_lock();
    if (!rows) rows = (sl_row *)calloc(ROWS, sizeof(sl_row));
    calls_total[cls]++; calls_logged[cls]++;
    if (x1 != owner) calls_owner_ne_x1[cls]++;
    if (sl_over) overflow_calls++;
    logs_stores[cls] += sl_n;
    int any_net = 0;
    char tmp[40];
    for (uint32_t i = 0; i < sl_n && rows; i++) {
        const char *lab; uint32_t off;
        classify(sl_buf[i].a, sp, &lab, &off, tmp);
        sl_row *r = row_for(cls, lab, off & ~7u);
        if (!r) continue;
        r->stores++;
        if (sl_buf[i].old == sl_buf[i].nw) r->same++; else r->diff++;
    }
    /* a row's "net" counts the calls in which one of its 8-byte words has a byte whose last value is not its first */
    for (uint32_t u = 0; u < nused && rows; u++) {
        sl_byte *b = &btab[bused[u]];
        if (b->first != b->last) {
            const char *lab; uint32_t off;
            classify(b->a, sp, &lab, &off, tmp);
            if (lab[0] == 's') continue;   /* (the call's own frame) */
            sl_row *r = row_for(cls, lab, off & ~7u);
            if (r) {
                r->net++;
                uint64_t wo = 0, wn = 0;   /* (the word's bytes: first value and last value; bytes the call did not store keep what memory has) */
                for (int j = 0; j < 8; j++) {
                    const uint64_t ba = (b->a & ~7ull) + j;
                    uint32_t h = (uint32_t)((ba * 0x9E3779B97F4A7C15ull) >> 40) & (BYTES - 1);
                    while (btab[h].used && btab[h].a != ba) h = (h + 1) & (BYTES - 1);
                    const uint8_t cur = *(uint8_t *)GP(ba);
                    wo |= (uint64_t)(btab[h].used ? btab[h].first : cur) << (8 * j);
                    wn |= (uint64_t)(btab[h].used ? btab[h].last : cur) << (8 * j);
                }
                r->so = wo; r->sn = wn;
            }
            any_net = 1;
            bytes_net[cls]++;
            if (lab[0] == 'o' && lab[1] == 't') bytes_net_other[cls]++;
        }
    }
    if (!any_net) calls_zero_net[cls]++;
    spin_unlock();
    for (uint32_t u = 0; u < nused; u++) memset(&btab[bused[u]], 0, sizeof(sl_byte));
    const int64_t now = hos_now_ns(), was = last_report;
    if (!was) last_report = now;
    else if (now - was >= 10000000000LL && InterlockedCompareExchange64((volatile LONG64 *)&last_report, now, was) == was) {
        spin_lock();
        report();
        spin_unlock();
    }
    return 1;
}
__attribute__((constructor)) static void hl_storelog_start(void) {
    const char *e = getenv("HL_STORE_CHECK");
    if (!e || e[0] != '1') return;
    const char *ev = getenv("HL_STORE_CHECK_EVERY");
    every = ev && atoi(ev) > 0 ? atoi(ev) : 1;
    check_on = 1;
    hl_gate_on_804f5030 = 1;
    hos_log("hl storecheck: on (the store log is in this build), one at-target call in %d", every);
}
#endif
typedef int hl_storelog_empty_unit;   /* (a normal build: nothing here) */
