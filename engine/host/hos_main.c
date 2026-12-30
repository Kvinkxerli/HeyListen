// Copyright (C) 2026 Sacrappy

/* Horizon OS layer, native host: process start and boot.

   What rtld and nn::init::Start do on hardware (see ports/zelda-totk/PORT.md, "How the game starts"), done here:
   map the guest window, load the relocated image (nx_image.py already linked it), make this host thread the
   guest main thread, run every module's DT_INIT in rtld's order (the SDK crt's _init: TLS registration with musl,
   then the module's constructors), then nninitStartup and nnMain.

   Usage: <game>.exe [image.bin] [--romfs <dir>] [--user <dir>] [--trace] [--fullscreen] [--prepare-shaders]
   Environment: HOS_TRACE=1 (log HLE calls), HOS_MEMORY_MB (memory the game is told it has),
                HOS_NVN_CONTINUE=1 (go on past nvnBootstrapLoader). */
#include "hos_v043.h"
#include "hos.h"
#include "hos_paths.h"
#include "ws_floor.h"        /* (the game's memory kept in RAM: HOS_WS_FLOOR_MB) */
#include "hos_run_logs.h"
#include "hl_guest.h"           /* (the call bridge: fp_guest_call is its first user) */
#include "../gpu/vk/vk_api.h"
#include "../gpu/vk/oot_cheat_items.h"
#include "../gpu/vk/vk_opt_ids.h"   /* (HL_OPT_FIRST_PERSON) */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef HOOKSHOT_VERSION   /* (nx2/build.py gives it: the release and a fingerprint of the sources, nx2/version.py) */
#define HOOKSHOT_VERSION "unknown"
#endif
#ifndef HOOKSHOT_LIFT_KEY   /* (nx2/build.py gives it: the lifted code's key, its "object keys: ... lifted code ...") */
#define HOOKSHOT_LIFT_KEY "unknown"
#endif
const char *hos_version(void) { return HOOKSHOT_VERSION; }   /* (discord_rpc.c's status) */
const char *hos_lift_key(void) { return HOOKSHOT_LIFT_KEY; } /* (the crash record: which game code ran) */
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#else
#include <windows.h>   /* (linux: host/posix's) */
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/sysinfo.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include "hos_atomic_file.h"   /* (the files the saves' move copies, saves-moved.txt and the settings: whole or not at all) */
/* (linux) the separator of the paths the executable's folder is joined with */
#ifdef _WIN32
#define SEP 92
#define SEP_S "\\"
#else
#define SEP '/'
#define SEP_S "/"
#endif

/* (heylisten) the map Link is in and his age, as the last map: line, for the performance summary (gpu/vk/perf_report.cpp
   through MkwVkHost perf_info) and the crash report's "where in the game": "" while no save is loaded */
static SRWLOCK map_lock = SRWLOCK_INIT;
static char map_now[100];
static int64_t map_changed_ns;   /* (hos_now_ns when the "map:" line last changed; 0 never) */
void hos_movie_stats(int64_t out[5]);   /* nn_video.c */
const char *hos_perf_info(char *map, int cap, int64_t movie[5]) {
    AcquireSRWLockShared(&map_lock);
    snprintf(map, (size_t)cap, "%s", map_now);
    ReleaseSRWLockShared(&map_lock);
    hos_movie_stats(movie);
    return HOOKSHOT_VERSION;
}

#ifdef A64_MEM_ZERO
/* web: guest address = wasm address; the guest window is wasm memory below the host's data (-sGLOBAL_BASE) */
extern char __global_base;
uint64_t hos_space_end;
#define GUEST_SPACE (hos_space_end)
#else
#define GUEST_SPACE HOS_GUEST_SPACE
#endif
#define IMAGE_BASE hos_image_base   /* (the lift's: Eden's layout) */

#ifdef _WIN32
static void no_power_throttling(void) {
    const char *e = getenv("HOS_POWER_THROTTLING");
    if (e && atoi(e)) return;
    typedef BOOL(WINAPI * SetInfo)(HANDLE, int, LPVOID, DWORD);
    SetInfo set = (SetInfo)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
    if (!set) return;
    struct { ULONG version, control, state; } s = {1, 0x1 | 0x4, 0};
    if (!set(GetCurrentProcess(), 4, &s, sizeof s)) {
        s.control = 0x1;
        set(GetCurrentProcess(), 4, &s, sizeof s);
    }
}
#endif

#ifdef _WIN32
/* (longshot 1618c190) The game's memory kept in RAM under memory pressure: a soft working-set minimum (host/ws_floor.h, HOS_WS_FLOOR_MB) */
static void ws_floor(void) {
    uint64_t mb, ram_mb;
    unsigned long err;
    /* (STALL1, 22 Nov: off unless HOS_WS_FLOOR_MB is set; the floor was the worst run on both benches under a memory hog) */
    const char *floor_env = getenv("HOS_WS_FLOOR_MB");
    const int r = ws_floor_apply(floor_env && *floor_env ? floor_env : "0", &mb, &ram_mb, &err);
    if (r > 0)
        hos_log("mem: the working set's minimum is %llu MB of the PC's %llu MB: Windows keeps that much of the game in RAM before "
                "it trims below it (HOS_WS_FLOOR_MB=0: Windows' own)", (unsigned long long)mb, (unsigned long long)ram_mb);
    else if (!r)
        hos_log("mem: the working set's minimum is Windows' own (HOS_WS_FLOOR_MB=0)");
    else
        hos_log("mem: a working set minimum of %llu MB was refused (error %lu): Windows' own stays", (unsigned long long)mb, err);
}
#endif

int hos_game_is_mkw(void) { return !strcmp(hos_main_build_id, "d00e4f399e411d0613aa8d26b1c02fef"); }

/* gen/hos_image.c (build.py lift) */
extern const uint64_t hos_main_stack_size;
extern const int hos_main_priority, hos_main_core, hos_module_count;
extern const uint64_t hos_module_init[];
extern const char *const hos_module_name[];
extern const uint64_t hos_entry_nninitStartup, hos_entry_nnMain;
extern const uint64_t hos_entry_init_libc0, hos_entry_init_libc1, hos_entry_init_libc2, hos_entry_nnosInitialize,
    hos_entry_nninitInitializeSdkModule;
/* nn_fs.c */
extern const char *hos_romfs_dir, *hos_user_dir;

/* HOS_LARGE_PAGES=1 (experiment): the guest window in 2 MB pages, for fewer TLB misses (the game touches hundreds of MB
   of scattered heap; 4 KB pages cover only ~12 MB of it in the CPU's TLB). The whole window is then physical memory at
   once (4 GB, locked), and Windows needs the account to hold "Lock pages in memory" (SeLockMemoryPrivilege, Local
   Security Policy > User Rights Assignment; log off and on after): without it this logs why and uses normal pages. */
int hos_large_pages;   /* (hos_mem.c: freed pages are not discarded then) */
#if defined(_WIN32) && !defined(A64_MEM_ZERO)
#pragma comment(lib, "advapi32.lib")   /* (the token privilege calls) */
static void *reserve_large(SIZE_T size) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return NULL;
    TOKEN_PRIVILEGES tp = {0};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL looked = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid);
    const BOOL adjusted = looked && AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL);
    const DWORD err = GetLastError();
    CloseHandle(token);
    if (!adjusted || err == ERROR_NOT_ALL_ASSIGNED) {
        hos_log("mem: HOS_LARGE_PAGES: this account does not hold SeLockMemoryPrivilege (\"Lock pages in memory\"): "
                "normal pages");
        return NULL;
    }
    const SIZE_T large = GetLargePageMinimum();
    if (!large || size % large) return NULL;
    void *p = VirtualAlloc((void *)A64_HOST_BASE, size, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (!p) hos_log("mem: HOS_LARGE_PAGES: %llu MB of large pages not available (error %lu): normal pages",
                    (unsigned long long)(size >> 20), GetLastError());
    return p;
}
#endif

#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
extern int hos_guest_memfd;   /* (below) */
#endif
/* The guest window lives at the constant A64_HOST_BASE (rt/a64.h), so lifted code never loads its base. */
static int reserve_guest(void) {
#if defined(A64_MEM_ZERO)
    hos_space_end = (uint64_t)(uintptr_t)&__global_base & ~0xFFFFULL;
    return hos_space_end >= (1ULL << 30);
#elif defined(_WIN32)
    /* Committed but untouched pages cost no physical memory. Write-watched: the renderer's buffer cache asks which
       pages changed (GetWriteWatch) so that it uploads only those (soft write watch builds mark pages themselves). */
#if defined(A64_WRITE_TRACK)
    const DWORD watch = 0;
    if (getenv("HOS_LARGE_PAGES") && reserve_large(GUEST_SPACE) == (void *)A64_HOST_BASE) {
        hos_large_pages = 1;
        hos_log("mem: the guest window is in large pages (%llu MB)", (unsigned long long)(GUEST_SPACE >> 20));
        return 1;
    }
#else
    const DWORD watch = MEM_WRITE_WATCH;
#endif
    /* mkw-recomp: 512 GB reserved (write-watched: the renderer's change tracking, a 16 MB bitmap), committed as the
       runtime hands memory out (hos_commit) or on first touch */
    void hos_commit_init(void);
    hos_commit_init();
#if defined(A64_WRITE_TRACK)
    /* (HOS_GUEST_LARGE=1, hos_guestlarge.c: parts of the window in large pages when the account holds the right; 0 and one
       line when not, and the window is reserved as below, as without the option) */
    if (hos_gl_wanted() && hos_gl_reserve(GUEST_SPACE)) return 1;
#endif
    int hos_reserve_guest_pages(int write_watch);   /* (mkw_glue.c: HOS_GUEST_PAGES=1, the heap and regions over a placeholder) */
    if (hos_reserve_guest_pages(watch != 0)) return 1;
    return VirtualAlloc((void *)A64_HOST_BASE, GUEST_SPACE, MEM_RESERVE | watch, PAGE_NOACCESS) == (void *)A64_HOST_BASE;
#else
    /* (linux) the whole window readable and writable at once, its pages made as they are first touched (no commit
       step: MAP_NORESERVE). Decommitting is madvise (host/posix/win32_posix.c VirtualFree): the pages read as zero. */
    void hos_commit_init(void);
    hos_commit_init();   /* (the crash report) */
    /* The window is a memfd's, shared, so the Vulkan back end can hand the GPU the game's own pages as a dma-buf
       (udmabuf, gpu/vk/vk_memory.cpp import_dma_buf) instead of a host pointer: amdgpu checks every page of a host-pointer
       import again at each command submission, 15-45 ms a submission in Kokiri Forest. Pages of a shared mapping are freed
       with MADV_REMOVE, not MADV_DONTNEED (hos_posix_guest_discard). HOS_GUEST_MEMFD=0: anonymous memory, as before */
    {
        /* (only where /dev/udmabuf can be opened: a shared mapping's pages cannot be host-pointer imports (RADV:
           VK_ERROR_INVALID_EXTERNAL_HANDLE), so a pool udmabuf refused would be no import at all. A pool larger than udmabuf's
           size_limit_mb (64 MB unless raised) is imported as several dma-bufs bound into one sparse buffer, so no setting is
           needed. HOS_GUEST_MEMFD=1: the memfd all the same) */
        const char *e = getenv("HOS_GUEST_MEMFD");
        int usable = 0;
        {
            const int u = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
            const int oe = errno;   /* (issue 166) why it failed, for the line below */
            if (u >= 0) {
                close(u);
                /* (issue 1135) usable whatever size_limit_mb says: the renderer reads the limit itself and takes udmabuf's
                   default, 64 MB, when it can't (gpu/vk/vk_memory.cpp import_dma_buf), and a limit too small only makes more
                   dma-bufs. A Flatpak's or Steam's container shows /dev/udmabuf but not /sys/module */
                FILE *f = fopen("/sys/module/udmabuf/parameters/size_limit_mb", "r");
                if (f)
                    fclose(f);
                else
                    hos_log("mem: udmabuf's size_limit_mb cannot be read (in a container?): its default, 64 MB, assumed");
                usable = 1;
            }
            if (!usable && !e) {
                /* (issue 166) the reason and its fix on the line itself: on a stock distro the device is root:kvm 0660 and
                   no player is in the kvm group, and "cannot be opened" alone gives them nothing to act on. The renderer
                   names the same causes (gpu/vk/vk_memory.cpp import_dma_buf); this is the host's own summary line */
                const char *why = oe == ENOENT
                        ? "/dev/udmabuf is missing: the udmabuf kernel module is not loaded (sudo modprobe udmabuf)"
                        : (oe == EACCES || oe == EPERM)
                          ? "/dev/udmabuf is not open to this user (sudo usermod -aG kvm $USER, then log out and back in)"
                          : "/dev/udmabuf cannot be opened";
                hos_log("mem: guest memory stays host-pointer imports for the GPU (slow submissions on AMD): %s", why);
            }
        }
        /* RX_VK_NO_DMABUF (set: the renderer makes no dma-bufs, gpu/vk/vk_memory.cpp import_dma_buf): anonymous memory, so
           its pools can be the host-pointer imports that switch asks for. Over the memfd they were no imports at all, every
           pool copied: 2-5 fps for ~15 s after the save loaded on an RX 9070 XT, and a teleport waited out that long
           arrival. HOS_GUEST_MEMFD=1: the memfd all the same */
        const int no_dmabuf = getenv("RX_VK_NO_DMABUF") != NULL;
        if (usable && no_dmabuf && !e)
            hos_log("mem: RX_VK_NO_DMABUF: the guest window is anonymous memory, for host-pointer imports");
        if (e ? atoi(e) != 0 : usable && !no_dmabuf) {
            const int fd = (int)syscall(SYS_memfd_create, "hookshot-guest", 1u /* MFD_CLOEXEC */ | 2u /* MFD_ALLOW_SEALING */);
            if (fd >= 0 && ftruncate(fd, (off_t)GUEST_SPACE) == 0) {
                fcntl(fd, 1033 /* F_ADD_SEALS */, 0x0002 /* F_SEAL_SHRINK */ | 0x0004 /* F_SEAL_GROW */);
                void *p = mmap((void *)A64_HOST_BASE, GUEST_SPACE, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, fd, 0);
                if (p == (void *)A64_HOST_BASE) {
                    hos_guest_memfd = fd;
                    hos_log("mem: the guest window is a memfd's (%d), shared with the GPU as dma-bufs", fd);
                    /* (issue 136) HOS_GUEST_HUGE=1 (Linux, off by default): ask for huge pages on the memfd guest window
                       (MADV_HUGEPAGE), so a shmem_enabled of "advise" or "inherit" under /sys/kernel/mm/transparent_hugepage
                       gives it 64 KB or 2 MB folios: about 4 to 5 times fewer page faults a session on RADV (RX 9070 XT), with no
                       longer submissions (the re-pinning of issue 312 did not show). The window's MADV_NOHUGEPAGE (issue 312, HOS_THP) is
                       never reached on this path */
                    if (getenv("HOS_GUEST_HUGE") && atoi(getenv("HOS_GUEST_HUGE")) != 0) {
                        const int r = madvise(p, GUEST_SPACE, 14 /* MADV_HUGEPAGE */);
                        hos_log("mem: HOS_GUEST_HUGE: MADV_HUGEPAGE on the guest window: %s (errno %d)", r == 0 ? "ok" : "refused",
                                r == 0 ? 0 : errno);
                    }
                    return 1;
                }
                if (p != MAP_FAILED) munmap(p, GUEST_SPACE);
            }
            if (fd >= 0) close(fd);
            hos_log("mem: no memfd for the guest window (errno %d): anonymous memory", errno);
        }
    }
    if (mmap((void *)A64_HOST_BASE, GUEST_SPACE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) != (void *)A64_HOST_BASE)
        return 0;
    /* (issue 312) no transparent huge pages in the guest window: the renderer imports its pools as userptr memory, and every
       collapse khugepaged makes in them changes their mappings, which the kernel answers by pinning the pages again at the
       next submission: ~250 ms a submit on RADV while the GPU sat idle. HOS_THP=1: as before */
    if (!getenv("HOS_THP")) madvise((void *)A64_HOST_BASE, GUEST_SPACE, MADV_NOHUGEPAGE);
#ifdef __linux__
    /* (HOS_NO_THP=1, experiment: none outside the window either. With THP "always" 400-450 MB of the host heap's and the binary's bss are huge
       pages, each resident whole when any of its 2 MB is touched) */
    if (getenv("HOS_NO_THP")) prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
#endif
    return 1;
#endif
}

#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
/* the guest window's memfd for the Vulkan back end (-1: anonymous memory), and freeing guest pages so that
   they read as zero again on either kind of mapping */
int hos_guest_memfd = -1;
int hos_posix_guest_memfd(void) { return hos_guest_memfd; }
int hos_posix_guest_discard(void *p, size_t n) {
    return madvise(p, n, hos_guest_memfd >= 0 ? MADV_REMOVE : MADV_DONTNEED);
}
#endif

/* The guest window, for the renderer (gpu/render/rx_buffer.cpp). */
uint8_t *hos_guest_base(void) { return A64_MEM; }
uint64_t hos_guest_size(void) { return GUEST_SPACE; }

/* Call guest code at `addr` as a fresh call from the top of the main thread's stack, with whatever arguments the
   caller put in x0-x7 (call_guest clears x0 and x1 first; call_guest_args keeps them). */
static void call_guest_args(Ctx *c, uint64_t addr, uint64_t sp, const char *what) {
    A64Fn f = a64_lookup(addr);
    if (!addr || !f) hos_fatal(c, "%s: no function at %#llx", what, (unsigned long long)addr);
    hos_log("boot: %s (%#llx)", what, (unsigned long long)addr);
    c->x[30] = 0;
    c->x[31] = sp;
    void hos_mem_checkpoint(const char *what);
    hos_mem_checkpoint(what);
    f(c);
}
static void call_guest(Ctx *c, uint64_t addr, uint64_t sp, const char *what) {
    c->x[0] = c->x[1] = 0;
    call_guest_args(c, addr, sp, what);
}

void hos_update_check(void);   /* (host/hos_update.c) */
#ifndef _WIN32
/* (linux) Saves live in $XDG_DATA_HOME/heylisten (~/.local/share/heylisten), so a rebuilt game folder still finds them.
   A user/ folder beside the executable from before is moved there the first time, entry by entry. Anything that
   cannot be moved keeps the old place. --user still wins.
   A symbolic link in it, to saves the player keeps elsewhere (a synced folder, another drive), is made again in the
   new place, to the same folder, and never entered. It was moved as it stood, and one written from where it stood
   ("../../saves") then named nothing; from another drive it was copied as the folder it names and delete_tree emptied
   that folder, which is not Hookshot's: the next start found the link still here, kept the old place, and showed no
   saves. A user/ that is a link itself is the player's choice of place, and is used as it is. */
