// Copyright (C) 2026 Sacrappy

/* Which renderer the rx_* calls go to (gpu/vk/vk_api.h): the WebGPU one in the executable (gpu/render, its
   functions renamed wgr_* by rx_wgpu_names.h) or, with RX_BACKEND=vulkan, the Vulkan one in mkw_vk.dll beside the
   executable. Decided at rx_start, before any other rx_* call; a DLL that is missing or finds no usable Vulkan
   device leaves the WebGPU renderer in place (logged). */
#include "hos.h"
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../gpu/vk/vk_api.h"
#include "../gpu/vk/dlss_math.h"

/* the WebGPU renderer (gpu/render, renamed) */
int wgr_start(void *hwnd);
void wgr_resize(int width, int height);
const char *wgr_describe(void);
void wgr_stats(int64_t *draws, int64_t *skipped, int64_t *pipelines);
void wgr_nvn_submit(const uint64_t *handles, int n);
uint64_t wgr_nvn_fence(void);
uint64_t wgr_nvn_pushed(void);
uint64_t wgr_nvn_replayed(void);
int wgr_nvn_wait(uint64_t fence, uint64_t timeout_ns);
void wgr_wait_writebacks_reading(const void *p, uint64_t n);
void wgr_nvn_finish(void);
void wgr_nvn_present(const nvn_tex *t, const int crop[4]);
void wgr_nvn_register_texture(int id, const nvn_tex *t, const nvn_view *v);
void wgr_nvn_register_sampler(int id, const nvn_samp_par *p);
void wgr_nvn_set_texture_pool_size(int n);
void wgr_nvn_texture_released(const nvn_tex *t);
void wgr_nvn_program_released(const nvn_prog *p);
void wgr_nvn_read_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst,
                         uint64_t row, uint64_t img);
void wgr_nvn_write_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r,
                          const uint8_t *src, uint64_t row, uint64_t img);
void wgr_nvn_invalidate(uint64_t gpu, uint64_t size);

/* what the Vulkan back end is given */
uint8_t *hos_guest_base(void);
uint64_t hos_guest_size(void);
uint8_t *hos_gpu_ptr(uint64_t va, uint64_t *avail);
uint64_t nvn_gpu_guest(uint64_t gpu);
int nvn_gpu_read(uint64_t gpu, void *dst, uint64_t n);
int nvn_gpu_write(uint64_t gpu, const void *src, uint64_t n);
uint32_t *rx_collect_written(int64_t *count);   /* gpu/render/rx_core.cpp: the soft write watch's pages */
void nvn_tex_layout(const nvn_texdesc *d, nvn_texlayout *o);
uint64_t nvn_tex_level_offset(const nvn_texdesc *d, unsigned level);
int nvn_fmt_bpb(int format, int *bw, int *bh);
int nvn_depth_minus_w(void);
int hos_gpu_pools(uint64_t (*out)[2], int max);
uint32_t hos_gpu_maps_generation(void);
uint32_t nvn_vmap_generation(void);
uint64_t hos_reserved_cpus(void);   /* hos_thread.c */
extern float hos_aspect_ratio;      /* hos_main.c: the guest camera aspect applied at startup, or 0 */
uint32_t hos_pad_raw(void);         /* nn_hid.c: the gamepads and the controls, for the Insert menu */
int hos_binding(int set, int button, int slot);
int hos_mic_count(void);            /* nn_audio_in.c: the microphones, for the Insert menu */
const char *hos_mic_name(int index);
void hos_mic_select(int mode, const char *name, int index);
int hos_out_count(void);            /* nn_audio.c: the audio outputs, for the Insert menu's Output device row */
const char *hos_out_name(int index);
const char *hos_out_id(int index);
void hos_out_select(int mode, const char *id, const char *name);
void hos_bind(int set, int button, int slot, int code);
const char *hos_perf_info(char *map, int cap, int64_t movie[5]);   /* hos_main.c: the performance summary's map and movies */
int hos_profile_pc(uintptr_t pc, uint64_t *key);   /* hos_profile.c: the performance profile's sampled counters */
uint64_t hos_profile_build_id(void);
int hos_profile_threads(uint32_t *tids, int max);
int hos_prompts_face(void);         /* prompts.c */
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
void hos_mark_written(const void *p, size_t n);
#endif

static void host_log(const char *line) { hos_log("%s", line); }
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
int hos_gpu_guest_ranges(uint64_t (*out)[2], int max);
int hos_gpu_guest_ranges_exact(uint64_t (*out)[2], int max);   /* (host/nvdrv.c, REFONTE) */
/* The soft write watch's marks (rt/a64.h A64_MARK, hos_mark_written) over the GPU-visible ranges, read and cleared:
   the Vulkan back end's own collection (gpu/render's rx_collect_written works only with the WebGPU renderer started).
   One consumer: with Vulkan the WebGPU renderer never runs. */
/* (HeyListen, TICK-061, C2) RX_VK_COLLECT_FAST=1 (off by default): the same scan with unaligned loads at the ranges' edges.
   collect_in below skips clean marks 256, 32 or 8 at a time only from a page number aligned to that size, so each of the
   ~1,500 capture ranges (and ~760 the replay collects) began and ended with up to ~17 single-page atomic loads: the scan took
   0.05-0.07 ms for ~830 KB of marks, twice a submit, six submits a frame. Here the blocks are read wherever the walk is (the
   marks are bytes: no alignment is needed, memcpy into words is an unaligned load), and only a non-zero byte of a non-zero
   block is exchanged.
   Same result: a page is taken when its mark reads non-zero and the exchange that clears it returns non-zero (acquire), in
   ascending page order within a range and in range order, as collect_in. A mark the game sets after the block was read is left
   for the next scan, as collect_in leaves a mark set after its own load of that byte (the scan was never a snapshot: it reads
   marks one after another while the game runs). The block reads are plain loads of bytes others store atomically, as
   collect_in's skip checks always were (x86-64: a byte load is atomic). tests/test_collect_fast.py compares the page lists. */
