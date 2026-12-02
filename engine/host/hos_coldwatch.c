// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen, REFONTE step M3, 1 Dec 2026) HOS_COLD_WATCH=1 (off by default): the static pools' write marks are not read
   while the processor guarantees nothing was written there.

   The renderer reads the write marks of the ranges the GPU can reach at every submit (host/rx_backend.c collect_in): about
   5 GB of pools in the Market, 1.2 M mark bytes, for the pages written since the last submit. Nearly all the writes land in
   the per-frame pools (flags 0x022, about 100 MB); the static pools (0x024: decoded textures and geometry, 3.35 GB; 0x064:
   shader code, 316 MB) took under 1 MB of writes in 35 s of play (docs/native-engine/memory-boundary.md section 7).

   Here a region (256 pages, 1 MB, the block collect_in looks at in one go) that lies wholly in a static pool and whose
   marks stayed clear for kQuiet passes of the cooler thread is made read-only, and its byte in a64_cold says so: collect_in
   skips a cold region's block without reading its marks. The first write into it faults; the handler clears the byte,
   gives the region its write access back and lets the store run again: the store's mark is then read like any other.
   The kernel does not come through the handler (a ReadFile into a read-only page fails): hos_commit and the back end's
   imports open their range first (hos_cold_release, called from hos_pool_trap_release's place).

   What is not exact, and what bounds it: a lifted store writes and then marks (the marks of a function are grouped), so a
   write made just before a region was closed can set its mark after the cooler's last look; and code that changes a page's
   protection without telling this file leaves a page writable inside a cold region. Every kSweep-th collection therefore
   reads every block as before (hos_cold_sweep_now), which finds any such mark within a few frames.
   Windows only. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* (a byte a region of 256 pages: 0 warm, 1 being closed, 2 cold: read-only, its marks not read) */
uint8_t *a64_cold;
int hos_cold_on;

#if defined(_WIN32) && !defined(__EMSCRIPTEN__) && defined(A64_WRITE_TRACK)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern uint8_t a64_dirty[];
int hos_pools_with_flags(const uint32_t *flags, int nflags, int64_t made_before_ns, uint64_t (*out)[2], int cap);

enum { kRegionPages = 256, kQuiet = 8, kPassMs = 250, kSweep = 64 };
#define COLD_REGIONS (A64_DIRTY_PAGES / kRegionPages)
static uint8_t *quiet;   /* (passes of the cooler a region's marks stayed clear, up to kQuiet) */
static volatile LONG64 st_closed, st_opened, st_opened_kernel, st_refused, st_late;
static volatile LONG cold_now;

static void region_open(uint64_t r, int kernel) {
    /* (the byte first: from here on the region's marks are read again; then the access, and the store runs) */
    const uint8_t was = __atomic_exchange_n(&a64_cold[r], 0, __ATOMIC_ACQ_REL);
    if (!was) return;
    DWORD old;
    VirtualProtect(GP((r * kRegionPages) << 12), (SIZE_T)kRegionPages << 12, PAGE_READWRITE, &old);
    quiet[r] = 0;
    if (was == 2) InterlockedDecrement(&cold_now);
    InterlockedIncrement64(kernel ? &st_opened_kernel : &st_opened);
}

static LONG CALLBACK cold_handler(EXCEPTION_POINTERS *info) {
    EXCEPTION_RECORD *rec = info->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2 || rec->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;   /* (writes only: a cold region reads as before) */
    const uint8_t *p = (const uint8_t *)rec->ExceptionInformation[1];
    if (p < A64_MEM || p >= A64_MEM + HOS_GUEST_SPACE) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t r = ((uint64_t)(p - A64_MEM) >> 12) / kRegionPages;
    if (r >= COLD_REGIONS) return EXCEPTION_CONTINUE_SEARCH;
    if (__atomic_load_n(&a64_cold[r], __ATOMIC_ACQUIRE)) {
        region_open(r, 0);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    /* (another thread opened it between this store's fault and here: writable by now, the store runs again; a page that is
       still read-only is not ours) */
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

/* [addr, addr + size) is about to be written by the kernel or the driver, or its protection changed by someone else: its
   cold regions opened first. One load and a branch when the watch is off */
void hos_cold_release(uint64_t addr, uint64_t size) {
    if (!hos_cold_on || !size || addr >= HOS_GUEST_SPACE) return;
    const uint64_t end = size > HOS_GUEST_SPACE - addr ? HOS_GUEST_SPACE : addr + size;
    for (uint64_t r = (addr >> 12) / kRegionPages; r <= ((end - 1) >> 12) / kRegionPages && r < COLD_REGIONS; r++)
        if (__atomic_load_n(&a64_cold[r], __ATOMIC_ACQUIRE)) region_open(r, 1);
}

/* every kSweep-th collection reads every block, cold or not (the file's header says why) */
int hos_cold_sweep_now(void) {
    static volatile LONG calls;
    return (InterlockedIncrement(&calls) % kSweep) == 0;
}
/* (collect_in met a mark in a cold region during a sweep) */
void hos_cold_late_mark(uint64_t page) {
    InterlockedIncrement64(&st_late);
    region_open(page / kRegionPages, 0);
}

static int region_clear(uint64_t r) {
    const uint64_t *w = (const uint64_t *)&a64_dirty[r * kRegionPages];
    uint64_t any = 0;
    for (int k = 0; k < kRegionPages / 8; k++) any |= w[k];
    return !any;
}

static DWORD WINAPI cooler_main(void *arg) {
    (void)arg;
    static uint64_t ranges[4096][2];
    static const uint32_t flags[] = {0x24, 0x64};
    int64_t last_log = hos_now_ns();
    for (;;) {
        Sleep(kPassMs);
        const int n = hos_pools_with_flags(flags, 2, hos_now_ns() - 2000000000ll, ranges, 4096);
        for (int i = 0; i < n; i++) {
            const uint64_t r0 = ((ranges[i][0] + ((uint64_t)kRegionPages << 12) - 1) >> 12) / kRegionPages, r1 = (ranges[i][1] >> 12) / kRegionPages;
            for (uint64_t r = r0; r < r1 && r < COLD_REGIONS; r++) {
                if (__atomic_load_n(&a64_cold[r], __ATOMIC_ACQUIRE)) continue;
                if (!region_clear(r)) { quiet[r] = 0; continue; }
                if (quiet[r] < kQuiet) { quiet[r]++; continue; }
                /* (only a region that is one committed read-write block: a page another mechanism holds (dropped, guarded,
                   not committed) keeps its own protection, and the region stays warm) */
                MEMORY_BASIC_INFORMATION mbi;
                void *base = GP((r * kRegionPages) << 12);
                if (!VirtualQuery(base, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE ||
                    (uint8_t *)mbi.BaseAddress + mbi.RegionSize < (uint8_t *)base + ((SIZE_T)kRegionPages << 12)) {
                    quiet[r] = 0;
                    InterlockedIncrement64(&st_refused);
                    continue;
                }
                __atomic_store_n(&a64_cold[r], 1, __ATOMIC_RELEASE);
                DWORD old;
                if (!VirtualProtect(base, (SIZE_T)kRegionPages << 12, PAGE_READONLY, &old)) {
                    __atomic_store_n(&a64_cold[r], 0, __ATOMIC_RELEASE);
                    quiet[r] = 0;
                    InterlockedIncrement64(&st_refused);
                    continue;
                }
                /* (a mark set while it was being closed: written just before; open again. Else cold, unless a fault
                   opened it meanwhile: the exchange fails and the region is warm) */
                if (!region_clear(r)) { region_open(r, 0); InterlockedDecrement64(&st_opened); continue; }
                uint8_t one = 1;
                if (__atomic_compare_exchange_n(&a64_cold[r], &one, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    InterlockedIncrement(&cold_now);
                    InterlockedIncrement64(&st_closed);
                }
            }
        }
        if (hos_now_ns() - last_log >= 10000000000ll) {
            last_log = hos_now_ns();
            hos_log("mem: cold watch (HOS_COLD_WATCH): %ld MB of static pools read-only now, their marks not read; closed %lld regions, opened %lld by a "
                    "write and %lld for the kernel or the driver, %lld not closed (not one read-write block), %lld marks found late by a sweep",
                    (long)cold_now, (long long)st_closed, (long long)st_opened, (long long)st_opened_kernel, (long long)st_refused, (long long)st_late);
        }
    }
    return 0;
}

void hos_cold_init(void) {
    const char *e = getenv("HOS_COLD_WATCH");
    if (!e || atoi(e) == 0) return;
    a64_cold = VirtualAlloc(NULL, COLD_REGIONS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    quiet = VirtualAlloc(NULL, COLD_REGIONS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!a64_cold || !quiet) { hos_log("mem: cold watch: no memory for its tables: off"); return; }
    AddVectoredExceptionHandler(1, cold_handler);
    __atomic_store_n(&hos_cold_on, 1, __ATOMIC_RELEASE);
    hos_log("mem: cold watch on (HOS_COLD_WATCH): a static pool's region quiet for %d ms is made read-only and its write marks are not read "
            "until a write opens it; every %d-th collection reads them all", kQuiet * kPassMs, kSweep);
    CloseHandle(CreateThread(NULL, 0, cooler_main, NULL, 0, NULL));
}
#else
void hos_cold_release(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
int hos_cold_sweep_now(void) { return 1; }
void hos_cold_late_mark(uint64_t page) { (void)page; }
void hos_cold_init(void) {}
#endif
