// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen, GAMECPU3, 2 Dec 2026) HOS_GUEST_LARGE=1 (off by default): parts of the guest window backed by Windows large
   pages (2 MB, MEM_LARGE_PAGES), for fewer data-TLB misses in the game's own CPU frame: half of the samples of the
   translated game code wait on a load from guest memory (docs/native-engine/game-cpu.md), and the window is 4 KB pages.

   What it takes: the account right "Lock pages in memory" (SeLockMemoryPrivilege), enabled in the process token here. A
   large page is committed whole, at the allocation, as one allocation of its own: it cannot be committed into an existing
   reservation, cannot be decommitted, discarded or reprotected in part (nor is it ever trimmed from the working set). So
   the parts are allocated first, at their fixed guest addresses, and the rest of the window is reserved around them, in
   pieces. Without the right, or when any step fails (no 2 MB frames, an incompatible switch, a piece of the window
   taken), everything done here is given back, one line says why, and the window is reserved as it is without this
   option: nothing else changes.

   Parts (HOS_GUEST_LARGE_PARTS, a list of the words sys, image, heap; default all three):
     sys    the system region (HOS_SYSTEM_BASE..HOS_SYSTEM_END, 96 MB): the guest threads' stacks, TLS, thread regions
     image  the program image (hos_image_base..hos_image_end, rounded up to 2 MB): the game's globals, singletons, rodata
     heap   the first HOS_GUEST_LARGE_MB (default 1024) of the heap (HOS_HEAP_BASE...): the game's own objects live there
   Everything that reprotects, decommits or discards guest pages steps aside for these ranges (hos_gl_overlap): the cold
   page passes (hl_mem.c), the freed-page discard and decommit (hos_mem.c, hos_svc.c), the kept regions, the write-back
   guard (vk_memory.cpp); commits go around them (hos_gl_commit). Not combined with HOS_GUEST_PAGES, HOS_COLD_WATCH or
   HOS_POOL_TRAP (they reprotect or split the window by pages): the option is then refused with a line. */

#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hos_log(const char *fmt, ...);

int hos_gl_n;   /* (parts in large pages; 0 when the option is off or fell back) */
uint64_t hos_gl_lo[3], hos_gl_hi[3];

int hos_gl_wanted(void) {
    static int want = -1;
    if (want < 0) {
        const char *e = getenv("HOS_GUEST_LARGE");
        want = e && atoi(e) != 0;
    }
    return want;
}

/* 1 when [lo, hi) (guest addresses) takes in a page of a part in large pages */
int hos_gl_overlap(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < hos_gl_n; i++)
        if (lo < hos_gl_hi[i] && hi > hos_gl_lo[i]) return 1;
    return 0;
}

#if defined(_WIN32) && !defined(__EMSCRIPTEN__) && defined(A64_WRITE_TRACK)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#pragma comment(lib, "advapi32.lib")   /* (the token privilege calls) */

/* (the right assigned to the account and switched on in this process's token: 1; else 0, and why in *err) */
static int privilege_held(DWORD *err) {
    HANDLE token;
    *err = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return *err = GetLastError(), 0;
    TOKEN_PRIVILEGES tp = {0};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL looked = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid);
    const BOOL adjusted = looked && AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL);
    *err = GetLastError();
    CloseHandle(token);
    return adjusted && *err != ERROR_NOT_ALL_ASSIGNED;
}

static int part_listed(const char *list, const char *word) {
    if (!list || !*list) return 1;
    const size_t n = strlen(word);
    for (const char *s = list; *s;) {
        const char *e = s;
        while (*e && *e != ',' && *e != ' ') e++;
        if ((size_t)(e - s) == n && !strncmp(s, word, n)) return 1;
        s = *e ? e + 1 : e;
    }
    return 0;
}

static void give_back(uint8_t *const *got, int ngot, uint8_t *const *res, int nres) {
    for (int i = 0; i < nres; i++) VirtualFree(res[i], 0, MEM_RELEASE);
    for (int i = 0; i < ngot; i++) VirtualFree(got[i], 0, MEM_RELEASE);
}

/* The window [0, space) in pieces: the large parts allocated, the gaps reserved. 1: done (hos_gl_n parts); 0: nothing is
   held, the caller reserves the window as before. */
