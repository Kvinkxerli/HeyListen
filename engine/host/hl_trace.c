// Copyright (C) 2026 Sacrappy

/* (HeyListen native engine) The crash recorder's game side (hl_trace.h; tools/bench/hltrace.py reads its file).

   HL_TRACE=<mask> (0 or unset: off, the default; 1: everything; else the bits of hl_trace.h: 2 memory, 4 jobs, 8 the
   native bricks' memory decisions, 16 scene). With the memory bit, entry gates on the game's heaps' allocation and free
   functions (every heap class's virtual alloc and free of docs/native-engine/memory-boundary.md section 2, and the
   standard allocator's aligned_alloc, malloc, calloc, realloc and free) record each block with its size, heap and the
   guest caller chain (6 return addresses from the frame chain) into the live blocks' table, and each free into the last
   frees' ring with the block's allocation record; the gates are in every build and switched on only by the trace.
   At a crash (the unhandled exception report, and the OS layer's FATAL, among them a call to an address with no
   function) the report says which block the faulting address and each register are in, live or freed, allocated and
   freed by whom and when, then the last 200 events of the crashing thread and the last 50 of every other thread merged
   by time, the same lines also into hl_trace_crash.txt; and hl_trace.bin is written in the game's folder.
   The back end (gpu/vk, through the renderer interface's trace_gpu) records its writes into guest memory (write-backs and
   the lazy release's), its mirrors made and given back, imports made and given back and readback pages: a block's report
   says which of them covered it, when, in which submission, and how far the GPU was.
   HL_TRACE_DUMP=<s>: also write hl_trace.bin <s> seconds after the start (runs that end by being stopped), after a
   report as a crash prints it (with the last 3 events of each thread). */
#include "hl_host.h"
#include "hl_trace.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/* The heaps' entry points, and how their arguments are: alloc functions return the block in x0. */
typedef struct {
    uint64_t guest;
    int size_arg;    /* the size's register (-1: calloc's two) */
    int ptr_arg;     /* free: the block's register; realloc: the old block's */
    int heap_arg;    /* the heap's register (-1: the standard allocator) */
} Entry;

static const uint64_t mem_gates[] = {0x809df950, 0x803b44e0, 0x834921a0, 0x801e8460, 0x80504840, 0x8080fd70, 0x834931b0,
                                     0x808101d0, 0x806a22f0, 0x834991f0, 0x83499320, 0x834bdd90, 0x834bdfc0, 0x8005eca0,
                                     0x814e6c90, 0x814e6ce0, 0x814e6d50, 0x80709580};
#define GATES_IN(what, list) hl_gates_in(what, list, (int)(sizeof list / sizeof list[0]))

/* The caller chain: the return address, then the frame chain from x29 (the gate runs before the function's own frame),
   followed while it stays on this thread's stack above sp. */
static void chain_of(Ctx *c, uint32_t *chain) {
    chain[0] = (uint32_t)c->x[30];
    uint64_t fp = c->x[29];
    const uint64_t sp = c->x[31];
    int k = 1;
    for (; k < HL_TRACE_CHAIN; k++) {
        if (!fp || (fp & 15) || fp < sp || fp - sp > (8u << 20)) break;
        const uint64_t lr = G64(fp + 8), next = G64(fp);
        chain[k] = (uint32_t)lr;
        if (next <= fp) {
            k++;
            break;
        }
        fp = next;
    }
    for (; k < HL_TRACE_CHAIN; k++) chain[k] = 0;
}

static _Thread_local int through;   /* the next gate entered on this thread lets the translated body run */

/* (CRASH3) RX_VK_STALE_HEAD_GUARD (default 1; 0: off): the big blocks the game's heaps freed, for the back end's bare storage entries
   (hl_stale_heads.h; the host table's bare_head_live, host/rx_backend.c). With it the gates run without the trace too: then
   only these two table writes, no chain and no record */
#include "hl_stale_heads.h"
static HlStaleHeads stale_heads;
static int stale_on;

