// Copyright (C) 2026 Sacrappy

/* Guest threads: one host thread each, with its own Ctx, TLS block and thread-local region.

   TPIDR_EL0 (TLS): a 4 KB block per thread, TP in its middle. TOTK's main reads its one thread-local at TP+0x10
   (local-exec, after AArch64's 16-byte TCB); the area below TP is zeroed room for whatever the SDK's musl keeps
   there. TPIDRRO_EL0 (thread-local region): 0x200 bytes; the SDK's nn::os keeps the current ThreadType* at
   +0x1F8, so lifted SDK code that reads it inline finds the same thread the HLE knows. */
#include "hos.h"
#include "hos_crash_record.h"
#include "hos_report_prefixes.h"
#include "hos_waitnote.h"
#include <stdio.h>
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION   /* (older Windows SDKs lack it: Windows 10 1803 and later take it) */
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#include <emmintrin.h>
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#ifdef __EMSCRIPTEN__
#include <sched.h>
#include <stdatomic.h>
#include <unistd.h>
#endif

_Thread_local int64_t hos_wn_ns[HOS_WN_KINDS];   /* (hos_waitnote.h) */

struct HosThread {
    Ctx ctx;
    uint64_t guest_tt, entry, arg, stack, stack_size, id;
    uint64_t tls_block, tlr;
    int priority, ideal_core;
    uint64_t core_mask;
    uint64_t tls_slots[HOS_TLS_SLOTS];
    char name[48];
    HANDLE handle;
    int started;
    /* the kernel side (hos_svc.c): this thread's Horizon handle and the event it blocks on */
    uint32_t kernel_handle;
    HANDLE wake;
    /* virtual cores (HOS_VCORES): the core held + 1 (0: none), the last one, a better waiter's request, queued, and
       whether it has run without one since an escape (vc_acquire; until its next block, hos_vcore_away, or the next
       hos_vcore_back); vc_starved: waiting longer than HOS_VCORE_STARVE_US (it goes first at the next release) */
    int vc_held, vc_last, vc_queued, vc_escaped, vc_starved;
    volatile int vc_kick;
    int64_t vc_since, vc_took;   /* (when it began to wait for a core; when it took the one it holds) */
    /* (relink, pixl27: HOS_BG_CAP) a background thread: until when it waits for the cores held to be few enough, and until
       when it is then left alone */
    int64_t vc_cap_until, vc_free_until;
    int vc_tid;   /* (Linux: the host thread that last asked for a core as this thread, for vc_where) */
    int bg_kind; int64_t bg_since;   /* (HeyListen, sprint 5: HOS_BG_THROTTLE, hos_vcore_checkpoint) */
    /* (HOS_CORE_COUNT, TICK-062 A10) calls that ask for the core number (HLE, svc 0x10), waits for a virtual core and their time */
    int64_t cc_hle, cc_svc, cc_vcw, cc_vcw_ns;
    /* (TICK-062 B2) hos_thread_of's per-thread cache */
    CONDITION_VARIABLE vc_cv;
    /* (hookshot) fibers: the context running now (NULL: ctx, the thread's own), the thread's host fiber once it
       switched to a guest fiber */
    Ctx *volatile run_ctx;
    void *host_fiber;
};

/* The SDK's own mutexes (InternalCriticalSection) tag a lock word with the owner's handle, read from
   ThreadType+0x1B0 through TLR+0x1F8 (sdk+0x13186c). Every thread gets a unique handle there. */
static void thread_gen_bump(void);
#define TT_HANDLE 0x1B0
static volatile LONG next_handle = 0x10000;
uint32_t hos_thread_handle(HosThread *t) { return t->kernel_handle; }

/* nnosInitialize gives the main thread the SDK's own ThreadType (it writes TLR+0x1F8): adopt it, so the HLE and the
   SDK agree on which object is the current thread. */
void hos_thread_adopt_guest(HosThread *t) {
    uint64_t tt = G64(t->tlr + 0x1F8);
    if (tt && tt != t->guest_tt) {
        t->guest_tt = tt;
        thread_gen_bump();
        G32(tt + TT_HANDLE) = t->kernel_handle;
    }
}
int hos_thread_prio(HosThread *t) { return t->priority; }

int hos_trace;
extern const uint64_t hos_thread_start_hook, hos_thread_exit_hook;   /* gen/hos_image.c */
static _Thread_local HosThread *cur;
static SRWLOCK threads_lock = SRWLOCK_INIT;
static HosThread *threads[1024];
static int nthreads;
static volatile LONG64 next_id = 0x50;

HosThread *hos_self(void) { return cur; }
/* (HeyListen native engine, host/hl_host.c) The calling host thread goes on as guest thread t, on t's own guest context
   (hos_ctx()), and back: returns who it was before. t's own host thread must stand still in host code meanwhile, as it
   does inside the bridge's wait; every per-thread thing the OS layer keeps is in the HosThread, so it follows. */
HosThread *hos_thread_act_as(HosThread *t) {
    HosThread *before = cur;
    cur = t;
    return before;
}
Ctx *hos_ctx(void) { return cur ? (cur->run_ctx ? cur->run_ctx : &cur->ctx) : NULL; }
uint64_t hos_thread_guest(HosThread *t) { return t->guest_tt; }
uint64_t hos_thread_id(HosThread *t) { return t->id; }
const char *hos_thread_name(HosThread *t) { return t->name; }
uint64_t *hos_tls_slots(HosThread *t) { return t->tls_slots; }
/* The core a thread runs on. Most of TOTK's threads have no ideal core (-2, "use default") and a one-core affinity
   mask, so the mask decides; the engine keys per-core resources (its command memory arenas, for one) on
   GetCurrentCoreNumber, so threads pinned to different cores must report different ones. */
/* HOS_PIN_BY_CORE=1 (experiment): every game thread runs on the host's logical core 2 x its core number (one per
   physical core on SMT machines), so threads the game puts on the same core never run at the same time, as on the
   Switch, where TOTK keeps per-core data without locks (both MacNativeGames and totk-pc-recomp found it relies on
   that); they are still time-sliced at any instruction, not scheduled by priority as Horizon does. */
static void pin_by_core(HosThread *t) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
    static int on = -1;
    if (on < 0) on = getenv("HOS_PIN_BY_CORE") != NULL;
    if (on && t->handle) SetThreadAffinityMask(t->handle, (DWORD_PTR)1 << (2 * hos_thread_core(t)));
#else
    (void)t;
#endif
}
void hos_thread_affinity(HosThread *t, int ideal, uint64_t mask) {
    if (ideal >= 0) t->ideal_core = ideal;
    if (mask) t->core_mask = mask;
    pin_by_core(t);
}
uint64_t hos_thread_mask(HosThread *t) { return t->core_mask; }
void hos_thread_boost(int level) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
    static int off = -1;
    if (off < 0) off = getenv("HOS_NO_PRIORITIES") != NULL;
    if (!off) SetThreadPriority(GetCurrentThread(), level >= 2 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL);
#else
    (void)level;
#endif
}

int hos_cores(void) {
    static int n;
    if (!n) {
        const char *e = getenv("HOS_CORES");
        n = e && atoi(e) >= 1 && atoi(e) <= 16 ? atoi(e) : 6;   /* (mkw-recomp: a Switch 2 application's six; HeyListen: up to 16) */
        if (!e && hos_game_cores()) n = hos_game_cores();   /* (totk_cores.c: the game set up for more cores) */
    }
    return n;
}
int hos_thread_core(HosThread *t) {
    if (!t) return 0;
    if (t->vc_held) return t->vc_held - 1;   /* (virtual cores: the one it holds) */
    const int n = hos_cores();
    if (t->ideal_core >= 0) return t->ideal_core % n;
    /* the mask's lowest core, wrapped (a thread pinned past the cores there are shares a core number: the extra
       BaseProc executors, totk_cores.c) */
    return t->core_mask ? (int)(__builtin_ctzll(t->core_mask) % (unsigned)n) : 0;
}
void hos_thread_stack(HosThread *t, uint64_t *addr, uint64_t *size) { *addr = t->stack; *size = t->stack_size; }

int hos_thread_priority(HosThread *t, int set, int value) {
    int old = t->priority;
    if (set) t->priority = value;
    return old;
}

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
static SRWLOCK log_lock = SRWLOCK_INIT, log_write_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE log_cv = CONDITION_VARIABLE_INIT;
/* (STUT3) 16384 lines: a writer stuck in a slow write (the PC 3050's 2-12 s writes with the system's commit at its limit) no
   longer fills it in a second of the stall watch's or the hitch log's lines; see log_queue for a full one */
enum { LOG_Q = 16384 };
static char *log_q[LOG_Q];
static int log_head, log_count;
static volatile LONG log_async = -1;
static volatile DWORD log_writer;   /* log_main's thread */

static int log_take_locked(char **out) {
    int n = 0;
    while (log_count) {
        out[n++] = log_q[log_head];
        log_head = (log_head + 1) % LOG_Q;
        log_count--;
    }
    return n;
}

/* (hookshot) A batch goes out in one write. stderr is unbuffered (hos_main.c), so each line was a write of its own: 30-90 a
   second in play, every one extending the log file. With the game on a slow disk (a SATA SSD, 90% full) those writes kept
   the disk busy: its 4 KB reads took 10-200 ms where they take 0.4 ms, and what the game read from it meanwhile (a page of
   its own code, a file of the game's) waited as long: the long frames of a session. */
static void log_write(char **lines, int n) {
    size_t total = 0;
    for (int i = 0; i < n; i++) total += strlen(lines[i]);
    char *all = n > 1 ? (char *)malloc(total + 1) : NULL;
    if (all) {
        size_t at = 0;
        for (int i = 0; i < n; i++) {
            const size_t len = strlen(lines[i]);
            memcpy(all + at, lines[i], len);
            at += len;
            free(lines[i]);
        }
        fwrite(all, 1, total, stderr);
        free(all);
    } else {   /* (one line, or no memory for the batch: line by line) */
        for (int i = 0; i < n; i++) {
            fputs(lines[i], stderr);
            free(lines[i]);
        }
    }
    fflush(stderr);
}

/* (hookshot) and the writer waits a little after the line it is woken for, so the lines of that time go out together: a few
   writes a second however many lines there are. A queue half full goes out at once, before a burst can fill it (a full
   queue has the thread that logs write the line itself). HOS_LOG_BATCH_MS=<ms> (default 250, at most 2000; 0: the lines
   there are at each wake, as before). Nothing waiting is lost: every way out writes the queue first (log_flush,
   log_crash_filter), and the writer holds no lock while it waits */
enum { LOG_BATCH_FULL = 1024 };
static DWORD log_batch_ms(void) {
    static int ms = -1;
    if (ms < 0) {
        const char *e = getenv("HOS_LOG_BATCH_MS");
        const int v = e && *e ? atoi(e) : 250;
        ms = v < 0 ? 0 : v > 2000 ? 2000 : v;
    }
    return (DWORD)ms;
}

static DWORD WINAPI log_main(void *p) {
    (void)p;
    static char *batch[LOG_Q];
    log_writer = GetCurrentThreadId();
    for (;;) {
        AcquireSRWLockExclusive(&log_lock);
        while (!log_count) SleepConditionVariableSRW(&log_cv, &log_lock, INFINITE, 0);
        /* (log_queue wakes it at each line: until the time is up or the queue half full) */
        const ULONGLONG until = GetTickCount64() + log_batch_ms();
        for (ULONGLONG now; log_count < LOG_BATCH_FULL && (now = GetTickCount64()) < until;)
            SleepConditionVariableSRW(&log_cv, &log_lock, (DWORD)(until - now), 0);
        const int n = log_take_locked(batch);
        AcquireSRWLockExclusive(&log_write_lock);
        ReleaseSRWLockExclusive(&log_lock);
        log_write(batch, n);
        ReleaseSRWLockExclusive(&log_write_lock);
    }
}

/* the queued lines straight to the handle (crash paths: no CRT stream, no write lock) */
static void log_drain_raw(void) {
    if (!TryAcquireSRWLockExclusive(&log_lock)) return;
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    while (log_count) {
        const char *line = log_q[log_head];
        DWORD written;
        WriteFile(err, line, (DWORD)strlen(line), &written, NULL);
        log_head = (log_head + 1) % LOG_Q;
        log_count--;
    }
    ReleaseSRWLockExclusive(&log_lock);
}

static void log_flush(void) {
    if (log_async <= 0) return;
    /* (a crash report on the writer itself, in its own write: it holds log_write_lock) */
    if (GetCurrentThreadId() == log_writer) { log_drain_raw(); return; }
    static char *batch[LOG_Q];
    AcquireSRWLockExclusive(&log_write_lock);
    AcquireSRWLockExclusive(&log_lock);
    const int n = log_take_locked(batch);
    ReleaseSRWLockExclusive(&log_lock);
    log_write(batch, n);
    ReleaseSRWLockExclusive(&log_write_lock);
}

static LPTOP_LEVEL_EXCEPTION_FILTER log_prev_filter;

static LONG WINAPI log_crash_filter(EXCEPTION_POINTERS *e) {
    if (GetCurrentThreadId() == log_writer) log_drain_raw();
    else {
        /* the writer may be in the middle of a batch: it finishes first (at most 2 s: a write stuck on the disk), then the
           rest of the queue goes out (before: the queue was left unwritten whenever the writer was busy) */
        int got = 0;
        for (int i = 0; i < 2000 && !(got = TryAcquireSRWLockExclusive(&log_write_lock)); i++) Sleep(1);
        log_drain_raw();
        if (got) ReleaseSRWLockExclusive(&log_write_lock);
    }
    return log_prev_filter ? log_prev_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}

/* Lines are written by log_main, not by the thread that logs: a write that blocks (a console; the log file while the
   disk is busy: the render thread was seen held 140-310 ms in one line's write) holds no game thread. Nothing queued is
   lost when the game ends or crashes: hos_fatal, report_crash/report_fatal (mkw_glue.c), log_crash_filter,
   svcExitProcess, the window's close and the process's exit (atexit) write the queue first. HOS_LOG_SYNC=1: each line
   written by the thread that logs it, as files and pipes were before */
