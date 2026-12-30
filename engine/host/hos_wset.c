// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen, JOBS9, 3 Dec 2026) HL_PHASE_WSET=1 (off by default; a tool for one run of one scene): which guest pages each phase of
   the game's frame graph reads and writes.

   What it measures. The game's frame graph (the 24-fence graph of docs/native-engine/game-cpu.md, eighth session) is a chain of
   phases: the jobs between two fences. From HL_PHASE_WSET_AT seconds on (default 80, in play), at the next frame graph the page
   protection of every committed read-write page of the guest window (but the guest threads' and fibers' stacks) is set to no
   access. The first access of a job to a page then faults; the handler records (phase, job function, page, read or write), gives
   the page the access it needs (read-only for a read, read-write for a write) and goes on. When the job that took the fault ends
   (the dispatcher's job marks, hl_host.c cb_job_mark), the pages it opened are closed again, so that the next job to touch a page,
   in the same phase or another, faults and is recorded too. Pages opened by a thread that is in no job (the main thread, the
   renderer, the dispatcher's own bookkeeping) are closed again at the next fence. After HL_PHASE_WSET_FRAMES frames (default 4,
   a frame being 24 fences of the frame graph) every page gets its access back and the sets are written to HL_PHASE_WSET_OUT.
   A group is the number of fences finished in the frame (0 to 23) for the jobs of the frame graph, 100 for the jobs of any other
   graph (the physics graphs, the module group, the other schedulers: their job function is in the record), 200 for code that is in
   no job.

   What it does not see. (1) A page a thread has open (the job that first touched it has not ended) can be accessed by another
   thread unseen: two jobs running at once are recorded only if they do not overlap on the page. Jobs of one phase run at once by
   the game's own declaration, so this loses nothing between phases of the frame graph, but a physics job running beside a phase
   can hide behind a longer job of the phase on the same page: read a "no conflict" of such a pair with that in mind. (2) Pages
   committed after the frame graph's last scan are not armed until the next frame's scan. (3) The granularity is the page: two jobs
   writing different bytes of one page are a conflict here. (4) Writes the kernel makes into guest memory (a file read into a
   buffer) are opened first by hos_commit (hos_wset_release); other kernel writers are not covered. (5) Every fault costs several
   microseconds: the frames of the window run many times slower than the game's own, and the game's timing is not the game's.
   Windows only. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int hos_wset_on;

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { S_NONE = 0, S_ARMED = 1, S_READ = 2, S_RW = 3, S_SKIP = 4, S_TRACE = 5 };
enum { K_READ = 1, K_WRITE = 2 };
enum { G_OTHER = 100, G_NOJOB = 200, kFences = 24 };
#define NPAGES ((uint64_t)HOS_GUEST_SPACE >> 12)
#define kFence 0x83ad04e0u

typedef struct { uint32_t page, fn; uint16_t group; uint8_t kind, pad; } Ev;
typedef struct { uint32_t fn; uint16_t group; } Frm;
typedef struct { uint64_t cell; uint32_t fn; uint16_t group; uint8_t kind, tid; } Fev;   /* (stage 2: a 16-byte cell of a traced page; kinds 1 read, 2 write, 3 to 6 the markers below; tid: the thread's index in the .thr file) */
enum { K_MBEGIN = 3, K_MEND = 4, K_MREG = 5, K_MFENCE = 6, K_MJOIN = 7, K_MDETACH = 8 };   /* (SCHED1: markers in the event stream: a marked job's begin / end (cell = its object), the frame graph's registration, a fence's end (cell = ordinal), a detached stage's join (begin 6 / end 7 job marks), a detach) */
typedef struct { Frm stk[16]; int depth; uint32_t *pg; uint32_t np, cap; uint32_t pend[4]; int npend; } Tls;

static uint8_t *st;                 /* (a byte a page of the window: S_*) */
static Ev *evs;
static Fev *fevs;
static volatile LONG64 nfev, fdropped;
static const uint64_t kFevCap = 1ull << 23;
static volatile LONG stage = 1;   /* 1: page sets, 2: the pages two groups share, traced access by access */
static int fine_on = 1;
static uint64_t traced_pages, shared_all;
static int max_groups = 5;
static uint32_t target_fn[8], ntarget;   /* (SCHED1: HL_PHASE_WSET_TARGET=hex,hex: stage 2 traces the pages these jobs write, whoever touches them; and the stream is kept in order) */
static uint32_t mark_fn[8], nmark;       /* (jobs whose begin and end are markers: the targets and 0x83b001c0) */
static int want_frames2;
static const int kDedupeBits = 22;
static volatile uint64_t *dedupe;
static volatile LONG64 n_dup;
static volatile LONG mk_seq;   /* (markers so far: an access repeated across a marker is recorded again) */
static int max_fn = 24;
static struct { char name[64]; unsigned long tid; } thr[256];
static volatile LONG nthr;
static __thread int my_thr;   /* (index + 1) */
static double fine_s = 25;
static volatile LONG64 n_lost_step, n_steps;
static volatile LONG64 nev, dropped, n_fault, n_arm_calls, n_rearm_pages, n_bg, n_kernel, n_fail;
static const uint64_t kEvCap = 1ull << 23;
static SRWLOCK lk = SRWLOCK_INIT;
static volatile LONG active, finished, sched_known;
static volatile uint64_t frame_sched;
static volatile LONG64 fence_ends;   /* (executions of the frame graph seen: a fence ordinal that does not go up) */
static volatile uint64_t fence_obj[kFences];   /* (the frame graph's fences' job objects, by ordinal: Stages.cpp, kind 5) */
static volatile LONG cur_phase = 0, last_ord = -1;
static double at_s = 80;
static int want_frames = 4;
static int64_t t_init;
static uint32_t *bg;                /* (pages opened by threads that are in no job) */
static uint32_t bg_n, bg_cap;
static __thread Tls tl;
static const char *out_path;
static int veh_added;

static int pg_cmp(const void *a, const void *b) { const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }

static void push_page(Tls *t, uint32_t page) {
    if (t->np == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 1024;
        t->pg = (uint32_t *)realloc(t->pg, (size_t)t->cap * 4);
    }
    t->pg[t->np++] = page;
}

/* (lk held) the pages listed (any order, duplicates allowed) that are open get closed again, in runs */
static void close_pages_locked(uint32_t *pg, uint32_t n) {
    if (!n) return;
    qsort(pg, n, 4, pg_cmp);
    for (uint32_t i = 0; i < n;) {
        if (st[pg[i]] != S_READ && st[pg[i]] != S_RW) { i++; continue; }
        uint32_t j = i + 1;
        while (j < n && (pg[j] == pg[j - 1] || (pg[j] == pg[j - 1] + 1 && (st[pg[j]] == S_READ || st[pg[j]] == S_RW)))) j++;
        /* (pg[i .. j): sorted, consecutive or equal) */
        const uint32_t first = pg[i], last = pg[j - 1];
        DWORD old;
        if (VirtualProtect(A64_MEM + ((uint64_t)first << 12), ((SIZE_T)(last - first) + 1) << 12, PAGE_NOACCESS, &old)) {
            memset(st + first, S_ARMED, (size_t)(last - first) + 1);
            n_rearm_pages += (LONG64)(last - first) + 1;
        } else {
            n_fail++;
            for (uint32_t q = first; q <= last; q++) st[q] = S_NONE;
        }
        i = j;
    }
}

static uint8_t thread_idx(void) {
    if (my_thr) return (uint8_t)(my_thr - 1);
    const LONG i = InterlockedIncrement(&nthr) - 1;
    if (i >= 255) { my_thr = 256; return 255; }
    HosThread *t = hos_self();
    thr[i].tid = GetCurrentThreadId();
    if (t) snprintf(thr[i].name, sizeof thr[i].name, "%s", hos_thread_name(t));
    else {
        PWSTR d = NULL;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &d)) && d && d[0]) snprintf(thr[i].name, sizeof thr[i].name, "host:%ls", d);
        else snprintf(thr[i].name, sizeof thr[i].name, "host:%lu", GetCurrentThreadId());
        if (d) LocalFree(d);
    }
    for (char *p = thr[i].name; *p; p++) if (*p == ' ') *p = '_';
    my_thr = (int)i + 1;
    return (uint8_t)i;
}
static int is_target(uint32_t fn) { for (uint32_t i = 0; i < ntarget; i++) if (target_fn[i] == fn) return 1; return 0; }
static int is_marked(uint32_t fn) { for (uint32_t i = 0; i < nmark; i++) if (mark_fn[i] == fn) return 1; return 0; }
/* (a marker in the event stream; stage 2 only) */
static void mark_ev(uint8_t kind, uint64_t cell, uint32_t fn, uint16_t group) {
    if (stage != 2 || !fevs) return;
    const LONG64 i = InterlockedIncrement64(&nfev) - 1;
    if ((uint64_t)i >= kFevCap) { InterlockedIncrement64(&fdropped); return; }
    InterlockedIncrement(&mk_seq);
    Fev *e = &fevs[i];
    e->cell = cell; e->kind = kind; e->fn = fn; e->group = group; e->tid = thread_idx();
}