static int is_dir(const char *p) {
    const DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static int is_link(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
}
static const char *move_old, *move_new;   /* (the user folder on the move, as realpath names it, and the new place) */
static int copy_link(const char *from, const char *to) {   /* (to what it names, in full; one that names nothing: as written) */
    char target[MAX_PATH], there[MAX_PATH];
    const size_t old = move_old ? strlen(move_old) : 0;
    if (!realpath(from, target)) {
        const ssize_t n = readlink(from, target, sizeof target - 1);
        if (n < 0) return 0;
        target[n] = 0;
    } else if (old && !strncmp(target, move_old, old) && target[old] == SEP) {   /* (to an entry that moves too: where it will be) */
        snprintf(there, sizeof there, "%s%s", move_new, target + old);
        snprintf(target, sizeof target, "%s", there);
    }
    return symlink(target, to) == 0;
}
static int has_link(const char *p) {
    if (is_link(p)) return 1;
    if (!is_dir(p)) return 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", p);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int found = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", p, fd.cFileName);
            found = has_link(a);
        } while (!found && FindNextFileA(h, &fd));
        FindClose(h);
    }
    return found;
}
static int copy_tree(const char *from, const char *to) {
    if (is_link(from)) return copy_link(from, to);
    if (!is_dir(from)) {
        return hos_atomic_copy_file(from, to);   /* (each file whole under its name, or not there) */
    }
    if (!CreateDirectoryA(to, NULL) && !is_dir(to)) return 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", from);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int ok = 1;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH], b[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", from, fd.cFileName);
            snprintf(b, sizeof b, "%s" SEP_S "%s", to, fd.cFileName);
            ok = copy_tree(a, b);
        } while (ok && FindNextFileA(h, &fd));
        FindClose(h);
    }
    return ok;
}
static void delete_tree(const char *p) {
    if (!is_dir(p) || is_link(p)) {   /* (a link goes; what it names stays) */
        DeleteFileA(p);
        return;
    }
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", p);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", p, fd.cFileName);
            delete_tree(a);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(p);
}
static const char *saves_dir(const char *beside) {
    static char dir[MAX_PATH];
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (is_link(beside)) return beside;
    if (xdg && xdg[0] == '/') snprintf(dir, sizeof dir, "%s", xdg);
    else if (home && home[0] == '/') {
        snprintf(dir, sizeof dir, "%s/.local", home);
        CreateDirectoryA(dir, NULL);
        snprintf(dir, sizeof dir, "%s/.local/share", home);
    } else return beside;
    CreateDirectoryA(dir, NULL);
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), "/heylisten");
    CreateDirectoryA(dir, NULL);
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES) return beside;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", beside);
    int moved = 0, kept = 0;
    char real[MAX_PATH];
    move_old = realpath(beside, real), move_new = dir;
    /* (looked at first, then moved: with an entry the new place has already, the old place is kept, and it keeps them all.
       The others used to go all the same, and the game then ran here without them. So does one that cannot go, a copy that
       fails (a full disk): the entries that went before it come back, and a copied one's old place goes only once all are
       there. They used to stay in the new place, and the next start found them there and kept the old place without them) */
    struct { char *name; int copied; } *went = NULL;
    size_t n_went = 0;
    for (int move = 0; move < 2 && !kept; move++) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) return dir;
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..") || (move && kept)) continue;
            char from[MAX_PATH], to[MAX_PATH];
            snprintf(from, sizeof from, "%s" SEP_S "%s", beside, fd.cFileName);
            snprintf(to, sizeof to, "%s" SEP_S "%s", dir, fd.cFileName);
            if (!move) {
                kept += GetFileAttributesA(to) != INVALID_FILE_ATTRIBUTES;
                continue;
            }
            void *more = realloc(went, (n_went + 1) * sizeof *went);
            char *name = more ? strdup(fd.cFileName) : NULL;
            if (more) went = more;
            if (!name) kept++;
            else if (!has_link(from) && MoveFileExA(from, to, 0)) went[n_went].name = name, went[n_went++].copied = 0;
            else if (copy_tree(from, to)) went[n_went].name = name, went[n_went++].copied = 1;
            else delete_tree(to), free(name), kept++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (size_t i = 0; i < n_went; i++) {
        char from[MAX_PATH], to[MAX_PATH];
        snprintf(from, sizeof from, "%s" SEP_S "%s", beside, went[i].name);
        snprintf(to, sizeof to, "%s" SEP_S "%s", dir, went[i].name);
        if (!kept) {
            moved++;
            if (went[i].copied) delete_tree(from);
        } else if (went[i].copied) delete_tree(to);
        else if (!MoveFileExA(to, from, 0)) hos_log("saves: %s could not come back to %s", to, from);
        free(went[i].name);
    }
    free(went);
    if (kept) {
        hos_log("saves: %d of %s's entries could not go to %s: the saves stay in %s", kept, beside, dir, beside);
        return beside;
    }
    RemoveDirectoryA(beside);
    if (moved) {
        char note[MAX_PATH];
        const char *sep = strrchr(beside, SEP);
        snprintf(note, sizeof note, "%.*s" SEP_S "saves-moved.txt", sep ? (int)(sep - beside) : 0, beside);
        char text[MAX_PATH + 160];
        const int n = snprintf(text, sizeof text, "HeyListen's saves are now in\n%s\n\nThey moved there from the user folder that was here.\n", dir);
        if (n > 0 && (size_t)n < sizeof text) hos_atomic_write(note, text, (size_t)n);
        hos_log("saves: moved from %s to %s", beside, dir);
    }
    return dir;
}
#endif

/* (longshot #976) What a write of a setting that a kill cut left (host/hos_atomic_file.h), at the start, before the game reads any
   setting: a "<name>.hosnew" beside the setting. language.txt and hookshot_options.ini are the game folder's; mouse_sens.txt is
   the user folder's. */
static void recover_writes(void) {
    char path[MAX_PATH];
    const DWORD len = hos_game_path_a(path, MAX_PATH);
    char *slash = len ? strrchr(path, SEP) : NULL;
    if (slash) {
        snprintf(slash + 1, (size_t)(path + MAX_PATH - slash - 1), "language.txt");
        hos_atomic_remove_stale(path);
        snprintf(slash + 1, (size_t)(path + MAX_PATH - slash - 1), "hookshot_options.ini");
        hos_atomic_remove_stale(path);
    }
    snprintf(path, sizeof path, "%s" SEP_S "mouse_sens.txt", hos_user_dir);
    hos_atomic_remove_stale(path);
}

/* hookshot_env.txt beside the game: NAME=VALUE lines set as environment variables before anything reads them, for the
   switches players are asked to test (RX_VK_NOOPT and the rest). Lines starting with # are notes. On Linux this runs
   before the window, so HOS_HEADLESS and HOS_WINDOW_SIZE are already set when the window is made.
   HOS_ENV_FILE=<path> reads that file instead: a scripted or A/B test run brings its own switches and leaves the
   player's hookshot_env.txt as it is.
   (hookshot) hookshot_env.txt is a file players pass around, so it sets only the game's own switches (RX_, HOS_,
   HOOKSHOT_, EDEN_, NVN_, TOTK_ and SDL_ names), never HOS_ENV_FILE or SDL's library override, and no value that is a
   path but RX_VK_DLSS_DIR's: the system's variables (the Vulkan loader's layers, PATH and the like) can load code, and
   the dump switches write files where they name. The file HOS_ENV_FILE names sets anything. */
static int env_line_allowed(const char *name, const char *value) {
    static const char *const prefixes[] = {"RX_", "HOS_", "HL_", "HOOKSHOT_", "EDEN_", "NVN_", "TOTK_", "SDL_"};
    int ok = 0;
    for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes; i++) ok |= !strncmp(name, prefixes[i], strlen(prefixes[i]));
    if (!ok || !strcmp(name, "HOS_ENV_FILE") || !strcmp(name, "SDL_DYNAMIC_API")) return 0;
    /* (heylisten) nor the crash test (a developer's switch from the environment only: host/hos_crash_dialog.c) or where reports
       go (HL_TELEMETRY_URL: never from a file the game folder holds) */
    if (!strcmp(name, "HOS_CRASH_TEST") || !strcmp(name, "HL_TELEMETRY_URL")) return 0;
    /* (hookshot) nor the libraries SDL loads by name (SDL_VULKAN_LIBRARY, SDL_OPENGL_LIBRARY, SDL_VIDEO_GL_DRIVER,
       SDL_VIDEO_EGL_DRIVER...): a bare file name is looked for beside the game and in the current folder on Windows */
    if (!strncmp(name, "SDL_", 4) && (strstr(name, "_LIB") || strstr(name, "GL_DRIVER"))) return 0;
    for (const char *p = name; *p; p++)
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) return 0;
    /* (hookshot) the switches that name a file to write or a folder take no value here, not even a bare name: one
       resolves in the game's folder (HOS_SAMPLE_FILE=hookshot_vk.dll emptied the renderer) */
    const size_t nl = strlen(name);
    const int names_file = (nl > 5 && (!strcmp(name + nl - 5, "_FILE") || !strcmp(name + nl - 4, "_DIR"))) ||
                           !strcmp(name, "RX_VK_FRAME_LOG") || !strcmp(name, "HOS_PRESENT_TRACE");
    /* RX_VK_DLSS_DIR: a folder on this PC, not a share (\\server\x or //server/x) or a device path */
    if (!strcmp(name, "RX_VK_DLSS_DIR"))
        return !((value[0] == '\\' || value[0] == '/') && (value[1] == '\\' || value[1] == '/'));
    if (names_file) return 0;
    const int drive = ((value[0] | 0x20) >= 'a' && (value[0] | 0x20) <= 'z' && value[1] == ':');
    return !strpbrk(value, "/\\") && !drive && value[0] != '~' && strcmp(value, ".") && strcmp(value, "..");
}
/* (HeyListen, sprint 5) The switches adopted together on 2026-11-12, on unless the environment (or hookshot_env.txt, read
   first) sets them, =0: off. One at a time each was inside the run-to-run spread; together, with the late pages of a
   texture's storage deferred (vk_memory.cpp) and the block lift, castle-move went 77.5 -> ~85 fps with the picture and
   the game's speed right (docs/tickets/SPRINT-5.md; the held flush's linger of nvn_native.c, first counted with them at
   ~91 fps, is off: its picture was wrong). Set before main (a constructor): hookshot_env.txt, read in main, and the
   environment itself still decide. */
__attribute__((constructor)) static void heylisten_env_defaults(void) {
    static const char *const on[] = {
        "RX_VK_MSYNC_FAST", "RX_VK_SEG_EARLY", "RX_VK_CAPTURE_CLAIM", "RX_VK_COLLECT_FAST", "RX_VK_SHADOW_FAST", "RX_VK_STAMP_SPLIT",
        "RX_VK_DRY_LEAN", "RX_VK_WORK_LOCAL", "RX_VK_SEG_SETUP_PAR", "RX_VK_OCC_PROXY_SKIP", "RX_VK_FENCE_POLL_FAST",
        "RX_VK_READBACK_TICKET", "HOS_CV_SIGNAL_FAST", "HOS_THREAD_OF_CACHE", "HOS_SHORT_SLEEP_PAUSE",
    };
    /* (sprint 5, session 4: 85.0 against 82.3 fps over 5 rounds together, each inside the spread alone) the capture copied ahead in
       one parallel round when the main thread leaves its end-of-frame wait, and the engine's pass-start and dispatch barriers
       trusting the game's */
    static const char *const more[][2] = {
        {"RX_VK_CAPTURE_PRECOPY", "1"}, {"RX_VK_PRECOPY_KICK", "2"}, {"HOS_PRECOPY_KICK", "1"},
        {"RX_VK_BARRIER_TRUST", "1"}, {"RX_VK_BARRIER_DEDUPE_PAR", "1"},
        {"RX_VK_REAP", "1"}, {"RX_VK_DESC_POOL_DIV", "2"}, {"RX_VK_WB_LAZY", "1"},
    };
    for (size_t i = 0; i < sizeof more / sizeof more[0]; i++)
        if (!getenv(more[i][0])) {
            char kv[64];
            snprintf(kv, sizeof kv, "%s=%s", more[i][0], more[i][1]);
#ifdef _WIN32
            _putenv(kv);
#else
            setenv(more[i][0], more[i][1], 0);
#endif
        }
    for (size_t i = 0; i < sizeof on / sizeof on[0]; i++)
        if (!getenv(on[i])) {
            char kv[64];
            snprintf(kv, sizeof kv, "%s=1", on[i]);
#ifdef _WIN32
            _putenv(kv);
#else
            setenv(on[i], "1", 0);
#endif
        }
}

/* (what hookshot_env.txt did, kept as text: the file is read before the log is open, so the lines are logged once it is: hos_env_notes_log) */
static char env_notes[16384];
static size_t env_notes_n;
static void env_note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const size_t room = sizeof env_notes - env_notes_n;
    if (room > 2) {
        const int w = vsnprintf(env_notes + env_notes_n, room - 1, fmt, ap);
        if (w > 0) env_notes_n += (size_t)w < room - 2 ? (size_t)w : room - 2;
        env_notes[env_notes_n++] = 10;
        env_notes[env_notes_n] = 0;
    }
    va_end(ap);
}
static void hos_env_notes_log(void) {
    for (char *l = env_notes; *l;) {
        char *e = strchr(l, 10);
        if (e) *e = 0;
        hos_log("%s", l);
        if (!e) break;
        l = e + 1;
    }
    env_notes_n = 0, env_notes[0] = 0;
}

/* (QUICK1, HL_NV_CACHE_DIR; idea: Rekarina's notes, 2026-11) The NVIDIA driver's own shader cache, kept beside the game instead of in
   the shared per-user default (Windows: %LOCALAPPDATA%\NVIDIA\DXCache and GLCache, on C:; Linux: ~/.nv), which is 1 GB for every
   program on the machine and, once full, drops entries to make room: Rekarina measured in-play pipeline builds at 533 ms on average
   (2.6 s at most) against 2-5 ms with the cache moved and enlarged. Our own VkPipelineCache (vk_draw.cpp pcache_init) holds what the
   driver hands back to it, ~1.1 GB, but the driver reports most precompiled pipelines as "not found in the app's cache" (~460 of
   ~12,900 here) and serves them from its own, so a driver cache that was evicted still costs a compile.
   Set before anything loads Vulkan (the driver reads these when its library is loaded): HL_NV_CACHE_DIR=1 the folder
   nv_shader_cache in the game's folder, =<path> that folder, unset or 0 off (off until measured). On NVIDIA only (its driver's
   library is there), and never over a value the environment already sets. __GL_SHADER_DISK_CACHE_SIZE 4 GB: four times the
   pipeline cache's size, so a driver update's new entries (they are keyed by driver version, the old ones stay) and the game's own
   do not push each other out; SKIP_CLEANUP=1 stops the driver deleting entries to stay under the size, which is what evicted ours. */
static int nvidia_driver_present(void) {
#ifdef _WIN32
    char sys[MAX_PATH + 32];
    const UINT n = GetSystemDirectoryA(sys, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    strcat(sys, "\\nvapi64.dll");
    return GetFileAttributesA(sys) != INVALID_FILE_ATTRIBUTES;
#else
    return access("/proc/driver/nvidia/version", F_OK) == 0;
#endif
}
static void nv_cache_env(void) {
    const char *want = getenv("HL_NV_CACHE_DIR");
    if (!want || !*want || !strcmp(want, "0")) return;
    if (!nvidia_driver_present()) {
        env_note("env: HL_NV_CACHE_DIR set, but no NVIDIA driver here: left alone");
        return;
    }
    if (getenv("__GL_SHADER_DISK_CACHE_PATH")) {
        env_note("env: HL_NV_CACHE_DIR: __GL_SHADER_DISK_CACHE_PATH is set already (%s): left alone", getenv("__GL_SHADER_DISK_CACHE_PATH"));
        return;
    }
    char dir[MAX_PATH + 32];
    if (!strcmp(want, "1")) {
        DWORD n = hos_game_path_a(dir, MAX_PATH);
        while (n && dir[n - 1] != 92 && dir[n - 1] != 47) n--;
        if (!n || n + 20 >= sizeof dir) return;
        memcpy(dir + n, "nv_shader_cache", 16);
    } else {
        if (strlen(want) >= MAX_PATH) return;
        snprintf(dir, sizeof dir, "%s", want);
    }
#ifdef _WIN32
    CreateDirectoryA(dir, NULL);
    char kv[MAX_PATH + 64];
    snprintf(kv, sizeof kv, "__GL_SHADER_DISK_CACHE_PATH=%s", dir);
    _putenv(kv);
    SetEnvironmentVariableA("__GL_SHADER_DISK_CACHE_PATH", dir);
    if (!getenv("__GL_SHADER_DISK_CACHE_SIZE")) {
        _putenv("__GL_SHADER_DISK_CACHE_SIZE=4294967296");
        SetEnvironmentVariableA("__GL_SHADER_DISK_CACHE_SIZE", "4294967296");
    }
    if (!getenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP")) {
        _putenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1");
        SetEnvironmentVariableA("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1");
    }
#else
    mkdir(dir, 0755);
    setenv("__GL_SHADER_DISK_CACHE_PATH", dir, 1);
    setenv("__GL_SHADER_DISK_CACHE_SIZE", "4294967296", 0);
    setenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1", 0);
#endif
    env_note("env: the NVIDIA driver's shader cache is %s (HL_NV_CACHE_DIR; 4 GB, no cleanup)", dir);
}

/* (RADEON1, the diagnostic build; host/hos_v043.h) RX_VK_V043=1 / RX_VK_V043_GROUPS=<groups> in hookshot_env.txt or the environment:
   the old value of every switch that changed since v0.4.3, unless the switch is set already. Each one set is logged. After
   load_hookshot_env, before order_thread_default (it reads RX_VK_ORDER_THREAD). */
static int v043_is_set(const char *name) { return getenv(name) != NULL; }
static void v043_defaults(void) {
    const HosV043Entry *plan[HOS_V043_N];
    const char *all = getenv("RX_VK_V043"), *groups = getenv("RX_VK_V043_GROUPS");
    const size_t n = hos_v043_plan(all, groups, v043_is_set, plan, HOS_V043_N);
    if (!hos_v043_flag(all) && !(groups && *groups)) return;
    env_note("diag: RX_VK_V043=%s RX_VK_V043_GROUPS=%s: the old (v0.4.3) behaviours of the groups asked for, %zu switches set by it; crash report on (the markers are not turned on: RX_VK_CHECKPOINTS)",
             all ? all : "-", groups ? groups : "-", n);
    for (size_t i = 0; i < n; i++) {
        char kv[96];
        snprintf(kv, sizeof kv, "%s=%s", plan[i]->name, plan[i]->value);
#ifdef _WIN32
        _putenv(kv);
#else
        setenv(plan[i]->name, plan[i]->value, 0);
#endif
        env_note("diag: V043 group %s sets %s", plan[i]->group, kv);
    }
}

static void load_hookshot_env(void) {
    char path[MAX_PATH + 32];
    const char *other = getenv("HOS_ENV_FILE");
    if (other && *other) {
        snprintf(path, sizeof path, "%s", other);
    } else {
        DWORD n = hos_game_path_a(path, MAX_PATH);
        while (n && path[n - 1] != 92 && path[n - 1] != 47) n--;
        memcpy(path + n, "hookshot_env.txt", 17);
    }
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s += 3;   /* (Notepad's BOM) */
        while (*s == ' ' || *s == 9) s++;
        size_t len = strlen(s);
        while (len && (s[len - 1] == 10 || s[len - 1] == 13 || s[len - 1] == ' ' || s[len - 1] == 9)) s[--len] = 0;
        if (!len || *s == '#' || !strchr(s, '=')) continue;
        char *eq = strchr(s, '=');
        *eq = 0;
        if (!(other && *other) && !env_line_allowed(s, eq + 1)) {
            env_note("env: hookshot_env.txt: %s left out (only the game's switches, and no paths, are taken from it)", s);
            continue;
        }
        {   /* (the file wins over the environment: say which keys it set, and over what) */
            const char *old = getenv(s);
            if (old && strcmp(old, eq + 1)) env_note("env: hookshot_env.txt sets %s=%s over the environment's %s", s, eq + 1, old);
            else env_note("env: hookshot_env.txt sets %s=%s", s, eq + 1);
        }
#ifdef _WIN32
        *eq = '=';
        _putenv(s);
#else
        setenv(s, eq + 1, 1);
#endif
    }
    fclose(f);
}