static volatile LONG log_dropped;   /* (STUT3: lines a full queue left out, not yet said) */
static volatile LONG log_dropped_total;   /* (STUT3: all of them, for the crash record's header: hos_log_dropped_total) */
long hos_log_dropped_total(void) { return (long)log_dropped_total; }
static int log_queue(const char *line, int must) {
    if (log_async < 0) {
        AcquireSRWLockExclusive(&log_lock);
        if (log_async < 0) {
            int on = !getenv("HOS_LOG_SYNC");
            if (on && !CreateThread(NULL, 0, log_main, NULL, 0, NULL)) on = 0;
            if (on) log_prev_filter = SetUnhandledExceptionFilter(log_crash_filter);
            if (on) atexit(log_flush);
            log_async = on;
        }
        ReleaseSRWLockExclusive(&log_lock);
    }
    if (!log_async) return 0;
    char *s = _strdup(line);
    if (!s) return 0;
    AcquireSRWLockExclusive(&log_lock);
    if (log_count < LOG_Q - 1) {
        /* (STUT3) the lines a full queue left out, said once there is room again */
        if (log_dropped && log_count < LOG_Q - 2) {
            char note[160];
            snprintf(note, sizeof note, "[hos host] log: %ld lines left out: the queue was full while the writer waited on the disk\n",
                     (long)log_dropped);
            char *d = _strdup(note);
            if (d) log_q[(log_head + log_count) % LOG_Q] = d, log_count++, log_dropped = 0;
        }
        log_q[(log_head + log_count) % LOG_Q] = s;
        log_count++;
        ReleaseSRWLockExclusive(&log_lock);
        WakeConditionVariable(&log_cv);
        return 1;
    }
    ReleaseSRWLockExclusive(&log_lock);
    /* (STUT3) Full: the writer is in a slow write. The thread that logs used to write the whole queue itself (log_flush), holding
       its guest core through the write and through the wait for the writer's lock: on the PC 3050 the presenting thread sat 2-12 s
       in WriteFile with core 4 (the vcore escape lines, "held 12027 ms at ntdll.dll+0x1664e4"). It cannot give the core up here
       (the virtual cores' own code logs under their lock), so the line is left out and counted; a fatal line still goes out at
       once, as before (hos_fatal and the crash paths write the queue themselves) */
    if (!must) {
        free(s);
        InterlockedIncrement(&log_dropped);
        InterlockedIncrement(&log_dropped_total);
        return 1;
    }
    free(s);
    log_flush();
    return 0;
}
#else
static int log_queue(const char *line, int must) { (void)line; (void)must; return 0; }
long hos_log_dropped_total(void) { return 0; }
static void log_flush(void) {}
#endif

void hos_log_flush(void) { log_flush(); }

/* One log line. qpc >= 0: the line ends with " @qpc <ticks>", the QueryPerformanceCounter value when it was logged, the
   clock PresentMon's TimeInQPC column counts in: a line then falls on the frames of the capture (the v0.4.0 benchmark's
   100-3700 ms frames on the PC 3050 could not be put next to the log's 5 s, cold-page and vcore lines without it) */
static int log_format(char *line, size_t cap, const char *who, const char *msg, long long qpc) {
    return qpc >= 0 ? snprintf(line, cap, "[hos %s] %s @qpc %lld\n", who, msg, qpc)
                    : snprintf(line, cap, "[hos %s] %s\n", who, msg);
}

/* HOS_LOG_QPC=1: every line stamped so (log_format); off by default, the lines as before */
static long long log_qpc_now(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_LOG_QPC");
        on = e && atoi(e) != 0;
    }
    if (!on) return -1;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (long long)q.QuadPart;
}

void hos_log(const char *fmt, ...) {
    char buf[1024], line[1152];   /* (room for the name, the message and the stamp) */
    const long long qpc = log_qpc_now();
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    int must = 0;   /* (STUT3: a fatal line is never left out by a full queue) */
    if (!strncmp(buf, HOS_REPORT_DEVICE_LOST_PREFIX, sizeof HOS_REPORT_DEVICE_LOST_PREFIX - 1))
        hos_crash_record_fatal(NULL, "device lost"), must = 1;
    else if (!strncmp(buf, HOS_REPORT_FATAL_PREFIX, sizeof HOS_REPORT_FATAL_PREFIX - 1))
        hos_crash_record_fatal(NULL, strstr(buf, "VK_ERROR_DEVICE_LOST") ? "device lost" : "Vulkan fatal"), must = 1;
    log_format(line, sizeof line, cur ? cur->name : "host", buf, qpc);
    if (log_queue(line, must)) return;
    fputs(line, stderr);
    fflush(stderr);
}

void hos_fatal(Ctx *c, const char *fmt, ...) {
    if (!c) c = hos_ctx();
    hos_crash_record_fatal(c ? c->x : NULL, "hos_fatal");
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_flush();
    fprintf(stderr, "[hos %s] FATAL: %s", cur ? cur->name : "host", buf);
    if (c) fprintf(stderr, " (lr %#llx sp %#llx)", (unsigned long long)c->x[30], (unsigned long long)c->x[31]);
    fprintf(stderr, "\n");
    fflush(stderr);
    void hos_backtrace(void), hos_hostcall_stats(void), hl_trace_on_crash(Ctx *, uint64_t);
    hos_backtrace();
    hl_trace_on_crash(c, 0);   /* (HL_TRACE: hl_trace.c) */
    hos_hostcall_stats();
    ExitProcess(3);
}

/* Traps from the lifted code (rt/a64_rt.c): name the thread, then stop. */
extern const int hos_added_count;   /* (gen/hos_image.c, nx2/subsdk_mods.py: the modules exeFS mods add) */
extern const uint64_t hos_added_span[][2];
extern const char *const hos_added_mod[];
void a64_on_trap(Ctx *c, uint64_t pc, uint32_t insn, const char *why) {
    /* (a jump to an address with no lifted function in a build with added modules: say which mod, plainly. A BLR's site is
       the instruction before x30; a BR leaves no site, so every added module is named then) */
    for (int i = 0; i < hos_added_count && !insn; i++)
        if (c->x[30] - 4 >= hos_added_span[i][0] && c->x[30] - 4 < hos_added_span[i][1]) {
            hos_log("mods: the added module of mods/%s called %#llx, which is no translated function of the game: the game stops. "
                    "Turn that mod off (put - before its folder's name) and build again", hos_added_mod[i], (unsigned long long)pc);
            break;
        } else if (i == hos_added_count - 1)
            for (int k = 0; k < hos_added_count; k++)
                hos_log("mods: this build has the added module of mods/%s: if it made this jump to %#llx (no translated function), "
                        "turn it off and build again", hos_added_mod[k], (unsigned long long)pc);
    hos_fatal(c, "%s at %#llx (insn %08x)", why, (unsigned long long)pc, insn);
}

static void setup_guest(HosThread *t) {
    t->tls_block = hos_sys_alloc(0x1000, 0x1000);
    t->tlr = hos_sys_alloc(0x200, 0x200);
    G64(t->tlr + 0x1F8) = t->guest_tt;
    t->kernel_handle = (uint32_t)InterlockedIncrement(&next_handle);
    G32(t->guest_tt + TT_HANDLE) = t->kernel_handle;
    /* (hookshot) SDK 22's InternalCriticalSection::IsLockedByCurrentThread reads the owner handle from TLR+0x110
       directly (SDK 21: ThreadType+0x1B0 through TLR+0x1F8). Left 0, every free mutex looked held by the caller
       and the first heap lock aborted in pthread_mutex_lock. */
    G32(t->tlr + 0x110) = t->kernel_handle;
    t->wake = CreateEventA(NULL, FALSE, FALSE, NULL);   /* auto-reset: one signal, one wake-up */
    Ctx *c = &t->ctx;
    memset(c, 0, sizeof *c);
    c->tpidr_el0 = t->tls_block + 0x800;
    c->tpidrro_el0 = t->tlr;
    c->thread = t;
}

static void track(HosThread *t) {
    AcquireSRWLockExclusive(&threads_lock);
    if (nthreads < 1024) threads[nthreads++] = t;
    thread_gen_bump();
    ReleaseSRWLockExclusive(&threads_lock);
}

/* Host handles of every running guest thread, for the profiler (hos_prof.c). */
int hos_thread_handles(HANDLE *out, const char **names, int max) {
    int n = 0;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads && n < max; i++)
        if (threads[i]->handle) { out[n] = threads[i]->handle; names[n] = threads[i]->name; n++; }
    ReleaseSRWLockShared(&threads_lock);
    return n;
}

/* (HeyListen, hl_mem.c) The guest stacks as {start, end}: every guest thread's (the game gives them, mostly from its heaps)
   and every fiber's that has not returned. At most max; the count is returned. Copied under the lists' locks only. */
static int fiber_stacks(uint64_t (*out)[2], int max);
int hos_guest_stacks(uint64_t (*out)[2], int max) {
    int n = 0;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads && n < max; i++)
        if (threads[i]->stack_size) out[n][0] = threads[i]->stack, out[n][1] = threads[i]->stack + threads[i]->stack_size, n++;
    ReleaseSRWLockShared(&threads_lock);
    return n + fiber_stacks(out + n, max - n);
}

/* (mkw-recomp) Every guest thread's name and guest registers as of its last call out of lifted code, with its
   frame chain from x29: what each thread of a stalled game waits in (mkw_glue.c, HOS_STATS_AFTER). */
void hos_thread_dump(void) {
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++) {
        const Ctx *c = &threads[i]->ctx;
        char bt[400];
        int n = 0;
        uint64_t fp = c->x[29];
        for (int k = 0; k < 12 && fp && !(fp & 15) && fp < HOS_GUEST_SPACE && n < (int)sizeof bt - 24; k++) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(GP(fp), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
            n += snprintf(bt + n, sizeof bt - n, " %#llx", (unsigned long long)G64(fp + 8));
            const uint64_t next = G64(fp);
            if (next <= fp) break;
            fp = next;
        }
        bt[n] = 0;
        hos_log("thread %-24s lr %#llx sp %#llx x0 %#llx; frames%s", threads[i]->name, (unsigned long long)c->x[30],
                (unsigned long long)c->x[31], (unsigned long long)c->x[0], bt);
        if (hos_game_is_mkw() && c->x[30] == 0x825c6844ULL) continue;   /* (MKW's idle thread loop) */
        /* registers (current at the call out), with the text a register (or the word it points to) leads to */
        for (int r = 0; r < 29; r++) {
            uint64_t v = c->x[r], s = 0;
            MEMORY_BASIC_INFORMATION mbi;
            for (int hop = 0; hop < 2 && v > 0x100000 && v < HOS_GUEST_SPACE - 64; hop++) {
                if (!VirtualQuery(GP(v), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
                const uint8_t *p = (const uint8_t *)GP(v);
                int k = 0;
                while (k < 48 && p[k] >= 0x20 && p[k] < 0x7f) k++;
                if (k >= 6 && (p[k] == 0 || k == 48)) { s = v; break; }
                v = G64(v);
            }
            if (s) hos_log("thread %s:   x%d %#llx -> \"%.48s\"", threads[i]->name, r, (unsigned long long)c->x[r],
                           (const char *)GP(s));
        }
    }
    ReleaseSRWLockShared(&threads_lock);
}

/* HOS_FP_REPORT=1 (debugging): the FPCR / FPSR of the busiest game threads, with the thread stats */
int hos_thread_fp_report(char *out, int cap) {
    int len = 0;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads && len < cap - 64; i++) {
        const char *nm = threads[i]->name;
        if (strstr(nm, "Main") || strstr(nm, "Worker") || strstr(nm, "Executor"))
            len += snprintf(out + len, cap - len, " %s fpcr %llx fpsr %llx;", nm,
                            (unsigned long long)threads[i]->ctx.fpcr, (unsigned long long)threads[i]->ctx.fpsr);
    }
    ReleaseSRWLockShared(&threads_lock);
    return len;
}

HosThread *hos_thread_by_handle(uint32_t h) {
    HosThread *r = NULL;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++)
        if (threads[i]->kernel_handle == h) { r = threads[i]; break; }
    ReleaseSRWLockShared(&threads_lock);
    return r;
}

/* Block on the thread's wake event (the kernel layer's lock must not be held). */
void hos_thread_wait(HosThread *t, int64_t timeout_ns, int *timed_out) {
    DWORD ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    const int away = hos_vcore_away();
    const int64_t w0 = hos_now_ns();
    *timed_out = WaitForSingleObject(t->wake, ms) == WAIT_TIMEOUT;
    hos_wn_add(HOS_WN_LOCK, hos_now_ns() - w0);
    if (away) hos_vcore_back();
}
void hos_thread_wake(HosThread *t) {
    HOS_JT(JT_K_WAKE, (uint64_t)(uintptr_t)t, hos_jt_lr());
    SetEvent(t->wake);
}

/* TICK-062 B2: hos_thread_of is a linear scan of every thread under a shared lock. HOS_THREAD_OF_CACHE=1: each thread keeps
   a few (ThreadType, thread) pairs, valid while thread_gen has not changed. thread_gen is bumped by everything that can
   change what the scan returns: a thread added (track) or removed (hos_thread_destroy), or a guest_tt rewritten (adopt).
   A reader takes the generation BEFORE the scan and stores the pair under it: a change during the scan leaves the pair
   stale at once, never served. The answer is then the scan's own (the first matching thread in the table), and a cached
   pointer to a destroyed thread cannot be served (destroy bumps the generation before the free). */