static void record(uint32_t page, uint8_t kind) {
    const LONG64 i = InterlockedIncrement64(&nev) - 1;
    if ((uint64_t)i >= kEvCap) { InterlockedIncrement64(&dropped); return; }
    Ev *e = &evs[i];
    e->page = page;
    e->kind = kind;
    if (tl.depth > 0) { const int k = (tl.depth > 16 ? 16 : tl.depth) - 1; e->group = tl.stk[k].group; e->fn = tl.stk[k].fn; }
    else { e->group = G_NOJOB; e->fn = 0; }
}

static LONG CALLBACK wset_handler(EXCEPTION_POINTERS *info) {
    EXCEPTION_RECORD *rec = info->ExceptionRecord;
    if (rec->ExceptionCode == EXCEPTION_SINGLE_STEP && tl.npend > 0) {
        /* (stage 2: the instruction that touched a traced page has run: the pages are closed again, the step ends) */
        for (int i = 0; i < tl.npend; i++) { DWORD old; VirtualProtect(A64_MEM + ((uint64_t)tl.pend[i] << 12), 0x1000, PAGE_NOACCESS, &old); }
        tl.npend = 0;
        n_steps++;
        info->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2 || rec->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;
    const uint8_t *p = (const uint8_t *)rec->ExceptionInformation[1];
    if (p < A64_MEM || p >= A64_MEM + HOS_GUEST_SPACE || !st) return EXCEPTION_CONTINUE_SEARCH;
    const uint32_t page = (uint32_t)((uint64_t)(p - A64_MEM) >> 12);
    const int write = rec->ExceptionInformation[0] == 1;
    if (stage == 2 && st[page] == S_TRACE) {
        const uint64_t a = (uint64_t)(p - A64_MEM);
        int dup = 0;
        if (dedupe) {   /* (SCHED1: an access identical to the cell's last recorded one (kind, job function, group, thread) says nothing new: the order of the others is kept) */
            const int k = (tl.depth > 0 ? (tl.depth > 16 ? 16 : tl.depth) - 1 : -1);
            const uint64_t fn = k >= 0 ? tl.stk[k].fn : 0, gr = k >= 0 ? tl.stk[k].group : G_NOJOB;
            uint64_t h = (a >> 4) * 0x9E3779B97F4A7C15ull ^ (fn << 3) * 0xC2B2AE3D27D4EB4Full ^ (gr << 17) ^ ((uint64_t)thread_idx() << 40) ^ (write ? 0x5555555555555555ull : 0) ^ ((uint64_t)mk_seq << 48);
            h = (h ^ (h >> 29)) * 0xBF58476D1CE4E5B9ull; h |= 1;
            volatile uint64_t *slot = &dedupe[((a >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - kDedupeBits)];
            if (*slot == h) dup = 1; else *slot = h;
        }
        const LONG64 i = dup ? -1 : InterlockedIncrement64(&nfev) - 1;
        if (dup) { InterlockedIncrement64(&n_dup); }
        else if ((uint64_t)i < kFevCap) {
            Fev *e = &fevs[i];
            e->cell = a >> 4;
            e->kind = write ? K_WRITE : K_READ;
            e->tid = thread_idx();
            if (tl.depth > 0) { const int k = (tl.depth > 16 ? 16 : tl.depth) - 1; e->group = tl.stk[k].group; e->fn = tl.stk[k].fn; }
            else { e->group = G_NOJOB; e->fn = 0; }
        } else InterlockedIncrement64(&fdropped);
        DWORD old;
        if (tl.npend >= 4) {   /* (a step that never came: close what is open and go on) */
            for (int i = 0; i < tl.npend; i++) VirtualProtect(A64_MEM + ((uint64_t)tl.pend[i] << 12), 0x1000, PAGE_NOACCESS, &old);
            tl.npend = 0;
            InterlockedIncrement64(&n_lost_step);
        }
        if (VirtualProtect(A64_MEM + ((uint64_t)page << 12), 0x1000, PAGE_READWRITE, &old)) {
            tl.pend[tl.npend++] = page;
            info->ContextRecord->EFlags |= 0x100u;   /* (one instruction, then the single-step exception above) */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (InterlockedIncrement64(&n_fail) < 6) hos_log("wset: stage 2: VirtualProtect failed for page %x: error %lu", page, (unsigned long)GetLastError());
        return EXCEPTION_CONTINUE_SEARCH;
    }
    AcquireSRWLockExclusive(&lk);
    const uint8_t s = st[page];
    LONG ret = EXCEPTION_CONTINUE_SEARCH;
    if (s == S_ARMED || (s == S_READ && write)) {
        DWORD old;
        const DWORD want = write ? PAGE_READWRITE : PAGE_READONLY;
        if (VirtualProtect(A64_MEM + ((uint64_t)page << 12), 0x1000, want, &old)) {
            st[page] = write ? S_RW : S_READ;
            n_fault++;
            record(page, write ? K_WRITE : K_READ);
            if (tl.depth > 0) push_page(&tl, page);
            else {
                if (bg_n == bg_cap) { bg_cap = bg_cap ? bg_cap * 2 : 4096; bg = (uint32_t *)realloc(bg, (size_t)bg_cap * 4); }
                bg[bg_n++] = page;
                n_bg++;
            }
            ret = EXCEPTION_CONTINUE_EXECUTION;
        }
    } else if (s == S_READ || s == S_RW || s == S_TRACE) {
        ret = EXCEPTION_CONTINUE_EXECUTION;   /* (another thread opened it between this access's fault and here; or stage 2 began meanwhile: the access faults again and is traced) */
    } else if (s == S_NONE || s == S_SKIP) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) ret = EXCEPTION_CONTINUE_EXECUTION;
    }
    ReleaseSRWLockExclusive(&lk);
    return ret;
}

/* (lk held) arm every committed read-write page of the window that is not armed or open yet and not in a stack */
static void scan_locked(void) {
    if (stage != 1) return;
    static uint64_t stacks[1024][2];
    const int ns = hos_guest_stacks(stacks, 1024);
    for (int i = 0; i < ns; i++) {
        const uint64_t lo = stacks[i][0] >> 12, hi = (stacks[i][1] + 0xFFF) >> 12;
        for (uint64_t q = lo; q < hi && q < NPAGES; q++) if (st[q] == S_NONE) st[q] = S_SKIP;
    }
    const uint8_t *end = A64_MEM + HOS_SPACE_END;
    for (const uint8_t *a = A64_MEM; a < end;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(a, &mbi, sizeof mbi)) break;
        const uint8_t *b = (const uint8_t *)mbi.BaseAddress, *e = b + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) {
            uint64_t q = (uint64_t)(b - A64_MEM) >> 12;
            const uint64_t qe = (uint64_t)(e - A64_MEM) >> 12;
            while (q < qe) {
                if (st[q] != S_NONE) { q++; continue; }
                uint64_t r = q + 1;
                while (r < qe && st[r] == S_NONE) r++;
                DWORD old;
                n_arm_calls++;
                if (VirtualProtect(A64_MEM + (q << 12), (SIZE_T)(r - q) << 12, PAGE_NOACCESS, &old)) memset(st + q, S_ARMED, (size_t)(r - q));
                else { n_fail++; memset(st + q, S_SKIP, (size_t)(r - q)); }
                q = r;
            }
        }
        a = e > a ? e : a + 0x1000;
    }
}