int hos_gl_reserve(uint64_t space) {
    if (!hos_gl_wanted()) return 0;
    {   /* (reprotecting or splitting by pages: not over large pages) */
        const char *why = NULL;
        const char *gp = getenv("HOS_GUEST_PAGES"), *cw = getenv("HOS_COLD_WATCH"), *pt = getenv("HOS_POOL_TRAP");
        if (gp && gp[0] == '1') why = "HOS_GUEST_PAGES=1";
        else if (cw && atoi(cw) != 0) why = "HOS_COLD_WATCH is set";
        else if (pt && *pt && strcmp(pt, "0")) why = "HOS_POOL_TRAP is set";
        if (why) {
            hos_log("mem: HOS_GUEST_LARGE: off (%s: it reprotects or splits the window by pages): normal pages", why);
            return 0;
        }
    }
    DWORD err;
    if (!privilege_held(&err)) {
        hos_log("mem: HOS_GUEST_LARGE: this account does not hold SeLockMemoryPrivilege (\"Lock pages in memory\", error %lu): "
                "normal pages, as without the option", (unsigned long)err);
        return 0;
    }
    const SIZE_T large = GetLargePageMinimum();
    if (!large || (A64_HOST_BASE % large)) {
        hos_log("mem: HOS_GUEST_LARGE: no large page size (%llu) here: normal pages", (unsigned long long)large);
        return 0;
    }
    const char *parts = getenv("HOS_GUEST_LARGE_PARTS");
    const char *mb_env = getenv("HOS_GUEST_LARGE_MB");
    uint64_t heap_mb = mb_env && atoi(mb_env) > 0 ? (uint64_t)atoi(mb_env) : 1024;
    const uint64_t up_mask = (uint64_t)large - 1;
    uint64_t lo[3], hi[3];
    int n = 0;
    if (part_listed(parts, "sys")) lo[n] = HOS_SYSTEM_BASE, hi[n] = HOS_SYSTEM_END, n++;
    if (part_listed(parts, "image")) lo[n] = hos_image_base & ~up_mask, hi[n] = (hos_image_end + up_mask) & ~up_mask, n++;
    if (part_listed(parts, "heap")) lo[n] = HOS_HEAP_BASE, hi[n] = HOS_HEAP_BASE + ((heap_mb << 20) & ~up_mask), n++;
    if (!n) {
        hos_log("mem: HOS_GUEST_LARGE: no part listed (HOS_GUEST_LARGE_PARTS=%s): normal pages", parts ? parts : "");
        return 0;
    }
    /* (ascending addresses: the gaps are reserved in that order) */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && lo[j] < lo[j - 1]; j--) {
            uint64_t t = lo[j]; lo[j] = lo[j - 1]; lo[j - 1] = t;
            t = hi[j]; hi[j] = hi[j - 1]; hi[j - 1] = t;
        }
    uint8_t *got[3], *res[5];
    int ngot = 0, nres = 0;
    for (int i = 0; i < n; i++) {
        if (hi[i] <= lo[i] || hi[i] > space || (i && lo[i] < hi[i - 1])) {
            hos_log("mem: HOS_GUEST_LARGE: the part %#llx..%#llx does not fit the window: normal pages", (unsigned long long)lo[i],
                    (unsigned long long)hi[i]);
            give_back(got, ngot, res, nres);
            return 0;
        }
        void *p = VirtualAlloc(A64_MEM + lo[i], (SIZE_T)(hi[i] - lo[i]), MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
        if (p != (void *)(A64_MEM + lo[i])) {
            const DWORD e = GetLastError();
            hos_log("mem: HOS_GUEST_LARGE: %llu MB of large pages at guest %#llx not available (error %lu%s): normal pages",
                    (unsigned long long)((hi[i] - lo[i]) >> 20), (unsigned long long)lo[i], (unsigned long)e,
                    e == 1450 ? ", no 2 MB frames free: fragmented or too little RAM" : e == 1314 ? ", right not held" : "");
            if (p) VirtualFree(p, 0, MEM_RELEASE);
            give_back(got, ngot, res, nres);
            return 0;
        }
        got[ngot++] = (uint8_t *)p;
    }
    uint64_t at = 0;
    for (int i = 0; i <= n; i++) {
        const uint64_t end = i < n ? lo[i] : space;
        if (end > at) {
            void *p = VirtualAlloc(A64_MEM + at, (SIZE_T)(end - at), MEM_RESERVE, PAGE_NOACCESS);
            if (p != (void *)(A64_MEM + at)) {
                hos_log("mem: HOS_GUEST_LARGE: the window piece %#llx..%#llx was not reserved (error %lu): normal pages",
                        (unsigned long long)at, (unsigned long long)end, (unsigned long)GetLastError());
                if (p) VirtualFree(p, 0, MEM_RELEASE);
                give_back(got, ngot, res, nres);
                return 0;
            }
            res[nres++] = (uint8_t *)p;
        }
        if (i < n) at = hi[i];
    }
    for (int i = 0; i < n; i++) hos_gl_lo[i] = lo[i], hos_gl_hi[i] = hi[i];
    hos_gl_n = n;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) total += hi[i] - lo[i];
    hos_log("mem: HOS_GUEST_LARGE: on: %d parts of the guest window in large pages (%llu KB each), %llu MB in all, committed and "
            "locked now; the rest reserved around them. Reprotect, decommit and discard step aside for them", n,
            (unsigned long long)(large >> 10), (unsigned long long)(total >> 20));
    for (int i = 0; i < n; i++)
        hos_log("mem: HOS_GUEST_LARGE: part %#llx..%#llx (%llu MB)", (unsigned long long)lo[i], (unsigned long long)hi[i],
                (unsigned long long)((hi[i] - lo[i]) >> 20));
    return 1;
}

/* MEM_COMMIT, read-write, of [p, p + n) (host pointers into the window) in the pieces that are not in large pages (those
   are committed already); 1 when all went through, else 0 with the error of the call that failed */
int hos_gl_commit(void *p, size_t n) {
    uint64_t a = (uint64_t)((uint8_t *)p - A64_MEM);
    const uint64_t end = a + n;
    while (a < end) {
        uint64_t next = end;
        int inside = 0;
        for (int i = 0; i < hos_gl_n; i++) {
            if (a >= hos_gl_lo[i] && a < hos_gl_hi[i]) { next = hos_gl_hi[i] < end ? hos_gl_hi[i] : end; inside = 1; break; }
            if (hos_gl_lo[i] > a && hos_gl_lo[i] < next) next = hos_gl_lo[i];
        }
        if (!inside && !VirtualAlloc(A64_MEM + a, (SIZE_T)(next - a), MEM_COMMIT, PAGE_READWRITE)) return 0;
        a = next;
    }
    return 1;
}

#else   /* (Linux, web, the hardware write watch: the option does not exist; a line when it is asked for) */

int hos_gl_reserve(uint64_t space) {
    (void)space;
    if (hos_gl_wanted()) hos_log("mem: HOS_GUEST_LARGE: Windows large pages only (and the soft write tracking build): normal pages");
    return 0;
}
int hos_gl_commit(void *p, size_t n) { (void)p; (void)n; return 1; }

#endif