static volatile LONG thread_gen;
static void thread_gen_bump(void) { InterlockedIncrement(&thread_gen); }
static HosThread *thread_of_scan(uint64_t guest_tt) {
    HosThread *r = NULL;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++)
        if (threads[i]->guest_tt == guest_tt) { r = threads[i]; break; }
    ReleaseSRWLockShared(&threads_lock);
    return r;
}
HosThread *hos_thread_of(uint64_t guest_tt) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_THREAD_OF_CACHE") && atoi(getenv("HOS_THREAD_OF_CACHE")) != 0;
    if (!on) return thread_of_scan(guest_tt);
    static _Thread_local struct { uint64_t tt; HosThread *t; LONG gen; } cache[8];
    const unsigned i = (unsigned)((guest_tt >> 4) * 0x9E3779B1u >> 7) & 7;
    const LONG g = *(volatile LONG *)&thread_gen;
    if (cache[i].tt == guest_tt && cache[i].gen == g && cache[i].t) return cache[i].t;
    HosThread *r = thread_of_scan(guest_tt);
    cache[i].tt = guest_tt, cache[i].t = r, cache[i].gen = g;
    return r;
}

Ctx *hos_boot_main_thread(uint64_t stack_size) {
    HosThread *t = (HosThread *)calloc(1, sizeof *t);
    t->guest_tt = hos_sys_alloc(0x400, 0x10);      /* a ThreadType for the main thread; the SDK never made one */
    t->stack_size = stack_size;
    t->stack = hos_sys_alloc(stack_size, 0x1000);
    t->id = InterlockedIncrement64(&next_id);
    t->priority = 44;                              /* main thread priority in TOTK's NPDM range */
    t->ideal_core = 0;
    t->started = 1;
    snprintf(t->name, sizeof t->name, "MainThread");
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->handle, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);   /* a real handle, for the profiler */
    SetThreadDescription(GetCurrentThread(), L"MainThread");   /* (HOS_SAMPLE finds threads by it) */
    hos_thread_pin(t->handle, t->name);
    setup_guest(t);
    t->ctx.x[31] = (t->stack + stack_size) & ~15ULL;
    cur = t;
    track(t);
    hos_vcore_back();   /* (virtual cores: before any guest code) */
    hos_fpcr_start(&t->ctx);
    return &t->ctx;
}

/* (ProjectReLink, pixl27; ported by LIFT2) The host's MXCSR follows the guest's FPCR.FZ: results flushed to zero (FTZ) and
   subnormal operands read as zeros (DAZ), which is what Arm's flush-to-zero mode does. With the lift option A64_NATIVE_FP
   (nx2/nativefp.py) the hot functions' floating point runs on the host's own instructions, and those flush as the guest
   expects only with both bits set; the exact helpers keep their values under them (with FZ they flush what they compute
   themselves). Such a lift's constructor calls hos_fpcr_follow() before main, and its code calls hos_fpcr_sync() after every
   MSR FPCR; the host syncs again at a thread's and a fiber's start (MXCSR is a thread's, and a fiber's with
   FIBER_FLAG_FLOAT_SWITCH). A lift without the option never asks: MXCSR is left alone, as before. HOS_FPCR_SYNC=0: left
   alone in any build (then a native lift's FZ is the host's default, no flush: a measurement switch only). */
static volatile LONG fpcr_follow;
static int fpcr_sync_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_FPCR_SYNC");
        on = !(e && e[0] == '0');
    }
    return on;
}
static void fpcr_apply(const Ctx *c) {
#if defined(__x86_64__) || defined(_M_X64)
    const unsigned want = ((uint32_t)c->fpcr & (1u << 24)) ? 0x8040u : 0u;
    const unsigned now = _mm_getcsr();
    if ((now & 0x8040u) != want) _mm_setcsr((now & ~0x8040u) | want);
#else
    (void)c;
#endif
}
void hos_fpcr_follow(void) {
    if (fpcr_sync_on()) InterlockedExchange(&fpcr_follow, 1);
}
void hos_fpcr_sync(Ctx *c) {
    if (fpcr_follow) fpcr_apply(c);
}
void hos_fpcr_start(const Ctx *c) {
    if (fpcr_follow) fpcr_apply(c);
}

static DWORD WINAPI thread_main(void *p) {
    HosThread *t = (HosThread *)p;
    cur = t;
    Ctx *c = &t->ctx;
    hos_fpcr_start(c);
    c->x[0] = t->arg;
    c->x[30] = 0;
    c->x[31] = (t->stack + t->stack_size) & ~15ULL;
    A64Fn f = a64_lookup(t->entry);
    if (!f) hos_fatal(c, "thread %s: entry %#llx is not a function", t->name, (unsigned long long)t->entry);
    hos_vcore_back();   /* (virtual cores: before any guest code) */
    if (hos_trace) hos_log("thread start: entry %#llx arg %#llx", (unsigned long long)t->entry, (unsigned long long)t->arg);
    /* What the SDK's own thread entry does before the thread function (see build.py thread_hooks): nnmusl's start
       hook gives the thread its TLS (thread pointer with the DTV at TP+8, every module's TLS block) and leaves the
       thread pointer at TLR+0x1F0. Without it every thread would share one DTV, and so every thread_local. */
    uint64_t hook = hos_thread_start_hook ? G64(hos_thread_start_hook) : 0;
    if (hook) {
        c->x[0] = t->guest_tt;
        a64_icall(c, hook);
        if (G64(t->tlr + 0x1F0)) c->tpidr_el0 = G64(t->tlr + 0x1F0);
        if (hos_trace || getenv("HOS_TLS_TRACE"))
            hos_log("thread %s: TLS hook gave TP %#llx, DTV %#llx; ideal core %d mask %#llx priority %d", t->name,
                    (unsigned long long)c->tpidr_el0, (unsigned long long)G64(c->tpidr_el0 + 8), t->ideal_core,
                    (unsigned long long)t->core_mask, t->priority);
        c->x[31] = (t->stack + t->stack_size) & ~15ULL;
    }
    c->x[0] = t->arg;
    c->x[30] = 0;
    f(c);
    hook = hos_thread_exit_hook ? G64(hos_thread_exit_hook) : 0;
    if (hook) {
        c->x[0] = t->guest_tt;
        a64_icall(c, hook);
    }
    if (hos_trace) hos_log("thread exit");
    hos_vcore_away();
    return 0;
}

void hos_stack_watch_check(const char *why);   /* nvdrv.c: HL_STACK_WATCH_CHECK=1 */
HosThread *hos_thread_create(uint64_t guest_tt, uint64_t entry, uint64_t arg, uint64_t stack, uint64_t stack_size,
                             int priority, int core) {
    HosThread *t = (HosThread *)calloc(1, sizeof *t);
    t->guest_tt = guest_tt;
    t->entry = entry;
    t->arg = arg;
    t->stack = stack;
    t->stack_size = stack_size;
    t->priority = priority;
    t->ideal_core = core;
    t->id = InterlockedIncrement64(&next_id);
    snprintf(t->name, sizeof t->name, "Thread_%llx", (unsigned long long)entry);
    setup_guest(t);   /* FPCR starts at 0, as the kernel does it; TOTK sets FZ itself (nnMain+0x474, thread entries) */
    track(t);
    hos_stack_watch_check("thread created");
    return t;
}

void hos_thread_start(HosThread *t) {
    if (t->started) return;
    t->started = 1;
    /* Host stack: lifted code nests a C call per guest call, so give it plenty. */
    t->handle = CreateThread(NULL, 64 << 20, thread_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->handle) hos_fatal(NULL, "CreateThread failed for %s", t->name);
    if (t->name[0]) {   /* (named before it started: the OS name too, for profilers and HOS_SAMPLE) */
        wchar_t w[48];
        MultiByteToWideChar(CP_UTF8, 0, t->name, -1, w, 48);
        SetThreadDescription(t->handle, w);
    }
    hos_thread_pin(t->handle, t->name);
    pin_by_core(t);
#ifdef __EMSCRIPTEN__
    { void web_thread_named(HANDLE t, const char *name); web_thread_named(t->handle, t->name); }
#endif
}

void hos_thread_join(HosThread *t) {
    if (!t->handle) return;
    const int away = hos_vcore_away();
    /* (EvilOOT, 11-07: a freeze after Load, one thread joining another for good: a join of over 10 s says who joins whom, once) */
    if (WaitForSingleObject(t->handle, 10000) == WAIT_TIMEOUT) {
        HosThread *self = hos_self();
        hos_log("thread %s: joining %s for 10 s", self ? hos_thread_name(self) : "?", t->name);
        WaitForSingleObject(t->handle, INFINITE);
    }
    if (away) hos_vcore_back();
}

void hos_thread_destroy(HosThread *t) {
    AcquireSRWLockExclusive(&threads_lock);
    for (int i = 0; i < nthreads; i++)
        if (threads[i] == t) { threads[i] = threads[--nthreads]; break; }
    thread_gen_bump();
    ReleaseSRWLockExclusive(&threads_lock);
    if (t->handle) CloseHandle(t->handle);
    free(t);
}

void hos_thread_set_name(HosThread *t, const char *name) {
    snprintf(t->name, sizeof t->name, "%s", name);
    if (t->handle) {
        wchar_t w[48];
        MultiByteToWideChar(CP_UTF8, 0, t->name, -1, w, 48);
        SetThreadDescription(t->handle, w);
        hos_thread_pin(t->handle, t->name);
    }
}

/* HOS_PIN=<name part>=<hex mask>,...[,*=<hex mask>] (experiment): host CPU affinity by thread name (game threads as
   they are named or started, host threads as they register); "*" for every other named thread. The first matching
   entry wins. (2026-10-20: the castle's MainThread and ModuleSystem workers each on a physical core of their own, the
   rest elsewhere, was slower than Windows' own scheduling: 63-68 against 69-71 fps.) */
/* HOS_PRIO=<name part>=<level>,... (experiment, same matching): host thread priority, -2 (lowest) to 2 (highest).
   (10-20: MainThread, ModuleSystem workers and BaseProc executors above normal: no change at the castle) */
typedef struct { char pat[40]; long long value; } NameSpec;
static int parse_name_specs(const char *e, NameSpec *out, int max, int base) {
    int n = 0;
    while (e && *e && n < max) {
        const char *eq = strchr(e, '='), *end = strchr(e, ',');
        if (!end) end = e + strlen(e);
        if (!eq || eq > end) break;
        snprintf(out[n].pat, sizeof out[n].pat, "%.*s", (int)(eq - e), e);
        out[n++].value = strtoll(eq + 1, NULL, base);
        e = *end ? end + 1 : end;
    }
    return n;
}
static const NameSpec *match_name_spec(const NameSpec *s, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(s[i].pat, "*") ? strstr(name, s[i].pat) != NULL : 1) return &s[i];
    return NULL;
}
/* The last physical core (its logical processors' mask), kept for the Vulkan back end's replay thread (gpu/vk
   vk_replay.cpp pins it there): the game's threads run on the others. The replay is on the frame's critical path
   (MKW waits for the last frame's GPU work before it submits the next), and on a core shared with game threads
   it ran ~1.7x slower than alone. Only on machines with 8+ logical processors; HOS_RESERVE_CORE=0: none.
   (hookshot) On a CPU with cores of more than one kind, the last core of the fastest kind: the last core of all is an
   efficiency core on Intel's hybrid CPUs (an i7-12700K's logical processors 16-19), the slowest place for the replay
   (an i7-13700K's Kokiri Forest: 48.7 fps with it there, 60 on a performance core). EfficiencyClass is higher the faster
   the core, and the same for every core of a CPU of one kind (the last core, as before). Only with 4+ cores of the
   fastest kind (8+ logical processors always have them on a CPU of one kind): a laptop's 2 performance cores and 8
   efficiency ones (i5-1235U) would keep one of the two from the game; then none is kept. The calling thread's
   processor group's cores: the masks the affinity calls take are its group's. Windows only: Linux keeps the last core,
   as before. */
/* (the choice: the cores' logical processor masks and EfficiencyClass, n of them; 0 for none. tests/test_reserved_core.py) */
static uint64_t pick_reserved_core(const uint64_t *masks, const unsigned char *classes, int n) {
    uint64_t last = 0;
    int best = -1, fast = 0, logical = 0;
    for (int i = 0; i < n; i++) {
        if (!masks[i]) continue;
        logical += __builtin_popcountll(masks[i]);
        if ((int)classes[i] > best) {
            best = classes[i], last = masks[i], fast = 1;
        } else if ((int)classes[i] == best) {
            fast++;
            if (masks[i] > last) last = masks[i];
        }
    }
    if (logical < 8 || fast < 4) return 0;
    return last;
}
#if defined(_WIN32)
/* (pick_reserved_core over the calling thread's group's cores; *cores: how many, 0 when they could not be read) */
static uint64_t last_fastest_core(int *cores) {
    static uint64_t masks[256];
    static unsigned char classes[256];
    DWORD len = 0;
    int n = 0;
    *cores = 0;
    GROUP_AFFINITY ga;
    const WORD group = GetThreadGroupAffinity(GetCurrentThread(), &ga) ? ga.Group : 0;
    if (GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len) || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return 0;
    char *buf = (char *)malloc(len);
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)buf, &len))
        for (DWORD at = 0; at < len && n < 256;) {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + at);
            if (!e->Size) break;
            if (e->Relationship == RelationProcessorCore && e->Processor.GroupCount && e->Processor.GroupMask[0].Group == group) {
                masks[n] = (uint64_t)e->Processor.GroupMask[0].Mask;
                classes[n] = e->Processor.EfficiencyClass;
                n++;
            }
            at += e->Size;
        }
    free(buf);
    *cores = n;
    return pick_reserved_core(masks, classes, n);
}
#endif
uint64_t hos_reserved_cpus(void) {
    static uint64_t mask = ~0ull;
    if (mask != ~0ull) return mask;
    mask = 0;
    if (getenv("HOS_RESERVE_CORE") && !atoi(getenv("HOS_RESERVE_CORE"))) return mask;
#if defined(_WIN32)
    {
        int cores = 0;
        const uint64_t fast = last_fastest_core(&cores);
        if (cores) return mask = fast;
    }
#endif
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION info[256];
    DWORD len = sizeof info;
    if (!GetLogicalProcessorInformation(info, &len)) return mask;
    int logical = 0;
    uint64_t last = 0;
    for (DWORD i = 0; i < len / sizeof info[0]; i++)
        if (info[i].Relationship == RelationProcessorCore) {
            logical += __builtin_popcountll((uint64_t)info[i].ProcessorMask);
            if ((uint64_t)info[i].ProcessorMask > last) last = (uint64_t)info[i].ProcessorMask;
        }
    if (logical >= 8) mask = last;
    return mask;
}