static int ev_cmp(const void *a, const void *b) {
    const Ev *x = (const Ev *)a, *y = (const Ev *)b;
    if (x->group != y->group) return x->group < y->group ? -1 : 1;
    if (x->page != y->page) return x->page < y->page ? -1 : 1;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    return x->fn < y->fn ? -1 : x->fn > y->fn;
}

static void finish_locked(void);
static DWORD WINAPI fine_watchdog(void *arg) {
    (void)arg;
    Sleep((DWORD)(fine_s * 1000));
    AcquireSRWLockExclusive(&lk);
    if (stage == 2 && active) { hos_log("wset: stage 2 stopped by its time limit (%.0f s)", fine_s); finish_locked(); }
    ReleaseSRWLockExclusive(&lk);
    return 0;
}
static int fev_cmp(const void *a, const void *b) {
    const Fev *x = (const Fev *)a, *y = (const Fev *)b;
    if (x->group != y->group) return x->group < y->group ? -1 : 1;
    if (x->cell != y->cell) return x->cell < y->cell ? -1 : 1;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    return x->fn < y->fn ? -1 : x->fn > y->fn;
}
static int ev_page_cmp(const void *a, const void *b) {
    const Ev *x = (const Ev *)a, *y = (const Ev *)b;
    return x->page < y->page ? -1 : x->page > y->page;
}