uint64_t hos_reserved_cpus(void);   /* hos_thread.c */
/* (DECOUPLE3, docs/research/decouple-cross-frame.md 4.9) The order thread (RX_VK_ORDER_THREAD: the replay's submits and presents on
   one ordered thread, the game's threads go on after the capture; PC 3050 +9.6% Kokiri, +9% Hyrule, +5% Market, matrix82) on where
   the host keeps a core for the replay (hos_reserved_cpus: 8 or more logical processors, 4 or more of the fastest kind), the core
   it is pinned to: it takes ~75% of one (hT2). Elsewhere it would take that share from the game's threads: off.
   RX_VK_ORDER_THREAD=0 in hookshot_env.txt or the environment: off, =1: on anywhere. After hookshot_env.txt (its
   HOS_RESERVE_CORE=0 counts, and hos_reserved_cpus keeps its first answer); the host's readers of the switch (nvn_native.c) and
   the renderer's read the same variable later, so they agree.
   It was off by default from 26 Nov 2026 (one-frame brightness flashes while the camera moved; docs/research/measures-2026-11-26.md);
   their cause is fixed (RX_VK_RB_C0_KEEP, docs/research/measures-2026-11-27.md section 4.5). ON BY DEFAULT AGAIN since 27 Nov
   2026 (the owner's decision after the test build v0.4.4-test2 and the PC 3050's pairs: the Market at a 60 limit 57.0 -> 59.5 fps,
   frames of 20-33 ms 12 % -> 5 %): the rule above decides unless HL_ORDER_THREAD_AUTO=0 says not to; RX_VK_ORDER_THREAD=0 / =1
   still win */
static void order_thread_default(void) {
    if (getenv("HL_ORDER_THREAD_AUTO") && atoi(getenv("HL_ORDER_THREAD_AUTO")) == 0) return;
    if (getenv("RX_VK_ORDER_THREAD") || !hos_reserved_cpus()) return;
#ifdef _WIN32
    _putenv("RX_VK_ORDER_THREAD=1");
#else
    setenv("RX_VK_ORDER_THREAD", "1", 0);
#endif
    env_note("env: RX_VK_ORDER_THREAD=1: a core is kept for the replay, the order thread is on (RX_VK_ORDER_THREAD=0: off)");
}

#ifdef __linux__
#include "hos_submit_thread.h"
/* (Linux) Mesa's submit thread (hos_submit_thread.h): decided in main() after load_hookshot_env (the switch may come from
   hookshot_env.txt) and before the first thread (SDL's, the log's, the game's): the setenv is not safe once another thread can
   getenv. The variable stays set for the process. The note goes to the log after its first line (game_main), and to the Vulkan
   back end, which says whether the device it picked is RADV (hos_posix_submit_thread_note, vk_main.cpp create_device) */
static char submit_thread_note[192];
const char *hos_posix_submit_thread_note(void) { return submit_thread_note; }

static void submit_thread_at_start(void) {
    const char *mesa = getenv("MESA_VK_ENABLE_SUBMIT_THREAD");
    const char *user = hos_submit_thread_user_value(mesa, getenv(HOS_SUBMIT_THREAD_MARK));
    if (mesa && !user) unsetenv("MESA_VK_ENABLE_SUBMIT_THREAD");   /* (inherited from a HeyListen: decided again here) */
    unsetenv(HOS_SUBMIT_THREAD_MARK);
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const unsigned threads = online > 0 ? (unsigned)online : 1u;
    const HosSubmitThread c =
        hos_submit_thread_decide(hos_drm_has_amdgpu("/sys/class/drm"), user, getenv("RX_VK_RADV_SUBMIT_THREAD"), threads);
    char *n = submit_thread_note;
    const size_t cap = sizeof submit_thread_note;
    switch (c) {
    case HOS_SUBMIT_THREAD_ON:
    case HOS_SUBMIT_THREAD_FORCED:
        setenv("MESA_VK_ENABLE_SUBMIT_THREAD", "1", 1);
        setenv(HOS_SUBMIT_THREAD_MARK, "1", 1);
        /* (the device is not picked yet: beside an AMD card another Mesa GPU's queues (ANV) get it too) */
        if (c == HOS_SUBMIT_THREAD_ON)
            snprintf(n, cap, "on: %u threads (RX_VK_RADV_SUBMIT_THREAD=0: off); it reaches any other Mesa GPU's queues too", threads);
        else snprintf(n, cap, "on: RX_VK_RADV_SUBMIT_THREAD=1 (%u threads); it reaches any other Mesa GPU's queues too", threads);
        break;
    case HOS_SUBMIT_THREAD_FEW_THREADS:
        snprintf(n, cap, "off: %u threads, below %u (RX_VK_RADV_SUBMIT_THREAD=1: on)", threads, HOS_SUBMIT_THREAD_MIN_THREADS);
        break;
    case HOS_SUBMIT_THREAD_SWITCH_OFF: snprintf(n, cap, "off: RX_VK_RADV_SUBMIT_THREAD=0 (Mesa's own choice)"); break;
    case HOS_SUBMIT_THREAD_USER_SET: snprintf(n, cap, "left as the user set it: MESA_VK_ENABLE_SUBMIT_THREAD=%.60s", user); break;
    case HOS_SUBMIT_THREAD_NO_AMDGPU: n[0] = 0; break;   /* (no AMD card: nothing to say) */
    }
}
/* (Linux) RADV_FORCE_VRS_CONFIG_FILE dropped before anything loads Vulkan. The Steam Deck's Game Mode sets it for Steam and
   everything it starts, naming a file it writes the Half Rate Shading rate to (/tmp/radv_vrs.<random>, "1x1" when off). While
   that file exists RADV forces VRS for the device and puts it into every graphics pipeline's key, so nothing built without it
   is found, in the driver's cache or ours: a start from Game Mode compiled all the preparation's pipelines again (about 20 a
   second on a Deck, 25-30 minutes) where one from the desktop loads them in seconds. Dropped only when it names a file that
   exists, which is when RADV reads it; no other driver reads it. RX_VK_HALF_RATE_SHADING=1 keeps it. RADV_FORCE_VRS, a rate
   someone set by hand, is never touched. Decided in main() beside submit_thread_at_start (the setenv is safe only while this
   is the one thread); the note goes to stderr now and to the game's log once it is open (game_main) */
static char driver_env_said[1024];
static void driver_env_choose(void) {
    const char *file = getenv("RADV_FORCE_VRS_CONFIG_FILE");
    struct stat st;
    if (!file || !*file || stat(file, &st) != 0) return;
    const char *keep = getenv("RX_VK_HALF_RATE_SHADING");
    if (keep && !strcmp(keep, "1")) {
        snprintf(driver_env_said, sizeof driver_env_said,
                 "vk: RADV_FORCE_VRS_CONFIG_FILE kept (RX_VK_HALF_RATE_SHADING=1): Steam's Half Rate Shading reaches the game, "
                 "and RADV gives every graphics pipeline another key than the preparation's, so they are compiled again");
    } else {
        snprintf(driver_env_said, sizeof driver_env_said,
                 "vk: RADV_FORCE_VRS_CONFIG_FILE=%.300s dropped: with it RADV gives every graphics pipeline another key than the "
                 "preparation's and compiles them all again; Steam's Half Rate Shading has no effect here "
                 "(RX_VK_HALF_RATE_SHADING=1 keeps it)", file);
        unsetenv("RADV_FORCE_VRS_CONFIG_FILE");
    }
    fprintf(stderr, "%s\n", driver_env_said);
}
/* (Linux, an AMD card) RADV_PERFTEST=nosam before anything loads Vulkan. With resizable BAR RADV puts its command streams and
   upload buffers in VRAM ("SAM"), and the replay thread writes every frame's commands there across PCIe. On an RX 9070 XT with
   resizable BAR on, suite cl42: the replay thread 5.65 -> 5.37 ms a frame in Kokiri Forest (127.9 -> 131.2 fps) and 7.34 ->
   6.90 ms in Zora's Domain (116.0 -> 119.3 fps), 4 rounds of 4 each. Set only when RADV_PERFTEST is unset: a value the
   user gave is kept as it is. RX_VK_RADV_SAM=1 leaves RADV's own choice. Decided in main() beside driver_env_choose (the
   setenv is safe only while this is the one thread); the note goes to stderr now and to the game's log once it is open */
static char radv_sam_said[256];
static void radv_sam_choose(void) {
    if (!hos_drm_has_amdgpu("/sys/class/drm")) return;
    const char *keep = getenv("RX_VK_RADV_SAM");
    const char *user = getenv("RADV_PERFTEST");
    if (keep && !strcmp(keep, "1"))
        snprintf(radv_sam_said, sizeof radv_sam_said,
                 "env: RADV's command streams left where RADV puts them (RX_VK_RADV_SAM=1)");
    else if (user && *user)
        snprintf(radv_sam_said, sizeof radv_sam_said, "env: RADV_PERFTEST=%.120s left as the user set it", user);
    else {
        setenv("RADV_PERFTEST", "nosam", 1);
        snprintf(radv_sam_said, sizeof radv_sam_said,
                 "env: RADV_PERFTEST=nosam: RADV's command streams in system memory, not VRAM (RX_VK_RADV_SAM=1: RADV's choice)");
    }
    fprintf(stderr, "%s\n", radv_sam_said);
}
#endif

int hos_oot_protect_hearts;
volatile int hos_oot_live_action;   /* (test runs) the live input file's "!cheat <action>": host/nn_hid.c */

int hos_oot_hearts_enabled(void) {
    int rx_option(int id, int otherwise);
    const int menu = rx_option(HOS_OPT_CHEAT_HEARTS, -1);
    return menu < 0 ? hos_oot_protect_hearts : menu;
}

int hos_oot_is_player(Ctx *c, uint64_t actor) {
    if (recomp_load64(c, actor) != 0x84b6c460ULL) return 0;
    // Other actors share this vtable. The actor's resource record identifies Link.
    const uint64_t resource = recomp_load64(c, actor + 16);
    return resource && recomp_load32(c, resource + 88) == 0x79616c50 &&
           recomp_load16(c, resource + 92) == 0x7265 &&
           recomp_load8(c, resource + 94) == 0;
}

#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
/* OneShotAddOrRemovePouchContent (f_828d4a70) for one pouch content by actor name: delta > 0 adds, < 0 removes.
   Returns the event status (top bits of the result word), or -1 when the pouch is not ready. */
static int oot_pouch_change(Ctx *c, const char *name, int delta) {
    const uint64_t pouch_singleton = recomp_load64(c, 0x84c9e0d0ULL);
    const uint64_t state_singleton = recomp_load64(c, 0x84c9e2a8ULL);
    const uint64_t actor_db = recomp_load64(c, 0x84eb6888ULL);
    const uint64_t actor_info = recomp_load64(c, 0x84e8c060ULL);
    A64Fn edit = a64_lookup(0x828d4a70ULL);
    if (!edit || !pouch_singleton || !recomp_load64(c, pouch_singleton) ||
        !state_singleton || !recomp_load64(c, state_singleton) || !actor_db || !actor_info || !delta ||
        strlen(name) >= 0x60) return -1;

    // OneShotAddOrRemovePouchContent reads the event parameters through pointers.
    const Ctx saved = *c;
    const uint64_t event = (c->x[31] - 0xe0) & ~0xfULL;
    memset(A64_PTR(event), 0, 0xe0);
    memcpy(A64_PTR(event + 0x80), name, strlen(name) + 1);
    recomp_store64_sp(c, event + 0x20, event + 0x60);
    recomp_store64_sp(c, event + 0x30, event + 0x70);
    recomp_store64_sp(c, event + 0x38, event + 0x68);
    recomp_store64_sp(c, event + 0x48, event + 0x74);
    recomp_store64_sp(c, event + 0x50, event + 0x74);
    recomp_store64_sp(c, event + 0x60, event + 0x80);
    recomp_store64_sp(c, event + 0x68, 0x83f0a6d8ULL); // Script
    recomp_store32_sp(c, event + 0x70, (uint32_t)delta);
    c->x[31] = event;
    c->x[0] = event;
    edit(c);
    const int result = (int)(recomp_load32(c, event + 0x18) >> 30);
    *c = saved;
    return result;
}

/* QueryGetPouchContentNumByActorName (f_82a3c260): f_805b63e0(pouch manager, &name, 0, 0) counts one content. */
static int oot_pouch_count(Ctx *c, const char *name) {
    const uint64_t manager = recomp_load64(c, 0x84e98e28ULL);
    A64Fn count = a64_lookup(0x805b63e0ULL);
    if (!manager || !count || strlen(name) >= 0x60) return -1;
    const Ctx saved = *c;
    const uint64_t frame = (c->x[31] - 0x80) & ~0xfULL;
    memcpy(A64_PTR(frame + 0x10), name, strlen(name) + 1);
    recomp_store64_sp(c, frame, frame + 0x10);
    c->x[31] = frame;
    c->x[0] = manager, c->x[1] = frame, c->x[2] = 0, c->x[3] = 0;
    count(c);
    const int n = (int)(int32_t)c->x[0];
    *c = saved;
    return n;
}

static void oot_edit_pouch(Ctx *c, int action) {
    static const char *const items[] = {
        "Item_DekuSeed", "Item_DekuNut", "Item_DekuStick", "Item_Bomb", "Item_Arrow_Normal"
    };
    const unsigned item = (unsigned)(action - 200) / 32;
    const int delta = (action - 200) % 32 - 10;
    if (item >= sizeof items / sizeof items[0] || !delta || delta < -10 || delta > 10) return;
    const int result = oot_pouch_change(c, items[item], delta);
    if (result >= 0) hos_log("cheats: pouch %s %+d (event status %d)", items[item], delta, result);
}

/* The Inventory page (gpu/vk/oot_cheat_items.h): counts go to the menu twice a second, edits come back as actions. */
#define OOT_ITEM_NAME(label, name, kind) name,
#define OOT_ITEM_KIND(label, name, kind) kind,
#define OOT_NO_SECTION(name)
static const char *const oot_item_names[] = {OOT_CHEAT_ITEMS(OOT_NO_SECTION, OOT_ITEM_NAME)};
static const unsigned char oot_item_kinds[] = {OOT_CHEAT_ITEMS(OOT_NO_SECTION, OOT_ITEM_KIND)};
#define OOT_ITEM_COUNT (sizeof oot_item_names / sizeof oot_item_names[0])

static int oot_item_count(Ctx *c, const char *name);

static int oot_gamedata_bool(Ctx *c, uint32_t hash, int *value);
static int oot_gamedata_string(Ctx *c, uint32_t hash, char *buf, size_t size);
static void oot_inventory_refresh(Ctx *c, int64_t now) {
    void rx_option_set(int id, int value);
    static int64_t next;
    static int probed;
    if (now < next) return;
    next = now + 500000000LL;
    {   /* (heylisten) the map Link is in and his age, logged when either changes: where a log's problem happened (the crash
           report's "map" reads the last of these lines) and the performance summary's map */
        static char logged[100];
        char map[80], line[100];
        int child = 1;
        if (oot_gamedata_string(c, 0x1d6189dau, map, sizeof map) && map[0]) {   /* Sequence_CurrentBanc */
            snprintf(line, sizeof line, "%s (%s)", map,
                     oot_gamedata_bool(c, 0xcea220d3u, &child) ? (child ? "child" : "adult") : "age not known");
            /* (a report's log of a long run keeps its last 2 MB, six minutes of it: the map said again each minute, so that
               the newest lines alone name where the player was; the same line as when it changed) */
            static int64_t map_repeat_next;
            if (!strcmp(line, logged) && now >= map_repeat_next) hos_log("map: %s", line), map_repeat_next = now + 60000000000LL;
            if (strcmp(line, logged)) {
                map_repeat_next = now + 60000000000LL;
                hos_log("map: %s", line), snprintf(logged, sizeof logged, "%s", line);
                __atomic_store_n(&map_changed_ns, hos_now_ns(), __ATOMIC_RELAXED);   /* (the crash report: hos_crash_times) */
                AcquireSRWLockExclusive(&map_lock);
                snprintf(map_now, sizeof map_now, "%s", line);
                ReleaseSRWLockExclusive(&map_lock);
            }
        }
        {   /* (heylisten) whether the game is loading a map, for the performance summary's hitch rows (an area change):
               Sequence_IsLoadingBanc, pushed to the renderer when it changes, as the inventory counts are
               (gpu/vk/perf_parts.h's HOS_OPT_PERF_LOADING, vk_menu.cpp's) */
            void rx_option_set(int id, int value);
            static int was = -1;
            int loading = 0;
            if (oot_gamedata_bool(c, 0xef2b60c2u, &loading) && loading) {
                if (was != 1) rx_option_set(91 /* HOS_OPT_PERF_LOADING */, 1);
                was = 1;
            } else if (was == 1) {
                rx_option_set(91 /* HOS_OPT_PERF_LOADING */, 0);
                was = 0;
            }
        }
    }
    for (unsigned i = 0; i < OOT_ITEM_COUNT; i++) rx_option_set(OOT_CHEAT_ITEM_BASE + (int)i, oot_item_count(c, oot_item_names[i]));
    if (!probed && oot_pouch_count(c, "Item_DekuSeed") >= 0) {
        probed = 1;   /* (one line naming every count, both spellings: which names the pouch knows) */
        static const char *const probes[] = {OOT_CHEAT_ITEM_PROBES};
        const unsigned total = (unsigned)(OOT_ITEM_COUNT + sizeof probes / sizeof probes[0]);
        char line[512];
        size_t used = 0;
        for (unsigned i = 0; i < total; i++) {   /* (several short lines: the log cuts long ones) */
            const char *name = i < OOT_ITEM_COUNT ? oot_item_names[i] : probes[i - OOT_ITEM_COUNT];
            used += (size_t)snprintf(line + used, sizeof line - used, " %s=%d", name, oot_pouch_count(c, name));
            if (used > 300 || i + 1 == total) hos_log("cheats: inventory probe:%s", line), used = 0;
        }
    }
}