/* (GAMECPU3, HOS_SPIN_AUTO=<n>, off by default) The game's busy threads: the guest cores it runs at once (six), the presenting thread and
   the renderer's ordering thread: eight. A wait that spins keeps its virtual core and a logical processor for up to HOS_SPIN_US
   (20 us) before it blocks; with fewer physical cores for the game than busy threads that logical processor is the sibling of a
   thread that works, and the spinner's issue slots are taken from it (and its virtual core from a runnable guest thread). So with
   HOS_SPIN_AUTO=1 (n = 8) or =<n> the default spin is 0 when the PC has fewer than n physical cores for the game (the cores of
   the PC less the one hos_reserved_cpus keeps for the replay), and 20 us otherwise. HOS_SPIN_US, when set, is the answer */
static int game_physical_cores(void) {
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION info[256];
    DWORD len = sizeof info;
    if (!GetLogicalProcessorInformation(info, &len)) return 0;
    int n = 0;
    for (DWORD i = 0; i < len / sizeof info[0]; i++)
        if (info[i].Relationship == RelationProcessorCore) n++;
    return n - (hos_reserved_cpus() ? 1 : 0);
}
int64_t hos_spin_default_us(void) {
    static volatile int64_t done = -1;
    if (done >= 0) return done;
    int64_t us = 20;   /* (decided in a local: a thread racing this one never reads 20 before the rule's 0) */
    const char *e = getenv("HOS_SPIN_AUTO");
    if (e && atoi(e) > 0) {
        const int need = atoi(e) == 1 ? 8 : atoi(e), have = game_physical_cores();
        if (have > 0 && have < need) us = 0;
        hos_log("threads: HOS_SPIN_AUTO=%s: %d physical cores for the game, %d wanted for spinning: waits spin %lld us", e, have, need,
                (long long)us);
    }
    done = us;
    return us;
}

void hos_thread_pin(void *h, const char *name) {
    const uint64_t reserved = hos_reserved_cpus();
    if (reserved) {
        DWORD_PTR proc = 0, sys = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
        if ((uint64_t)proc & ~reserved) SetThreadAffinityMask(h, (DWORD_PTR)((uint64_t)proc & ~reserved));
    }
    static NameSpec pins[24], prios[24];
    static int npins = -1, nprios;
    static SRWLOCK lk = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lk);
    if (npins < 0) {
        npins = parse_name_specs(getenv("HOS_PIN"), pins, 24, 16);
        nprios = parse_name_specs(getenv("HOS_PRIO"), prios, 24, 10);
    }
    ReleaseSRWLockExclusive(&lk);
    const NameSpec *p = match_name_spec(pins, npins, name);
    if (p && p->value) SetThreadAffinityMask(h, (DWORD_PTR)p->value);
    static const int levels[5] = {THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_NORMAL,
                                  THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_HIGHEST};
    if ((p = match_name_spec(prios, nprios, name)) && p->value >= -2 && p->value <= 2)
        SetThreadPriority(h, levels[p->value + 2]);
    else if (strstr(name, "OptimizeChange") && !getenv("HOS_OCB_NORMAL")) {
        /* (OoT's OptimizeChangeBank (guest priority 27, a background thread) walks every placed object of the
           area by name, again and again (Kokiri: ~344 names, ~250k lookups a second). On the console it only gets the
           time nothing more important wants; at the host's normal priority it took the renderer's and the driver's
           cores and the frame waited (Kokiri, RX 6600 + 5600G: 17-20 fps; lowest: 21-28). HOS_OCB_NORMAL=1: as before) */
        SetThreadPriority(h, THREAD_PRIORITY_LOWEST);
    }
}

/* ---- time ------------------------------------------------------------------------------------------------ */
uint64_t hos_ticks(void) { return recomp_cntpct(NULL); }

int64_t hos_now_ns(void) {
    static LARGE_INTEGER freq;
    static int64_t ns_per_tick;
    LARGE_INTEGER now;
    if (!freq.QuadPart) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        ns_per_tick = 1000000000LL % f.QuadPart == 0 ? 1000000000LL / f.QuadPart : 0;
        freq = f;
    }
    QueryPerformanceCounter(&now);
    if (ns_per_tick) return (int64_t)now.QuadPart * ns_per_tick;
    return (int64_t)((now.QuadPart / freq.QuadPart) * 1000000000LL + (now.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
}

static void sleep_ns(int64_t ns, int guest);
/* How sleeps under a millisecond wait: 0, all yield until their time; 1, the game's own (SleepThread) wait on the timer
   and the host's (the frame limiter, the audio renderer) yield; 2, all wait on the timer. asked: the value of
   HOS_SHORT_SLEEP_TIMER, NULL when it is not set; set, "" or 0 is off (all yield), anything else on (all on the timer).
   posix: not set, Linux's default is 1, Windows' 0.
   (hookshot a1eb46046, #2637) Linux: OoT's five idle job workers and sead::MainThread yielded 3.3-3.6 ms a frame each in
   Hyrule Field (RTX 3090, 7900X, 24 threads), ~9 ms of CPU a frame in all; with the timer the frame's CPU fell
   44.8 -> 35.4 ms at the same median frame (11.30 / 11.32 ms). The job workers are not on the frame's critical path
   there, so their later wake costs nothing measured; on 4-8 thread CPUs those yields took processors the frame needs.
   On Linux the timer is clock_nanosleep (win32_posix.c), not Windows' ~0.5 ms high-resolution timer. */
static int short_sleep_how(const char *asked, int posix) {
    if (asked) return asked[0] && asked[0] != '0' ? 2 : 0;
    return posix ? 1 : 0;
}
/* (longshot 11-18, #1663) A yield gives up the virtual core only, not the processor too (HOS_OS_YIELD=1: SwitchToThread
   as well, as before). OoT's job system yields after every job and every actor callback. On a PC of 4 cores in Castle
   Town's market the job threads' CPU time was about their running time plus their time inside SwitchToThread (the six
   BaseProc executors 107 % of a core measured, 45.5 % of it running, 51.6 % in SwitchToThread): kernel time handing the
   processor to another thread and taking it back, about 0.75 of the four processors over the job threads. On 4 cores
   their frames were 2.1 % and 1.7 % shorter without it; on 16 cores no difference. hos_vcore_yield already hands the
   virtual core to a waiting game thread of better or equal priority, which is what the game's yield asks for, and the OS
   still moves threads between processors at the end of their time slices. */
static int os_yield(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("HOS_OS_YIELD");
        v = e && e[0] && e[0] != '0';
    }
    return v;
}
/* (virtual cores: a sleep gives the core up, SleepThread(0) offers it to a waiter as good) guest: the game's own sleep */
static void sleep_away(int64_t ns, int guest) {
    if (ns <= 0) {
        hos_vcore_yield();
        if (os_yield()) SwitchToThread();
        return;
    }
    const int away = hos_vcore_away();
    const int64_t w0 = hos_now_ns();
    sleep_ns(ns, guest);
    hos_wn_add(HOS_WN_SLEEP, hos_now_ns() - w0);
    if (away) hos_vcore_back();
}
void hos_sleep_ns(int64_t ns) { sleep_away(ns, 0); }
static void sleep_ns(int64_t ns, int guest) {
    /* A high-resolution waitable timer (one per thread) sleeps to within ~0.5 ms without spinning; Sleep() rounds to
       the timer resolution, so without one the last millisecond is spun (threads that sleep in short steps, the
       vibration thread for one, used 15% of a core spinning). */
    static _Thread_local HANDLE timer;
    static _Thread_local int tried;
    int64_t until = hos_now_ns() + ns;
#ifdef __EMSCRIPTEN__
    /* The web has no high-resolution timer, and its clock is a call into JavaScript: spinning to the deadline below
       burned ~0.8 of a core across TOTK's sleeping threads (cores its game, render and WebGPU threads needed). A
       timed wait (a futex: Atomics.wait) to `slack` before the time, then the rest spun; slack follows how late the
       waits wake (HOS_WEB_SPIN_SLEEP=1: spun, as before). */
    static int web_spin = -1;
    if (web_spin < 0) web_spin = getenv("HOS_WEB_SPIN_SLEEP") != NULL;
    static _Atomic int64_t slack = 300000;
    const int64_t s = atomic_load_explicit(&slack, memory_order_relaxed);
    if (!web_spin && ns > s + 50000) {
        const int64_t want = until - s;
        usleep((useconds_t)((want - hos_now_ns()) / 1000));
        const int64_t late = hos_now_ns() - want;
        int64_t next = s + (late + 25000 - s) / 8;
        next = next < 50000 ? 50000 : next > 2000000 ? 2000000 : next;
        atomic_store_explicit(&slack, next, memory_order_relaxed);
    }
    while (hos_now_ns() < until) sched_yield();
    return;
#endif
    /* Under a millisecond: yielded away until the time (Windows' timer's ~0.5 ms granularity made TOTK's 20 us waits for
       its job workers 25x longer, ~2000 a second on the frame's critical path), or the timer for the game's own sleeps
       on Linux (short_sleep_how). HOS_SHORT_SLEEP_TIMER=0: all yield; =1: all on the timer */
    static int short_timer = -1;
    if (short_timer < 0) {
#if defined(_WIN32)
        const int how = short_sleep_how(getenv("HOS_SHORT_SLEEP_TIMER"), 0);
#else
        const int how = short_sleep_how(getenv("HOS_SHORT_SLEEP_TIMER"), 1);
#endif
        static volatile LONG told;
        if (how && !InterlockedExchange(&told, 1))
            hos_log("sleep: %s sleeps under a millisecond wait on the timer (HOS_SHORT_SLEEP_TIMER=0: all yield)",
                    how == 2 ? "all" : "the game's");
        short_timer = how;
    }
    if (ns < 1000000 && short_timer < (guest ? 1 : 2)) {
        /* TICK-062 B4, HOS_SHORT_SLEEP_PAUSE=1: one yield, then a PAUSE loop to the deadline (SwitchToThread in a loop
           keeps calling into the kernel and bounces the SMT sibling's work) */
        static int pause_spin = -1;
        /* (QUICK1, HOS_SHORT_SLEEP_PAUSE=2: the clock read once per eight pauses instead of four, one QPC read less in two;
           idea: Rekarina's notes, 2026-11; off until measured: 1 stays four) */
        if (pause_spin < 0) pause_spin = getenv("HOS_SHORT_SLEEP_PAUSE") ? atoi(getenv("HOS_SHORT_SLEEP_PAUSE")) : 0;
        if (pause_spin) {
            if (hos_now_ns() < until) SwitchToThread();
            if (pause_spin >= 2) {
                while (hos_now_ns() < until) {
                    YieldProcessor(); YieldProcessor(); YieldProcessor(); YieldProcessor();
                    YieldProcessor(); YieldProcessor(); YieldProcessor(); YieldProcessor();
                }
                return;
            }
            while (hos_now_ns() < until) { YieldProcessor(); YieldProcessor(); YieldProcessor(); YieldProcessor(); }
            return;
        }
        while (hos_now_ns() < until)
            if (!SwitchToThread()) YieldProcessor();
        return;
    }
    if (!tried) {
        tried = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(ns / 100 > 0 ? ns / 100 : 1);   /* relative, 100 ns units */
        if (SetWaitableTimerEx(timer, &due, 0, NULL, NULL, NULL, 0)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    if (ns > 2000000) Sleep((DWORD)((ns - 1000000) / 1000000));
    while (hos_now_ns() < until) SwitchToThread();
}

/* ---- nn::os threads -------------------------------------------------------------------------------------- */
static HosThread *thread_arg(Ctx *c, uint64_t tt) {
    HosThread *t = hos_thread_of(tt);
    if (!t) hos_fatal(c, "unknown nn::os::ThreadType %#llx", (unsigned long long)tt);
    return t;
}

/* nn::os::CreateThread(ThreadType*, void (*)(void*), void* arg, void* stack, unsigned long size, int prio) */
HLE(_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi) {
    HOS_TRACE_CALL("CreateThread");
    hos_thread_create(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), (int)ARG(5), -2);
    RET(0);
}

/* nn::os::CreateThread(ThreadType*, void (*)(void*), void* arg, void* stack, unsigned long size, int prio,
   int idealCore) (hookshot: OoT's Porter thread pool uses this overload; left to the guest SDK it reached
   ThreadManagerImplByHorizon::MapAliasStack, which needs svcMapMemory, and aborted) */
HLE(_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mii) {
    HOS_TRACE_CALL("CreateThread");
    hos_thread_create(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), (int)ARG(5), (int)ARG(6));
    RET(0);
}

HLE(_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE) {
    HOS_TRACE_CALL("StartThread");
    hos_thread_start(thread_arg(c, ARG(0)));
}

HLE(_ZN2nn2os10WaitThreadEPNS0_10ThreadTypeE) {
    HOS_TRACE_CALL("WaitThread");
    hos_thread_join(thread_arg(c, ARG(0)));
}

HLE(_ZN2nn2os13DestroyThreadEPNS0_10ThreadTypeE) {
    HOS_TRACE_CALL("DestroyThread");
    HosThread *t = thread_arg(c, ARG(0));
    hos_thread_join(t);
    hos_thread_destroy(t);
}