/* (CRASH1, HL_TRACE=2 HL_TRACE_WB=1) the guard judged against the recorder's exact live blocks: at each question for a bare written
   entry the recorder says what it knows of the address, and a freed block's start (or a small CPU object over it) is a stale
   pointer the guard must refuse. Each table's answer is counted by that class (0 no block known, 1 inside a live block, 4 a live big
   block starts there, 5 a live small block starts there, 6 the start of a freed block, 7 a place inside a freed block). A stale one (class 5 or 6) told live is a miss of that table: a stale write the guard let through. The first of each
   distinct address missed is described (the recorder's lines for it) */
enum { BARE_CLASSES = 8, BARE_CACHE = 1024, BARE_TOLD = 32 };
static struct {
    atomic_flag lock;
    int on;
    struct { uint64_t addr, at_ms; int cls; } cache[BARE_CACHE];   /* (the slow lookups' answers, kept 1 s) */
    uint64_t told[BARE_TOLD];
    _Atomic uint64_t asked, told_live[3][BARE_CLASSES], told_stale[3][BARE_CLASSES];   /* [0] the direct-mapped table, [1] the exact one, [2] the NVN buffers' */
} bare;

static void bare_check(uint64_t guest, const int stale[3]) {
    int cls = 4;
    uint64_t live_size = 0;
    atomic_fetch_add_explicit(&bare.asked, 1, memory_order_relaxed);
    if (hl_trace_live_start(guest, &live_size)) {
        cls = live_size < HL_STALE_BIG ? 5 : 4;
    } else {
        const uint64_t now = GetTickCount64();
        const uint32_t k = (uint32_t)((guest >> 4) * 0x9E3779B97F4A7C15ull >> 40) & (BARE_CACHE - 1);
        while (atomic_flag_test_and_set_explicit(&bare.lock, memory_order_acquire)) {}
        const int hit = bare.cache[k].addr == guest && now - bare.cache[k].at_ms < 1000;
        if (hit) cls = bare.cache[k].cls;
        atomic_flag_clear_explicit(&bare.lock, memory_order_release);
        if (!hit) {
            HlTraceRecord live;
            HlTraceFree fr;
            const int got = hl_trace_lookup(guest, &live, &fr);   /* (a scan of the tables: once a second for an address) */
            cls = !(got & 2) ? got : fr.freed.addr == guest ? 6 : (got & 1) ? 1 : 7;   /* (a freed block's own start; inside a live block, whatever was freed there once; else inside a freed one) */
            while (atomic_flag_test_and_set_explicit(&bare.lock, memory_order_acquire)) {}
            bare.cache[k].addr = guest, bare.cache[k].at_ms = now, bare.cache[k].cls = cls;
            atomic_flag_clear_explicit(&bare.lock, memory_order_release);
        }
    }
    if ((cls == 5 || cls == 6 || cls == 7) && (!stale[0] || !stale[1])) {
        int fresh = 0;
        while (atomic_flag_test_and_set_explicit(&bare.lock, memory_order_acquire)) {}
        for (int k = 0; k < BARE_TOLD; k++) {
            if (bare.told[k] == guest) break;
            if (!bare.told[k]) {
                bare.told[k] = guest;
                fresh = 1;
                break;
            }
        }
        atomic_flag_clear_explicit(&bare.lock, memory_order_release);
        if (fresh) {
            hos_log("hl stale heads: CHECK: a bare written entry points at %#llx, %s; told live by %s:", (unsigned long long)guest,
                    cls == 5 ? "where a small block (a CPU object) starts now" : cls == 6 ? "the start of a block the game freed" : "a place inside a block the game freed",
                    !stale[0] && !stale[1] ? "both heap tables" : !stale[0] ? "the direct-mapped table" : "the exact table");
            hl_trace_describe("bare entry", guest);
        }
    }
    for (int w = 0; w < 3; w++)
        atomic_fetch_add_explicit(stale[w] ? &bare.told_stale[w][cls] : &bare.told_live[w][cls], 1, memory_order_relaxed);
}/* (CRASH1) The NVN buffers the game made, by their start in guest memory (the pools' storage is guest memory): nvnBufferInitialize lists a
   buffer of 4 KB or more live, nvnBufferFinalize marks it freed (host/nvn_native.c). The game finalizes the culling buffer in its destroy
   path before the heap takes the memory back, so this says what the heaps' gates say without them: a lift whose functions the gates do
   not match (a Linux builder's, a build with code mods) has no heap table, and these reports of v0.4.4 did not stop there. Always listed;
   judged with the heap table or, where the gates are missing, in its place (RX_VK_STALE_HEAD_NVN=0: never). In 2.9 million questions of a 15 minute run\n   its answers were the exact heap table's, none against a live buffer; it also covers a freed start that a CPU object of 4 KB or more takes */