/* (REFONTE M3, HOS_COLD_WATCH, host/hos_coldwatch.c) a cold region's block of 256 marks is not read, except in a sweep */
extern uint8_t *a64_cold;
extern int hos_cold_on;
int hos_cold_sweep_now(void);
void hos_cold_late_mark(uint64_t page);
static int collect_fast_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RX_VK_COLLECT_FAST");
        v = e && atoi(e) != 0;
    }
    return v;
}
static inline void collect_take(uint64_t p, uint32_t **out, size_t *n, size_t *cap) {
    if (__atomic_exchange_n(&a64_dirty[p], 0, __ATOMIC_ACQUIRE)) {
        if (*n == *cap) *out = hos_xrealloc(*out, (*cap *= 2) * sizeof **out, "the written pages' list");
        (*out)[(*n)++] = (uint32_t)p;
    }
}
static int64_t collect_in_fast(const uint64_t (*ranges)[2], int nranges, uint32_t **pages) {
    const int cold = __atomic_load_n(&hos_cold_on, __ATOMIC_ACQUIRE), sweep = cold ? hos_cold_sweep_now() : 1;
    size_t n = 0, cap = 4096;
    uint32_t *out = hos_xmalloc(cap * sizeof *out, "the written pages' list");
    for (int r = 0; r < nranges; r++) {
        const uint64_t lo = ranges[r][0], hi = ranges[r][1] < hos_guest_size() ? ranges[r][1] : hos_guest_size();
        uint64_t p1 = (hi + 4095) >> 12;
        if (p1 > A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES;
        uint64_t p = lo >> 12;
        while (p < p1) {
            if (p + 256 <= p1) {   /* (256 pages a look; the marked bytes taken from the block as read) */
                if (cold && !(p & 255) && a64_cold[p >> 8] == 2 && !sweep) {
                    p += 256;
                    continue;
                }
                uint64_t w[32], any = 0;
                memcpy(w, &a64_dirty[p], 256);
                for (int k = 0; k < 32; k++) any |= w[k];
                if (any && cold && a64_cold[p >> 8]) hos_cold_late_mark(p);
                if (any)
                    for (int k = 0; k < 32; k++)
                        for (int b = 0; w[k] && b < 8; b++)
                            if ((w[k] >> (8 * b)) & 0xFF) collect_take(p + 8 * k + b, &out, &n, &cap);
                p += 256;
                continue;
            }
            if (p + 32 <= p1) {   /* (32 pages a load; the marked bytes of a block taken from the block as read) */
                uint64_t w[4];
                memcpy(w, &a64_dirty[p], 32);
                if (w[0] | w[1] | w[2] | w[3])
                    for (int k = 0; k < 4; k++)
                        for (int b = 0; w[k] && b < 8; b++)
                            if ((w[k] >> (8 * b)) & 0xFF) collect_take(p + 8 * k + b, &out, &n, &cap);
                p += 32;
                continue;
            }
            if (p + 8 <= p1) {
                uint64_t w;
                memcpy(&w, &a64_dirty[p], 8);
                for (int b = 0; w && b < 8; b++)
                    if ((w >> (8 * b)) & 0xFF) collect_take(p + b, &out, &n, &cap);
                p += 8;
                continue;
            }
            if (__atomic_load_n(&a64_dirty[p], __ATOMIC_RELAXED)) collect_take(p, &out, &n, &cap);
            p++;
        }
    }
    *pages = out;
    return (int64_t)n;
}
static int64_t collect_in(const uint64_t (*ranges)[2], int nranges, uint32_t **pages) {
    if (collect_fast_on()) return collect_in_fast(ranges, nranges, pages);
    const int cold = __atomic_load_n(&hos_cold_on, __ATOMIC_ACQUIRE), sweep = cold ? hos_cold_sweep_now() : 1;
    size_t n = 0, cap = 4096;
    uint32_t *out = hos_xmalloc(cap * sizeof *out, "the written pages' list");
    for (int r = 0; r < nranges; r++) {
        const uint64_t lo = ranges[r][0], hi = ranges[r][1] < hos_guest_size() ? ranges[r][1] : hos_guest_size();
        uint64_t p1 = (hi + 4095) >> 12;
        if (p1 > A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES;
        for (uint64_t p = lo >> 12; p < p1;) {
            if (!(p & 255) && p + 256 <= p1) {   /* (256 pages at a time while none is marked: the ranges are mostly clean) */
                if (cold && a64_cold[p >> 8] == 2 && !sweep) {   /* (HOS_COLD_WATCH: read-only since its marks were last clear) */
                    p += 256;
                    continue;
                }
                uint64_t w[32], any = 0;
                memcpy(w, &a64_dirty[p], 256);
                for (int k = 0; k < 32; k++) any |= w[k];
                if (any && cold && a64_cold[p >> 8]) hos_cold_late_mark(p);
                if (!any) {
                    p += 256;
                    continue;
                }
            }
            if (!(p & 31) && p + 32 <= p1) {   /* (32 pages at a time while none is marked) */
                uint64_t w[4];
                memcpy(w, &a64_dirty[p], 32);
                if (!(w[0] | w[1] | w[2] | w[3])) {
                    p += 32;
                    continue;
                }
            }
            if (!(p & 7) && p + 8 <= p1) {   /* (eight pages a load while none is marked) */
                uint64_t w;
                memcpy(&w, &a64_dirty[p], 8);
                if (!w) {
                    p += 8;
                    continue;
                }
            }
            if (__atomic_load_n(&a64_dirty[p], __ATOMIC_RELAXED) && __atomic_exchange_n(&a64_dirty[p], 0, __ATOMIC_ACQUIRE)) {
                if (n == cap) out = hos_xrealloc(out, (cap *= 2) * sizeof *out, "the written pages' list");
                out[n++] = (uint32_t)p;
            }
            p++;
        }
    }
    *pages = out;
    return (int64_t)n;
}
/* (RECRUN4, RX_VK_COLLECT_PEEK) 1 when any mark within the ranges is set, 0 when none: the pages collect_in reads, read only (clears
   nothing, no cold-watch bookkeeping: a mark in a block collect_in would skip as cold counts as set here, and the caller then
   takes the marks as it always did). 256 marks a load pair, then 32, then one */
static int host_collect_peek_in(const uint64_t (*ranges)[2], int nranges) {
    for (int r = 0; r < nranges; r++) {
        const uint64_t lo = ranges[r][0], hi = ranges[r][1] < hos_guest_size() ? ranges[r][1] : hos_guest_size();
        uint64_t p1 = (hi + 4095) >> 12;
        if (p1 > A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES;
        uint64_t p = lo >> 12;
        while (p + 256 <= p1) {
            uint64_t w[32], any = 0;
            memcpy(w, &a64_dirty[p], 256);
            for (int k = 0; k < 32; k++) any |= w[k];
            if (any) return 1;
            p += 256;
        }
        while (p + 32 <= p1) {
            uint64_t w[4];
            memcpy(w, &a64_dirty[p], 32);
            if (w[0] | w[1] | w[2] | w[3]) return 1;
            p += 32;
        }
        for (; p < p1; p++)
            if (__atomic_load_n(&a64_dirty[p], __ATOMIC_RELAXED)) return 1;
    }
    return 0;
}
static int64_t host_collect(uint32_t **pages) {
    static uint64_t (*ranges)[2];
    if (!ranges) ranges = hos_xmalloc(sizeof *ranges * 4096, "the GPU ranges' list");
    return collect_in(ranges, hos_gpu_guest_ranges(ranges, 4096), pages);
}
/* (HeyListen, TICK-054) HOS_NVN_HOLD_CHECK=1 (nvn_native.c): what a held submit's capture would have held, taken at the submit:
   the marks over the GPU ranges read and cleared, and the pages' bytes copied (at most 16 K pages, 64 MB). At the flush,
   hos_hold_check counts the pages marked again since (the game wrote them between the submit and the flush) and those whose
   bytes differ from the copy, then marks them all again so that the flush's capture takes them, as it would have. */
int64_t hos_hold_snapshot(uint32_t **pages, uint8_t **copy) {
    static uint64_t (*ranges)[2];
    if (!ranges) ranges = hos_xmalloc(sizeof *ranges * 4096, "the GPU ranges' list");
    const int64_t n = collect_in(ranges, hos_gpu_guest_ranges(ranges, 4096), pages);
    *copy = NULL;
    if (n > 0 && n <= 16384) {
        *copy = malloc((size_t)n * 4096);
        if (*copy) {
            const uint8_t *base = hos_guest_base();
            for (int64_t i = 0; i < n; i++) memcpy(*copy + i * 4096, base + ((uint64_t)(*pages)[i] << 12), 4096);
        }
    }
    return n;
}
void hos_hold_check(uint32_t *pages, int64_t n, uint8_t *copy, int64_t *again, int64_t *differ) {
    const uint8_t *base = hos_guest_base();
    *again = *differ = 0;
    for (int64_t i = 0; i < n; i++) {
        const uint32_t p = pages[i];
        if (__atomic_load_n(&a64_dirty[p], __ATOMIC_ACQUIRE)) {
            (*again)++;
            if (copy && memcmp(copy + i * 4096, base + ((uint64_t)p << 12), 4096)) (*differ)++;
        }
    }
    for (int64_t i = 0; i < n; i++) __atomic_store_n(&a64_dirty[pages[i]], 1, __ATOMIC_RELEASE);
    free(pages);
    free(copy);
}
/* (only within the given guest ranges: the submit-time capture of the mirrored pools, a small part of the 20 ms the
   whole collection takes) */
static int64_t host_collect_in(const uint64_t (*ranges)[2], int n, uint32_t **pages) { return collect_in(ranges, n, pages); }
#else
static int64_t host_collect(uint32_t **pages) {
    int64_t n = -1;
    *pages = rx_collect_written(&n);
    return n;
}
static int64_t host_collect_in(const uint64_t (*ranges)[2], int n, uint32_t **pages) { (void)ranges, (void)n; *pages = 0; return 0; }
static int host_collect_peek_in(const uint64_t (*ranges)[2], int n) { (void)ranges, (void)n; return 1; }
#endif
static void host_free_pages(uint32_t *pages) { free(pages); }
static void host_mark_written(const void *p, uint64_t n) {
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
    hos_mark_written(p, (size_t)n);
#else
    (void)p, (void)n;
#endif
}

/* (the renderer's own guest memory: the address space above the heap, as the game's own regions, committed and
   zeroed; the region allocator never hands it to the game) */
static uint64_t host_guest_alloc(uint64_t size) {
    const uint64_t a = hos_region_alloc(size, 0x10000);
    if (a) memset(hos_guest_base() + a, 0, size);
    return a;
}

void hos_watch_guest_writes(const uint8_t *data, uint64_t size);   /* nvn_native.c */
static void host_watch_guest_writes(uint64_t guest, uint64_t size) { hos_watch_guest_writes(hos_guest_base() + guest, size); }
static float host_aspect_ratio(void) { return hos_aspect_ratio; }
int hos_mouse_pointer(MkwVkPointer *out);   /* display.c, posix/display_sdl.c */
int hos_sdl_gyro_status(void);   /* pad_sdl.c */
extern const char *hos_romfs_dir;   /* nn_fs.c, set by hos_main.c */
static const char *host_romfs_dir(void) { return hos_romfs_dir; }

#ifdef _WIN32
static unsigned char menu_key_press[256];
void hos_vk_note_key_press(unsigned key) {
    if (key < sizeof menu_key_press) __atomic_store_n(&menu_key_press[key], 1, __ATOMIC_RELAXED);
}
int hos_vk_take_key_press(int key) {
    return (unsigned)key < sizeof menu_key_press &&
           __atomic_exchange_n(&menu_key_press[key], 0, __ATOMIC_RELAXED);
}
#define host_take_key_press hos_vk_take_key_press
#else
#define host_take_key_press NULL
#endif

/* (issue 55 and 62, Longshot 1280) the renderer's C++ allocations refused for 5 s at the commit limit: the line and the notice (waited
   for: the game stops right after), then the fatal, as hos_alloc_failed ends */
static void host_out_of_memory(const char *what) {
    hos_log("mem: %s: out of memory", what);
    hos_out_of_memory(1);
#ifdef _WIN32
    hos_fatal(NULL, "out of memory (RAM plus the page file): %s", what);
#else
    hos_fatal(NULL, "out of memory (RAM plus swap): %s", what);
#endif
}

/* (heylisten, version 16) the Vulkan back end found only a software renderer (llvmpipe, lavapipe, SwiftShader): the game cannot run
   on it, and the GPU's own driver is missing. The window (a message box: Windows', on Linux SDL's, through host/posix's MessageBoxA,
   which also writes it to stderr; none for HOS_HEADLESS), then the game ends with 3, the code of no usable Vulkan in a
   --prepare-shaders run (hos_main.c). A clean end: the crash window has nothing to say about it */
static void host_no_usable_gpu(const char *text) {
    hos_log("rx: no usable Vulkan GPU: only a software renderer was found, so the game stops (exit code 3)");
    const char *headless = getenv("HOS_HEADLESS");
    if (!headless || atoi(headless) == 0) {
#ifndef _WIN32
        int hos_sdl_load(void);
        hos_sdl_load();   /* (host/posix MessageBoxA shows it through the SDL already loaded) */
#endif
        MessageBoxA(NULL, text, "HeyListen: graphics driver", MB_OK | MB_ICONERROR | MB_TOPMOST);
    }
    hos_log_flush();
    void hos_crash_clean_end(void);
    hos_crash_clean_end();
    ExitProcess(3);
}

int hos_oot_player_seen(void);   /* (host/hos_main.c) */
int hos_bare_head_live(uint64_t guest);   /* (host/hl_trace.c, CRASH3: a bare storage entry's block freed by the game) */
void hos_gpu_wrote(uint64_t guest, uint64_t size, uint64_t value);   /* (host/mkw_glue.c: the crash record's last GPU write-back by page) */
static MkwVkHost vk_host = {   /* (not const: trace_gpu set when HL_TRACE is on) */
    MKWVK_API_VERSION, host_log, hos_guest_base, hos_guest_size, hos_gpu_ptr, nvn_gpu_guest, nvn_gpu_read,
    nvn_gpu_write, host_collect, host_free_pages, host_mark_written, hos_ticks, hos_now_ns, nvn_tex_layout,
    nvn_tex_level_offset, nvn_fmt_bpb, nvn_tex_level_tiles, nvn_tex_linear_stride, nvn_depth_minus_w, hos_gpu_pools,
    hos_gpu_maps_generation, nvn_vmap_generation, hos_reserved_cpus, host_collect_in, host_guest_alloc,
    host_watch_guest_writes, hos_pad_raw, hos_binding, hos_bind, host_aspect_ratio, host_take_key_press,
    hos_mouse_pointer, hos_mic_count, hos_mic_name, hos_mic_select, hos_sdl_gyro_status, hos_log_flush, hos_prompts_face,
    host_romfs_dir, NULL, hos_perf_info, host_out_of_memory, host_no_usable_gpu, hos_profile_pc, hos_profile_build_id, hos_profile_threads, hos_oot_player_seen,
    hos_out_count, hos_out_name, hos_out_id, hos_out_select, hos_bare_head_live, hos_gpu_wrote, hos_gpu_guest_ranges_exact, host_collect_peek_in,
};

static const MkwVkRenderer *vk;   /* the Vulkan back end, when it was chosen and started */
static void (*vk_precopy_kick)(void);   /* (TICK-054) the renderer's pre-copy thread kicked (RX_VK_PRECOPY_KICK=1) */
/* (TICK-054) HOS_PRECOPY_KICK=1 (host/nn_os_sync.c): the capture's pre-copy thread starts a round now */
void rx_precopy_kick(void) { if (vk_precopy_kick) vk_precopy_kick(); }
static HMODULE vk_module;   /* (the last back end loaded: rx_close_asked) */
/* (PIPE2, RX_VK_ORDER_THREAD) the back end replays on an order thread: an event poll waits for the jobs handed over before it, as
   the submitting thread's replay had them done (nvn_native.c nvnEventGetValue); the core given up only when there are some */
static int (*vk_order_join)(void), (*vk_order_behind)(void);
void rx_order_join(void) {
    if (!vk_order_behind || !vk_order_behind()) return;
    const int away = hos_vcore_away();
    vk_order_join();
    if (away) hos_vcore_back();
}

/* The game registers its first textures and samplers before the window's thread starts the renderer (NVN is up
   first): those calls are kept here and given to the renderer rx_start chose, in order. Without that the Vulkan back
   end never knew the first ~0x60 texture slots, and lit geometry sampled them as its black dummy.
   The texels the game writes then (WriteTexels) are kept too, with a copy of their data: without a renderer they went
   nowhere (Linux has no WebGPU renderer to take them), and a texture filled so at boot kept zeros in its storage. OoT's
   4x4 white placeholder is one: bound in place of the ground fog's depth, it read 0 and hid the ground fog at some camera
   angles. That happened when the window's thread started the renderer after the game had begun (windowed, not headless). */
typedef struct {
    int kind;   /* 0 texture registration, 1 sampler registration, 2 texture pool size, 3 texture finalized, 4 texture
                   made, 5 texels written */
    int id;
    nvn_tex t;
    nvn_view v;
    int has_view;
    nvn_samp_par p;
    /* (5: WriteTexels) */
    unsigned level, layer0;
    NVNcopyRegion r;
    uint64_t row, img;
    uint8_t *data;
} early_call;
static early_call *early;
static size_t n_early, cap_early;
static volatile LONG started;   /* rx_start chose (the calls go straight to the renderer from then on) */
static SRWLOCK early_lock = SRWLOCK_INIT;

static void forward(const early_call *c);
/* Keeps a call made before rx_start; 0 when the renderer is chosen already (the caller forwards it) */
static int keep_early(const early_call *c) {
    if (started) return 0;
    AcquireSRWLockExclusive(&early_lock);
    if (started) {
        ReleaseSRWLockExclusive(&early_lock);
        return 0;
    }
    if (n_early == cap_early) {
        cap_early = cap_early ? cap_early * 2 : 1024;
        early = (early_call *)realloc(early, cap_early * sizeof *early);
    }
    early[n_early++] = *c;
    ReleaseSRWLockExclusive(&early_lock);
    return 1;
}
/* rx_start: the kept calls given to the renderer chosen, then the gate opened */
static void flush_early(void) {
    AcquireSRWLockExclusive(&early_lock);
    size_t texels = 0;
    for (size_t i = 0; i < n_early; i++) {
        forward(&early[i]);
        if (early[i].kind == 5) texels++, free(early[i].data);
    }
    if (n_early)
        hos_log("rx: %zu texture and sampler calls made before the renderer started (%zu texel writes), given to it", n_early,
                texels);
    free(early);
    early = NULL, n_early = cap_early = 0;
    InterlockedExchange(&started, 1);
    ReleaseSRWLockExclusive(&early_lock);
}

/* (TICK-015) the back end's second export: a game pool's NVN flags (which pools the CPU may read back) */
static void (*vk_pool_flags)(uint64_t gpu, uint64_t size, uint32_t flags);
static int pool_call_gives_core(void);   /* (below) */
void rx_nvn_pool_flags(uint64_t gpu, uint64_t size, uint32_t flags) {
    if (!vk || !vk_pool_flags) return;
    const int away = pool_call_gives_core() ? hos_vcore_away() : 0;
    vk_pool_flags(gpu, size, flags);
    if (away) hos_vcore_back();
}
/* (HeyListen, RX_VK_POOL_FINALIZE) and a live pool's finalize (only a pool object still live: nvn_native.c checks its magic), so the
   back end can retire the import chunks no live pool is left in */
static void (*vk_pool_finalized)(uint64_t gpu, uint64_t size);
void rx_nvn_pool_finalized(uint64_t gpu, uint64_t size) {
    if (!vk || !vk_pool_finalized) return;
    const int away = pool_call_gives_core() ? hos_vcore_away() : 0;
    vk_pool_finalized(gpu, size);
    if (away) hos_vcore_back();
}

/* dll: mkw_vk.dll (our Vulkan back end) or mkw_eden.dll (Eden's renderer driven natively, gpu/eden): one export */
static const MkwVkRenderer *load_vulkan(const char *dll) {
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    char *slash = n ? (strrchr(path, '\\') ? strrchr(path, '\\') : strrchr(path, '/')) : NULL;   /* (linux: '/') */
    if (!slash) return NULL;
    strcpy(slash + 1, dll);
    /* (TICK-054) RX_VK_GONE_RING on by default (=0: off): its switch is read in gpu/vk/vk_texture.cpp, which TICK-053 works on;
       set for the back end here, before it loads, when the user has not set it (the back end and this exe share the UCRT's
       environment: the renderer logs it at its first parallel replay) */
#ifdef _WIN32
    if (!getenv("RX_VK_GONE_RING")) _putenv("RX_VK_GONE_RING=1");
#else
    setenv("RX_VK_GONE_RING", "1", 0);   /* (0: kept when the user set it) */
#endif
    HMODULE m = LoadLibraryA(path);
    if (!m) {
        hos_log("rx: RX_BACKEND=vulkan, but %s did not load (%lu): WebGPU", path, GetLastError());
        return NULL;
    }
    vk_module = m;
    mkwvk_init_fn init = (mkwvk_init_fn)(void *)GetProcAddress(m, "mkwvk_init");
    vk_pool_flags = (void (*)(uint64_t, uint64_t, uint32_t))(void *)GetProcAddress(m, "mkwvk_pool_flags");   /* (TICK-015; optional) */
    vk_pool_finalized = (void (*)(uint64_t, uint64_t))(void *)GetProcAddress(m, "mkwvk_pool_finalized");   /* (RX_VK_POOL_FINALIZE; optional) */
    vk_precopy_kick = (void (*)(void))(void *)GetProcAddress(m, "mkwvk_precopy_kick");   /* (TICK-054; optional) */
    vk_order_join = (int (*)(void))(void *)GetProcAddress(m, "mkwvk_order_join");   /* (PIPE2; optional) */
    vk_order_behind = (int (*)(void))(void *)GetProcAddress(m, "mkwvk_order_behind");
    {   /* (HL_TRACE: the back end's writes into guest memory, for the crash report; host/hl_trace.c) */
        extern volatile uint32_t hl_trace_mask;
        void hl_trace_gpu(uint32_t what, uint64_t guest, uint64_t size, uint64_t pool, uint64_t value, uint64_t done);
        if (hl_trace_mask) vk_host.trace_gpu = hl_trace_gpu;
    }
    const MkwVkRenderer *r = init ? init(&vk_host) : NULL;
    if (!r || r->version != MKWVK_API_VERSION) {
        hos_log("rx: the Vulkan back end did not start: WebGPU");
        return NULL;
    }
    return r;
}

int rx_start(void *hwnd) {
    const char *b = getenv("RX_BACKEND");
    const int eden = b && !_stricmp(b, "eden");
    if (!b || !_stricmp(b, "vulkan") || eden) {   /* (hookshot: Vulkan unless told otherwise; a started game has no RX_BACKEND) */
        const char *dll = eden ? "mkw_eden.dll" : "hookshot_vk.dll";
        const MkwVkRenderer *r = load_vulkan(dll);
        if (r && r->start(hwnd)) {
            vk = r;
            hos_log("rx: renderer: %s (%s)", eden ? "Eden's" : "Vulkan", dll);
            flush_early();
            return 1;
        }
        if (r) hos_log("rx: the Vulkan back end could not start on the window: WebGPU");
        /* (v0.4.2 and v0.4.3: three players whose vkCreateInstance failed fell through to the WebGPU renderer, which panicked
           inside wgpu_native.dll (an uncaught C++ exception, KERNELBASE 0xe06d7363) and ended as a crash report. That renderer was
           never made for this game: a PC with no usable Vulkan driver is told so, and the log keeps the reason the back end gave.
           RX_BACKEND=webgpu (or any other value) still reaches it) */
        if (!eden && !getenv("HOS_VK_FALLBACK_WEBGPU"))
            hos_fatal(NULL, "no usable Vulkan driver: HeyListen needs a GPU driver with Vulkan 1.3 (update your graphics driver; the log "
                            "has the Vulkan back end's reason, \"vk: vkCreateInstance failed\" or the device lines before it)");
    }
    const int ok = wgr_start(hwnd);
    flush_early();
    return ok;
}
/* (hookshot) hookshot --prepare-shaders: the Vulkan back end started with no window and no game, which prepares
   every shader in its start (gpu/vk/vk_main.cpp started_up) and is then let go. 0 when there is no usable Vulkan */
int rx_prepare_shaders(void) {
    const MkwVkRenderer *r = load_vulkan("hookshot_vk.dll");
    return r && r->start(NULL);
}
/* (hookshot) the window is being closed: a back end still preparing its shaders stops and keeps what it made first (a few
   seconds at most). One without the export (an older one) has nothing to keep */
void rx_close_asked(void) {
    /* (first, before anything that takes time: the player asked to quit, so however the process ends from here (a second
       close of a window that stopped answering) the crash window says nothing; a crash still counts: host/hos_crash_dialog.h) */
    void hos_crash_quit_asked(void);
    hos_crash_quit_asked();
    if (!vk_module) return;
    void (*close_asked)(void) = (void (*)(void))(void *)GetProcAddress(vk_module, "mkwvk_close_asked");
    if (close_asked) close_asked();
}
void rx_resize(int width, int height) { vk ? vk->resize(width, height) : wgr_resize(width, height); }
const char *rx_describe(void) { return vk ? vk->describe() : wgr_describe(); }
void rx_stats(int64_t *draws, int64_t *skipped, int64_t *pipelines) {
    vk ? vk->stats(draws, skipped, pipelines) : wgr_stats(draws, skipped, pipelines);
}
void rx_nvn_submit(const uint64_t *handles, int n) { vk ? vk->nvn_submit(handles, n) : wgr_nvn_submit(handles, n); }
void rx_nvn_submit_q(const uint64_t *handles, int n, uint64_t queue) {
    if (vk && vk->nvn_submit_q) vk->nvn_submit_q(handles, n, queue);
    else rx_nvn_submit(handles, n);
}
uint64_t rx_nvn_fence(void) { return vk ? vk->nvn_fence() : wgr_nvn_fence(); }
uint64_t rx_nvn_fence_q(uint64_t queue) { return vk && vk->nvn_fence_q ? vk->nvn_fence_q(queue) : rx_nvn_fence(); }
uint64_t rx_nvn_pushed(void) { return vk ? vk->nvn_pushed() : wgr_nvn_pushed(); }
uint64_t rx_nvn_replayed(void) { return vk ? vk->nvn_replayed() : wgr_nvn_replayed(); }
int rx_nvn_wait(uint64_t fence, uint64_t timeout_ns) {
    return vk ? vk->nvn_wait(fence, timeout_ns) : wgr_nvn_wait(fence, timeout_ns);
}
void rx_wait_writebacks_reading(const void *p, uint64_t n) {
    vk ? vk->wait_writebacks_reading(p, n) : wgr_wait_writebacks_reading(p, n);
}
void rx_nvn_finish(void) { vk ? vk->nvn_finish() : wgr_nvn_finish(); }
static volatile LONG presents;   /* (the frames shown, for the camera jitter below) */
void rx_nvn_present(const nvn_tex *t, const int crop[4]) {
    InterlockedIncrement(&presents);
    void hos_wide_ui_tick(void);   /* (host/hos_wide_ui.c: the HUD's layout for the picture's shape, each present) */
    hos_wide_ui_tick();
    vk ? vk->nvn_present(t, crop) : wgr_nvn_present(t, crop);
}
/* (hookshot, nx2/oot_jitter.py) the temporal upscaler's camera jitter (NVIDIA DLSS, AMD FSR 4: gpu/vk/vk_temporal.cpp): this frame's sub-pixel offset of the scene's projection, in clip
   space (what P[0][2] and P[1][2] get), into out, for the projection matrix at guest address projection (row major, as the
   game fills its views' uniform buffers from it); 0 when there is none: DLSS and FSR off (or a renderer without them: rx_option
   HOS_OPT_DLSS_JITTER_W and _H, the scene's size in pixels, are 0), or a projection that is not one of the picture's
   (gpu/vk/dlss_math.h dlss_jitter_clip: a shadow map's, the HUD's). The renderer reads the offset back from
   the camera's uniform buffer (gpu/vk/vk_temporal.cpp), so this only has to pick sub-pixel offsets that cover a pixel evenly:
   the Halton (2, 3) sequence, over as many frames as the upscaler's scale wants (HOS_OPT_DLSS_JITTER_PHASES: gpu/vk/dlss_math.h
   dlss_jitter_phases, 8 for DLAA up to 64). */
int hos_dlss_jitter_clip(uint64_t projection, float out[2]) {
    static LONG at = -1;
    static float w, h;
    static int phases;
    const LONG frame = presents;
    if (frame != at) {   /* (asked once a frame: the renderer's lock is not taken for every view) */
        at = frame;
        w = (float)rx_option(HOS_OPT_DLSS_JITTER_W, 0), h = (float)rx_option(HOS_OPT_DLSS_JITTER_H, 0);
        phases = rx_option(HOS_OPT_DLSS_JITTER_PHASES, 16);
    }
    float p[16];
    memcpy(p, GP(projection), sizeof p);
    extern volatile float hos_wide_ratio;
    return dlss_jitter_clip(p, hos_wide_ratio, (unsigned)frame, phases, w, h, out);
}
static void forward(const early_call *c) {
    switch (c->kind) {
    case 0: {
        const nvn_view *v = c->has_view ? &c->v : NULL;
        vk ? vk->nvn_register_texture(c->id, &c->t, v) : wgr_nvn_register_texture(c->id, &c->t, v);
        break;
    }
    case 1: vk ? vk->nvn_register_sampler(c->id, &c->p) : wgr_nvn_register_sampler(c->id, &c->p); break;
    case 2: vk ? vk->nvn_set_texture_pool_size(c->id) : wgr_nvn_set_texture_pool_size(c->id); break;
    case 3: vk ? vk->nvn_texture_released(&c->t) : wgr_nvn_texture_released(&c->t); break;
    case 4: if (vk && vk->nvn_texture_created) vk->nvn_texture_created(&c->t); break;
    case 5:
        vk ? vk->nvn_write_texels(&c->t, c->level, c->layer0, &c->r, c->data, c->row, c->img)
           : wgr_nvn_write_texels(&c->t, c->level, c->layer0, &c->r, c->data, c->row, c->img);
        break;
    }
}
void rx_nvn_register_texture(int id, const nvn_tex *t, const nvn_view *v) {
    if (!started && t) {
        early_call c = {0, id};
        c.t = *t;
        if (v) c.v = *v, c.has_view = 1;
        if (keep_early(&c)) return;
    }
    vk ? vk->nvn_register_texture(id, t, v) : wgr_nvn_register_texture(id, t, v);
}
void rx_nvn_register_sampler(int id, const nvn_samp_par *p) {
    if (!started && p) {
        early_call c = {1, id};
        c.p = *p;
        if (keep_early(&c)) return;
    }
    vk ? vk->nvn_register_sampler(id, p) : wgr_nvn_register_sampler(id, p);
}
void rx_nvn_set_texture_pool_size(int n) {
    if (!started) {
        early_call c = {2, n};
        if (keep_early(&c)) return;
    }
    vk ? vk->nvn_set_texture_pool_size(n) : wgr_nvn_set_texture_pool_size(n);
}
/* (1 when the variable is set to anything but "" or "0") */
static int env_on(const char *name) {
    const char *e = getenv(name);
    return e && e[0] && e[0] != '0';
}
/* (Longshot 1780fbe0c by SadTransGirl, #1827, by hand: the give-up itself came earlier, Mooseca's 77bd2f86d; this adds its off
   switch) A texture's texels read or written by the CPU wait in the Vulkan back end for the GPU to finish everything submitted
   before, and that work can itself wait for a signal the game's main thread makes later. The thread gives its virtual core up
   for the call (a worker on that core waited ~1 s behind it at an area change). HOS_TEXELS_KEEP_CORE=1: kept through the wait,
   as before */
static int texels_keep_core(void) {
    static int keep = -1;
    if (keep < 0) keep = env_on("HOS_TEXELS_KEEP_CORE");
    return keep;
}
/* (HeyListen, v0.4.4, RX_VK_RELEASE_HINT / HOS_RELEASE_KEEP_CORE) A texture's or a program's release, with the replay not
   asynchronous, drains the stopped queues under the order lock and takes the replay's lock: behind a whole submission being
   replayed, 2 s with an RX 580's pipeline compiles (OptimizeChangeBanc held core 4 for 2.0-2.5 s inside hookshot_vk.dll,
   issue 67), and every game thread allowed on that core waited for it. The thread gives its core up for the call when the
   back end says the call would wait (nvn_release_may_wait: a lock held now); releases are thousands a load, so a call
   with the locks free keeps the core and pays nothing. HOS_RELEASE_KEEP_CORE=1: kept always, as before */
/* (STUT3) the window is closing: the back end's caches written, waiting at most budget_ms (MkwVkRenderer::save_caches); 0 when
   there is no Vulkan back end or it did not finish in time */
int rx_save_caches_at_exit(unsigned budget_ms) {
    return vk && vk->save_caches ? vk->save_caches(budget_ms) : 0;
}
static int release_gives_core(void) {
    static int off = -1;
    if (off < 0) off = env_on("HOS_RELEASE_KEEP_CORE");
    if (off || !vk) return 0;
    return !vk->nvn_release_may_wait || vk->nvn_release_may_wait();
}
void rx_nvn_texture_released(const nvn_tex *t) {
    if (!started && t) {
        early_call c = {3, 0};
        c.t = *t;
        if (keep_early(&c)) return;
    }
    const int away = release_gives_core() ? hos_vcore_away() : 0;
    vk ? vk->nvn_texture_released(t) : wgr_nvn_texture_released(t);
    if (away) hos_vcore_back();
}
void rx_nvn_texture_created(const nvn_tex *t) {
    if (!started && t) {
        early_call c = {4, 0};
        c.t = *t;
        if (keep_early(&c)) return;
    }
    if (vk && vk->nvn_texture_created) vk->nvn_texture_created(t);
}
void rx_nvn_program_released(const nvn_prog *p) {
    const int away = release_gives_core() ? hos_vcore_away() : 0;   /* (the replay may be translating it: as texture releases) */
    vk ? vk->nvn_program_released(p) : wgr_nvn_program_released(p);
    if (away) hos_vcore_back();
}
void rx_nvn_read_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst,
                        size_t row, size_t img) {
    /* (the back end's texel copies take replay_mu, which the replay holds through a whole submission: hundreds of ms while
       pipelines compile at boot or a zone's load. No virtual core held meanwhile, as rx_nvn_invalidate) */
    const int away = texels_keep_core() ? 0 : hos_vcore_away();
    vk ? vk->nvn_read_texels(t, level, layer0, r, dst, row, img) : wgr_nvn_read_texels(t, level, layer0, r, dst, row, img);
    if (away) hos_vcore_back();
}
void rx_nvn_write_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src,
                         size_t row, size_t img) {
    if (!started && t && r && src) {   /* (kept with a copy of the data: the caller's buffer is its own again on return) */
        int bw = 1, bh = 1;
        const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
        if (bpb > 0 && bw > 0 && bh > 0 && r->width > 0 && r->height > 0) {
            const uint64_t wb = (uint64_t)((r->width + bw - 1) / bw) * (uint64_t)bpb, hb = (uint64_t)((r->height + bh - 1) / bh);
            const uint64_t depth = r->depth > 0 ? (uint64_t)r->depth : 1;
            /* (the bytes the copy reads: the last row of the last slice ends the data, whatever the strides) */
            const uint64_t n = (depth - 1) * img + (hb - 1) * row + wb;
            early_call c = {5, 0};
            c.t = *t, c.level = level, c.layer0 = layer0, c.r = *r, c.row = row, c.img = img;
            c.data = (uint8_t *)malloc(n);
            if (c.data) {
                memcpy(c.data, src, n);
                if (keep_early(&c)) return;
                free(c.data);
            }
        }
    }
    const int away = texels_keep_core() ? 0 : hos_vcore_away();   /* (replay_mu: as rx_nvn_read_texels) */
    vk ? vk->nvn_write_texels(t, level, layer0, r, src, row, img)
       : wgr_nvn_write_texels(t, level, layer0, r, src, row, img);
    if (away) hos_vcore_back();
}
void rx_nvn_invalidate(uint64_t gpu, uint64_t size) {
    /* The callback can wait for replay or GPU write-back: let another guest thread use this core meanwhile. */
    const int away = hos_vcore_away();
    extern void hl_cull_inval(uint64_t, int64_t, int64_t);   /* (host/hl_cull.c: HL_CULL_LOG's window times it) */
    const int64_t t0 = hos_now_ns();
    vk ? vk->nvn_invalidate(gpu, size) : wgr_nvn_invalidate(gpu, size);
    hl_cull_inval(size, t0, hos_now_ns());
    if (away) hos_vcore_back();
}
int rx_guest_imported(uint64_t lo, uint64_t hi) {
    /* (mkw-recomp 16bc3bc: it takes the back end's pool lock, which the replay holds at times: no virtual core held) */
    const int away = hos_vcore_away();
    const int r = vk && vk->guest_imported ? vk->guest_imported(lo, hi) : 0;
    if (away) hos_vcore_back();
    return r;
}
/* (nvn_native.c: the CPU set an event's value) in order with the submits, for the GPU's waits on it */
int rx_option(int id, int otherwise) { return vk && vk->option ? vk->option(id) : otherwise; }
void rx_option_set(int id, int value) { if (vk && vk->option_set) vk->option_set(id, value); }
void rx_nvn_event_signal(uint64_t gpu, uint32_t value) {
    if (vk && vk->nvn_event_signal) vk->nvn_event_signal(gpu, value);
}
/* (nvn_native.c: virtual pages about to be unmapped or remapped) the Vulkan back end writes what the GPU drew there into
   their memory first */
void rx_nvn_vmap_changing(uint64_t gpu, uint64_t size) {
    /* (mkw-recomp 16bc3bc: it may wait for the replay and the GPU's texels: no virtual core held meanwhile) */
    const int away = hos_vcore_away();
    if (vk && vk->nvn_vmap_changing) vk->nvn_vmap_changing(gpu, size);
    if (away) hos_vcore_back();
}
/* (HeyListen, v0.4.4) The memory pool calls (a pool made, its flags, its finalize: a few hundred a boot, none in the frames) take the
   back end's pool locks, which an import or a replay in progress holds: BootupBackgroundWorkThread sat in a futex inside the renderer
   for 165 s holding core 2 at the start of an Arc B580's boot on Linux (issue 88; every other game thread "ran without a core after
   2000 ms"). The core is given up for them. HOS_RELEASE_KEEP_CORE=1: kept, as before */
static int pool_call_gives_core(void) {
    static int off = -1;
    if (off < 0) off = env_on("HOS_RELEASE_KEEP_CORE");
    return !off;
}
void rx_nvn_pool_created(uint64_t gpu, uint64_t size) {
    if (!vk || !vk->nvn_pool_created) return;
    const int away = pool_call_gives_core() ? hos_vcore_away() : 0;
    vk->nvn_pool_created(gpu, size);
    if (away) hos_vcore_back();
}