HLE(_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc) {
    HosThread *t = thread_arg(c, ARG(0));
    hos_thread_set_name(t, ARG(1) ? (const char *)GP(ARG(1)) : "");
    if (hos_trace) hos_log("SetThreadName %s", t->name);
}

HLE(_ZN2nn2os16GetCurrentThreadEv) { RET(cur->guest_tt); }
HLE(_ZN2nn2os11GetThreadIdEPKNS0_10ThreadTypeE) { RET(thread_arg(c, ARG(0))->id); }
HLE(_ZN2nn2os17GetThreadPriorityEPKNS0_10ThreadTypeE) { RET((uint32_t)hos_thread_priority(thread_arg(c, ARG(0)), 0, 0)); }
HLE(_ZN2nn2os20ChangeThreadPriorityEPNS0_10ThreadTypeEi) {
    RET((uint32_t)hos_thread_priority(thread_arg(c, ARG(0)), 1, (int)ARG(1)));
}

/* nn::os::SetThreadCoreMask(ThreadType*, int idealCore, unsigned long mask) */
HLE(_ZN2nn2os17SetThreadCoreMaskEPNS0_10ThreadTypeEim) {
    HosThread *t = thread_arg(c, ARG(0));
    hos_thread_affinity(t, (int)ARG(1), ARG(2));
}

/* TICK-062 A10, HOS_CORE_COUNT=1 (diagnostic, no behaviour change): per guest thread, the calls that ask for the core number
   (nn::os::GetCurrentCoreNumber, svc 0x10) and the waits for a virtual core, logged every 5 s (cumulative) */
int hos_core_count_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_CORE_COUNT") != NULL;
    return on;
}
void hos_core_count_svc(void) { if (cur) cur->cc_svc++; }
static void core_count_log(void) {
    static volatile LONG64 last;
    const int64_t now = hos_now_ns();
    const int64_t l = last;
    if (now - l < 5000000000LL || InterlockedCompareExchange64(&last, now, l) != l) return;
    if (!l) return;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++) {
        const HosThread *t = threads[i];
        if (t->cc_hle + t->cc_svc + t->cc_vcw)
            hos_log("corecount: %-24s core-number calls %lld (hle %lld, svc %lld), virtual-core waits %lld (%.1f ms)", t->name,
                    (long long)(t->cc_hle + t->cc_svc), (long long)t->cc_hle, (long long)t->cc_svc, (long long)t->cc_vcw,
                    t->cc_vcw_ns / 1e6);
    }
    ReleaseSRWLockShared(&threads_lock);
}
HLE(_ZN2nn2os20GetCurrentCoreNumberEv) {
    if (hos_core_count_on()) { cur->cc_hle++; core_count_log(); }
    RET((uint32_t)hos_thread_core(cur));
}
HLE(_ZN2nn2os26GetThreadAvailableCoreMaskEv) { RET((1u << hos_cores()) - 1); }   /* cores 0-2: what an application gets */

HLE(_ZN2nn2os19GetCurrentStackInfoEPmS1_) {
    if (ARG(0)) G64(ARG(0)) = cur->stack;
    if (ARG(1)) G64(ARG(1)) = cur->stack_size;
}

HLE(_ZN2nn2os11YieldThreadEv) {
    hos_vcore_yield();
    if (os_yield()) SwitchToThread();   /* (longshot 11-18, #1663: the virtual core only, HOS_OS_YIELD=1: as before) */
}
/* HOS_SLEEP_LOG=1 (diagnostic): guest sleeps by caller (LR) every 5 s: count, asked, slept */
void hos_sleep_logged(int64_t ns, uint64_t lr) {
    /* HOS_POLL_SLEEP_NS=<ns> (experiment): a guest sleep of up to 100 us lasts at most that long. TOTK's job system
       waits for its workers by sleeping 20 us and looking again (~90 times a frame at the castle, on MainThread and
       the workers): a shorter step notices the job's end sooner (the loop looks again; nothing else changes).
       Measured 2026-10-21 (castle, 2000 ns, 3 rounds): no change. */
    static int64_t poll_cap = -1;
    if (poll_cap < 0) {
        const char *e = getenv("HOS_POLL_SLEEP_NS");
        poll_cap = e ? atoll(e) : 0;
    }
    if (poll_cap && ns > poll_cap && ns <= 100000) ns = poll_cap;
    static int on = -1;
    if (on < 0) on = getenv("HOS_SLEEP_LOG") != NULL;
    if (hos_jt_on) {
        HOS_JT(JT_SLEEP_B, ns, lr);
        sleep_away(ns, 1);
        HOS_JT(JT_SLEEP_E, ns, lr);
        return;
    }
    if (!on) { sleep_away(ns, 1); return; }
    const int64_t t0 = hos_now_ns();
    sleep_away(ns, 1);
    const int64_t took = hos_now_ns() - t0;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { uint64_t lr; int64_t n, asked, slept; } tab[64];
    static int64_t last;
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 64 && tab[i].lr && tab[i].lr != lr) i++;
    if (i < 64) {
        tab[i].lr = lr;
        tab[i].n++;
        tab[i].asked += ns > 0 ? ns : 0;
        tab[i].slept += took;
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 64 && tab[k].lr; k++)
            if (tab[k].n)
                hos_log("sleep: lr %#llx: %lld calls, asked %.2f ms, slept %.2f ms (%.1f us each)",
                        (unsigned long long)tab[k].lr, (long long)tab[k].n, tab[k].asked / 1e6, tab[k].slept / 1e6,
                        tab[k].slept / 1e3 / tab[k].n);
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
}

/* (hookshot) OoT's present waits for its frame's GPU work by polling an NVN event, sleeping ~1.6 ms between looks
   (0x80590500: `while (nvnEventGetValue(e) != 1) SleepThread(...)`, ~3.5 sleeps a frame, 2 ms each on Windows): the
   frame noticed the GPU's signal late, ~7 ms of the 25 ms frame asleep on its critical path. The GPU writes the event
   into guest memory itself, so the sleep looks at it between yields (its virtual core given up) and ends once it is
   1, at the latest when the asked time is up. Only where the poll is nvnEventGetValue. HOS_PRESENT_POLL=1 (an
   experiment: no fps change measured, and it keeps a core busy while it looks) */
static int present_poll(Ctx *c, int64_t ns) {
    static int on = -1;
    static uint64_t fn_ok, fn_bad;
    if (on < 0) on = getenv("HOS_PRESENT_POLL") && atoi(getenv("HOS_PRESENT_POLL")) != 0;
    if (!on || c->x[30] != 0x80590520 || ns <= 0 || ns > 20000000) return 0;
    const uint64_t fp = G64(c->x[24]);
    if (fp != fn_ok) {
        if (fp == fn_bad) return 0;
        const char *hos_hostcall_name(uint64_t addr);
        const char *n = hos_hostcall_name(fp);
        if (!n || strcmp(n, "nvnEventGetValue")) { fn_bad = fp; return 0; }
        fn_ok = fp;
        hos_log("sleep: OoT's present poll looks at its event between yields (HOS_PRESENT_POLL)");
    }
    int hos_nvn_event_value(uint64_t guest_event, uint32_t *v);
    const uint64_t ev = c->x[23] + (uint64_t)G32(c->x[22] + 0x164) * 64;
    uint32_t v = 0;
    if (!hos_nvn_event_value(ev, &v)) return 0;
    const int away = hos_vcore_away();
    const int64_t end = hos_now_ns() + ns;
    while (v != 1 && hos_now_ns() < end) {
        SwitchToThread();
        for (int i = 0; i < 64; i++) _mm_pause();
        hos_nvn_event_value(ev, &v);
    }
    if (away) hos_vcore_back();
    return 1;
}
HLE(_ZN2nn2os11SleepThreadENS_8TimeSpanE) {
    if (present_poll(c, (int64_t)ARG(0))) return;
    if (c->x[30] == 0x80590520 && getenv("HOS_SLEEP_LOG")) {   /* (hookshot, diagnostic: OoT's present poll) */
        static int logged;
        if (logged++ < 3) {
            const char *hos_hostcall_name(uint64_t addr);
            const uint64_t fp = G64(c->x[24]), sync = c->x[23] + (uint64_t)G32(c->x[22] + 0x164) * 64;
            const char *n = hos_hostcall_name(fp);
            hos_log("sleep: OoT's present poll: fn %#llx (%s), arg %#llx, sleep %lld ns", (unsigned long long)fp,
                    n ? n : "guest code", (unsigned long long)sync, (long long)ARG(0));
        }
    }
    hos_sleep_logged((int64_t)ARG(0), c->x[30]);
}

/* ---- TLS slots --------------------------------------------------------------------------------------------- */
static volatile LONG slot_used[HOS_TLS_SLOTS];

/* nn::os::AllocateTlsSlot(TlsSlot*, void (*)(unsigned long)) -> Result */
HLE(_ZN2nn2os15AllocateTlsSlotEPNS0_7TlsSlotEPFvmE) {
    for (int i = 0; i < HOS_TLS_SLOTS; i++) {
        if (!InterlockedCompareExchange(&slot_used[i], 1, 0)) {
            G32(ARG(0)) = (uint32_t)i;
            RET(0);
            return;
        }
    }
    RET(0x2C01);   /* os::ResultOutOfResource */
}

HLE(_ZN2nn2os11FreeTlsSlotENS0_7TlsSlotE) { if ((uint32_t)ARG(0) < HOS_TLS_SLOTS) slot_used[(uint32_t)ARG(0)] = 0; }
HLE(_ZN2nn2os11GetTlsValueENS0_7TlsSlotE) { RET((uint32_t)ARG(0) < HOS_TLS_SLOTS ? cur->tls_slots[(uint32_t)ARG(0)] : 0); }
HLE(_ZN2nn2os11SetTlsValueENS0_7TlsSlotEm) { if ((uint32_t)ARG(0) < HOS_TLS_SLOTS) cur->tls_slots[(uint32_t)ARG(0)] = ARG(1); }

/* ---- ticks ------------------------------------------------------------------------------------------------- */
volatile uint64_t hos_gfx_module;
/* HOS_TICK_LOG=1 (diagnostic): who reads the clock, by caller (LR), every 5 s */
static void tick_log(uint64_t lr) {
    static CRITICAL_SECTION cs; static volatile LONG once; static uint64_t lrs[512]; static uint32_t counts[512]; static int64_t next;
    if (!InterlockedExchange(&once, 1)) InitializeCriticalSection(&cs);
    EnterCriticalSection(&cs);
    for (int i = (int)((lr >> 2) * 2654435761u >> 8) & 511, n = 0; n < 512; n++, i = (i + 1) & 511)
        if (!lrs[i] || lrs[i] == lr) { lrs[i] = lr; counts[i]++; break; }
    const int64_t now = hos_now_ns();
    if (now > next) {
        next = now + 5000000000LL;
        char line[1500]; int n = 0;
        for (int k = 0; k < 40 && n < 1400; k++) {
            int best = -1;
            for (int i = 0; i < 512; i++) if (counts[i] && (best < 0 || counts[i] > counts[best])) best = i;
            if (best < 0) break;
            n += snprintf(line + n, sizeof line - n, " %llx:%u", (unsigned long long)lrs[best], counts[best]);
            counts[best] = 0;
        }
        memset(counts, 0, sizeof counts);
        hos_log("tick readers in 5 s:%s", line);
    }
    LeaveCriticalSection(&cs);
}
HLE(_ZN2nn2os13GetSystemTickEv) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_TICK_LOG") != NULL;
    if (on) tick_log(c->x[30]);
    /* (hookshot) The graphics module: x19 at its frame-end clock read (main+0x346c770 is after the bl), for nn_vi.c's
       real-time step */
    if (c->x[30] == 0x8348c770) hos_gfx_module = c->x[19];
    RET(hos_ticks());
}
HLE(_ZN2nn2os22GetSystemTickFrequencyEv) { RET(HOS_TICK_HZ); }
/* (hookshot) At the counter's own rate, HOS_TICK_HZ (31.25 MHz: 32 ns a tick). These converted at the Switch 1's
   19.2 MHz (ticks = ns * 12 / 625) while GetSystemTick counts 31.25 MHz, so a tick span came out 1.63x too long: OoT's
   present slept 1.63 ms for its 1 ms poll step (0x80590500: SleepThread(ConvertToTimeSpan(frequency / 1000))), and
   any of its timing through these was off by as much. HOS_TICK_CONVERT_192=1: as before */
static int tick_convert_192(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_TICK_CONVERT_192") != NULL;
    return on;
}
HLE(_ZN2nn2os13ConvertToTickENS_8TimeSpanE) {
    int64_t ns = (int64_t)ARG(0);
    if (tick_convert_192()) { RET((ns / 625) * 12 + (ns % 625) * 12 / 625); return; }
    RET(ns / (int64_t)(1000000000ULL / HOS_TICK_HZ));
}
HLE(_ZN2nn2os17ConvertToTimeSpanENS0_4TickE) {
    int64_t t = (int64_t)ARG(0);
    if (tick_convert_192()) { RET((t / 12) * 625 + (t % 12) * 625 / 12); return; }
    RET(t * (int64_t)(1000000000ULL / HOS_TICK_HZ));
}

/* ---- fibers (hookshot: nn::async's FiberTaskCoordinator, on OoT's nn.npln threads) ----------------------------
   A guest fiber is a Win32 fiber with its own guest context: the lifted frames on its host stack keep using that
   context wherever it runs, so a fiber may resume on another thread. Switching in, it takes the running thread's
   identity (TLS registers, host thread object); the thread's own context stays in HosThread.ctx. The fiber function
   returns the FiberType to switch to next (nn::os semantics). */
typedef struct HosFiber {
    Ctx ctx;   /* (first: a context's fiber is found from its address) */
    uint64_t ft, fn, arg, stack, size;
    void *host;
    int started, done;
    struct HosFiber *next;
} HosFiber;
static SRWLOCK fibers_lock = SRWLOCK_INIT;
static HosFiber *fibers;