static HlStaleHeads nvn_bufs;
static int nvn_on;
void hos_nvn_buffer_made(uint64_t guest, uint64_t size) { hl_stale_alloc(&nvn_bufs, guest, size); }
void hos_nvn_buffer_gone(uint64_t guest) { hl_stale_free(&nvn_bufs, guest); }

int hos_bare_head_live(uint64_t guest) {
    if (!stale_on && !nvn_on) return 1;
    const int all[3] = {hl_stale_freed_old(&stale_heads, guest), hl_stale_freed_exact(&stale_heads, guest),
                        hl_stale_freed_exact(&nvn_bufs, guest)};
    if (bare.on) bare_check(guest, all);
    if (!((stale_on && all[stale_heads.old ? 0 : 1]) || (nvn_on && all[2]))) return 1;
    atomic_fetch_add_explicit(&stale_heads.unbound, 1, memory_order_relaxed);
    return 0;
}
static DWORD WINAPI stale_counts_every(void *p) {   /* (its counts in the log once a minute, when they changed) */
    (void)p;
    uint64_t last[5] = {~0ull, 0, 0, 0, 0};
    for (;;) {
        Sleep(60000);
        const uint64_t now[5] = {atomic_load(&stale_heads.unbound), atomic_load(&stale_heads.revived), atomic_load(&stale_heads.freed),
                                 atomic_load(&stale_heads.listed), atomic_load(&stale_heads.kept)};
        if (!memcmp(now, last, sizeof now)) continue;
        memcpy(last, now, sizeof now);
        hos_log("hl stale heads: %llu bindings of a bare written storage entry left unbound (its block freed by the game), %llu freed "
                "starts allocated big again; %llu big heap blocks freed, %llu listed, %llu not listed in the exact table (%s table; "
                "RX_VK_STALE_HEAD_GUARD)", (unsigned long long)now[0], (unsigned long long)now[1], (unsigned long long)now[2],
                (unsigned long long)now[3], (unsigned long long)now[4], stale_heads.old ? "direct-mapped" : "exact");
        if (bare.on) {
            static const char *const names[BARE_CLASSES] = {"no block known", "inside a live block", "(unused)", "(unused)",
                                                            "a live big block starts there", "a live small block starts there", "the start of a freed block", "inside a freed block"};
            hos_log("hl stale heads: CHECK against the recorder: %llu questions", (unsigned long long)atomic_load(&bare.asked));
            for (int w = 0; w < 3; w++)
                for (int k = 0; k < BARE_CLASSES; k++) {
                    const unsigned long long l = atomic_load(&bare.told_live[w][k]), s = atomic_load(&bare.told_stale[w][k]);
                    if (l || s)
                        hos_log("hl stale heads: CHECK %s table, %s: told live %llu, left unbound %llu%s", w == 2 ? "NVN buffers" : w ? "exact" : "direct-mapped",
                                names[k], l, s, l && (k == 5 || k == 6) ? "  <-- a stale write let through" : l && k == 7 ? "  (not a start: not judged)" : "");
                }
        }
    }
    return 0;
}