/* Masks share one slot (the Happy Mask Shop lends one at a time). The game takes "Item_Mask_X" when adding one and
   may keep it as "Armor_Child_Mask_X", so both spellings count and a new mask first returns the one held. */
static int oot_mask_alias(const char *name, char *alias, size_t size) {
    if (!strncmp(name, "Armor_Child_Mask_", 17)) return snprintf(alias, size, "Item_Mask_%s", name + 17), 1;
    return 0;
}

static int oot_item_count(Ctx *c, const char *name) {
    char alias[64];
    const int n = oot_pouch_count(c, name);
    if (!oot_mask_alias(name, alias, sizeof alias)) return n;
    const int m = oot_pouch_count(c, alias);
    return n > m ? n : m;
}

static void oot_inventory_edit(Ctx *c, int action) {
    const unsigned item = (unsigned)(action - OOT_CHEAT_ITEM_ACTION) / 256, op = (unsigned)(action - OOT_CHEAT_ITEM_ACTION) % 256;
    if (item >= OOT_ITEM_COUNT) return;
    const char *name = oot_item_names[item];
    char alias[64];
    const int is_mask = oot_mask_alias(name, alias, sizeof alias);
    const int have = oot_item_count(c, name);
    int delta = 0;
    if (op == 200) delta = have > 0 ? -have : 1;   /* unlock / relock */
    else if (op < 128) delta = (int)op - 64;
    if (!delta || have < 0) return;
    if (is_mask && delta > 0) {   /* return whichever mask is in the slot first */
        for (unsigned i = 0; i < OOT_ITEM_COUNT; i++) {
            char other_alias[64];
            if (i == item || !oot_mask_alias(oot_item_names[i], other_alias, sizeof other_alias)) continue;
            const char *spellings[2] = {oot_item_names[i], other_alias};
            for (unsigned k = 0; k < 2; k++) {
                const int held = oot_pouch_count(c, spellings[k]);
                if (held > 0) hos_log("cheats: inventory returned %s (status %d)", spellings[k], oot_pouch_change(c, spellings[k], -held));
            }
        }
        delta = 1;
    }
    int result = -1;
    if (is_mask && delta < 0) {   /* remove under whichever spelling holds it */
        const char *spellings[2] = {name, alias};
        for (unsigned k = 0; k < 2; k++) {
            const int held = oot_pouch_count(c, spellings[k]);
            if (held > 0) result = oot_pouch_change(c, spellings[k], -held);
        }
    } else {
        result = oot_pouch_change(c, is_mask ? alias : name, delta);   /* (masks are added as Item_Mask_X, as the shop does) */
    }
    hos_log("cheats: inventory %s %+d (had %d, now %d, event status %d)", name, delta, have, oot_item_count(c, name), result);
}

static void oot_set_time(Ctx *c, unsigned hour) {
    // ExecuteWmSetTime passes seconds since midnight to the world manager.
    const uint64_t singleton = recomp_load64(c, 0x84c9e898ULL);
    const uint64_t world = singleton ? recomp_load64(c, singleton) : 0;
    A64Fn set_time = a64_lookup(0x834722d0ULL);
    if (!set_time || !world || !recomp_load64(c, world + 0x510)) {
        hos_log("cheats: world clock unavailable");
        return;
    }
    const Ctx saved = *c;
    c->x[0] = world;
    c->x[1] = hour * 3600;
    set_time(c);
    *c = saved;
    hos_log("cheats: requested %02u:00", hour);
}

/* Cross-map teleport (build e0f3ccfa). Map changes in this game only run through an event: an entrance actor
   requests the Dm_SY_BancChangeGo event with NextBanc / NextStartPos / BootEventName arguments, the event calls
   GameSystemActor's ReserveBancChange, and the sequence's ChangeBancOnEvent loads the map when the event ends.
   This builds the same event request (see work/oot-teleport-research.md). The menu labels in gpu/vk/vk_menu.cpp
   (teleport_names) follow this table's order. */
typedef struct {
    const char *child_banc, *child_start, *child_boot;
    const char *adult_banc, *adult_start, *adult_boot;
} OotDestination;
static const OotDestination oot_destinations[] = {   /* (generated: work/oot-teleport-tools/write_destinations.py) */
    {"KokiriForest_Child", "LostWoodBridge_FrontOfHyruleField", "Dm_SY_BancChangeArrive",
     "KokiriForest_Adult", "LostWoodBridge_FrontOfHyruleField", "Dm_SY_BancChangeArrive"},   /* Kokiri Forest */
    {"HyruleField_Child", "HyruleField_FrontOfLostWoodBridge", "Dm_SY_BancChangeArrive",
     "HyruleField_Adult", "HyruleField_FrontOfLostWoodBridge", "Dm_SY_BancChangeArrive"},   /* Hyrule Field */
    {"KakarikoVillage_Child", "KakarikoVillage_Entrance", "Dm_SY_BancChangeArrive_KakarikoVillage_01",
     "KakarikoVillage_Adult", "KakarikoVillage_Entrance", "Dm_SY_BancChangeArrive_KakarikoVillage_01"},   /* Kakariko Village */
    {"Market_Child", "Market_Entrance", "Dm_SY_BancChangeArrive_Market_02",
     "Market_Adult", "Market_Entrance", "Dm_SY_BancChangeArrive_Market_02"},   /* Market */
    {"HyruleCastle", "HyruleCastle_Entrance", "Dm_SY_BancChangeArrive_HyruleCastle_01",
     "GanonCastle", "GanonCastleEntrance", "Dm_SY_BancChangeArrive_GanonCastle_01"},   /* Hyrule Castle */
    {"LostWood_Child", "LostWood_FrontOfSacredForestMeadow", "Dm_SY_BancChangeArrive_LostWood",
     "LostWood_Adult", "LostWood_FrontOfSacredForestMeadow", "Dm_SY_BancChangeArrive_LostWood"},   /* Lost Woods */
    {"SacredForestMeadow_Child", "OutsideOfForestTemple", "Dm_SY_BancChangeArrive_SacredForestMeadow_01",
     "SacredForestMeadow_Adult", "OutsideOfForestTemple", "Dm_SY_BancChangeArrive_SacredForestMeadow_01"},   /* Sacred Forest Meadow */
    {"HyruleField_Child", "LakeHylia_FromGerudoValley", "Dm_SY_BancChangeArrive_LakeHylia_02",
     "HyruleField_Adult", "LakeHylia_FromGerudoValley", "Dm_SY_BancChangeArrive_LakeHylia_02"},   /* Lake Hylia */
    {"Graveyard_Child", "GraveYard_KakarikoSide", "Dm_SY_BancChangeArrive_Graveyard_01",
     "Graveyard_Adult", "GraveYard_KakarikoSide", "Dm_SY_BancChangeArrive_Graveyard_01"},   /* Graveyard */
    {"DeathMountainTrail_Child", "MountainTrail_KakarikoSide", "Dm_SY_BancChangeArrive_DeathMountainTrail_01",
     "DeathMountainTrail_Adult", "MountainTrail_KakarikoSide", "Dm_SY_BancChangeArrive_DeathMountainTrail_01"},   /* Death Mountain Trail */
    {"DeathMountainCrater_Child", "Crater_GoronCitySide", "DeathMountainCrater_Arrive",
     "DeathMountainCrater_Adult", "Crater_GoronCitySide", "DeathMountainCrater_Arrive"},   /* Death Mountain Crater */
    {"GoronCity_Child", "GoronCity_MountainTrailSide", "Dm_SY_BancChangeArrive_GoronCity_01",
     "GoronCity_Adult", "GoronCity_MountainTrailSide", "Dm_SY_BancChangeArrive_GoronCity_01"},   /* Goron City */
    {"ZoraRiver_Child", "ZoraRiver_Entrance", "Dm_SY_BancChangeArrive",
     "ZoraRiver_Adult", "ZoraRiver_Entrance", "Dm_SY_BancChangeArrive"},   /* Zora's River */
    {"ZoraDomain_Child", "ZoraDomain_FromZoraRiver", "Dm_SY_BancChangeArrive",
     "ZoraDomain_Adult", "ZoraDomain_FromZoraRiver", "Dm_SY_BancChangeArrive"},   /* Zora's Domain */
    {"ZoraFountain_Child", "ZoraFountain_FromZoraDomain", "Dm_SY_BancChangeArrive",
     "ZoraFountain_Adult", "ZoraFountain_FromZoraDomain", "Dm_SY_BancChangeArrive"},   /* Zora's Fountain */
    {"GerudoValley_Child", "GerudoValley_Entrance", "FromHyruleField_ArriveGerudoValley",
     "GerudoValley_Adult", "GerudoValley_Entrance", "FromHyruleField_ArriveGerudoValley"},   /* Gerudo Valley */
    {NULL, NULL, NULL,
     "GerudoFortress_Adult", "GerudoFortress_FromHountedWasteland", "Dm_SY_BancChangeArrive_GerudoFortress_02"},   /* Gerudo Fortress */
    {"HountedWasteland_Child", "HountedWasteland_FromGerudoFortress", "FromGerudoFortress_ArriveWateland",
     "HountedWasteland_Adult", "HountedWasteland_FromGerudoFortress", "FromGerudoFortress_ArriveWateland"},   /* Haunted Wasteland */
    {"DesertColossus_Child", "DesertColossus_FromHountedWasteland", "Dm_SY_BancChangeArrive_DesertColossus_01",
     "DesertColossus_Adult", "DesertColossus_FromHountedWasteland", "Dm_SY_BancChangeArrive_DesertColossus_01"},   /* Desert Colossus */
    {"InsideTheDekuTree", "Entrance", "Dm_SY_BancChangeArrive_InsideTheDekuTree_01",
     "InsideTheDekuTree", "Entrance", "Dm_SY_BancChangeArrive_InsideTheDekuTree_01"},   /* Inside the Deku Tree */
    {"DodongoCavern", "DodongoCavern_MountainTrailSide", "Dm_SY_BancChangeArrive",
     "DodongoCavern", "DodongoCavern_MountainTrailSide", "Dm_SY_BancChangeArrive"},   /* Dodongo's Cavern */
    {"InsideJabuJabuBelly", "InsideJabuJabuBelly_FromZoraFountain", "Dm_SY_BancChangeArrive",
     "InsideJabuJabuBelly", "InsideJabuJabuBelly_FromZoraFountain", "Dm_SY_BancChangeArrive"},   /* Jabu-Jabu's Belly */
    {"ForestTemple", "ForestTemple", "Dm_SY_BancChangeArrive",
     "ForestTemple", "ForestTemple", "Dm_SY_BancChangeArrive"},   /* Forest Temple */
    {"FireTemple", "FireTemple", "Dm_SY_BancChangeArrive",
     "FireTemple", "FireTemple", "Dm_SY_BancChangeArrive"},   /* Fire Temple */
    {"WaterTemple", "WaterTemple_FromLakeHylia", "SageOfWater_Arrival_WaterTemple",
     "WaterTemple", "WaterTemple_FromLakeHylia", "SageOfWater_Arrival_WaterTemple"},   /* Water Temple */
    {"ShadowTemple", "Entrance", "ShadowTemple_Arrive",
     "ShadowTemple", "Entrance", "ShadowTemple_Arrive"},   /* Shadow Temple */
    {"SpiritTemple", "SpiritTemple_FromRightHand", "Dm_SY_BancChangeArrive",
     "SpiritTemple", "SpiritTemple_FromRightHand", "Dm_SY_BancChangeArrive"},   /* Spirit Temple */
    {"BottomOfTheWell", "Well_KakarikoSide", "Dm_SY_BancChangeArrive",
     "BottomOfTheWell", "Well_KakarikoSide", "Dm_SY_BancChangeArrive"},   /* Bottom of the Well */
    {"IceCavern", "IceCavern_FromZoraFountain", "SageOfWater_Arrival_IceCavern",
     "IceCavern", "IceCavern_FromZoraFountain", "SageOfWater_Arrival_IceCavern"},   /* Ice Cavern */
    {"GerudoTrainingGround", "GerudoTrainingGround_FromGerudoFortress", "FromGerudoFortress_ArriveTrainingGround",
     "GerudoTrainingGround", "GerudoTrainingGround_FromGerudoFortress", "FromGerudoFortress_ArriveTrainingGround"},   /* Gerudo Training Ground */
    {"InsideGanonCastle", "Entrance", "Dm_SY_BancChangeArrive_InsideGanonCastle_01",
     "InsideGanonCastle", "Entrance", "Dm_SY_BancChangeArrive_InsideGanonCastle_01"},   /* Ganon's Castle */
};
#define OOT_AGE_ACTION 999   /* (the Cheats page's Age row) */
#define OOT_TELEPORT_ACTION 1000   /* (pouch edits use 200 to 348) */
#define OOT_GAMEDATA_SLOT 0x84c9e180ULL   /* GameDataMgr, as ReserveBancChange's readers load it */
#define OOT_EVENTMGR_SLOT 0x84c9e090ULL   /* EventMgr, as SeqOneShotRequestEvent loads it */
#define OOT_EVENT_ARG_SIZE 0x1b20ULL      /* EventRequestArg: SeqOneShotRequestEvent reserves this much stack */

static uint64_t oot_singleton(Ctx *c, uint64_t slot) {
    const uint64_t holder = recomp_load64(c, slot);
    return holder ? recomp_load64(c, holder) : 0;
}

/* GameDataMgr getters by MurMur3 name hash: f_8022d9c0 (bool) and f_80cd0ea0 (String64). 1 when found. */
static int oot_gamedata_bool(Ctx *c, uint32_t hash, int *value) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    A64Fn get = a64_lookup(0x8022d9c0ULL);
    if (!mgr || !get) return 0;
    const Ctx saved = *c;
    const uint64_t out = (c->x[31] - 0x40) & ~0xfULL;
    recomp_store64_sp(c, out, 0);
    c->x[31] = out;
    c->x[0] = mgr, c->x[1] = out, c->x[2] = hash;
    get(c);
    const int found = (int)(c->x[0] & 1);
    *value = recomp_load8(c, out) & 1;
    *c = saved;
    return found;
}

static int oot_gamedata_string(Ctx *c, uint32_t hash, char *buf, size_t size) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    A64Fn get = a64_lookup(0x80cd0ea0ULL);
    buf[0] = 0;
    if (!mgr || !get) return 0;
    const Ctx saved = *c;
    const uint64_t out = (c->x[31] - 0x40) & ~0xfULL;
    recomp_store64_sp(c, out, 0);
    c->x[31] = out;
    c->x[0] = mgr, c->x[1] = out, c->x[2] = hash;
    get(c);
    const int found = (int)(c->x[0] & 1);
    const uint64_t text = recomp_load64(c, out);
    *c = saved;
    if (!found || !text) return 0;
    for (size_t i = 0; i + 1 < size; i++) {
        buf[i] = (char)recomp_load8(c, text + i);
        buf[i + 1] = 0;
        if (!buf[i]) break;
    }
    return 1;
}

/* One argument of an EventRequestArg: the array of 200-byte entries at arg+8, capacity arg+0, count arg+16.
   Entry: +0 type (1 string pointer, 4 bool), +8 name buffer, +16 its capacity, +152 the value. As
   QueryBancChangeEventRequestArg (f_829df380) fills them. A string value is a pointer the request does not copy. */
static int oot_event_arg(Ctx *c, uint64_t arg, const char *name, uint32_t type, uint64_t value) {
    const uint32_t capacity = recomp_load32(c, arg), count = recomp_load32(c, arg + 16);
    if (count >= capacity) return 0;
    const uint64_t entry = recomp_load64(c, arg + 8) + (uint64_t)count * 200;
    const uint64_t name_buf = recomp_load64(c, entry + 8);
    const uint32_t name_cap = recomp_load32(c, entry + 16);
    const size_t length = strlen(name);
    if (!name_buf || length + 1 > name_cap) return 0;
    memcpy(A64_PTR(name_buf), name, length + 1);
    if (type == 4) recomp_store8(c, entry + 152, value & 1);
    else recomp_store64(c, entry + 152, value);
    recomp_store32(c, entry, type);
    recomp_store32(c, arg + 16, count + 1);
    return 1;
}

static struct {
    int64_t requested_at, check_at;
    unsigned destination;
} teleport;

static int oot_teleport(Ctx *c, uint64_t actor, unsigned index) {
    if (index >= sizeof oot_destinations / sizeof oot_destinations[0]) return 0;
    const int64_t now = hos_now_ns();
    if (teleport.requested_at && now - teleport.requested_at < 8000000000LL) {
        hos_log("cheats: teleport ignored, a request is still in progress");
        return 0;
    }
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    A64Fn make_arg = a64_lookup(0x80d99f10ULL), request = a64_lookup(0x80d9a820ULL);
    A64Fn set_link = a64_lookup(0x802dc440ULL), release_link = a64_lookup(0x8022b6f0ULL);
    if (!events || !make_arg || !request || !set_link || !release_link) {
        hos_log("cheats: teleport unavailable (event manager %#llx)", (unsigned long long)events);
        return 0;
    }
    if (recomp_load64(c, events + 104)) {   /* (the Main sequence's "Event" test: an event is playing) */
        hos_log("cheats: teleport waits until the current event ends");
        return 0;
    }
    int loading = 0, child = 1;
    if (oot_gamedata_bool(c, 0xef2b60c2u, &loading) && loading) {   /* Sequence_IsLoadingBanc */
        hos_log("cheats: teleport ignored while a map loads");
        return 0;
    }
    if (!oot_gamedata_bool(c, 0xcea220d3u, &child)) hos_log("cheats: Sequence_IsChildhood not found, using child maps");
    const OotDestination *d = &oot_destinations[index];
    const char *banc = child ? d->child_banc : d->adult_banc;
    const char *start = child ? d->child_start : d->adult_start;
    const char *boot = child ? d->child_boot : d->adult_boot;
    if (!banc) {
        hos_log("cheats: teleport %u has no %s map", index, child ? "child" : "adult");
        return 0;
    }

    /* The event reads its string arguments after this request returns, so they live in memory that stays. */
    static uint64_t strings;
    if (!strings) strings = hos_sys_alloc(512, 16);
    if (!strings) return 0;
    memset(A64_PTR(strings), 0, 512);
    memcpy(A64_PTR(strings), banc, strlen(banc) + 1);
    memcpy(A64_PTR(strings + 128), start, strlen(start) + 1);
    memcpy(A64_PTR(strings + 256), boot, strlen(boot) + 1);

    const char *event_env = getenv("HOS_OOT_TELEPORT_EVENT");
    const char *event = event_env && *event_env ? event_env : "Dm_SY_BancChangeGo";
    const char *starter_env = getenv("HOS_OOT_TELEPORT_STARTER");
    const int with_starter = !(starter_env && !strcmp(starter_env, "0"));

    const Ctx saved = *c;
    const uint64_t arg = (c->x[31] - OOT_EVENT_ARG_SIZE - 0x100) & ~0xfULL;
    c->x[31] = arg;
    c->x[0] = arg;
    make_arg(c);
    int ok = 1;
    {   /* the event's name: arg+6800 points at its buffer, arg+6808 the capacity */
        const uint64_t buf = recomp_load64(c, arg + 6800);
        const uint32_t cap = recomp_load32(c, arg + 6808);
        if (!buf || strlen(event) + 1 > cap) ok = 0;
        else memcpy(A64_PTR(buf), event, strlen(event) + 1);
    }
    ok = ok && oot_event_arg(c, arg, "NextBanc", 1, strings);
    ok = ok && oot_event_arg(c, arg, "NextStartPos", 1, strings + 128);
    ok = ok && oot_event_arg(c, arg, "BootEventName", 1, strings + 256);
    ok = ok && oot_event_arg(c, arg, "IsCheckAir", 4, 0);
    if (ok && with_starter) {   /* the starter actor (arg+0x1950), as OneShotEventMemberRequestEventByEventName sets it */
        c->x[31] = arg;
        c->x[0] = arg + 0x1950, c->x[1] = actor, c->x[2] = 0;
        set_link(c);
    }
    uint64_t result = 0;
    if (ok) {
        c->x[31] = arg;
        c->x[0] = events, c->x[1] = arg;
        request(c);
        result = c->x[0];
    }
    /* SeqOneShotRequestEvent's cleanup of the arg's two actor links */
    for (unsigned i = 0; i < 2; i++) {
        const uint64_t link = arg + (i ? 0x1950 : 0x1968);
        recomp_store64(c, link, 0x84994b20ULL);
        c->x[31] = arg;
        c->x[0] = link;
        release_link(c);
    }
    *c = saved;
    teleport.requested_at = now;
    teleport.check_at = now + 1500000000LL;
    teleport.destination = index;
    hos_log("cheats: teleport %s to %s at %s (boot %s, event %s, starter %d): request %s, result %#llx",
            child ? "child" : "adult", banc, start, boot, event, with_starter, ok ? "sent" : "not built",
            (unsigned long long)result);
    return ok;   /* (sent; the request's own result is only logged) */
}