/* (lk held) stage 1 is over: the pages that two groups touch and one of them writes (about the conflicts of the table) keep no
   access and are traced access by access; every other page gets its access back */
static void to_stage2_locked(void) {
    const uint64_t n = (uint64_t)nev < kEvCap ? (uint64_t)nev : kEvCap;
    qsort(evs, (size_t)n, sizeof(Ev), ev_page_cmp);
    uint8_t *cbits = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)(NPAGES / 8), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!cbits) { finish_locked(); return; }
    for (uint64_t i = 0; i < n;) {
        uint64_t j = i;
        uint32_t mask = 0, fns[64];
        int w = 0, tw = 0, nf = 0;
        while (j < n && evs[j].page == evs[i].page) {
            const uint32_t g = evs[j].group;
            const uint32_t bit = g <= kFences ? g : g == G_OTHER ? kFences + 1 : 31;
            if (bit != 31) { mask |= 1u << bit; if (evs[j].kind == K_WRITE) w = 1; }
            if (ntarget && evs[j].kind == K_WRITE && is_target(evs[j].fn)) tw = 1;
            if (nf < 64) { int k = 0; for (; k < nf; k++) if (fns[k] == evs[j].fn) break; if (k == nf) fns[nf++] = evs[j].fn; } else nf = 64;
            j++;
        }
        const int pc = __builtin_popcount(mask);
        if (ntarget) {   /* (SCHED1: the pages a target job writes, but the infrastructure's: touched by more than max_fn job functions) */
            if (tw && nf <= max_fn) { cbits[evs[i].page >> 3] |= (uint8_t)(1u << (evs[i].page & 7)); traced_pages++; }
            else if (tw) shared_all++;
        }
        else if (w && pc >= 2 && pc <= max_groups) { cbits[evs[i].page >> 3] |= (uint8_t)(1u << (evs[i].page & 7)); traced_pages++; }
        else if (w && pc > max_groups) shared_all++;
        i = j;
    }
    for (uint64_t q = 0; q < NPAGES;) {
        if (!(q & 7) && *(uint64_t *)(st + q) == 0) { q += 8; continue; }
        const uint8_t s0 = st[q];
        if (s0 != S_ARMED && s0 != S_READ && s0 != S_RW) { q++; continue; }
        const int trace = (cbits[q >> 3] >> (q & 7)) & 1;
        uint64_t r = q + 1;
        while (r < NPAGES && (st[r] == S_ARMED || st[r] == S_READ || st[r] == S_RW) && (((cbits[r >> 3] >> (r & 7)) & 1) == trace)) r++;
        DWORD old;
        if (VirtualProtect(A64_MEM + (q << 12), (SIZE_T)(r - q) << 12, trace ? PAGE_NOACCESS : PAGE_READWRITE, &old)) memset(st + q, trace ? S_TRACE : S_NONE, (size_t)(r - q));
        else { n_fail++; if (!trace) memset(st + q, S_NONE, (size_t)(r - q)); }
        q = r;
    }
    VirtualFree(cbits, 0, MEM_RELEASE);
    nev = (LONG64)n;   /* (the events stay: the dump needs them) */
    fence_ends = 0;
    InterlockedExchange(&stage, 2);
    CloseHandle(CreateThread(NULL, 0, fine_watchdog, NULL, 0, NULL));
    hos_log("wset: stage 1 done: %llu events; %llu pages shared by 2 to %d groups and written by one are traced from now on; %llu shared by more groups are not (infrastructure)", (unsigned long long)n, (unsigned long long)traced_pages, max_groups, (unsigned long long)shared_all);
}