static int alloc_gate(Ctx *c, uint64_t guest, int size_arg, int heap_arg) {
    if (through) {
        through = 0;
        return 0;
    }
    static A64Fn fns[16];
    static uint64_t addrs[16];
    A64Fn fn = NULL;
    for (int k = 0; k < 16 && !fn; k++)
        if (addrs[k] == guest) fn = fns[k];
    if (!fn) {
        fn = hl_translated(guest);
        if (!fn) return 0;
        for (int k = 0; k < 16; k++)
            if (!addrs[k] || addrs[k] == guest) {
                fns[k] = fn;
                addrs[k] = guest;
                break;
            }
    }
    uint32_t chain[HL_TRACE_CHAIN] = {0};
    if (hl_trace_mask) chain_of(c, chain);
    const uint64_t size = size_arg < 0 ? c->x[0] * c->x[1] : c->x[size_arg];
    const uint64_t heap = heap_arg < 0 ? 0 : c->x[heap_arg];
    const uint64_t old = guest == 0x814e6d50 ? c->x[0] : 0;   /* (realloc: the block it may free) */
    through = 1;
    fn(c);
    const uint64_t block = c->x[0];
    if (old && block) {   /* (moved, or resized in place: listed again with its new size) */
        if (old != block) hl_stale_free(&stale_heads, old);
        hl_trace_free(old, 0, chain);
    }
    hl_stale_alloc(&stale_heads, block, size);
    hl_trace_alloc(block, size, heap, chain);
    return 1;
}

static int free_gate(Ctx *c, int ptr_arg, int heap_arg) {
    if (through) {
        through = 0;
        return 0;
    }
    hl_stale_free(&stale_heads, c->x[ptr_arg]);
    if (!hl_trace_mask) return 0;
    uint32_t chain[HL_TRACE_CHAIN];
    chain_of(c, chain);
    hl_trace_free(c->x[ptr_arg], heap_arg < 0 ? 0 : c->x[heap_arg], chain);
    return 0;   /* (the translated free runs after the record: a block reused after it is seen allocated after it) */
}

/* the heap classes' virtual alloc (heap, size, alignment) and free (heap, block) */
HL_GATE(809df950, "1163e6600b20a70c") { return alloc_gate(c, 0x809df950, 1, 0); }
HL_GATE(803b44e0, "2cb7c92bec707d9a") { return free_gate(c, 1, 0); }
HL_GATE(834921a0, "9ddaa391731b56d9") { return alloc_gate(c, 0x834921a0, 1, 0); }
HL_GATE(801e8460, "8ddb0194e8ec8bf0") { return alloc_gate(c, 0x801e8460, 1, 0); }
HL_GATE(80504840, "dbbe8ced21c227e1") { return free_gate(c, 1, 0); }
HL_GATE(8080fd70, "260b46a53e4654b2") { return alloc_gate(c, 0x8080fd70, 1, 0); }
HL_GATE(834931b0, "7d29d01f835a53bf") { return free_gate(c, 1, 0); }
HL_GATE(808101d0, "7fcfd7ef9a74c5ad") { return alloc_gate(c, 0x808101d0, 1, 0); }
HL_GATE(806a22f0, "8eebf72d129c7e71") { return free_gate(c, 1, 0); }
HL_GATE(834991f0, "c3f2f9bdbeeb8f2b") { return alloc_gate(c, 0x834991f0, 1, 0); }
HL_GATE(83499320, "9b7b3f4409f116d0") { return free_gate(c, 1, 0); }
HL_GATE(834bdd90, "18cfbfaad7a9cd94") { return alloc_gate(c, 0x834bdd90, 1, 0); }
HL_GATE(834bdfc0, "c65f768e158ffd75") { return free_gate(c, 1, 0); }
/* the standard allocator: aligned_alloc (alignment, size), malloc (size), calloc (n, size), realloc (block, size), free */
HL_GATE(8005eca0, "0ce5468d82ee701d") { return alloc_gate(c, 0x8005eca0, 1, -1); }
HL_GATE(814e6c90, "770aecd6a5b7e353") { return alloc_gate(c, 0x814e6c90, 0, -1); }
HL_GATE(814e6ce0, "d3b49da72eac206e") { return alloc_gate(c, 0x814e6ce0, -1, -1); }
HL_GATE(814e6d50, "3b72a1fb983c411a") { return alloc_gate(c, 0x814e6d50, 1, -1); }
HL_GATE(80709580, "e67268a6064c41d8") { return free_gate(c, 0, -1); }

static const char *thread_name(void) {   /* (a thread of the OS layer's or the back end's has no guest thread) */
    HosThread *t = hos_self();
    return t ? hos_thread_name(t) : "host";
}
/* (at a crash the report also goes to hl_trace_crash.txt, written through at each line: a log queue the process's end
   does not drain loses nothing there) */