/* Writes a GameData bool directly: GameDataMgr+32 is the (hash, index) table (+44 its size), the bools are 24-byte
   entries at GameDataMgr+24 (+16 their count) with the value at +22, as f_8022d9c0 reads them. 1 when found. */
static int oot_gamedata_set_bool(Ctx *c, uint32_t hash, int value) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    if (!mgr) return 0;
    const uint64_t table = recomp_load64(c, mgr + 32);
    const uint32_t size = recomp_load32(c, mgr + 44);
    if (!table || !size) return 0;
    for (uint32_t probe = 0, slot = hash % size; probe < size; probe++, slot = (slot + 1) % size) {
        const uint32_t key = recomp_load32(c, table + slot * 8ULL);
        if (!key) return 0;
        if (key != hash) continue;
        const uint32_t index = recomp_load32(c, table + slot * 8ULL + 4), count = recomp_load32(c, mgr + 16);
        if (index >= count) return 0;
        recomp_store8(c, recomp_load64(c, mgr + 24) + index * 24ULL + 22, value ? 1 : 0);
        return 1;
    }
    return 0;
}

/* Age toggle: flips Sequence_IsChildhood (what the Temple of Time event sets) and reloads the current map, or the
   Market when this map is not in oot_destinations, through the teleport so the other age's map and Link load. */
static void oot_toggle_age(Ctx *c, uint64_t actor) {
    int child = 1;
    if (!oot_gamedata_bool(c, 0xcea220d3u, &child)) {
        hos_log("cheats: age toggle: Sequence_IsChildhood not found");
        return;
    }
    char current[80];
    oot_gamedata_string(c, 0x1d6189dau, current, sizeof current);   /* Sequence_CurrentBanc */
    unsigned target = 3;   /* Market (the Temple of Time is in it) */
    for (unsigned i = 0; i < sizeof oot_destinations / sizeof oot_destinations[0]; i++) {
        const OotDestination *d = &oot_destinations[i];
        const char *other = child ? d->adult_banc : d->child_banc;
        if (other && ((d->child_banc && !strcmp(d->child_banc, current)) || (d->adult_banc && !strcmp(d->adult_banc, current)))) {
            target = i;
            break;
        }
    }
    if (!oot_gamedata_set_bool(c, 0xcea220d3u, !child)) {
        hos_log("cheats: age toggle: could not write Sequence_IsChildhood");
        return;
    }
    hos_log("cheats: age toggle: %s -> %s, reloading via destination %u (current map \"%s\")",
            child ? "child" : "adult", child ? "adult" : "child", target, current);
    if (!oot_teleport(c, actor, target)) {
        oot_gamedata_set_bool(c, 0xcea220d3u, child);
        hos_log("cheats: age toggle undone, the map change was not requested");
    }
}

static void oot_teleport_followup(Ctx *c) {
    if (!teleport.check_at || hos_now_ns() < teleport.check_at) return;
    teleport.check_at = 0;
    char next[80], current[80];
    oot_gamedata_string(c, 0xee27bf71u, next, sizeof next);     /* Sequence_ReservedNextBanc */
    oot_gamedata_string(c, 0x1d6189dau, current, sizeof current);   /* Sequence_CurrentBanc */
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    hos_log("cheats: teleport check: reserved \"%s\", current \"%s\", event playing %d", next, current,
            events && recomp_load64(c, events + 104) ? 1 : 0);
}

static uint64_t oot_gameplay_view(Ctx *c) {
    const uint64_t singleton = recomp_load64(c, 0x84ca6bc0ULL);
    const uint64_t manager = singleton ? recomp_load64(c, singleton) : 0;
    const uint64_t cameras = manager && recomp_load32(c, manager + 32) ? recomp_load64(c, manager + 40) : 0;
    const uint64_t camera = cameras ? recomp_load64(c, cameras) : 0;
    return camera ? recomp_load64(c, camera + 120) : 0;
}