static void finish_locked(void) {
    InterlockedExchange(&active, 0);
    /* (every page its access back) */
    uint64_t opened = 0;
    for (uint64_t q = 0; q < NPAGES;) {
        if (!(q & 7) && *(uint64_t *)(st + q) == 0) { q += 8; continue; }
        if (st[q] == S_ARMED || st[q] == S_READ || st[q] == S_TRACE) {
            uint64_t r = q + 1;
            while (r < NPAGES && (st[r] == S_ARMED || st[r] == S_READ || st[r] == S_TRACE)) r++;
            DWORD old;
            VirtualProtect(A64_MEM + (q << 12), (SIZE_T)(r - q) << 12, PAGE_READWRITE, &old);
            opened += r - q;
            q = r;
            continue;
        }
        q++;
    }
    memset(st, 0, (size_t)NPAGES);
    InterlockedExchange(&finished, 1);
    const uint64_t n = (uint64_t)nev < kEvCap ? (uint64_t)nev : kEvCap;
    qsort(evs, (size_t)n, sizeof(Ev), ev_cmp);
    FILE *f = fopen(out_path, "w");
    if (!f) { hos_log("wset: cannot write %s", out_path); return; }
    fprintf(f, "# wset frames %d events %llu dropped %lld faults %lld arm_calls %lld rearm_pages %lld bg %lld kernel %lld fail %lld opened_at_end %llu\n",
            want_frames, (unsigned long long)n, (long long)dropped, (long long)n_fault, (long long)n_arm_calls, (long long)n_rearm_pages,
            (long long)n_bg, (long long)n_kernel, (long long)n_fail, (unsigned long long)opened);
    uint64_t lines = 0;
    for (uint64_t i = 0; i < n; i++) {
        if (i && !ev_cmp(&evs[i], &evs[i - 1])) continue;
        fprintf(f, "%u %x %u %x\n", evs[i].group, evs[i].page, evs[i].kind, evs[i].fn);
        lines++;
    }
    if (fevs && nfev) {
        const uint64_t m = (uint64_t)nfev < kFevCap ? (uint64_t)nfev : kFevCap;
        if (ntarget) {   /* (SCHED1: the stream in the order it was recorded, raw, and the thread names) */
            char p2[600];
            snprintf(p2, sizeof p2, "%s.bin", out_path);
            FILE *fb = fopen(p2, "wb");
            if (fb) { fwrite(fevs, sizeof(Fev), (size_t)m, fb); fclose(fb); }
            snprintf(p2, sizeof p2, "%s.thr", out_path);
            fb = fopen(p2, "w");
            if (fb) { const LONG nt = nthr < 255 ? nthr : 255; for (LONG q = 0; q < nt; q++) fprintf(fb, "%ld %lu %s\n", (long)q, thr[q].tid, thr[q].name); fclose(fb); }
        }
        qsort(fevs, (size_t)m, sizeof(Fev), fev_cmp);
        fprintf(f, "#F fine events %llu dropped %lld traced pages %llu, not traced (over %d groups) %llu, steps %lld, lost steps %lld\n", (unsigned long long)m, (long long)fdropped, (unsigned long long)traced_pages, max_groups, (unsigned long long)shared_all, (long long)n_steps, (long long)n_lost_step);
        for (uint64_t i = 0; i < m; i++) {
            if (i && !fev_cmp(&fevs[i], &fevs[i - 1])) continue;
            if (fevs[i].kind > K_WRITE) continue;
            fprintf(f, "F %u %llx %u %x\n", fevs[i].group, (unsigned long long)fevs[i].cell, fevs[i].kind, fevs[i].fn);
        }
    }
    fclose(f);
    hos_log("wset: %llu events, %llu distinct lines, %lld faults, written to %s (repeats not recorded: %lld)", (unsigned long long)n, (unsigned long long)lines, (long long)n_fault, out_path, (long long)n_dup);
}