static FILE *crash_file;
static void out_line(const char *line) {
    hos_log("%s", line);
    if (crash_file) {
        fputs(line, crash_file);
        fputc('\n', crash_file);
        fflush(crash_file);
    }
}

/* (rx_backend.c gives it to the back end: vk_api.h trace_gpu) */
void hl_trace_gpu(uint32_t what, uint64_t guest, uint64_t size, uint64_t pool, uint64_t value, uint64_t done) {
    hl_trace_gpu_record(what, guest, size, pool, value, done);
}

/* (the crash reporter, mkw_glue.c, and hos_fatal, hos_thread.c) */
void hl_trace_on_crash(Ctx *c, uint64_t fault) {
    static volatile LONG once;
    if (!hl_trace_mask || InterlockedExchange(&once, 1)) return;
    static const char *const names[31] = {"x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
                                          "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21",
                                          "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x29", "x30"};
    hos_log_flush();
    crash_file = fopen("hl_trace_crash.txt", "w");
    hl_trace_report(fault, c ? c->x : NULL, names, c ? 31 : 0, 200, 50);
    hos_log_flush();
    const int failed = hl_trace_write("hl_trace.bin");
    out_line(failed ? "TRACE: could not write hl_trace.bin" : "TRACE: wrote hl_trace.bin");
    hos_log_flush();
    if (crash_file) fclose(crash_file), crash_file = NULL;
}

static DWORD WINAPI dump_after(void *p) {
    Sleep((DWORD)(uintptr_t)p * 1000);
    /* (the report as a crash prints it, on this thread's state, with every thread's last 3 events: the format seen) */
    hl_trace_report(0, NULL, NULL, 0, 0, 3);
    uint64_t a, f, u, full, t;
    hl_trace_counts(&a, &f, &u, &full, &t);
    hos_log("hl trace: %llu allocations, %llu frees (%llu of blocks not seen allocated), %llu not listed, %llu threads; %s "
            "hl_trace.bin", (unsigned long long)a, (unsigned long long)f, (unsigned long long)u, (unsigned long long)full,
            (unsigned long long)t, hl_trace_write("hl_trace.bin") ? "could not write" : "wrote");
    return 0;
}

/* ---- HL_STEP_SCAN=<s> (with HL_TRACE=1): which of the game's objects count frames and which count time ----
   At <s> seconds every live block of 16 KB or less (512 MB at most) is copied; W seconds later (HL_STEP_SCAN_SECS, 5) each 32-bit word is
   compared with its copy. Over those W seconds P frames were presented: a word that went up by P (+-1) is a frame counter,
   one that went up by 60 W (+-3%) counts the game's time in 1/60 s; a float that went up by P, by 60 W or by W (+-3%) the
   same in floats. Words are summed by the allocation site of their block (its caller chain's first two return
   addresses): at a frame rate 10% or more away from 60 (HL_FPS_LIMIT=120, or HOS_FRAME_SLEEP_MS for a slower one) the
   frame-counted objects and their makers stand
   apart from the time-counted ones. The table goes to the log and to hl_step_scan.txt. */