static HosFiber *fiber_of_ft(uint64_t ft) {
    AcquireSRWLockShared(&fibers_lock);
    HosFiber *f = fibers;
    while (f && f->ft != ft) f = f->next;
    ReleaseSRWLockShared(&fibers_lock);
    return f;
}
static HosFiber *fiber_of_ctx(Ctx *c) {
    AcquireSRWLockShared(&fibers_lock);
    HosFiber *f = fibers;
    while (f && &f->ctx != c) f = f->next;
    ReleaseSRWLockShared(&fibers_lock);
    return f;
}
static void fiber_switch(Ctx *from, HosFiber *to);
static int fiber_stacks(uint64_t (*out)[2], int max) {
    int n = 0;
    AcquireSRWLockShared(&fibers_lock);
    for (HosFiber *f = fibers; f && n < max; f = f->next)
        if (!f->done && f->size) out[n][0] = f->stack, out[n][1] = f->stack + f->size, n++;
    ReleaseSRWLockShared(&fibers_lock);
    return n;
}

static void WINAPI fiber_main(void *p) {
    HosFiber *f = (HosFiber *)p;
    Ctx *c = &f->ctx;
    c->x[0] = f->arg;
    c->x[30] = 0;
    c->x[31] = (f->stack + f->size) & ~15ULL;
    hos_fpcr_start(c);   /* (a new fiber has the default MXCSR and the FPCR of whoever started it) */
    a64_icall(c, f->fn);   /* FiberType* (*)(void*) */
    const uint64_t next = c->x[0];
    f->done = 1;
    HosFiber *to = next ? fiber_of_ft(next) : NULL;   /* (NULL: back to the thread's own context, as nn::os does) */
    if (next && !to) hos_fatal(c, "fiber %#llx returned %#llx: not an initialized fiber", (unsigned long long)f->ft,
                               (unsigned long long)next);
    fiber_switch(c, to);
    hos_fatal(c, "fiber %#llx: switched to after it returned", (unsigned long long)f->ft);
}

/* from: the context calling (the thread's own or a fiber's); to: NULL for the thread's own context */
static void fiber_switch(Ctx *from, HosFiber *to) {
    HosThread *t = cur;
    if (!t->host_fiber) {
        t->host_fiber = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
        if (!t->host_fiber) hos_fatal(from, "ConvertThreadToFiber failed (%lu)", GetLastError());
    }
    Ctx *dst = to ? &to->ctx : &t->ctx;
    if (dst == from) return;
    if (to) {
        if (to->done) hos_fatal(from, "SwitchToFiber(%#llx): that fiber has returned", (unsigned long long)to->ft);
        if (!to->started) {   /* the thread's state it inherits: FPCR, then the identity below */
            to->started = 1;
            to->ctx.fpcr = from->fpcr;
            to->ctx.fpsr = from->fpsr;
        }
    }
    /* the running thread's identity, whoever ran this context last */
    dst->tpidr_el0 = t->ctx.tpidr_el0;
    dst->tpidrro_el0 = t->ctx.tpidrro_el0;
    dst->thread = t->ctx.thread;
    if (from->poll) dst->poll = 1;   /* (a pending virtual-core request follows the thread) */
    t->run_ctx = to ? &to->ctx : NULL;
    SwitchToFiber(to ? to->host : t->host_fiber);
    /* back in `from`, maybe on another thread: take that one's identity (fiber_switch's caller set it already) */
}

/* InitializeFiber(FiberType*, FiberType* (*)(void*), void* arg, void* stack, unsigned long size, int flags) */
HLE(_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi) {
    HosFiber *f = fiber_of_ft(ARG(0));
    if (!f) {
        f = (HosFiber *)calloc(1, sizeof *f);
        f->ft = ARG(0);
        AcquireSRWLockExclusive(&fibers_lock);
        f->next = fibers, fibers = f;
        ReleaseSRWLockExclusive(&fibers_lock);
    } else if (f->host) {
        DeleteFiber(f->host);
    }
    memset(&f->ctx, 0, sizeof f->ctx);
    f->fn = ARG(1), f->arg = ARG(2), f->stack = ARG(3), f->size = ARG(4);
    f->started = f->done = 0;
    f->host = CreateFiberEx(64 << 10, 64 << 20, FIBER_FLAG_FLOAT_SWITCH, fiber_main, f);
    if (!f->host) hos_fatal(c, "CreateFiberEx failed (%lu)", GetLastError());
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 8 || hos_trace)
        hos_log("fiber %#llx: function %#llx arg %#llx stack %#llx+%#llx flags %d", (unsigned long long)f->ft,
                (unsigned long long)f->fn, (unsigned long long)f->arg, (unsigned long long)f->stack,
                (unsigned long long)f->size, (int)ARG(5));
    hos_stack_watch_check("fiber initialised");
}

HLE(_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE) {
    HosFiber *f = fiber_of_ft(ARG(0));
    if (f && f->host && &f->ctx != c) { DeleteFiber(f->host); f->host = NULL; f->done = 1; }
}

HLE(_ZN2nn2os15GetCurrentFiberEv) {
    HosFiber *f = c == &cur->ctx ? NULL : fiber_of_ctx(c);
    RET(f ? f->ft : 0);
}

/* SwitchToFiber(FiberType*): NULL goes back to the thread's own context */
HLE(_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE) {
    HosFiber *to = NULL;
    if (ARG(0) && !(to = fiber_of_ft(ARG(0))))
        hos_fatal(c, "SwitchToFiber(%#llx): not an initialized fiber", (unsigned long long)ARG(0));
    fiber_switch(c, to);
}

/* Every thread's kernel handle (the tag its SDK mutexes hold), for hos_kernel_dump. */
void hos_thread_log_handles(void) {
    AcquireSRWLockShared(&threads_lock);
    /* (lr: the return address of the thread's last call, x0 its first argument: in a wait, which game code waits on
       what; the web has no stack walk) */
    for (int i = 0; i < nthreads; i++)
        hos_log("kernel:   handle %#x = %s: lr %#llx x0 %#llx x19 %#llx x20 %#llx x21 %#llx x22 %#llx",
                threads[i]->kernel_handle, threads[i]->name, (unsigned long long)threads[i]->ctx.x[30],
                (unsigned long long)threads[i]->ctx.x[0], (unsigned long long)threads[i]->ctx.x[19],
                (unsigned long long)threads[i]->ctx.x[20], (unsigned long long)threads[i]->ctx.x[21],
                (unsigned long long)threads[i]->ctx.x[22]);
    ReleaseSRWLockShared(&threads_lock);
}

/* ---- virtual cores (on unless HOS_VCORES=0) -------------------------------------------------------------------
   Horizon runs at most one thread per core, and TOTK keys per-core data (allocators, job queues) by the current core
   number without locks; both MacNativeGames (threads.c) and totk-pc-recomp (runtime/kernel.c, MIT) schedule the game's
   threads on three virtual cores for it. Here a guest thread holds one of hos_cores() cores while it runs guest code
   and gives it up where Horizon would switch threads: in every block (hos_cv_sleep, hos_thread_wait, hos_sleep_ns,
   the NVN waits), at a yield, at exit. A free core goes to the best waiter allowed on it (lower priority value first,
   then the one waiting longest). A waiter better than a holder asks it to give the core up (vc_kick), which it does at
   its next checkpoint (every nn::os call and SVC: hos_vcore_checkpoint), as Horizon would run the better thread at
   once. Guest code with no checkpoint (a spin loop) keeps its core, so a waiter that has waited too long runs anyway
   without one (an "escape", logged with the holders): HOS_VCORE_ESCAPE_US for a better waiter, HOS_VCORE_ESCAPE_EQ_US
   otherwise (both 2000000: 2 s). An escape runs a thread with no core while the holder still runs on it, so two threads
   share per-core state (#1929); it is kept only as a deadlock breaker. 250 ms was the default before: on the 25-minute
   route it escaped 6-8 times a run, at waits that ended by themselves within 1.2 s (0 escapes at 2 s, frame times the
   same or better). A thread that waits only because better threads keep winning its core (they take it in turns at every
   block, or one of them runs on) is starved, not deadlocked, and an escape runs it beside the holder for nothing: once
   it has waited HOS_VCORE_STARVE_US (1000000: 1 s; 0: never) it goes before every other waiter at the next release of a
   core it may use, and asks the worst holder of those cores to give the core up, whatever its priority. It runs a turn,
   the holders ask for the core back as for any worse thread, and a wait that long ends in a grant, not an escape (#262;
   the 5 s line counts these grants). Every 5 s the log has a "vcores:" line. GetCurrentCoreNumber answers the
   core a thread holds. */
#if !defined(__EMSCRIPTEN__)
static SRWLOCK vc_lock = SRWLOCK_INIT;
static HosThread *vc_owner[16];
static HosThread *vc_queue[1024];
static int vc_nq;
static struct { int64_t takes, waits, wait_ns, max_ns, escapes, kicks, yields, boosts, since; } vc_st;

int hos_vcores_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_VCORES");
        on = e ? atoi(e) != 0 : 1;   /* (mkw-recomp: on unless HOS_VCORES=0; the game's job queues need it) */
    }
    return on;
}
static int vc_cores(void) { return hos_cores() > 16 ? 16 : hos_cores(); }
static unsigned vc_allowed(HosThread *t) {
    const unsigned all = (1u << vc_cores()) - 1;
    unsigned m = (unsigned)(t->core_mask & all);
    if (!m) m = 1u << hos_thread_core(t);
    return m;
}
/* a runs before b: a starved waiter first (the one waiting longest first among them), then by priority */
static int vc_better(HosThread *a, HosThread *b) {
    if (a->vc_starved != b->vc_starved) return a->vc_starved;
    if (!a->vc_starved && a->priority != b->priority) return a->priority < b->priority;
    return a->vc_since < b->vc_since;
}
/* (relink, pixl27, 12/11; HOS_BG_CAP) Background threads and the host's cores. On the console a thread on an idle core costs the
   others nothing. Here the virtual cores run on the host's physical cores, and a 6-core machine has five for the game's threads
   once one is kept for the replay (hos_reserved_cpus): a background thread that runs while the frame's threads are busy takes its
   share of a physical core from one of them (the sibling logical processor). ReLink measured it at the Lost Woods' heavy spot,
   Link standing: OptimizeChangeBanc and ParallelDecompThread both kept waiting for a core by chance 56.7 fps, one of them
   54.3-55.2, neither 52.3-52.7.
   So a background thread (priority value over 18: ParallelDecompThread 19 ... OptimizeChangeBanc 27; the frame's threads are 16
   and 17) takes a free virtual core only while fewer than `cap` are held, and gives its core up when a frame thread takes one past
   the cap. HOS_BG_CAP=auto: the physical cores the game's threads have (the host's, less the one kept for the replay); =<n>: that
   many; unset or 0: no limit, as before; no limit either when it is at least the number of virtual cores (a host with 8 cores or
   more). It waits at most HOS_BG_WAIT_US (8000) for that, then takes any free core and is left alone for HOS_BG_RUN_US (2000):
   slowed down while the frame's threads need the cores, never starved. (Beside HOS_BG_THROTTLE, which limits OptimizeChangeBanc's
   own run time whatever the cores hold, and HOS_OCB_HOLD_MS, which cuts the preloads it is given: three different cuts.) */