/* the dispatcher's job marks: kind 1 begin, 0 end, 4 the 24-fence frame graph registered (obj 0, fn 0, scheduler) */
void hos_wset_job(uint64_t obj, uint64_t fn, uint64_t sched, int kind) {
    if (kind == 5) { if (fn < kFences) fence_obj[fn] = obj; return; }
    if (kind == 4) {
        mark_ev(K_MREG, 0, 0, 0);
        frame_sched = sched;
        if (!sched_known) InterlockedExchange(&sched_known, 1);
        if (!active && !finished && (double)(hos_now_ns() - t_init) / 1e9 >= at_s) {
            AcquireSRWLockExclusive(&lk);
            if (!veh_added) { AddVectoredExceptionHandler(1, wset_handler); veh_added = 1; }
            fence_ends = 0; cur_phase = 0; last_ord = -1;
            scan_locked();
            InterlockedExchange(&active, 1);
            ReleaseSRWLockExclusive(&lk);
            hos_log("wset: armed at frame graph %#llx (%lld arm calls, %lld failed)", (unsigned long long)sched, (long long)n_arm_calls, (long long)n_fail);
        }
        return;
    }
    if (!active) return;
    if (kind >= 6) { mark_ev(kind == 8 ? K_MDETACH : K_MJOIN, kind == 7, (uint32_t)fn, (uint16_t)(kind == 7)); return; }   /* (SCHED1: Stages.cpp: 6 a join begins, 7 it ends, 8 a stage was detached) */
    if (kind == 1) {
        if (tl.np) {   /* (the enclosing job's pages: closed, it opens them again as it needs them) */
            AcquireSRWLockExclusive(&lk);
            close_pages_locked(tl.pg, tl.np);
            ReleaseSRWLockExclusive(&lk);
            tl.np = 0;
        }
        if (tl.depth < 16) {
            tl.stk[tl.depth].fn = (uint32_t)fn;
            tl.stk[tl.depth].group = (sched == frame_sched) ? (uint16_t)cur_phase : G_OTHER;
        }
        if (nmark && is_marked((uint32_t)fn)) mark_ev(K_MBEGIN, obj, (uint32_t)fn, tl.stk[tl.depth < 16 ? tl.depth : 15].group);
        tl.depth++;
        return;
    }
    if (kind == 0) {
        if (tl.depth <= 0) return;
        if (tl.np) {
            AcquireSRWLockExclusive(&lk);
            close_pages_locked(tl.pg, tl.np);
            ReleaseSRWLockExclusive(&lk);
            tl.np = 0;
        }
        tl.depth--;
        if (nmark && is_marked((uint32_t)fn)) mark_ev(K_MEND, obj, (uint32_t)fn, 0);
        if ((uint32_t)fn == kFence && sched == frame_sched) {
            int ord = -1;
            for (int k = 0; k < kFences; k++) if (fence_obj[k] == obj) { ord = k; break; }
            if (ord < 0) return;
            AcquireSRWLockExclusive(&lk);
            if (active) {
                const int wrapped = ord <= last_ord;
                if (wrapped) fence_ends++;   /* (a new execution of the graph) */
                last_ord = ord;
                cur_phase = ord + 1;
                mark_ev(K_MFENCE, (uint64_t)ord, 0, (uint16_t)(ord + 1));
                if (stage == 1) {
                    close_pages_locked(bg, bg_n);
                    bg_n = 0;
                    if (wrapped) scan_locked();   /* (an execution's end: the pages committed meanwhile) */
                    if (fence_ends >= want_frames) { if (fine_on) to_stage2_locked(); else finish_locked(); }
                } else if (fence_ends >= want_frames2) finish_locked();
            }
            ReleaseSRWLockExclusive(&lk);
        }
    }
}