typedef struct {
    uint64_t addr, size, off;
    uint32_t site0, site1;
} ScanBlock;
typedef struct {
    ScanBlock *blocks;
    size_t n, cap;
    uint8_t *bytes;
    uint64_t used, budget;
} Scan;
static void scan_take(const HlTraceRecord *r, void *u) {
    Scan *s = u;
    if (r->size == 0 || r->size > 16384 || s->used + r->size > s->budget || s->n == s->cap) return;
    s->blocks[s->n++] = (ScanBlock){r->addr, r->size, s->used, r->chain[0], r->chain[1]};
    s->used += r->size;
}
typedef struct {
    uint32_t site0, site1;
    uint32_t frames, time, fframes, ftime, fsec, words;
} Site;
static int by_frames(const void *a, const void *b) {
    const Site *x = a, *y = b;
    const uint32_t fx = x->frames + x->fframes, fy = y->frames + y->fframes;
    return fx < fy ? 1 : fx > fy ? -1 : 0;
}
static int by_time(const void *a, const void *b) {
    const Site *x = a, *y = b;
    const uint32_t fx = x->time + x->ftime + x->fsec, fy = y->time + y->ftime + y->fsec;
    return fx < fy ? 1 : fx > fy ? -1 : 0;
}
static DWORD WINAPI step_scan(void *p) {
    Sleep((DWORD)(uintptr_t)p * 1000);
    int64_t hos_vi_presents(void);
    Scan s = {0};
    s.cap = 4u << 20;
    s.budget = 512ull << 20;
    s.blocks = malloc(s.cap * sizeof *s.blocks);
    s.bytes = malloc(s.budget);
    if (!s.blocks || !s.bytes) return 0;
    hl_trace_live_each(scan_take, &s);
    const int64_t p0 = hos_vi_presents();
    for (size_t k = 0; k < s.n; k++) memcpy(s.bytes + s.blocks[k].off, GP(s.blocks[k].addr), s.blocks[k].size);
    const char *ws = getenv("HL_STEP_SCAN_SECS");
    const int W = ws && atoi(ws) > 0 ? atoi(ws) : 5;
    Sleep((DWORD)W * 1000);
    const int64_t P = hos_vi_presents() - p0, T = 60 * W;   /* (frames presented; the game's time in 1/60 s) */
    enum { SITES = 1 << 16 };
    Site *sites = calloc(SITES, sizeof *sites);
    if (!sites) return 0;
    uint64_t frames = 0, time = 0;
    for (size_t k = 0; k < s.n; k++) {
        const ScanBlock *b = &s.blocks[k];
        Site *st = NULL;
        for (uint32_t h = (b->site0 * 2654435761u ^ b->site1) & (SITES - 1);; h = (h + 1) & (SITES - 1)) {
            if (!sites[h].site0 || (sites[h].site0 == b->site0 && sites[h].site1 == b->site1)) {
                st = &sites[h];
                break;
            }
        }
        st->site0 = b->site0, st->site1 = b->site1;
        const uint8_t *was = s.bytes + b->off, *now = GP(b->addr);
        for (uint64_t o = 0; o + 4 <= b->size; o += 4) {
            uint32_t a, c;
            memcpy(&a, was + o, 4);
            memcpy(&c, now + o, 4);
            if (a == c) continue;
            st->words++;
            const int64_t d = (int64_t)(int32_t)(c - a);
            const int apart = P < T * 9 / 10 || P > T * 11 / 10;   /* (frames and time told apart) */
            if (apart && d >= P - 1 && d <= P + 1) st->frames++, frames++;
            else if (apart && d >= T * 97 / 100 && d <= T * 103 / 100) st->time++, time++;
            float fa, fc;
            memcpy(&fa, &a, 4);
            memcpy(&fc, &c, 4);
            const float df = fc - fa;
            if (fa == fa && fc == fc && fa > -1e7f && fa < 1e7f && fc > -1e7f && fc < 1e7f) {
                const int apart = P < T * 9 / 10 || P > T * 11 / 10;
                if (apart && df > 0.98f * P && df < 1.02f * P) st->fframes++, frames++;
                else if (apart && df > 0.97f * T && df < 1.03f * T) st->ftime++, time++;
                else if (apart && df > 0.97f * W && df < 1.03f * W) st->fsec++, time++;
            }
        }
    }
    FILE *f = fopen("hl_step_scan.txt", "w");
    char line[256];
#define SCAN_OUT(...) do { snprintf(line, sizeof line, __VA_ARGS__); hos_log("%s", line); if (f) fprintf(f, "%s\n", line); } while (0)
    SCAN_OUT("hl step scan: %llu blocks (%llu MB) compared over %d s with %lld frames presented: %llu words counting frames, "
             "%llu counting time", (unsigned long long)s.n, (unsigned long long)(s.used >> 20), W, (long long)P,
             (unsigned long long)frames, (unsigned long long)time);
    qsort(sites, SITES, sizeof *sites, by_frames);
    for (int k = 0; k < 40 && sites[k].frames + sites[k].fframes; k++)
        SCAN_OUT("hl step scan: frames: site %#x %#x: %u ints, %u floats counting frames (time: %u ints, %u floats, %u seconds; "
                 "%u words changed)", sites[k].site0, sites[k].site1, sites[k].frames, sites[k].fframes, sites[k].time,
                 sites[k].ftime, sites[k].fsec, sites[k].words);
    qsort(sites, SITES, sizeof *sites, by_time);
    for (int k = 0; k < 20 && sites[k].time + sites[k].ftime + sites[k].fsec; k++)
        SCAN_OUT("hl step scan: time: site %#x %#x: %u ints, %u floats in 1/60 s, %u in seconds (frames: %u ints, %u floats)",
                 sites[k].site0, sites[k].site1, sites[k].time, sites[k].ftime, sites[k].fsec, sites[k].frames, sites[k].fframes);
#undef SCAN_OUT
    if (f) fclose(f);
    free(sites);
    free(s.blocks);
    free(s.bytes);
    return 0;
}