static float oot_load_float(Ctx *c, uint64_t addr) {
    const uint32_t bits = recomp_load32(c, addr);
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static _Thread_local uint64_t flight_transform_controller;
static _Thread_local uint64_t flight_pose_actor;
static _Thread_local float flight_transform_yaw;
static int64_t flight_player_seen;
static int64_t play_began;   /* (the first time the player ran, hos_now_ns clock; 0 before) */
/* (OLD1, the crash report: host/mkw_glue.c "CRASH: play:") seconds since play began and since the map last changed, -1 for
   never; the map's name as the "map:" line gives it. Read on the crash path: two atomic loads and a copy, no lock (a crash
   inside the map lock must not wait for it; the copy may be torn at worst) */
void hos_crash_times(double *since_play, double *since_map, char *map, size_t cap) {
    const int64_t now = hos_now_ns(), p = __atomic_load_n(&play_began, __ATOMIC_RELAXED),
                  m = __atomic_load_n(&map_changed_ns, __ATOMIC_RELAXED);
    *since_play = p ? (double)(now - p) / 1e9 : -1;
    *since_map = m ? (double)(now - m) / 1e9 : -1;
    if (cap) {
        size_t i = 0;
        for (; i + 1 < cap && i < sizeof map_now && map_now[i]; i++) map[i] = map_now[i];
        map[i] = 0;
    }
}
static int64_t process_start_ns;   /* (hos_now_ns when main began) */

/* First person, the Gameplay page's First person row (HL_OPT_FIRST_PERSON). The player's update keeps Link's place, facing
   and eye height for the view (oot_build_free_view, which puts the eye there) and hides his head while it is on.

   The head is hidden the way the game's own AI node OneshotModelSetMaterialVisible does it (its execute at main+0x29637f0):
   components (actor+624) +8 is a component whose getter (vtable +248) gives the model holder (the default getter, the GOT slot
   0x84cd9d58, returns component+24); the holder's +40 is an array of model slots, each slot's first word a model. On a model,
   vtable +208 (model, &name) is a material's index (negative: none) and vtable +456 (model, index, visible) shows or hides it.
   The head is the face, eyes, eyebrows, eyelashes, teeth and front hair of the body model (Player_Child / Player_Adult) and the
   hair model (Armor_*_Default_Head, Mt_Hair); the hat is the tunic's material and stays (22 materials on the child, logged
   at the first hide). */
static volatile float fp_link[3], fp_link_yaw, fp_eye_height = 1.15f;
static volatile int fp_link_known;
static volatile int fp_head_ready;   /* (the head hidden in this stretch of first person: the view waits for it) */
static volatile int fp_head_scaled;   /* (the head bone is at scale 0 now: the eye can sit at his eyes) */

static const char *const kHeadMaterials[] = {"Mt_Face", "Mt_Face_Eyelid", "Mt_Face_SoftEdge", "Mt_Eye_Inner", "Mt_Eye_Outer",
    "Mt_Eyebrow", "Mt_Eyelashes", "Mt_Eyelashes_01", "Mt_Eyelashes_02", "Mt_Eyelashes_03", "Mt_Eyeshadow", "Mt_EyeShadow_test",
    "Mt_Teeth", "Mt_Hairs", "Mt_Hair"};

static int fp_in_main(uint64_t a) { return a >= 0x80020000ULL && a < 0x85020000ULL; }
extern uint64_t hos_heap_size;
/* A guest range that may be read: 8-byte aligned, all n bytes inside the heap or inside main (a guest address elsewhere, or
   one the end of a range cuts, is not mapped: a read there is a host fault). Every pointer followed while an object is only
   a guess goes through this first */
static int fp_rd(uint64_t a, uint64_t n) {
    if (a & 7) return 0;
    if (a >= HOS_HEAP_BASE) return a < HOS_HEAP_BASE + hos_heap_size && n <= HOS_HEAP_BASE + hos_heap_size - a;
    return a >= 0x80020000ULL && a < 0x85020000ULL && n <= 0x85020000ULL - a;
}

/* a guest call with the stack at sp and up to three arguments: x0 after it, in *ret; 0 when the function is not known */
static int fp_guest_call(Ctx *c, uint64_t fn, uint64_t sp, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t *ret) {
    const uint64_t args[3] = {a0, a1, a2};
    return hl_game_call(c, fn, sp, args, 3, ret);   /* (the call bridge, host/hl_guest.h) */
}

/* Shows or hides the named materials on each of an actor's models; how many were set (visible < 0: only looked up, how many
   are there) */
static int fp_set_materials_on(Ctx *c, uint64_t components, const char *const *names, unsigned count, int visible, int log,
                               const char *what, const char *only_with);
static int fp_set_materials(Ctx *c, uint64_t components, const char *const *names, unsigned count, int visible, int log,
                            const char *what) {
    return fp_set_materials_on(c, components, names, count, visible, log, what, NULL);
}
/* (only_with: only the models that have a material of that name; NULL every model) */
static int fp_set_materials_on(Ctx *c, uint64_t components, const char *const *names, unsigned count, int visible, int log,
                               const char *what, const char *only_with) {
    if (!fp_rd(components + 8, 8)) return 0;
    const uint64_t comp = recomp_load64(c, components + 8);
    if (!comp || !fp_rd(comp, 32) || !fp_in_main(recomp_load64(c, comp))) return 0;
    if (!fp_rd(recomp_load64(c, comp) + 248, 8)) return 0;
    const uint64_t getter = recomp_load64(c, recomp_load64(c, comp) + 248);
    const uint64_t scratch = (c->x[31] - 256) & ~15ULL;   /* (below the guest stack: the name's pointer, then the name) */
    uint64_t holder = 0;
    if (getter == recomp_load64(c, 0x84cd9d58ULL)) holder = recomp_load64(c, comp + 24);
    else if (!fp_guest_call(c, getter, scratch - 16, comp, 0, 0, &holder)) return 0;
    const uint64_t slots = holder && fp_rd(holder + 40, 8) ? recomp_load64(c, holder + 40) : 0;
    if (!slots || !fp_rd(slots, 16 * 8)) return 0;   /* (a holder or a slot list that is not in the heap: not a model list) */
    int set = 0;
    for (int i = 0; i < 16; i++) {
        const uint64_t slot = recomp_load64(c, slots + i * 8);
        const uint64_t model = slot && fp_rd(slot, 8) ? recomp_load64(c, slot) : 0;
        if (!model || !fp_rd(model, 8)) break;
        const uint64_t vt = recomp_load64(c, model);
        if (!fp_in_main(vt) || !fp_rd(vt + 208, 8) || !fp_rd(vt + 456, 8)) break;
        if (only_with) {   /* (the model counts only if it has that material) */
            const size_t len = strlen(only_with);
            for (size_t k = 0; k <= len; k++) recomp_store8_sp(c, scratch + 16 + k, (uint8_t)only_with[k]);
            recomp_store64_sp(c, scratch, scratch + 16);
            uint64_t index = ~0ULL;
            const int has = fp_guest_call(c, recomp_load64(c, vt + 208), scratch - 16, model, scratch, 0, &index) &&
                            !(index & 0x80000000u);
            if (log) hos_log("first person: model %d (vtable %#llx): %s %s", i, (unsigned long long)vt, has ? "has" : "has no", only_with);
            if (!has) continue;
        }
        int found = 0;
        for (unsigned n = 0; n < count; n++) {
            const char *name = names[n];
            const size_t len = strlen(name);
            for (size_t k = 0; k <= len; k++) recomp_store8_sp(c, scratch + 16 + k, (uint8_t)name[k]);
            recomp_store64_sp(c, scratch, scratch + 16);
            uint64_t index = ~0ULL;
            if (!fp_guest_call(c, recomp_load64(c, vt + 208), scratch - 16, model, scratch, 0, &index) || (index & 0x80000000u))
                continue;
            if (visible >= 0)
                fp_guest_call(c, recomp_load64(c, vt + 456), scratch - 16, model, (uint32_t)index, visible ? 1 : 0, NULL);
            found++;
        }
        if (log)
            hos_log("first person: model %d (vtable %#llx): %d %s materials %s", i, (unsigned long long)vt, found, what,
                    visible ? "shown" : "hidden");
        set += found;
    }
    return set;
}
static int fp_set_head_visible(Ctx *c, uint64_t components, int visible, int log) {
    return fp_set_materials(c, components, kHeadMaterials, sizeof kHeadMaterials / sizeof kHeadMaterials[0], visible, log,
                            "head");
}

static const char *const kNaviMaterials[] = {"Mt_Body", "Mt_Body_AlphaMask", "Mt_Wings"};
/* Navi, kept out of the eye: she hovers by Link's head, so in first person her glowing body and wings filled the view. Here
   she is a second actor of Link's own class (the same vtable), beside him, whose models carry her wings (Link's own models
   have no Mt_Wings). The movement update runs for Link only, so she is looked for from him (fp_navi_search): the 8-byte
   words of his actor (0x2000 bytes) and components (0x400), and one step further from each object found there, are taken
   as pointers. An object counts only if it is in the heap, starts with a vtable in main, has components (+624) whose model
   component (+8) is of the class Link's is (the same getter at its vtable +248: no other code is called on a guess), and
   stands within 5 m of Link (+796); then its models are asked, look-up only, for a material named Mt_Wings. The first
   such object is hers. While first person is on, her materials (Mt_Body, Mt_Body_AlphaMask, Mt_Wings) are hidden on that
   actor's models that have Mt_Wings, and nowhere else; her place is not known, so she is hidden all the time in first
   person, not only near the eye, and shown again when it is off. Her light (a small glow) stays. */
static const char *const kNaviWings[] = {"Mt_Wings"};
static volatile uint64_t fp_navi_vt, fp_navi_found;
static int fp_heap_ptr(uint64_t a) { return !(a & 7) && a >= HOS_HEAP_BASE && a + 0x1000 < HOS_HEAP_BASE + hos_heap_size; }
/* (one search's account: the objects that reached a model look-up, at most kNaviLookups of them, each once) */
enum { kNaviLookups = 48 };
typedef struct { int logged, lookups; uint64_t done[kNaviLookups]; } FpNaviScan;
static int fp_navi_try(Ctx *c, uint64_t obj, uint64_t link, uint64_t getter, FpNaviScan *scan) {
    if (obj == link || !fp_heap_ptr(obj) || !fp_in_main(recomp_load64(c, obj))) return 0;   /* (Link himself: not her) */
    const uint64_t comps = recomp_load64(c, obj + 624);
    if (!fp_heap_ptr(comps)) return 0;
    const uint64_t comp = recomp_load64(c, comps + 8);
    if (!fp_heap_ptr(comp) || !fp_in_main(recomp_load64(c, comp)) || !fp_rd(recomp_load64(c, comp) + 248, 8) ||
        recomp_load64(c, recomp_load64(c, comp) + 248) != getter)
        return 0;
    float l2 = 0;
    for (unsigned i = 0; i < 3; i++) {
        const float d = oot_load_float(c, obj + 796 + i * 4) - fp_link[i];
        l2 += d * d;
    }
    if (!(l2 < 25.0f)) return 0;
    for (int i = 0; i < scan->lookups; i++)
        if (scan->done[i] == obj) return 0;
    if (scan->lookups >= kNaviLookups) return 0;   /* (the search's cost is bounded) */
    scan->done[scan->lookups++] = obj;
    const int wings = fp_set_materials(c, comps, kNaviWings, 1, -1, 0, "Navi");
    if (scan->logged < 24)
        scan->logged++, hos_log("first person: Navi search: object %#llx (vtable %#llx) %.2f m from Link, wings %d", (unsigned long long)obj,
                             (unsigned long long)recomp_load64(c, obj), sqrtf(l2), wings);
    if (wings <= 0) return 0;
    fp_navi_vt = recomp_load64(c, obj), fp_navi_found = obj;
    hos_log("first person: Navi is %#llx (vtable %#llx)", (unsigned long long)obj, (unsigned long long)fp_navi_vt);
    return 1;
}
static void fp_navi_search(Ctx *c, uint64_t link, uint64_t components) {
    if (!fp_rd(components + 8, 8)) return;
    const uint64_t lcomp = recomp_load64(c, components + 8);
    if (!fp_heap_ptr(lcomp) || !fp_in_main(recomp_load64(c, lcomp)) || !fp_rd(recomp_load64(c, lcomp) + 248, 8)) return;
    const uint64_t getter = recomp_load64(c, recomp_load64(c, lcomp) + 248);
    static uint64_t first[1280];
    int n = 0, tried = 0;
    FpNaviScan scan = {0, 0, {0}};
    const uint64_t roots[2][2] = {{link, 0x2000}, {components, 0x400}};
    for (int r = 0; r < 2; r++) {
        if (!fp_rd(roots[r][0], roots[r][1])) continue;
        for (uint64_t off = 0; off < roots[r][1]; off += 8) {
            const uint64_t p = recomp_load64(c, roots[r][0] + off);
            if (!fp_heap_ptr(p) || !fp_rd(p, 0x400)) continue;
            int seen = 0;
            for (int k = 0; k < n && !seen; k++) seen = first[k] == p;
            if (seen) continue;
            tried++;
            if (fp_navi_try(c, p, link, getter, &scan)) return;
            if (n < 1280) first[n++] = p;
        }
    }
    for (int i = 0; i < n && scan.lookups < kNaviLookups; i++)   /* (one step further: 0x400 bytes of each) */
        for (uint64_t off = 0; off < 0x400; off += 8) {
            const uint64_t p = recomp_load64(c, first[i] + off);
            if (!fp_heap_ptr(p)) continue;
            tried++;
            if (fp_navi_try(c, p, link, getter, &scan)) return;
        }
    hos_log("first person: Navi search: not found (%d pointers, %d objects one step on, %d with a model near Link)", tried, n, scan.logged);
}
static void fp_navi(Ctx *c, uint64_t link, uint64_t components, int want, int64_t now) {
    static int hidden, logs, searches;
    static int64_t at, searched_at;
    if (!want) searches = 0;   /* (a new stretch of first person looks again) */
    if (fp_navi_found && (recomp_load64(c, fp_navi_found) != fp_navi_vt || !fp_heap_ptr(recomp_load64(c, fp_navi_found + 624))))
        fp_navi_found = 0, searches = 0, hidden = 0;   /* (gone with a scene load: looked for again) */
    if (want && !fp_navi_found && searches < 5 && now - searched_at > 2000000000LL)
        searched_at = now, searches++, fp_navi_search(c, link, components);
    const uint64_t navi = fp_navi_found;
    if (!navi) return;
    if (!want && !hidden) return;
    if (want && hidden && now - at < 500000000LL) return;   /* (again every half second while on: new models after a load) */
    const uint64_t comps = recomp_load64(c, navi + 624);
    if (!fp_heap_ptr(comps)) return;
    const int n = fp_set_materials_on(c, comps, kNaviMaterials, sizeof kNaviMaterials / sizeof kNaviMaterials[0], !want,
                                      logs < 2, "Navi", "Mt_Wings");
    if (logs < 2 || (!want && hidden)) hos_log("first person: Navi %s (%d materials, on her models with wings)", want ? "hidden" : "shown", n);
    if (logs < 2) logs++;
    hidden = want, at = now;
}


/* Link's head through its bone: its local scale 0 while first person is on, so the head, hair and hat (the hat is
   the tunic's mesh, skinned to the head's bones) go with it, and the eye can sit at his eyes.
   The model's skeleton is nn::g3d's (model +0xf8): its local matrices at [skel+0x18], 0x60 bytes a bone (flags, scale at
   +0x10, the 3x4 matrix at +0x20), the resource's bone dictionary at [[skel]+8] (a count at +4, a bone's name at
   [dict + 0x20 + 16 * index] + 2). The model's vtable +0x48 gives a bone's name by index and +0x60 (model, &scale,
   index) sets its local scale (main+0x3596360: it clears the bone's identity flags and marks the skeleton dirty), as the
   game's own animation does. The animation writes the bones every frame, so this runs every player update.
   HL_FP_HEAD_BONE=0 leaves the bone alone (the materials are hidden as before). */
static int fp_head_bone(Ctx *c, uint64_t components, int log) {
    static int env = -1;
    if (env < 0) {
        const char *e = getenv("HL_FP_HEAD_BONE");
        env = e ? atoi(e) != 0 : 1;
    }
    if (!env) return 0;
    const uint64_t comp = recomp_load64(c, components + 8);
    if (!comp || !fp_in_main(recomp_load64(c, comp))) return 0;
    const uint64_t getter = recomp_load64(c, recomp_load64(c, comp) + 248);
    const uint64_t scratch = (c->x[31] - 256) & ~15ULL;
    uint64_t holder = 0;
    if (getter == recomp_load64(c, 0x84cd9d58ULL)) holder = recomp_load64(c, comp + 24);
    else if (!fp_guest_call(c, getter, scratch - 16, comp, 0, 0, &holder)) return 0;
    const uint64_t slots = holder ? recomp_load64(c, holder + 40) : 0;
    if (!slots) return 0;
    recomp_store32_sp(c, scratch, 0), recomp_store32_sp(c, scratch + 4, 0), recomp_store32_sp(c, scratch + 8, 0);
    int set = 0;
    uint64_t done[16];
    int ndone = 0;
    for (int i = 0; i < 16; i++) {
        const uint64_t slot = recomp_load64(c, slots + i * 8);
        const uint64_t model = slot ? recomp_load64(c, slot) : 0;
        if (!model) break;
        const uint64_t vt = recomp_load64(c, model);
        if (!fp_in_main(vt)) break;
        int seen = 0;
        for (int k = 0; k < ndone; k++) seen |= done[k] == model;
        if (seen) continue;
        done[ndone++] = model;
        const uint64_t skel = recomp_load64(c, model + 0xf8);
        const uint64_t res = skel ? recomp_load64(c, skel) : 0;
        const uint64_t dict = res ? recomp_load64(c, res + 8) : 0;
        if (!dict) continue;
        const uint32_t count = recomp_load32(c, dict + 4);
        int head = -1;
        for (uint32_t b = 0; b < count && b < 1024; b++) {
            const uint64_t key = recomp_load64(c, dict + 0x20 + 16 * (uint64_t)b);
            if (key && !strcmp((const char *)A64_PTR(key + 2), "Head")) { head = (int)b; break; }
        }
        if (log) hos_log("first person: model %d: %u bones, Head %d", i, count, head);
        if (head < 0) continue;
        fp_guest_call(c, recomp_load64(c, vt + 0x60), scratch - 16, model, scratch, (uint64_t)head, NULL);
        set++;
    }
    return set;
}

static void oot_first_person_player(Ctx *c, uint64_t actor, uint64_t components, int64_t now) {
    int rx_option(int id, int otherwise);
    static int hidden, logs, bone_logs;
    if (rx_option(HL_OPT_FIRST_PERSON, 0) && !rx_option(HOS_OPT_CHEAT_CAMERA, 0)) {
        const int n = fp_head_bone(c, components, bone_logs < 2);
        if (bone_logs < 2) bone_logs++, hos_log("first person: the head bone scaled to 0 on %d models", n);
        fp_head_scaled = n > 0;
    } else {
        fp_head_scaled = 0;
    }
    static int64_t hidden_at, age_at;
    const int want = rx_option(HL_OPT_FIRST_PERSON, 0) && !rx_option(HOS_OPT_CHEAT_CAMERA, 0);
    if (!want) fp_head_ready = 0;
    for (unsigned i = 0; i < 3; i++) fp_link[i] = oot_load_float(c, actor + 796 + i * 4);
    fp_link_yaw = atan2f(oot_load_float(c, actor + 816), oot_load_float(c, actor + 840));
    fp_link_known = 1;
    if (want && now - age_at > 2000000000LL) {   /* (his eyes: about 1.15 m as a child, 1.55 m as an adult) */
        int child = 1;
        if (oot_gamedata_bool(c, 0xcea220d3u, &child)) fp_eye_height = child ? 1.15f : 1.55f;
        age_at = now;
    }
    fp_navi(c, actor, components, want, now);
    /* again every half second while on: a scene load or a change of age or tunic makes new models */
    if (want && (!hidden || now - hidden_at > 500000000LL)) {
        const int n = fp_set_head_visible(c, components, 0, logs < 2);
        if (logs < 2) logs++, hos_log("first person: %d head materials hidden", n);
        hidden = 1;
        fp_head_ready = 1;
        hidden_at = now;
    } else if (!want && hidden) {
        hos_log("first person: %d head materials shown again", fp_set_head_visible(c, components, 1, 1));
        hidden = 0;
        logs = 0;
    }
}

static void oot_update_player_cheats(Ctx *c, uint64_t actor, uint64_t components) {
    int rx_option(int id, int otherwise);
    static uint64_t flying_actor, marked_actor, marked_controller;
    static int64_t last_tick, last_player_tick;
    static float target[3], velocity[3], mark[3], yaw;
    const int flying = rx_option(HOS_OPT_CHEAT_FLIGHT, 0) > 0;
    if (!flying) flying_actor = 0;
    const int64_t now = hos_now_ns();
    __atomic_store_n(&flight_player_seen, now, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&play_began, __ATOMIC_RELAXED)) {
        __atomic_store_n(&play_began, now, __ATOMIC_RELAXED);
        /* (the bench harness cuts its window here: tools/bench/run_bench.py, "play" origin; the clock is the harness's own) */
        hos_log("play: began at clock %lld ns, %.2f s after the process started", (long long)now,
                (double)(now - process_start_ns) / 1e9);
    }
    oot_first_person_player(c, actor, components, now);
    if (marked_actor != actor || now - last_player_tick > 2000000000LL) marked_controller = 0;
    last_player_tick = now;
    int action = rx_option(HOS_OPT_CHEAT_ACTION, 0);
    if (!action) action = __atomic_exchange_n(&hos_oot_live_action, 0, __ATOMIC_RELAXED);
    oot_teleport_followup(c);
    oot_inventory_refresh(c, now);
    if (action >= OOT_CHEAT_ITEM_ACTION && action < OOT_CHEAT_ITEM_ACTION + 256 * (int)OOT_ITEM_COUNT) {
        oot_inventory_edit(c, action);
    } else if (action == OOT_AGE_ACTION) {
        oot_toggle_age(c, actor);
    } else if (action >= OOT_TELEPORT_ACTION) {
        oot_teleport(c, actor, (unsigned)(action - OOT_TELEPORT_ACTION));
    } else if (action >= 200) {
        oot_edit_pouch(c, action);
    } else if (action >= 100 && action < 124) {
        oot_set_time(c, action - 100);
    }
    if (!flying && action != 2 && action != 3) return;

    // Follow OneShotPhysicsCctChangePosition to Link's controller.
    const unsigned offsets[] = {80, 32, 16, 8};
    uint64_t controller = components;
    for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
        controller = recomp_load64(c, controller + offsets[i]);
        if (!controller) return;
    }
    const uint64_t vtable = recomp_load64(c, controller);
    if (vtable != 0x84c54f10ULL || recomp_load64(c, vtable + 0xe8) != 0x806d2530ULL) return;
    A64Fn change_position = a64_lookup(0x806d2530ULL);
    if (!change_position) return;

    if (action == 2) {
        for (unsigned i = 0; i < 3; i++) {
            const uint32_t bits = recomp_load32(c, actor + 796 + i * 4);
            memcpy(&mark[i], &bits, sizeof bits);
        }
        marked_actor = actor;
        marked_controller = controller;
        hos_log("cheats: marked position %.2f %.2f %.2f", mark[0], mark[1], mark[2]);
    }
    const int returning = action == 3 && marked_controller == controller;
    if (action == 3 && !returning) hos_log("cheats: no mark for this player controller");
    if (!flying && !returning) return;
    const int64_t elapsed = now - last_tick;
    if (flying_actor != actor)
        yaw = atan2f(oot_load_float(c, actor + 816), oot_load_float(c, actor + 840));
    if (returning) {
        memcpy(target, mark, sizeof target);
        memset(velocity, 0, sizeof velocity);
        flying_actor = flying ? actor : 0;
    } else if (flying_actor != actor || elapsed < 0 || elapsed > 250000000) {
        for (unsigned i = 0; i < 3; i++) target[i] = oot_load_float(c, actor + 796 + i * 4);
        memset(velocity, 0, sizeof velocity);
        flying_actor = actor;
        last_tick = now;
        return;
    } else if (elapsed == 0) {
        return;
    }
    last_tick = now;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    if (!returning) {
        const float dt = fminf((float)elapsed * 1e-9f, 0.05f);
        float desired[3] = {0};
        if (foreground == GetCurrentProcessId() && !rx_option(1, 0) && !rx_option(HOS_OPT_CHEAT_CAMERA, 0)) {
            uint64_t hos_flight_input(void);
            const uint64_t axes = hos_flight_input();
            const float right = (int16_t)axes / 32767.0f, forward = (int16_t)(axes >> 16) / 32767.0f;
            const int vertical = (GetAsyncKeyState(VK_PRIOR) < 0) - (GetAsyncKeyState(VK_NEXT) < 0);
            const uint64_t view = oot_gameplay_view(c);
            float rx = 1, rz = 0;
            if (view && recomp_load64(c, view) == 0x84c18a88ULL) {
                const float x = oot_load_float(c, view + 8), z = oot_load_float(c, view + 16);
                const float length = hypotf(x, z);
                if (length > 0.01f) rx = x / length, rz = z / length;
            }
            desired[0] = rx * right + rz * forward;
            desired[1] = vertical ? vertical : (int16_t)(axes >> 32);
            desired[2] = rz * right - rx * forward;
        }
        const float length = sqrtf(desired[0] * desired[0] + desired[1] * desired[1] + desired[2] * desired[2]);
        const float speed = 4.0f / fmaxf(1.0f, length);
        const float blend = 1.0f - expf(-12.0f * dt);
        for (unsigned i = 0; i < 3; i++) {
            velocity[i] += (desired[i] * speed - velocity[i]) * blend;
            target[i] += velocity[i] * dt;
        }
        if (hypotf(desired[0], desired[2]) > 0.08f) {
            const float delta = remainderf(atan2f(desired[0], desired[2]) - yaw, 6.28318531f);
            yaw += fmaxf(-8.0f * dt, fminf(delta, 8.0f * dt));
        }
    }

    const Ctx saved = *c;
    const uint64_t arg = c->x[31] - 16;
    for (unsigned i = 0; i < 3; i++) {
        uint32_t bits;
        memcpy(&bits, &target[i], sizeof bits);
        recomp_store32_sp(c, arg + i * 4, bits);
    }
    recomp_store32_sp(c, arg + 12, 0);
    c->x[31] = arg;
    c->x[0] = controller;
    c->x[1] = arg;
    flight_transform_yaw = yaw;
    flight_pose_actor = flying && !returning ? actor : 0;
    flight_transform_controller = flying && !returning ? controller : 0;
    change_position(c);
    flight_transform_controller = 0;
    *c = saved;
    if (returning) hos_log("cheats: returned to %.2f %.2f %.2f", mark[0], mark[1], mark[2]);
}
#endif

/* Whether the player has run in the last quarter second: play is on (host/oot_autoload.c stops its presses on it). */
int hos_oot_player_seen(void) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    const int64_t seen = __atomic_load_n(&flight_player_seen, __ATOMIC_RELAXED);
    return seen && hos_now_ns() - seen < 250000000;
#else
    return 0;
#endif
}

int hos_oot_flight_shortcut_ready(void) {
    return hos_oot_player_seen();
}

/* When play began (hos_now_ns clock; 0 until the player has run once): host/nn_hid.c's HOS_INPUT_FROM_PLAY. */
int64_t hos_oot_play_ns(void) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    return __atomic_load_n(&play_began, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
static void oot_write_flight_rotation(Ctx *c, uint64_t matrix) {
    const float s = sinf(flight_transform_yaw), co = cosf(flight_transform_yaw);
    const float rotation[3][3] = {{co, 0, s}, {0, 1, 0}, {-s, 0, co}};
    for (unsigned row = 0; row < 3; row++) {
        for (unsigned col = 0; col < 3; col++) {
            uint32_t bits;
            memcpy(&bits, &rotation[row][col], sizeof bits);
            recomp_store32(c, matrix + row * 16 + col * 4, bits);
        }
    }
}
#endif

void hos_oot_flight_rotation(Ctx *c, uint64_t controller, uint64_t matrix) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    if (flight_transform_controller == controller) oot_write_flight_rotation(c, matrix);
#else
    (void)c;
    (void)controller;
    (void)matrix;
#endif
}

void hos_oot_flight_pose(Ctx *c, uint64_t actor, uint64_t matrix) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    if (flight_pose_actor == actor) {
        flight_pose_actor = 0;
        oot_write_flight_rotation(c, matrix);
    }
#else
    (void)c;
    (void)actor;
    (void)matrix;
#endif
}

void hos_oot_lift_player(Ctx *c, uint64_t actor) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    flight_pose_actor = 0;
    if (recomp_load64(c, actor) != 0x84b45e18ULL) return;
    const uint64_t components = recomp_load64(c, actor + 624);
    const uint64_t movement = components ? recomp_load64(c, components + 800) : 0;
    if (movement < HOS_HEAP_BASE + 0x1d50 || recomp_load64(c, movement + 24) != actor ||
        !hos_oot_is_player(c, movement - 0x1d50)) return;
    void hos_oot_note_link(uint64_t components);   /* host/hl_high_fps.c: his driven body's target above 60 fps (Longshot d30b9479;
                                                      here, in the debug tools' block, as the player's other hooks: built on both) */
    hos_oot_note_link(components);

    // Link can be updated by different guest workers on successive frames.
    static SRWLOCK cheats_lock = SRWLOCK_INIT;
    if (!TryAcquireSRWLockExclusive(&cheats_lock)) return;
    oot_update_player_cheats(c, actor, components);
    ReleaseSRWLockExclusive(&cheats_lock);
#else
    (void)c;
    (void)actor;
#endif
}

#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
/* first: the first-person view: the eye at Link's eyes, 0.35 m out along the way you look so his head, hair and hat stay
   behind it, turned by the right stick from his facing; the free camera's flying is not used. The view is an eye, a yaw and a
   pitch, as the free camera's, so another source of the look (a headset) can take their place. */