/* [addr, addr + size) is about to be written by the kernel: its armed pages are opened for it (and closed at the next fence) */
void hos_wset_release(uint64_t addr, uint64_t size) {
    if (!active || !size || addr >= HOS_GUEST_SPACE) return;
    const uint64_t end = size > HOS_GUEST_SPACE - addr ? HOS_GUEST_SPACE : addr + size;
    AcquireSRWLockExclusive(&lk);
    for (uint64_t q = addr >> 12; q < (end + 0xFFF) >> 12 && q < NPAGES; q++) {
        if (st[q] != S_ARMED && st[q] != S_READ && st[q] != S_TRACE) continue;
        DWORD old;
        if (!VirtualProtect(A64_MEM + (q << 12), 0x1000, PAGE_READWRITE, &old)) continue;
        if (st[q] == S_TRACE) { st[q] = S_NONE; n_kernel++; continue; }
        st[q] = S_RW;
        n_kernel++;
        if (bg_n == bg_cap) { bg_cap = bg_cap ? bg_cap * 2 : 4096; bg = (uint32_t *)realloc(bg, (size_t)bg_cap * 4); }
        bg[bg_n++] = (uint32_t)q;
    }
    ReleaseSRWLockExclusive(&lk);
}

void hos_wset_init(void) {
    const char *e = getenv("HL_PHASE_WSET");
    if (!e || atoi(e) == 0) return;
    if ((e = getenv("HL_PHASE_WSET_AT"))) at_s = atof(e);
    if ((e = getenv("HL_PHASE_WSET_FRAMES")) && atoi(e) > 0) want_frames = atoi(e);
    if ((e = getenv("HL_PHASE_WSET_FINE"))) fine_on = atoi(e) != 0;
    if ((e = getenv("HL_PHASE_WSET_MAXG")) && atoi(e) > 1) max_groups = atoi(e);
    if ((e = getenv("HL_PHASE_WSET_FINE_S")) && atof(e) > 0) fine_s = atof(e);
    if ((e = getenv("HL_PHASE_WSET_TARGET"))) {
        for (const char *p = e; *p && ntarget < 8;) { char *q; const unsigned long v = strtoul(p, &q, 16); if (q == p) break; target_fn[ntarget++] = (uint32_t)v; p = *q == ',' ? q + 1 : q; }
        for (uint32_t i = 0; i < ntarget; i++) mark_fn[nmark++] = target_fn[i];
        if (ntarget) mark_fn[nmark++] = 0x83b001c0u;
    }
    if ((e = getenv("HL_PHASE_WSET_FRAMES2")) && atoi(e) > 0) want_frames2 = atoi(e);
    if ((e = getenv("HL_PHASE_WSET_MAXFN")) && atoi(e) > 0) max_fn = atoi(e);
    if (!want_frames2) want_frames2 = want_frames;
    out_path = getenv("HL_PHASE_WSET_OUT");
    if (!out_path || !*out_path) out_path = "wset.txt";
    st = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)NPAGES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    evs = (Ev *)VirtualAlloc(NULL, (SIZE_T)(kEvCap * sizeof(Ev)), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    fevs = (Fev *)VirtualAlloc(NULL, (SIZE_T)(kFevCap * sizeof(Fev)), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!st || !evs || !fevs) { hos_log("wset: no memory for its tables: off"); return; }
    if (ntarget) dedupe = (volatile uint64_t *)VirtualAlloc(NULL, (SIZE_T)8 << kDedupeBits, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    t_init = hos_now_ns();
    hos_wset_on = 1;
    hos_log("wset on (HL_PHASE_WSET): armed at the first frame graph after %.0f s, %d frames, written to %s", at_s, want_frames, out_path);
}
#else
void hos_wset_job(uint64_t obj, uint64_t fn, uint64_t sched, int kind) { (void)obj, (void)fn, (void)sched, (void)kind; }
void hos_wset_release(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
void hos_wset_init(void) {}
#endif