/* (CRASH3) HL_TRACE_WB=1 (with HL_TRACE's memory bit): the write-back watch (hl_trace.h hl_trace_wb_counts); its counts in
   the log every 30 s */
static DWORD WINAPI wb_counts_every(void *p) {
    (void)p;
    for (;;) {
        Sleep(30000);
        HlTraceWbCounts n;
        hl_trace_wb_counts(&n);
        hos_log("hl trace wb: %llu write-backs into live heap blocks, %llu blocks allocated over and %llu freed under a "
                "target written back in the last 5 s; %llu targets seen, %llu of them hit; %llu poisoned", (unsigned long long)n.into_live,
                (unsigned long long)n.allocs_over, (unsigned long long)n.frees_under, (unsigned long long)n.targets,
                (unsigned long long)n.targets_hit, (unsigned long long)n.poisoned);
    }
    return 0;
}

/* (CRASH3) HL_TRACE_WB_POISON=1 (a debug switch, with HL_TRACE_WB=1): a write-back into a live heap block leaves
   HL_TRACE_WB_POISON_WORD over that block's bytes instead of the mirror's, for HL_TRACE_WB_POISON_MS: what a stale
   write-back can do at worst, made visible at once (the crash's pointers read 0xbadc0de0bad) */
static void wb_poison(uint64_t guest, uint64_t size) {
    uint8_t *p = (uint8_t *)hos_guest_range(guest, size);
    if (!p) return;
    for (uint64_t k = 0; k < size; k++) {
        const uint64_t at = guest + k;
        p[k] = (uint8_t)(HL_TRACE_WB_POISON_WORD >> (8 * (at & 7)));
    }
    HOS_WRITTEN(p, size);
}
static DWORD WINAPI wb_poison_every(void *p) {
    (void)p;
    Sleep(5000);
    hos_log("hl trace wb: POISON on (HL_TRACE_WB_POISON=1): a write-back into a live heap block leaves %#llx there",
            (unsigned long long)HL_TRACE_WB_POISON_WORD);
    for (;;) {
        Sleep(2);
        hl_trace_wb_poison_tick();
    }
    return 0;
}

/* (a constructor: the heaps' first allocations come before the game's code runs anything else) */__attribute__((constructor)) static void hl_trace_switch(void) {
    const char *e = getenv("HL_TRACE");
    uint32_t mask = e && e[0] ? (uint32_t)strtoul(e, NULL, 0) : 0;
    if (!mask) return;
    if (mask == 1) mask = HL_TR_ALL;
    const char *wb = getenv("HL_TRACE_WB");
    const char *wp = getenv("HL_TRACE_WB_POISON");
    const int watch = (mask & HL_TR_MEM) && wb && atoi(wb) != 0;
    const HlTraceConfig config = {.thread_name = thread_name, .out = out_line, .wb_watch = watch,
                                  .poison = watch && wp && atoi(wp) != 0 ? wb_poison : NULL};
    if (!hl_trace_start(mask, &config)) return;
    if (config.wb_watch) CreateThread(NULL, 0, wb_counts_every, NULL, 0, NULL);
    if (config.poison) CreateThread(NULL, 0, wb_poison_every, NULL, 0, NULL);
    const char *d = getenv("HL_TRACE_DUMP");
    if (d && atoi(d) > 0) CreateThread(NULL, 0, dump_after, (void *)(uintptr_t)atoi(d), 0, NULL);
    const char *sc = getenv("HL_STEP_SCAN");
    if (sc && atoi(sc) > 0) CreateThread(NULL, 0, step_scan, (void *)(uintptr_t)atoi(sc), 0, NULL);
}