static void oot_build_free_view(Ctx *c, uint64_t view, uint64_t out, int first) {
    int rx_option(int id, int otherwise);
    static uint64_t active_view;
    static int64_t last_tick;
    static int was_first;
    static double eye[3], yaw, pitch;
    const int64_t now = hos_now_ns();
    const int64_t elapsed = now - last_tick;

    if (!view) {
        active_view = 0;
        return;
    }
    if (first != was_first) active_view = 0, was_first = first;   /* (switching between the two starts again) */
    /* (first person turned on, or back from the free camera: the game's own view until the player's update has hidden the head
       again, so not one frame shows it from inside) */
    if (first && (!fp_link_known || !fp_head_ready)) return;
    if (active_view != view || elapsed > 500000000) {
        double target[3];
        memcpy(eye, A64_PTR(view + 96), sizeof eye);
        memcpy(target, A64_PTR(view + 120), sizeof target);
        const double x = eye[0] - target[0], y = eye[1] - target[1], z = eye[2] - target[2];
        yaw = atan2(x, z);
        pitch = atan2(y, hypot(x, z));
        if (first) yaw = fp_link_yaw + 3.14159265358979, pitch = 0;   /* (the way Link faces: the view's z axis points back) */
        active_view = view;
        hos_log("%s at %.2f %.2f %.2f", first ? "first person: view" : "cheats: free camera", eye[0], eye[1], eye[2]);
    }
    last_tick = now;
    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    const double dt = elapsed > 0 && elapsed < 100000000 ? (double)elapsed * 1e-9 : 0;
    const int control = foreground == GetCurrentProcessId() && !rx_option(1, 0);
    int height = 0;
    uint64_t hos_free_camera_input(int *height);
    const uint64_t input = control ? hos_free_camera_input(&height) : 0;
    if (control) {
        yaw -= 1.6 * dt * (int16_t)(input >> 32) / 32767.0;
        pitch -= 1.2 * dt * (int16_t)(input >> 48) / 32767.0;
        if (first) {   /* the native mouse, one to one (host/mouse_native.c); as the right stick it came in above */
            int hos_mouse_first_person(double *yaw, double *pitch);
            double my, mp;
            if (hos_mouse_first_person(&my, &mp)) yaw += my, pitch += mp;
        }
        pitch = first ? fmax(-1.1, fmin(1.3, pitch)) : fmax(-1.55, fmin(1.55, pitch));   /* (first: not straight down at his feet) */
    }
    const double sy = sin(yaw), cy = cos(yaw), sp = sin(pitch), cp = cos(pitch);
    const double axes[3][3] = {{cy, 0, -sy}, {-sp * sy, cp, -sp * cy}, {cp * sy, sp, cp * cy}};
    if (first) {
        /* In the air (a leap off a ledge, a fall) his jump pose leans the head forward and his hair flies up past 0.35 m: while his
           height changes faster than a walk on a slope does, the eye eases out to 0.7 m (80 ms), and back after he lands (400 ms).
           Read from his height over time, so it needs no game state. */
        static double last_y, air;
        static int air_told;
        if (dt > 0) {
            const double vy = (fp_link[1] - last_y) / dt;
            const int in_air = fabs(vy) > 2.5;   /* (m/s: walking and running on slopes stay well below) */
            air = in_air ? fmin(1.0, air + dt / 0.08) : fmax(0.0, air - dt / 0.4);
            if (in_air && !air_told) air_told = 1, hos_log("first person: in the air (%.1f m/s up): the eye eased out", vy);
        }
        last_y = fp_link[1];
        /* (with the head bone at scale 0 nothing of his head is left in front of the eye: HL_FP_EYE_OUT metres, 0.10 if unset) */
        static double head_out = -1;
        if (head_out < 0) {
            const char *e = getenv("HL_FP_EYE_OUT");
            head_out = e ? atof(e) : 0.10;
        }
        const double out_m = fp_head_scaled ? head_out : 0.35 + 0.35 * air;
        eye[0] = fp_link[0] - out_m * axes[2][0];
        eye[1] = fp_link[1] + fp_eye_height - out_m * axes[2][1];
        eye[2] = fp_link[2] - out_m * axes[2][2];
    } else if (control) {
        const double step = dt * (GetAsyncKeyState(VK_CONTROL) < 0 ? 30.0 : 8.0);
        const double right = (int16_t)input / 32767.0;
        const double forward = (int16_t)(input >> 16) / 32767.0;
        const int key_height = (GetAsyncKeyState(VK_PRIOR) < 0) - (GetAsyncKeyState(VK_NEXT) < 0);
        eye[1] += step * (key_height ? key_height : height);
        for (int i = 0; i < 3; i++)
            eye[i] += step * (right * axes[0][i] - forward * axes[2][i]);
    }
    for (int row = 0; row < 3; row++) {
        const double *axis = axes[row];
        const float values[4] = {(float)axis[0], (float)axis[1], (float)axis[2],
            (float)-(axis[0] * eye[0] + axis[1] * eye[1] + axis[2] * eye[2])};
        for (int col = 0; col < 4; col++) {
            uint32_t bits;
            memcpy(&bits, &values[col], sizeof bits);
            recomp_store32(c, out + (row * 4 + col) * 4, bits);
        }
    }
}
#endif

void hos_oot_free_view(Ctx *c, uint64_t view) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    int rx_option(int id, int otherwise);
    if (!view || recomp_load64(c, view) != 0x84c18a88ULL) return;

    // Camera zero supplies the gameplay view. The same matrix routine also serves other cameras.
    if (oot_gameplay_view(c) != view) return;

    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    const int enabled = rx_option(HOS_OPT_CHEAT_CAMERA, 0);
    const int first = !enabled && rx_option(HL_OPT_FIRST_PERSON, 0);   /* (first person) */
    oot_build_free_view(c, enabled || first ? view : 0, view + 8, first);
    ReleaseSRWLockExclusive(&lock);
#else
    (void)c;
    (void)view;
#endif
}

/* (nx2/oot_near.py) After the camera update loads its near distance (s0): while first person is on, the gameplay
   camera's near plane at 5 cm at most, so his hands and what they hold are not cut off in front of the eye. Events keep the
   game's; the camera's own field is never written. */
void hos_oot_near(Ctx *c, uint64_t camera) {
#if defined(_WIN32) || defined(__linux__)
    int rx_option(int id, int otherwise);
    if (!camera || !rx_option(HL_OPT_FIRST_PERSON, 0) || rx_option(HOS_OPT_CHEAT_CAMERA, 0)) return;
    const uint64_t views = recomp_load64(c, camera + 0x18);
    const uint64_t view = views ? recomp_load64(c, views + 8) : 0;
    if (!view || view != oot_gameplay_view(c)) return;
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    if (events && recomp_load64(c, events + 104)) return;
    float near_m;
    memcpy(&near_m, c->vreg[0], sizeof near_m);
    if (!isfinite(near_m) || near_m <= 0.05f) return;
    static int told;
    if (!told) told = 1, hos_log("first person: near plane %.3f -> 0.050 m", near_m);
    const float want = 0.05f;
    uint32_t bits;
    memcpy(&bits, &want, sizeof bits);
    a64_vset64(c->vreg[0], bits);
#else
    (void)c;
    (void)camera;
#endif
}

float hos_aspect_ratio = 0;   /* (the window's default shape: host/display.c) */
/* (nx2/oot_wide.py) read by the widescreen patches in the game's code; 0: the game's own 16:9 */
volatile uint64_t hos_wide_out, hos_wide_scene;
/* (nx2/oot_native_resolution.py) mode 1's scene base scale 1.0 instead of 0.8: Resolution 100% (host/nn_vi.c keeps it current),
   HOS_SCENE_NATIVE=0/1 over it */
volatile int hos_native_scene;
volatile int hos_fix_res;   /* (nx2/oot_native_resolution.py's cached-scale refresh: HOS_FIX_RES=1; #849's fixed-scale patch does it by default) */
volatile float hos_wide_ratio, hos_wide_squeeze, hos_wide_margin;
/* (the screens whose UI keeps the whole picture, bit k of nx2/oot_wide.py's KEEP_VTABLES: the item wheel's background, the
   pause / system menus, the event fade, the loading fade. Every bit on a wider picture, as this tree draws them; on a
   narrower one the menus and the loading fade fit its width instead (host/hos_wide_ui.c) */
volatile uint32_t hos_wide_keep_mask;
/* (nx2/oot_occlusion.py) read by the game's code where it decides to make occlusion queries: 1, none (HOOKSHOT_OCCLUSION_OFF=1) */
volatile int hos_occlusion_off;
static void occlusion_switch(void) {
    const char *e = getenv("HOOKSHOT_OCCLUSION_OFF");
    hos_occlusion_off = e && e[0] == '1';
    if (hos_occlusion_off) hos_log("occlusion off: the game makes no occlusion queries (HOOKSHOT_OCCLUSION_OFF=1)");
}
/* (hookshot, issue 1241) The game needs about 10 GB of memory and swap together (the page file on Windows): on 8 GB of RAM
   and no swap it closed before the title with no word of why, and adding swap let it play. Below that, the log says so and
   a message says it once at boot; the game starts anyway. The text, or 0 when there is enough */
#define HOS_MEMORY_NEEDED_MB 10240ull
static int memory_notice_text(unsigned long long ram_mb, unsigned long long swap_mb, char *out, size_t cap) {
    if (ram_mb + swap_mb >= HOS_MEMORY_NEEDED_MB) return 0;
    snprintf(out, cap,
             "This PC has %.1f GB of memory and %.1f GB of swap (the page file on Windows). The game needs about %llu GB of the "
             "two together; with less it can close by itself while it loads.\n\nClose other programs, or add swap (on Windows: "
             "let it manage the page file's size), then start the game again. It starts now anyway.",
             ram_mb / 1024.0, swap_mb / 1024.0, HOS_MEMORY_NEEDED_MB / 1024);
    return 1;
}
#ifndef A64_MEM_ZERO
static void memory_notice(void) {
    unsigned long long ram = 0, swap = 0;   /* (MB) */
#ifdef _WIN32
    MEMORYSTATUSEX m = {sizeof m};
    if (!GlobalMemoryStatusEx(&m)) return;
    ram = m.ullTotalPhys >> 20;
    swap = m.ullTotalPageFile > m.ullTotalPhys ? (m.ullTotalPageFile - m.ullTotalPhys) >> 20 : 0;   /* (the commit limit: RAM and page file) */
#elif defined(__linux__)
    struct sysinfo si;
    if (sysinfo(&si)) return;
    ram = ((unsigned long long)si.totalram * si.mem_unit) >> 20, swap = ((unsigned long long)si.totalswap * si.mem_unit) >> 20;
#else
    return;
#endif
    char text[512];
    if (!memory_notice_text(ram, swap, text, sizeof text)) {
        hos_log("boot: %llu MB of memory, %llu MB of swap", ram, swap);
        return;
    }
    hos_log("boot: LOW MEMORY: %llu MB of memory, %llu MB of swap, below the ~%llu MB the game needs", ram, swap, HOS_MEMORY_NEEDED_MB);
    if (getenv("HOS_HEADLESS")) return;
#ifndef _WIN32
    int hos_sdl_load(void);
    hos_sdl_load();   /* (host/posix MessageBoxA shows it through the SDL already loaded) */
#endif
    MessageBoxA(NULL, text, "HeyListen", MB_OK | MB_ICONWARNING);
}
#endif
/* (HeyListen, #55: seven "Title and intro" crashes since v0.4.1, "exception 0xc0000005 (write 0x100000000000, guest 0)" in the
   guest's memset, from the module system's set-up (f_83b797e0), on RTX 3060, RX 580, RX 6700 XT.) The game sizes the heap of each
   of its modules from a file of its own, System/HeapSize/Product.Nin_Ounce_NVN2.HeapDef.byml.zs, which it opens first of all. Where
   the game's files do not hold it (an incomplete or another version's romfs folder), nothing says so: the game reads no sizes,
   creates no heap for its third module, and its first allocation there returns null and is written through. A run with that
   file taken out crashes with the same address and the same eleven guest frames. The file's absence (or an empty one) is told
   before the boot instead, and the game does not start. HOS_ROMFS_CHECK=0: not checked (as before). */