static int64_t vc_bg_wait_ns = 8000000, vc_bg_run_ns = 2000000;
static int vc_bg_cap(void) {
    static int cap = -1;
    if (cap < 0) {
        const char *e = getenv("HOS_BG_CAP"), *w = getenv("HOS_BG_WAIT_US"), *r = getenv("HOS_BG_RUN_US");
        int n = 0;
        /* (auto by default since 2026-11-22: on the PC 3050's 6 cores, 8 runs a side in the Lost Woods, Kokiri and Kakariko, it
           cut the steady frames over 25 ms by 8-30% with fps unchanged; a no-op on hosts with 8 cores or more) */
        if (!e) e = "auto";
        if (strcmp(e, "auto")) {
            n = atoi(e);
        } else {
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION info[256];
            DWORD len = sizeof info;
            if (GetLogicalProcessorInformation(info, &len))
                for (DWORD i = 0; i < len / sizeof info[0]; i++) n += info[i].Relationship == RelationProcessorCore;
            if (hos_reserved_cpus()) n--;
        }
        if (w) vc_bg_wait_ns = atoll(w) * 1000;
        if (r) vc_bg_run_ns = atoll(r) * 1000;
        cap = n >= 2 && n < vc_cores() ? n : 0;
        if (cap)
            hos_log("vcores: a background thread (priority over 18) takes a core only while fewer than %d are held, waiting "
                    "%lld us at most (HOS_BG_CAP=0: no limit)", cap, (long long)(vc_bg_wait_ns / 1000));
        else
            hos_log("vcores: HOS_BG_CAP=%s: no limit (%d physical cores for the game, %d virtual)", e, n, vc_cores());
    }
    return cap;
}
static int vc_held_n(void) {
    int n = 0;
    for (int k = 0; k < vc_cores(); k++) n += vc_owner[k] != NULL;
    return n;
}
/* t may not take a free core now: a background thread, the cap reached, its wait not over; holding vc_lock */
static int vc_capped(const HosThread *t) {
    const int cap = vc_bg_cap();
    return cap && t->priority > 18 && vc_held_n() >= cap && hos_now_ns() < t->vc_cap_until;
}
/* a free core t may run on (its last one, its ideal one, then the lowest), or -1; holding vc_lock */
static int vc_free_for(HosThread *t) {
    const unsigned m = vc_allowed(t);
    if (vc_capped(t)) return -1;
    if (t->vc_last > 0 && (m >> (t->vc_last - 1) & 1) && !vc_owner[t->vc_last - 1]) return t->vc_last - 1;
    const int ideal = hos_thread_core(t);
    if ((m >> ideal & 1) && !vc_owner[ideal]) return ideal;
    for (int c = 0; c < vc_cores(); c++)
        if ((m >> c & 1) && !vc_owner[c]) return c;
    return -1;
}
static void vc_take(HosThread *t, int c) {
    vc_owner[c] = t;
    t->vc_held = c + 1;
    t->vc_last = c + 1;
    t->vc_kick = 0;
    t->vc_took = hos_now_ns();
    t->vc_starved = 0;
    /* (relink, vc_bg_cap) a frame thread took a core past the cap: the worst background holder not left alone gives its own up at
       its next checkpoint (vc_kick 3: vc_yield lets it go even with nobody waiting for that core) */
    const int cap = vc_bg_cap();
    if (cap && t->priority <= 18 && vc_held_n() > cap) {
        HosThread *worst = NULL;
        int64_t now = 0;
        for (int k = 0; k < vc_cores(); k++) {
            HosThread *h = vc_owner[k];
            if (h && h->priority > 18 && !h->vc_kick && (!worst || h->priority > worst->priority)) {
                if (!now) now = hos_now_ns();
                if (now >= h->vc_free_until) worst = h;
            }
        }
        if (worst) {
            worst->vc_kick = 3;
            Ctx *rc = worst->run_ctx;
            __atomic_store_n(rc ? &rc->poll : &worst->ctx.poll, 1, __ATOMIC_RELAXED);
            vc_st.kicks++;
        }
    }
}
static void vc_dequeue(HosThread *t) {
    for (int i = 0; i < vc_nq; i++)
        if (vc_queue[i] == t) {
            const int last = vc_nq - 1;
            vc_queue[i] = vc_queue[last];
            __atomic_store_n(&vc_nq, last, __ATOMIC_RELEASE);
            break;
        }
    t->vc_queued = 0;
}
/* core c is free: to the best waiter allowed on it; holding vc_lock */
static void vc_grant(int c) {
    HosThread *best = NULL;
    for (int i = 0; i < vc_nq; i++)
        if ((vc_allowed(vc_queue[i]) >> c & 1) && (!best || vc_better(vc_queue[i], best)) && !vc_capped(vc_queue[i]))
            best = vc_queue[i];
    if (!best) return;
    vc_st.boosts += best->vc_starved;
    vc_dequeue(best);
    vc_take(best, c);
    WakeConditionVariable(&best->vc_cv);
}
static void vc_thread_log(double secs);
static void vc_stats_locked(int64_t now) {
    if (!vc_st.since) vc_st.since = now;
    if (now - vc_st.since < 5000000000LL) return;
    hos_log("vcores: %lld takes, %lld waits (mean %.0f us, longest %.1f ms), %lld kicks, %lld yields, %lld starved grants, %lld escapes in %.0f s",
            (long long)vc_st.takes, (long long)vc_st.waits, vc_st.waits ? vc_st.wait_ns / 1e3 / vc_st.waits : 0.0,
            vc_st.max_ns / 1e6, (long long)vc_st.kicks, (long long)vc_st.yields, (long long)vc_st.boosts,
            (long long)vc_st.escapes, (now - vc_st.since) / 1e9);
    vc_thread_log((now - vc_st.since) / 1e9);
    memset(&vc_st, 0, sizeof vc_st);
    vc_st.since = now;
}
/* HOS_VCORE_LOG=1 (diagnostic): with the "vcores:" line, each thread that waited for a core: its waits, the time in
   them, its priority and core mask (which threads the six cores hold back, and from whom) */
static struct { HosThread *t; int64_t n, ns; } vc_th[64];
static void vc_thread_note(HosThread *t, int64_t waited) {   /* holding vc_lock */
    static int on = -1;
    if (on < 0) on = getenv("HOS_VCORE_LOG") != NULL;
    if (!on) return;
    int i = 0;
    while (i < 64 && vc_th[i].t && vc_th[i].t != t) i++;
    if (i == 64) return;
    vc_th[i].t = t;
    vc_th[i].n++;
    vc_th[i].ns += waited;
}
static void vc_thread_log(double secs) {   /* holding vc_lock */
    for (int k = 0; k < 64 && vc_th[k].t; k++) {
        int best = k;
        for (int j = k + 1; j < 64 && vc_th[j].t; j++)
            if (vc_th[j].ns > vc_th[best].ns) best = j;
        const __typeof__(vc_th[0]) tmp = vc_th[k];
        vc_th[k] = vc_th[best];
        vc_th[best] = tmp;
        if (k < 16)
            hos_log("vcores: %s (priority %d, mask %#llx, ideal %d): %lld waits, %.2f ms a second", vc_th[k].t->name,
                    vc_th[k].t->priority, (unsigned long long)vc_th[k].t->core_mask, vc_th[k].t->ideal_core,
                    (long long)vc_th[k].n, vc_th[k].ns / 1e6 / secs);
    }
    memset(vc_th, 0, sizeof vc_th);
}
static int64_t vc_env_ns(const char *name, int64_t us) {
    const char *e = getenv(name);
    return (e ? atoll(e) : us) * 1000;
}
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
/* (Linux) vc_where without stopping the thread (no SuspendThread here, and a signal would cut its wait short): the kernel
   says what it is blocked in, /proc/self/task/<tid>/syscall ("<number> <6 args> <sp> <pc>", "running" when it is not in
   one) and stat's state, and its stack from that sp is read with process_vm_readv (a word past the stack's end fails, it
   does not fault) for return addresses: a word inside an object's code whose bytes before it are a call. The first ones
   are the host functions it waits in, written <module>+<offset from its load base> as the crash and prof lines are
   (hookshot.map / hookshot_vk.so.map name them; nx2/samap.py). A stale word that looks like a return address can be
   among them: the leaf frames come first and are the ones to trust. */
typedef struct { uintptr_t lo, hi, base; char name[40]; } VcCode;
static VcCode vc_code[48];
static int vc_ncode;
static pthread_once_t vc_code_once = PTHREAD_ONCE_INIT;
static int vc_code_cb(struct dl_phdr_info *info, size_t size, void *p) {
    (void)size, (void)p;
    const char *n = info->dlpi_name && info->dlpi_name[0] ? info->dlpi_name : program_invocation_short_name;
    const char *b = strrchr(n, '/');
    uintptr_t base = UINTPTR_MAX;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_LOAD && info->dlpi_addr + info->dlpi_phdr[i].p_vaddr < base)
            base = info->dlpi_addr + (info->dlpi_phdr[i].p_vaddr & ~(uintptr_t)0xfff);
    for (int i = 0; i < info->dlpi_phnum && vc_ncode < 48; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X) || !(ph->p_flags & PF_R)) continue;
        VcCode *c = &vc_code[vc_ncode++];
        c->lo = info->dlpi_addr + ph->p_vaddr, c->hi = c->lo + ph->p_memsz, c->base = base;
        snprintf(c->name, sizeof c->name, "%s", b ? b + 1 : n);
    }
    return 0;
}
static void vc_code_init(void) { dl_iterate_phdr(vc_code_cb, NULL); }
static const VcCode *vc_code_of(uintptr_t a) {
    for (int i = 0; i < vc_ncode; i++)
        if (a - vc_code[i].lo < vc_code[i].hi - vc_code[i].lo) return &vc_code[i];
    return NULL;
}
/* the bytes before a are an x86-64 call: e8 rel32, or ff /2 (register, [reg], [reg+disp8/32], [rip+disp32], with a SIB) */
static int vc_after_call(uintptr_t a, const VcCode *c) {
    if (a - c->lo < 8) return 0;
    const uint8_t *p = (const uint8_t *)a;
    if (p[-5] == 0xe8) return 1;
    for (int len = 2; len <= 7; len++) {
        if (p[-len] != 0xff) continue;
        const uint8_t m = p[-len + 1];
        if ((m >> 3 & 7) != 2) continue;
        const int mod = m >> 6, rm = m & 7, sib = mod != 3 && rm == 4;
        const int disp = mod == 1 ? 1 : mod == 2 ? 4 : mod == 0 && rm == 5 ? 4 : 0;
        if (2 + sib + disp == len) return 1;
    }
    return 0;
}
static int vc_read_file(const char *path, char *buf, size_t cap) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    const ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return n > 0 ? (int)n : 0;
}
static void vc_where_linux(int tid, char *out, size_t cap) {
    if (tid <= 0 || cap < 64) return;
    pthread_once(&vc_code_once, vc_code_init);
    char path[64], st[512], sc[256];
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    if (!vc_read_file(path, st, sizeof st)) return;
    const char *rp = strrchr(st, ')');
    char state = '?';
    long long nice = 0;
    if (rp) sscanf(rp + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %lld", &state, &nice);
    char how[24] = "";   /* (a lowered thread: OptimizeChangeBanc's nice 19 waits behind every other runnable one) */
    if (nice) snprintf(how, sizeof how, ", nice %lld", nice);
    snprintf(path, sizeof path, "/proc/self/task/%d/syscall", tid);
    vc_read_file(path, sc, sizeof sc);
    long long nr = -2;
    unsigned long long a[6] = {0}, sp = 0, pc = 0;
    const int got = sscanf(sc, "%lld %llx %llx %llx %llx %llx %llx %llx %llx", &nr, &a[0], &a[1], &a[2], &a[3], &a[4], &a[5],
                           &sp, &pc);
    size_t len = 0;
    if (got == 9)
        len = (size_t)snprintf(out, cap, " at [%c%s, syscall %lld (%#llx, %#llx, %#llx)]", state, how, nr, a[0], a[1], a[2]);
    else if (got == 3)   /* ("-1 <sp> <pc>": blocked, not in a syscall) */
        sp = a[0], pc = a[1], len = (size_t)snprintf(out, cap, " at [%c%s, no syscall]", state, how);
    else {
        snprintf(out, cap, " at [%c%s, %s]", state, how, strncmp(sc, "running", 7) ? "?" : "running");
        return;
    }
    const VcCode *pcc = vc_code_of((uintptr_t)pc);
    if (pcc && len < cap)
        len += (size_t)snprintf(out + len, cap - len, " %s+%#llx", pcc->name, (unsigned long long)(pc - pcc->base));
    /* the stack from sp, up to 32 KB or 8 return addresses */
    uint64_t words[512];
    int found = 0;
    for (uintptr_t at = (uintptr_t)sp & ~(uintptr_t)7, end = at + 32768; at < end && found < 8 && len < cap - 48;) {
        const size_t n = (end - at < sizeof words) ? end - at : sizeof words;
        struct iovec l = {words, n}, r = {(void *)at, n};
        const ssize_t g = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
        if (g <= 0) break;
        for (size_t i = 0; i < (size_t)g / 8 && found < 8 && len < cap - 48; i++) {
            const VcCode *c = vc_code_of((uintptr_t)words[i]);
            if (!c || !vc_after_call((uintptr_t)words[i], c)) continue;
            len += (size_t)snprintf(out + len, cap - len, " < %s+%#llx", c->name, (unsigned long long)(words[i] - c->base));
            found++;
        }
        at += (size_t)g;
        if ((size_t)g < n) break;
    }
}
/* HOS_VCORE_WHERE=all (diagnostic): at each of the first 12 escapes, where every thread of the process is, a line each:
   the one a holder waits for (a lock's owner, the thread that would signal it) holds no core and is not in the escape line */
static void vc_where_all(void) {
    static int on = -1, left = 12;
    if (on < 0) on = getenv("HOS_VCORE_WHERE") && !strcmp(getenv("HOS_VCORE_WHERE"), "all");
    if (!on || left <= 0) return;
    left--;
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        const int tid = atoi(e->d_name);
        if (tid <= 0) continue;
        char path[64], comm[32] = "", at[400] = "";
        snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
        vc_read_file(path, comm, sizeof comm);
        comm[strcspn(comm, "\n")] = 0;
        vc_where_linux(tid, at, sizeof at);
        hos_log("vcores:   task %d %s%s", tid, comm, at);
    }
    closedir(d);
}
#endif
/* Where a core's holder is now, for the escape line: " at <module>+<offset>" of its host thread's instruction pointer
   (HeyListen.exe's link map names the lifted function, f_<guest address>, or the host function around it), sampled with
   the thread stopped for the one GetThreadContext call. Nothing is called while it is stopped: a lock it holds (the heap's,
   the loader's) cannot be waited for here. (Linux: vc_where_linux, once vc_lock is let go: vc_acquire) */
#ifndef __linux__
static void vc_where(HosThread *h, char *out, size_t cap) {
    out[0] = 0;
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
    if (!h->handle || SuspendThread(h->handle) == (DWORD)-1) return;
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL;
    const BOOL got = GetThreadContext(h->handle, &ctx);
    ResumeThread(h->handle);
    if (!got) return;
    HMODULE mod = NULL;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)ctx.Rip, &mod))
        GetModuleFileNameA(mod, path, sizeof path);
    const char *base = strrchr(path, '\\');
    snprintf(out, cap, " at %s+%#llx", base ? base + 1 : path, (unsigned long long)(ctx.Rip - (uintptr_t)mod));
#else
    (void)h, (void)cap;