/* The gates go on once the lift's gates are known (hl_gates_in reads the presence lines' constructors: asked at the
   first use, from the OS layer's start). */
void hl_trace_gates(void) {
    const char *sh = getenv("RX_VK_STALE_HEAD_GUARD");
    const int stale = !sh || atoi(sh) != 0;
    if (!(hl_trace_mask & HL_TR_MEM) && !stale) return;
    const int in = GATES_IN(hl_trace_mask & HL_TR_MEM ? "HL_TRACE memory" : "RX_VK_STALE_HEAD_GUARD", mem_gates);
    if (hl_trace_mask & HL_TR_MEM)
        hos_log("hl trace: on (mask %#x): the heaps' allocations and frees %s", hl_trace_mask,
                in ? "recorded (18 entry gates)" : "NOT recorded (gates missing from this lift)");
    hos_log("hl stale heads: %s", !stale ? "off (RX_VK_STALE_HEAD_GUARD=0): bare storage entries bound as before"
                                  : in ? "on: a bare written storage entry whose pointer starts a heap block the game freed is left unbound"
                                       : "NOT on (the heaps' gates are missing from this lift)");
    /* (CRASH1) RX_VK_STALE_HEAD_NVN (default 1; 0: off): the NVN buffers'
       finalizes judge a bare written entry too (nvnBufferFinalize marks the buffer's start freed), with no heap gates needed */
    const char *nv = getenv("RX_VK_STALE_HEAD_NVN");
    nvn_on = stale && (nv && nv[0] ? atoi(nv) != 0 : 1);
    if (nvn_on) hl_stale_prealloc(&nvn_bufs, 0x1000000000ull >> 12, 8ull << 18);   /* (CRASH2: as the heap table's leaves, below) */
    if (nvn_on) hos_log("hl stale heads: the NVN buffers finalized by the game judge a bare written entry as well%s", in ? " (with the heap table)" : " (no heap gates in this lift)");
    if (!in) {
        if (nvn_on) CreateThread(NULL, 0, stale_counts_every, NULL, 0, NULL);
        return;
    }
    stale_on = stale;
    /* (CRASH2) the tables' leaves are made here, once, for the guest heap's range (HOS_HEAP_BASE up 8 GB: the heap, the pools in it, the
       buffers of the pools): never in a gate */
    hl_stale_prealloc(&stale_heads, 0x1000000000ull >> 12, 8ull << 18);
    /* (CRASH1) RX_VK_STALE_HEAD_EXACT (default 1; 0: off): the freed big blocks kept in an exact table, a word for each 4 KB page, so that a
       freed start is never forgotten; 0 judges by v0.4.4's direct-mapped table, which lost a freed start whenever another big block took its slot */
    const char *ex = getenv("RX_VK_STALE_HEAD_EXACT");
    stale_heads.old = ex && atoi(ex) == 0;
    const char *wb = getenv("HL_TRACE_WB");
    bare.on = stale && (hl_trace_mask & HL_TR_MEM) && wb && atoi(wb) != 0;
    if (stale)
        hos_log("hl stale heads: judged by the %s table%s (RX_VK_STALE_HEAD_EXACT=0: the direct-mapped one)", stale_heads.old ? "direct-mapped" : "exact",
                bare.on ? ", and checked against the recorder's live blocks (HL_TRACE_WB)" : "");
    if (stale) CreateThread(NULL, 0, stale_counts_every, NULL, 0, NULL);
    hl_gate_on_809df950 = hl_gate_on_803b44e0 = hl_gate_on_834921a0 = hl_gate_on_801e8460 = hl_gate_on_80504840 = 1;
    hl_gate_on_8080fd70 = hl_gate_on_834931b0 = hl_gate_on_808101d0 = hl_gate_on_806a22f0 = hl_gate_on_834991f0 = 1;
    hl_gate_on_83499320 = hl_gate_on_834bdd90 = hl_gate_on_834bdfc0 = hl_gate_on_8005eca0 = hl_gate_on_814e6c90 = 1;
    hl_gate_on_814e6ce0 = hl_gate_on_814e6d50 = hl_gate_on_80709580 = 1;
}