#ifndef A64_MEM_ZERO
#define HOS_ROMFS_SHOWN "System/HeapSize/Product.Nin_Ounce_NVN2.HeapDef.byml"
#define HOS_ROMFS_BOOT_FILE "System" SEP_S "HeapSize" SEP_S "Product.Nin_Ounce_NVN2.HeapDef.byml"
static int romfs_file_ok(const char *romfs, const char *rel_with_ext) {
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s" SEP_S "%s", romfs, rel_with_ext);
    const DWORD at = GetFileAttributesA(p);
    if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    FILE *f = fopen(p, "rb");   /* (not empty, readable, and the kind of file it is named: CRASH2, #55) */
    if (!f) return 0;
    unsigned char b[4] = {0};
    const size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    /* (the game's "Title and intro" crashes since v0.4.1: a heap-size file of the right name that is not a game file, 300
       random bytes in a run here, crashes the boot at the same place as no file. A ".zs" file is a zstd frame (its magic
       28 B5 2F FD, or a skippable frame's 2A 4D 18 5x), the plain one a byml (BY or YB)) */
    const size_t len = strlen(rel_with_ext);
    if (len >= 3 && !strcmp(rel_with_ext + len - 3, ".zs"))
        return n == 4 && ((b[0] == 0x28 && b[1] == 0xB5 && b[2] == 0x2F && b[3] == 0xFD) ||
                          ((b[0] & 0xF0) == 0x50 && b[1] == 0x2A && b[2] == 0x4D && b[3] == 0x18));
    return n >= 2 && ((b[0] == 'B' && b[1] == 'Y') || (b[0] == 'Y' && b[1] == 'B'));
}
/* 1: the boot file is in the folder (the compressed one the game asks for, or the plain one it falls back to) */
static int romfs_boot_file_present(const char *romfs) {
    return romfs_file_ok(romfs, HOS_ROMFS_BOOT_FILE ".zs") || romfs_file_ok(romfs, HOS_ROMFS_BOOT_FILE);
}
static int romfs_notice(const char *romfs, int quiet) {   /* 1: the game can start */
    const char *off = getenv("HOS_ROMFS_CHECK");
    if (!romfs || (off && atoi(off) == 0) || romfs_boot_file_present(romfs)) return 1;
    hos_log("boot: the game's files are incomplete or damaged: %s lacks the game's heap sizes, or holds a file that is not them (" HOS_ROMFS_SHOWN ".zs): "
            "the game would crash right after its window opens (HOS_ROMFS_CHECK=0: start anyway)", romfs);
    if (quiet || getenv("HOS_HEADLESS")) return 0;
    char text[MAX_PATH + 700];
    snprintf(text, sizeof text,
             "The game's files in this folder are incomplete:\n\n%s\n\nThe file " HOS_ROMFS_SHOWN ".zs is missing, empty or damaged, "
             "and without it the game stops with a crash when its window opens.\n\nPrepare the game's files again with "
             "HeyListen Builder (the full game, with its update), then start the game.", romfs);
#ifndef _WIN32
    int hos_sdl_load(void);
    hos_sdl_load();
#endif
    MessageBoxA(NULL, text, "HeyListen: the game's files", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return 0;
}
#endif
#ifdef _WIN32
/* (hookshot) On laptops with two GPUs, the drivers run a program on the dedicated one when it exports these (NVIDIA Optimus, AMD
   PowerXpress): without them a laptop could put the game on its integrated GPU, 5 fps (issue 176) */
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

/* (hookshot) The game's paths are UTF-8 char strings through Windows' A functions and fopen: its manifest (nx2/win_manifest.py)
   makes the process's code page UTF-8, from Windows 10 1903 on. Before that, or with the manifest missing, those take the system's
   ANSI code page, and a folder name it cannot spell (Japanese on a Western Windows, an emoji) comes back as "?": nothing opens and
   the game closed with no window and no log. The exe's own path through GetModuleFileNameA must name the exe (a name past MAX_PATH
   bytes fails the same way); when it does not, a message says why (none for the builder's --prepare-shaders run: its log has it). */
static int narrow_paths_ok(int argc, char **argv) {
    char a[MAX_PATH];
    const DWORD n = GetModuleFileNameA(NULL, a, MAX_PATH);
    if (n && n < MAX_PATH && GetFileAttributesA(a) != INVALID_FILE_ATTRIBUTES) return 1;
    wchar_t w[MAX_PATH * 2] = L"";
    GetModuleFileNameW(NULL, w, MAX_PATH * 2);
    fprintf(stderr, "hookshot: this folder's path cannot be opened (code page %u, %s): move the game to a folder with a plain name\n",
            GetACP(), n >= MAX_PATH ? "too long" : "has characters the code page lacks");
    int quiet = getenv("HOS_HEADLESS") != NULL;
    for (int i = 1; i < argc; i++) quiet |= !strcmp(argv[i], "--prepare-shaders");
    if (!quiet) {
        wchar_t text[MAX_PATH * 2 + 640];
        _snwprintf(text, sizeof text / sizeof text[0],
                   L"HeyListen can't open its files in this folder:\n\n%ls\n\n"
                   L"%ls\n\nMove the game folder somewhere with a shorter name of plain letters and digits (for example C:\\Games\\Hookshot), "
                   L"or update Windows.",
                   w, GetACP() == CP_UTF8 ? L"The path is too long."
                                          : L"Its name has characters this Windows can only give the game from Windows 10 version 1903 on.");
        text[sizeof text / sizeof text[0] - 1] = 0;
        MessageBoxW(NULL, text, L"HeyListen", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    }
    return 0;
}

int main(int argc, char **argv) {
#else
static int game_main(int argc, char **argv) {
#endif
#ifdef _WIN32
    {   /* (heylisten) the crash window's helper of this run (host/hos_crash_dialog.c): first, so it starts nothing of the game */
        int hos_crash_helper_main(int argc, char **argv);
        const int helper = hos_crash_helper_main(argc, argv);
        if (helper >= 0) return helper;
    }
    if (!narrow_paths_ok(argc, argv)) return 1;
    load_hookshot_env();
    v043_defaults();
    order_thread_default();
    nv_cache_env();
#endif
#if defined(_WIN32) || defined(__linux__)
    process_start_ns = hos_now_ns();
#endif
    occlusion_switch();
    {
        const char *protect_hearts = getenv("HOS_OOT_PROTECT_HEARTS");
        hos_oot_protect_hearts = protect_hearts && !strcmp(protect_hearts, "1");
    }
#ifdef _WIN32
    {   // (the whole process, not only the window's thread: the renderer asks the window's size from its own, and on a 4K screen at 150%
        // Windows answered such a thread 2560 x 1440: the picture was that size, in the corner of the window. Hookshot issues 15, 18, 20)
        typedef BOOL(WINAPI * SetAware)(void *);
        SetAware set = (SetAware)(void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext");
        if (set && !getenv("HOS_DPI_UNAWARE")) set((void *)(intptr_t)-4);
    }
#endif
    void hos_crash_record_prepare(const char *log_path);
    {   // (started from its icon the game has nowhere to log to: hookshot_log.txt beside it, last run only, for players to send in)
#ifdef _WIN32
        {   /* (started again by the Insert menu's Restart now (host/hos_relaunch.c): the run before still has its log open until
               it exits, so wait for it (up to 10 s) before the log moves to .1, or the move fails and its log is overwritten) */
            const char *of = getenv("HOS_RESTART_OF");
            if (of && *of) {
                HANDLE before = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(of, NULL, 10));
                if (before) WaitForSingleObject(before, 10000), CloseHandle(before);
                SetEnvironmentVariableA("HOS_RESTART_OF", NULL);   /* (not passed on: a later restart sets its own) */
                _putenv("HOS_RESTART_OF=");
            }
        }
#endif
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        if (!err || err == INVALID_HANDLE_VALUE || GetFileType(err) == FILE_TYPE_UNKNOWN) {
            char path[MAX_PATH + 32];
            DWORD n = hos_game_path_a(path, MAX_PATH);
            while (n && path[n - 1] != 92 && path[n - 1] != 47) n--;
            memcpy(path + n, "hookshot_log.txt", 17);
            hos_crash_record_prepare(path);   /* recovery before rotation; keep this run's actual destination */
            /* (the four runs before stay as hookshot_log.1.txt (the last) to .4.txt: a player who started the game again after a
               crash sent in the new run's log, and the crash was gone) */
            char from[MAX_PATH + 32], to[MAX_PATH + 32];
            for (int k = 4; k >= 1; k--) {
                if (k == 1) memcpy(from + n, "hookshot_log.txt", 17), memcpy(from, path, n);
                else memcpy(from, path, n), snprintf(from + n, 32, "hookshot_log.%d.txt", k - 1);
                memcpy(to, path, n), snprintf(to + n, 32, "hookshot_log.%d.txt", k);
                MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
            }
            memcpy(path + n, "hookshot_log.txt", 17);
            if (freopen(path, "w", stderr)) {
                setvbuf(stderr, NULL, _IONBF, 0);
                char gdir[MAX_PATH + 32];
                memcpy(gdir, path, n), gdir[n] = 0;
                hos_run_logs_make(gdir, path);   /* (logs/hookshot.log and .1 to .4: RecompLauncher's crash report) */
            }
        } else hos_crash_record_prepare(NULL);   /* an externally supplied stderr, not the game's log */
    }
    hos_log("hookshot %s", HOOKSHOT_VERSION);   /* (the log's first line: which build a report comes from) */
    const char *hos_report_run_id(void);
    hos_log("run_id: %s", hos_report_run_id());
    hos_log("object keys: lifted code %s", HOOKSHOT_LIFT_KEY);   /* (which game code ran, as the build said it) */
    void hos_crash_record_log_notes(void);
    hos_crash_record_log_notes();
#ifdef __linux__
    if (submit_thread_note[0])   /* (decided in main, before any thread: submit_thread_at_start) */
        hos_log("env: Mesa's submit thread %s", submit_thread_note);
    if (driver_env_said[0]) hos_log("%s", driver_env_said);   /* (decided in main: driver_env_choose) */
    if (radv_sam_said[0]) hos_log("%s", radv_sam_said);   /* (decided in main: radv_sam_choose) */
#endif
    hos_env_notes_log();
    /* (heylisten) the window after a crash: a helper that waits for this run to end (host/hos_crash_dialog.c), started before
       the guest, the renderer, the sound and the input; none for --prepare-shaders, HOS_HEADLESS or HOS_CRASH_WATCH=0 */
    void hos_crash_watch_start(int argc, char **argv);
    hos_crash_watch_start(argc, argv);
    void hos_perf_send_start(void);
    hos_perf_send_start();   /* (the summaries the last runs left in perf_pending: only with Send performance statistics on and an address) */
    const char *image = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--romfs") && i + 1 < argc) hos_romfs_dir = argv[++i];
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) hos_user_dir = argv[++i];
        else if (!strcmp(argv[i], "--trace")) hos_trace = 1;
        else if (!strcmp(argv[i], "--fullscreen")) {   /* (heylisten) the start's display mode for this one run (RecompLauncher's PR 91
                                                           asked for it): as the Fullscreen row of hookshot_options.ini, which the
                                                           launcher writes for its own setting, but written nowhere, so the player's
                                                           saved row is not touched (vk_menu.cpp fullscreen_tick leaves it alone) */
#ifdef _WIN32
            _putenv("HOS_FULLSCREEN=1");   /* (the window is made after this, hos_display_start: host/display.c goes fullscreen) */
#endif
            /* (Linux's main sets it before the display is made: here the argument is only kept out of the image's place) */
        }
        else if (!strcmp(argv[i], "--prepare-shaders")) {   /* (hookshot) a build's last step: no game */
#ifdef _WIN32
            _putenv("HOOKSHOT_PREPARE_ONLY=1");
#else
            setenv("HOOKSHOT_PREPARE_ONLY", "1", 1);
#endif
            int rx_prepare_shaders(void);
            if (rx_prepare_shaders()) {
                printf("@@done shaders\n");
                return 0;
            }
            printf("@@error no usable Vulkan here: the game prepares its shaders at its first start\n");
            return 3;
        }
        else if (!image) image = argv[i];
    }
    {   /* (RecompLauncher) its data folder ({data}, RECOMPLAUNCHER_DATA) holds what user/ holds, saves in its save/, on every system; --user still wins */
        const char *data = getenv("RECOMPLAUNCHER_DATA");
        if (!hos_user_dir && data && *data) hos_user_dir = data;
    }
#ifdef _WIN32
    {   /* (hookshot) the Discord status (discord_rpc.c), a game run only (a --prepare-shaders run returned above). Linux starts
           it in its own main, below; on Windows it was never started: no status and no "discord:" line in any log */
        void hos_discord_start(void);
        hos_discord_start();
    }
#endif
    static char beside_image[MAX_PATH], beside_romfs[MAX_PATH], beside_user[MAX_PATH];
    if (!image) {   /* (hookshot) started with nothing, as a game is: everything beside the executable (the builder's folder) */
        char dir[MAX_PATH];
        const DWORD len = hos_game_path_a(dir, MAX_PATH);
        char *slash = len ? strrchr(dir, SEP) : NULL;
        if (slash) {
            *slash = 0;
            SetCurrentDirectoryA(dir);
            snprintf(beside_image, MAX_PATH, "%s" SEP_S "image.bin", dir);
            snprintf(beside_romfs, MAX_PATH, "%s" SEP_S "romfs", dir);
            snprintf(beside_user, MAX_PATH, "%s" SEP_S "user", dir);
            if (GetFileAttributesA(beside_image) != INVALID_FILE_ATTRIBUTES) {
                hos_update_check();   /* (a game folder from the builder: is a newer release out? host/hos_update.c) */
                image = beside_image;
                if (!hos_romfs_dir) hos_romfs_dir = beside_romfs;
#ifndef _WIN32
                if (!hos_user_dir) hos_user_dir = saves_dir(beside_user);
#else
                if (!hos_user_dir) hos_user_dir = beside_user;
#endif
            }
        }
    }
    if (!image) {
        fprintf(stderr, "usage: %s [image.bin] [--romfs <dir>] [--user <dir>] [--trace] [--fullscreen] [--prepare-shaders]\n",
                argv[0]);
        return 2;
    }
    if (getenv("HOS_TRACE")) hos_trace = 1;
    if (!hos_user_dir) hos_user_dir = "user";
    recover_writes();   /* (what a write of a setting that a kill cut left: before anything reads the settings) */
    CreateDirectoryA(hos_user_dir, NULL);
    if (!reserve_guest()) {
        fprintf(stderr, "cannot reserve the guest window\n");
        return 1;
    }
    void hos_crash_test_arm(void);
    hos_crash_test_arm();   /* (HOS_CRASH_TEST: a crash on purpose, once the crash handlers are set up: host/hos_crash_dialog.c) */
#ifdef A64_MEM_ZERO
    web_fs_init(NULL, hos_romfs_dir);
    /* (the whole file, no range: the server sends it brotli-compressed, 85 -> 26 MB) */
    const int got = web_fetch_all(image, A64_MEM + IMAGE_BASE, GUEST_SPACE - IMAGE_BASE);
    if (got < 0) {
        fprintf(stderr, "cannot fetch %s\n", image);
        return 1;
    }
    size_t n = (size_t)got;
#else
    FILE *f = fopen(image, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", image);
        return 1;
    }
    /* exactly the file's size: a read into "the rest of the guest window" (~4 GB) made Windows commit physical memory
       for ~2 GB of it before the game ran (the whole heap was resident from the start, ~1.3 GB of it never used) */
    fseek(f, 0, SEEK_END);
    const long long file_size = _ftelli64(f);
    fseek(f, 0, SEEK_SET);
    if (file_size > 0) hos_commit(IMAGE_BASE, (uint64_t)file_size);
    size_t n = file_size > 0 && (uint64_t)file_size <= GUEST_SPACE - IMAGE_BASE
                   ? fread(A64_MEM + IMAGE_BASE, 1, (size_t)file_size, f) : 0;
    fclose(f);
#endif
    if (IMAGE_BASE + n != hos_image_end) {
        fprintf(stderr, "%s: %zu bytes, the lifted code expects %#llx: lift and image do not match\n", image, n,
                (unsigned long long)(hos_image_end - IMAGE_BASE));
        return 1;
    }
    hos_mem_init(hos_image_end);
    {   /* (hookshot) Widescreen and ultrawide (nx2/oot_wide.py): HOS_ASPECT=<ratio> (2.3889 for 3440x1440), else the Insert menu's
           Ultrawide (off unless it says 1) takes the main monitor's shape. The game's picture takes that shape at its own height (the
           world wider at the sides on an ultrawide screen, narrower on a 16:10 or 4:3 one), its 16:9 cameras the picture's ratio. Wider
           than 16:9 the HUD, menus and movies keep the middle 16:9; narrower they fill the picture's width. Until now the one 16:9
           constant in the game's data was changed and the 16:9 picture stretched to the window. */
        const char *e = getenv("HOS_ASPECT");
        float want = e ? (float)atof(e) : 0.0f;
        if (!e) {
            int on = 0;
            char path[MAX_PATH];
            const DWORD len = hos_game_path_a(path, MAX_PATH);
            char *slash = len ? strrchr(path, SEP) : NULL;
            if (slash) {
                snprintf(slash + 1, (size_t)(path + MAX_PATH - slash - 1), "hookshot_options.ini");
                FILE *o = fopen(path, "r");
                if (o) {
                    char line[80];
                    while (fgets(line, sizeof line, o)) {
                        if (!strncmp(line, "ultrawide=", 10)) on = atoi(line + 10) != 0;
                        /* (the game sizes its scene before the menu is up: Resolution 100% read here too) */
                        /* (resolution=1 no longer raises the scene: #849 makes a fixed Resolution reach the 3D; HOS_SCENE_NATIVE=1 below) */
                    }
                    fclose(o);
                }
            }
            const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
            if (on && sh > 0) want = (float)sw / (float)sh;
        }
        if (getenv("HOS_SCENE_NATIVE")) hos_native_scene = atoi(getenv("HOS_SCENE_NATIVE")) != 0;
        if (getenv("HOS_FIX_RES")) hos_fix_res = atoi(getenv("HOS_FIX_RES")) != 0;
        if (hos_native_scene) hos_log("boot: HOS_SCENE_NATIVE=1: the scene's base scale 1.0 (the game's 0.8 otherwise)");
        extern volatile uint64_t hos_wide_out, hos_wide_scene;
        extern volatile float hos_wide_ratio, hos_wide_squeeze, hos_wide_margin;
        extern volatile uint32_t hos_wide_keep_mask;
        const double game = 16.0 / 9.0;
        /* (a screen narrower than 16:9 too, 16:10 to 5:4: the picture keeps the game's height and is narrower, the
           cameras take its ratio, and the HUD fills its width instead of a middle 16:9 wider than the screen. A 4:3 CRT
           at the 1440 output: picture 1920 x 1440, scene 1440 x 1080, HUD 100%) */
        if (want > game * 1.01 || (want > 1.0f && want < game * 0.99)) {
            double r = want > 32.0 / 9.0 ? 32.0 / 9.0 : want < 5.0 / 4.0 ? 5.0 / 4.0 : want;
            uint32_t hos_output_size(int height);   /* (host/nn_applet.c: the Output resolution's height, 1440 as shipped) */
            unsigned oh = hos_output_size(1), ow = (unsigned)(oh * r / 8 + 0.5) * 8;   /* (whole multiples of 8 pixels) */
            /* (at most 3840 x 2160's pixels, the shape kept: the game's render targets come from a pool sized for its picture
               (host/nn_applet.c hos_rt_pool_size), and a 32:9 screen at the 4K output made a 7680 x 2160 one. Its pool at the
               output's size ran out as Kokiri Forest loaded (a null pointer, issue 1031); a pool for the whole picture, 1.4 GB,
               failed the game's own reservation at boot. 5400 x 1520 there, more than the 5120 x 1440 screens it was seen on) */
            if ((double)ow * oh > 3840.0 * 2160.0) {
                oh = (unsigned)(sqrt(3840.0 * 2160.0 / r) / 8) * 8;
                ow = (unsigned)(oh * r / 8) * 8;
            }
            const unsigned sh = oh * 3 / 4, sw = (unsigned)(ow * 0.75 / 8 + 0.5) * 8;   /* (the scene, 3/4 of the picture as shipped) */
            hos_wide_out = (uint64_t)oh << 32 | ow;
            hos_wide_scene = (uint64_t)sh << 32 | sw;
            hos_wide_ratio = (float)ow / (float)oh;
            hos_wide_squeeze = (float)fmin(1.0, game / ((double)ow / oh));   /* (a narrower screen: the whole width) */
            hos_wide_margin = (1.0f - hos_wide_squeeze) / 2.0f;
            /* (nx2/oot_wide.py's KEEP_VTABLES, by bit: 0 the item wheel's background, 1 the pause / system menus, 2 the
               event fade, 3 the loading fade. A wider picture keeps them all whole, as before; a narrower one keeps only
               0 and 2, so the menus and the loading fade are drawn smaller to fit its width, never stretched taller
               (host/hos_wide_ui.c) */
            hos_wide_keep_mask = want > game ? 0xfu : 0x5u;
            hos_aspect_ratio = hos_wide_ratio;
            hos_log("boot: widescreen: picture %ux%u, scene %ux%u, camera ratio %.4f, movies in the middle %.1f%%, "
                    "HUD at the screen's edges (Graphics' HUD layout row)", ow, oh, sw, sh, (double)hos_wide_ratio,
                    hos_wide_squeeze * 100.0);
        } else if (want > 1.0f) {
            hos_log("boot: widescreen: a %.4f screen is 16:9: the game's own picture", (double)want);
        }
    }
    hos_log("boot: image %zu MB at %#llx, %llu MB of memory for the game", n >> 20, IMAGE_BASE,
            (unsigned long long)(hos_total_memory >> 20));
#ifndef A64_MEM_ZERO
    memory_notice();
    {   /* (a romfs folder without the game's heap sizes: told here, not crashed on later; the builder's shader run has no window to tell) */
        int prepare = 0;
        for (int i = 1; i < argc; i++) prepare |= !strcmp(argv[i], "--prepare-shaders");
        if (!romfs_notice(hos_romfs_dir, prepare)) return 4;
    }
#endif
    void hos_mods_init(const char *image_path);
    hos_mods_init(image);   /* mods.c: <exe folder>\mods (RomFS files) */

    Ctx *c = hos_boot_main_thread(hos_main_stack_size);
    uint64_t sp = c->x[31];
    void hos_prof_start(void);
    hos_prof_start();   /* HOS_PROFILE=<seconds> */
    hos_jt_start();     /* (TICK-039) HOS_JOBTRACE=<path> */
#ifdef _WIN32
    timeBeginPeriod(1);   /* 1 ms timer resolution: the 60 Hz vsync and the game's frame pacing sleep in short steps */
    no_power_throttling();
    ws_floor();   /* (the game's memory kept in RAM under memory pressure: host/ws_floor.h) */
#endif
    void hos_display_start(void);
    hos_display_start();  /* the game's window; HOS_HEADLESS=1 for none */
    /* nn::init::Start's order (sdk+0xfa060), with rtld's three callbacks done here: f1 only marks rtld initialized,
       f2 is every module's DT_INIT, f3 the DT_FINIs (not needed: we never return from nnMain to unload). */
    call_guest(c, hos_entry_init_libc0, sp, "_init_libc0");
    c->x[0] = hos_thread_handle(hos_self());   /* the main thread's handle */
    c->x[1] = 0;                               /* program arguments: none (an unmapped address) */
    call_guest_args(c, hos_entry_nnosInitialize, sp, "nnosInitialize");
    void hos_thread_adopt_guest(HosThread *t);
    hos_thread_adopt_guest(hos_self());
    call_guest(c, hos_entry_init_libc1, sp, "_init_libc1");
    /* nninitInitializeSdkModule (sdk+0xfa000) only opens the SDK's service clients (sm:, diag, oe, aoc, err, fs,
       pctl) over IPC; the HLE stands in for every one of them, so it is not run. */
    call_guest(c, hos_entry_nninitStartup, sp, "nninitStartup");
    call_guest(c, hos_entry_init_libc2, sp, "_init_libc2");
    for (int i = 0; i < hos_module_count; i++) {
        char what[64];
        snprintf(what, sizeof what, "%s DT_INIT", hos_module_name[i]);
        call_guest(c, hos_module_init[i], sp, what);
    }
    call_guest(c, hos_entry_nnMain, sp, "nnMain");
    hos_log("nnMain returned");
    void hos_crash_clean_end(void);
    hos_crash_clean_end();
    return 0;
}

#ifndef _WIN32
/* (linux) The window belongs on the process's main thread (SDL), so the game runs on a thread of its own, with the
   stack the guest main thread's lifted code needs (the main thread has the system's 8 MB): host/posix/display_sdl.c */
static int game_argc;
static char **game_argv;
static DWORD WINAPI game_thread(void *p) {
    (void)p;
    const UINT result = (UINT)game_main(game_argc, game_argv);
    void hos_crash_clean_end(void);
    hos_crash_clean_end();
    ExitProcess(result);
}
int main(int argc, char **argv) {
    {   /* (heylisten) the crash window's helper of this run (host/hos_crash_dialog.c): first, so it starts nothing of the game */
        int hos_crash_helper_main(int argc, char **argv);
        const int helper = hos_crash_helper_main(argc, argv);
        if (helper >= 0) return helper;
    }
    int hos_display_init(void);
    void hos_display_loop(void);
    load_hookshot_env();
    v043_defaults();
    order_thread_default();
    nv_cache_env();
#ifdef __linux__
    /* (after hookshot_env.txt, which may set RX_VK_RADV_SUBMIT_THREAD, and before hos_display_init's SDL_Init, the first
       thread: its setenv is safe only while this is the one thread. HL_TRACE's dump threads, a constructor's, are the one
       exception, as for load_hookshot_env's own setenv) */
    submit_thread_at_start();
    driver_env_choose();
    radv_sam_choose();
#endif
    game_argc = argc, game_argv = argv;
    int prepare_shaders = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--prepare-shaders")) prepare_shaders = 1;
        else if (!strcmp(argv[i], "--romfs") || !strcmp(argv[i], "--user")) i++;
        else if (!strcmp(argv[i], "--fullscreen")) setenv("HOS_FULLSCREEN", "1", 1);   /* (before the display: display_sdl.c reads it
                                                                                            when the window is made; the parse inside
                                                                                            game_main only keeps it out of the
                                                                                            image's place) */
    }
    /* The builder's preparation worker needs Vulkan, but no SDL display. */
    const int window = prepare_shaders ? 0 : hos_display_init();
    if (window < 0) {
        hos_log_flush();
        return 1;
    }
    if (!prepare_shaders) {   /* (hookshot) the Discord status (discord_rpc.c): only a game run */
        void hos_discord_start(void);
        hos_discord_start();
    }
    HANDLE t = CreateThread(NULL, 64u << 20, game_thread, NULL, 0, NULL);
    if (!t) {
        fprintf(stderr, "cannot start the game's thread\n");
        return 1;
    }
    SetThreadDescription(t, L"Game");
    if (window) hos_display_loop();   /* (does not return: the window's events until the process ends) */
    WaitForSingleObject(t, INFINITE);
    return 0;
}
#endif