#endif
}
#endif
static void vc_acquire(HosThread *t) {
    static int64_t esc_better = -1, esc_eq, slice, starve;
    if (esc_better < 0) {
        esc_eq = vc_env_ns("HOS_VCORE_ESCAPE_EQ_US", 2000000);
        esc_better = vc_env_ns("HOS_VCORE_ESCAPE_US", 2000000);
        slice = vc_env_ns("HOS_VCORE_SLICE_US", 2000);
        starve = vc_env_ns("HOS_VCORE_STARVE_US", 1000000);
    }
#ifdef __linux__
    static _Thread_local int my_tid;
    if (!my_tid) my_tid = (int)syscall(SYS_gettid);
    t->vc_tid = my_tid;
#endif
    AcquireSRWLockExclusive(&vc_lock);
    vc_st.takes++;
    if (vc_bg_cap() && t->priority > 18) {   /* (vc_bg_cap: how long it waits for the cores held to be few enough) */
        const int64_t now = hos_now_ns();
        t->vc_cap_until = now < t->vc_free_until ? 0 : now + vc_bg_wait_ns;
    }
    int c = vc_free_for(t);
    if (c >= 0) {
        vc_take(t, c);
        ReleaseSRWLockExclusive(&vc_lock);
        return;
    }
    /* (TICK-058) the record says whom it waits behind: a = its allowed cores | its priority << 8 | the holder's << 16,
       b = the holder of its first allowed core (tools/bench/critpath.py names it) */
    if (__builtin_expect(hos_jt_on, 0)) {
        const unsigned am = vc_allowed(t);
        HosThread *h = am ? vc_owner[__builtin_ctz(am)] : NULL;
        HOS_JT(JT_VC_WAIT_B, am | (uint64_t)(t->priority & 0xff) << 8 | (uint64_t)(h ? h->priority & 0xff : 0xff) << 16,
               (uintptr_t)h);
    }
    const int64_t t0 = hos_now_ns();
#ifdef __linux__
    struct { int core, tid; char name[48]; } wheres[16];   /* (an escape's long holders, for the lines after it) */
    int nwhere = 0, where_all = 0;
#endif
    t->vc_since = t0;
    t->vc_queued = 1;
    if (vc_nq < 1024) {
        vc_queue[vc_nq] = t;
        __atomic_store_n(&vc_nq, vc_nq + 1, __ATOMIC_RELEASE);
    }
    vc_st.waits++;
    for (;;) {
        /* the worst holder worse than t on a core t may use gives it up at its next checkpoint; after
           HOS_VCORE_SLICE_US (2000) of waiting, a holder as good as t does too (a time slice: Horizon would leave
           it running, but its threads never run two at once on one core, which the game's per-core data needs); once
           t is starved (HOS_VCORE_STARVE_US), the worst holder there is, whatever its priority. The holder sees the
           request at its next nn::os call or SVC, or at a loop header (the interrupt polls) */
        const unsigned m = vc_allowed(t);
        HosThread *worst = NULL;
        for (int k = 0; k < vc_cores(); k++) {
            HosThread *h = vc_owner[k];
            if ((m >> k & 1) && h && h->priority > t->priority && (!worst || h->priority > worst->priority)) worst = h;
        }
        if (!worst && hos_now_ns() - t0 > slice)
            for (int k = 0; k < vc_cores() && !worst; k++)
                if ((m >> k & 1) && vc_owner[k] && vc_owner[k]->priority == t->priority) worst = vc_owner[k];
        if (!worst && t->vc_starved)
            for (int k = 0; k < vc_cores(); k++) {
                HosThread *h = vc_owner[k];
                if ((m >> k & 1) && h && (!worst || h->priority > worst->priority)) worst = h;
            }
        if (worst && !worst->vc_kick) {
            worst->vc_kick = worst->priority > t->priority ? 1 : 2;
            Ctx *rc = worst->run_ctx;   /* (a fiber's context while it runs one) */
            __atomic_store_n(rc ? &rc->poll : &worst->ctx.poll, 1, __ATOMIC_RELAXED);
            vc_st.kicks++;
        }
        SleepConditionVariableSRW(&t->vc_cv, &vc_lock, 1, 0);
        if (t->vc_held) break;   /* granted by a release */
        if ((c = vc_free_for(t)) >= 0) {
            vc_dequeue(t);
            vc_take(t, c);
            break;
        }
        const int64_t waited = hos_now_ns() - t0;
        if (starve > 0 && waited > starve) t->vc_starved = 1;
        if (waited > (worst ? esc_better : esc_eq)) {
            vc_dequeue(t);
            t->vc_starved = 0;
            t->vc_escaped = 1;
            vc_st.escapes++;
            static int logged;
            if (logged < 400) {   /* (40 were all spent in a zone's load: the escapes of steady play went unlogged) */
                logged++;
                /* (each holder with how long it has held its core: a holder that took it after this wait began handed
                   it on in between; one that has held it all along ran that long without an nn::os call, an SVC or a
                   loop poll, or sat blocked in host code with its core: where it is then, vc_where) */
                char who[480] = "";
                int len = 0;
                const int64_t now = hos_now_ns();
#ifdef __linux__
                /* (Linux: where a holder waits is a longer story, the kernel's word on its wait and a few host frames: a
                   line of its own after this one, "vcores: core <k> holder <name> at ...", read once vc_lock is let go:
                   the /proc reads take a while, and every thread that takes or gives a core waits for vc_lock) */
                nwhere = 0;
#endif
                for (int k = 0; k < vc_cores() && len < 360; k++)
                    if (m >> k & 1) {
                        HosThread *h = vc_owner[k];
                        char at[96] = "";
#ifdef __linux__
                        if (h && now - h->vc_took > esc_eq / 2 && nwhere < 16) {
                            wheres[nwhere].core = k, wheres[nwhere].tid = h->vc_tid;
                            snprintf(wheres[nwhere].name, sizeof wheres[0].name, "%s", h->name);
                            nwhere++;
                        }
#else
                        if (h && now - h->vc_took > esc_eq / 2) vc_where(h, at, sizeof at);
#endif
                        len += snprintf(who + len, sizeof who - len, " core %d: %s (%d)%s, held %.0f ms%s;", k,
                                        h ? h->name : "-", h ? h->priority : 0, h && h->vc_kick ? " asked" : "",
                                        h ? (now - h->vc_took) / 1e6 : 0.0, at);
                    }
                hos_log("vcores: %s (priority %d) ran without a core after %.1f ms:%s", t->name, t->priority, waited / 1e6, who);
#ifdef __linux__
                where_all = 1;
#endif
            }
            break;
        }
    }
    const int64_t waited = hos_now_ns() - t0;
    if (t->vc_cap_until && t0 + waited >= t->vc_cap_until) t->vc_free_until = t0 + waited + vc_bg_run_ns;   /* (vc_bg_cap) */
    vc_st.wait_ns += waited;
    if (waited > vc_st.max_ns) vc_st.max_ns = waited;
    vc_thread_note(t, waited);
    t->cc_vcw++, t->cc_vcw_ns += waited;
    hos_wn_add(HOS_WN_VCORE, waited);
    vc_stats_locked(hos_now_ns());
    ReleaseSRWLockExclusive(&vc_lock);
#ifdef __linux__
    for (int k = 0; k < nwhere; k++) {
        char at[400] = "";
        vc_where_linux(wheres[k].tid, at, sizeof at);
        hos_log("vcores: core %d holder %s%s", wheres[k].core, wheres[k].name, at);
    }
    if (where_all) vc_where_all();
#endif
    HOS_JT(JT_VC_WAIT_E, 0, 0);
}
static void vc_release_locked(HosThread *t) {   /* (holding vc_lock) */
    const int c = t->vc_held - 1;
    vc_owner[c] = NULL;
    t->vc_held = 0;
    t->vc_kick = 0;
    vc_grant(c);
    /* (relink, vc_bg_cap) fewer cores held: a background thread kept waiting by the cap may take a free core of its own mask now,
       not only this one */
    if (vc_nq && vc_bg_cap())
        for (int k = 0; k < vc_cores(); k++)
            if (!vc_owner[k]) vc_grant(k);
}
static void vc_release(HosThread *t) {
    if (!t->vc_held) return;
    AcquireSRWLockExclusive(&vc_lock);
    vc_release_locked(t);
    ReleaseSRWLockExclusive(&vc_lock);
}
/* (longshot 7daafa7a, #1553) HOS_VC_YIELD_FAST=0: a yield always takes vc_lock, twice when it gives the core up, as before.
   By default a thread that holds a core with nobody queued and no kick pending returns without the lock (a waiter that
   comes later asks for a checkpoint itself, vc_acquire; a kick left over goes through the lock below, which clears it
   without losing a newer one), and a yield that gives the core up releases it in the same hold that found the waiter */
static int vc_yield_fast(void) {
    static int v = -1;
    int on = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (on < 0) {
        const char *e = getenv("HOS_VC_YIELD_FAST");
        __atomic_store_n(&v, on = !(e && !strcmp(e, "0")), __ATOMIC_RELAXED);
    }
    return on;
}
/* gives the core to a waiter allowed on it that is better than t (strict) or as good (a yield), or starved */
static void vc_yield(HosThread *t, int strict) {
    if (!t->vc_held) return;
    const int fast = vc_yield_fast();
    if (fast && !__atomic_load_n(&vc_nq, __ATOMIC_ACQUIRE) && !__atomic_load_n(&t->vc_kick, __ATOMIC_RELAXED)) return;
    AcquireSRWLockExclusive(&vc_lock);
    const int c = t->vc_held - 1;
    int any = 0;
    for (int i = 0; i < vc_nq && !any; i++) {
        HosThread *w = vc_queue[i];
        any = (vc_allowed(w) >> c & 1) && (w->vc_starved || (strict ? w->priority < t->priority : w->priority <= t->priority));
    }
    /* (relink, vc_bg_cap) asked by vc_take: a background thread while too many cores are held */
    if (!any && t->vc_kick == 3 && vc_held_n() > vc_bg_cap() && hos_now_ns() >= t->vc_free_until) any = 1;
    t->vc_kick = 0;
    if (any) {
        vc_st.yields++;
        if (fast) vc_release_locked(t);
    }
    ReleaseSRWLockExclusive(&vc_lock);
    if (!any) return;
    if (!fast) vc_release(t);
    vc_acquire(t);
}
/* 1 when the caller is to take a core again after its block (hos_vcore_back): it gave its core up, or it has run without
   one since an escape. An escape lasts until the thread's next block, as every other thread waits for a core after one;
   it took none again before, so an escaped thread ran with no core, and the core number of a core another thread held,
   for the rest of its life (issue 1929) */
int hos_vcore_away(void) {
    HosThread *t = cur;
    if (!hos_vcores_on() || !t) return 0;
    if (!t->vc_held) {
        const int escaped = t->vc_escaped;   /* (only the outermost block of nested ones takes the core again) */
        t->vc_escaped = 0;
        return escaped;
    }
    vc_release(t);
    return 1;
}
void hos_vcore_back(void) {
    HosThread *t = cur;
    if (!hos_vcores_on() || !t) return;
    /* after it the thread holds a core or has escaped again (vc_acquire sets the flag again): the escape the flag stood
       for has ended, also at a back without its away (a thread's start). A flag left up while a core is held would make
       a later inner block's away answer 1 and take a core in the middle of the outer block */
    t->vc_escaped = 0;
    if (!t->vc_held) vc_acquire(t);
}
/* Lifted code calls this from its interrupt polls with the loop's guest registers still in host registers (a64_poll_cur,
   mkw_glue.c: the poll hands over no context, so the compiler need not spill them). It, and everything it calls, must never
   read or write the thread's guest context (Ctx) or run guest code: what it would see there may be older than the loop. A
   stall dump of a thread spinning in a polled loop shows such older registers for the same reason. */
/* (HeyListen, sprint 5) HOS_BG_THROTTLE=<run us>:<sleep us> (default 300:3000, =0: off): OoT's OptimizeChangeBanc (guest
   priority 27, the lowest: on the console it gets only the time nothing else wants) runs without end here, 35-44% of a logical
   processor at the Market, at the host's lowest priority, which keeps it off no SMT sibling: the executor, module worker or
   replay thread on the other half of its core runs up to 1.7x slower while it does (the replay's measurement, hos_reserved_cpus).
   After <run> of running it gives its virtual core up and sleeps <sleep>, at a checkpoint (an nn::os call or SVC, where Horizon
   could switch it out too): ~9% of a processor instead. */
static void bg_throttle(HosThread *t) {
    static int64_t run_ns = -1, sleep_ms;
    if (run_ns < 0) {
        const char *e = getenv("HOS_BG_THROTTLE");
        long long r = 300, s = 3000;
        if (e && sscanf(e, "%lld:%lld", &r, &s) < 1) r = 300;
        sleep_ms = s >= 1000 ? s / 1000 : 1;
        if (r > 0) hos_log("threads: OptimizeChangeBanc runs %lld us, then sleeps %lld ms (HOS_BG_THROTTLE)", r, (long long)sleep_ms);
        run_ns = r > 0 ? r * 1000 : 0;
    }
    if (!t->bg_kind) t->bg_kind = strstr(t->name, "OptimizeChange") ? 1 : 2;
    if (t->bg_kind != 1 || !run_ns) return;
    const int64_t now = hos_now_ns();
    if (!t->bg_since) t->bg_since = now;
    if (now - t->bg_since < run_ns) return;
    const int away = hos_vcore_away();
    Sleep((DWORD)sleep_ms);
    if (away) hos_vcore_back();
    t->bg_since = hos_now_ns();
}
void hos_vcore_checkpoint(void) {
    HosThread *t = cur;
    if (t && t->bg_kind != 2) bg_throttle(t);
    if (t && t->vc_kick) vc_yield(t, t->vc_kick == 1);
}
void hos_vcore_yield(void) {
    HosThread *t = cur;
    if (hos_vcores_on() && t) vc_yield(t, 0);
}
/* SleepConditionVariableSRW for guest threads: the core given up for the wait; after it the lock is let go while a
   core is taken again (waiting for a core while holding it could stall the thread that will wake the next waiter),
   so callers see a spurious wake-up and look at their condition again, as they do anyway */
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    const int away = hos_vcore_away();
    const int64_t w0 = hos_now_ns();
    const BOOL r = SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
    hos_wn_add(HOS_WN_LOCK, hos_now_ns() - w0);
    if (away) {
        ReleaseSRWLockExclusive((PSRWLOCK)lk);
        hos_vcore_back();
        AcquireSRWLockExclusive((PSRWLOCK)lk);
    }
    return r;
}
#else
int hos_vcores_on(void) { return 0; }
int hos_vcore_away(void) { return 0; }
void hos_vcore_back(void) {}
void hos_vcore_checkpoint(void) {}
void hos_vcore_yield(void) {}
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
}
#endif
