// Direct3D 10 / DXGI bridge for DMC4 Special Edition on Android (arm64-v8a):
// Bridges 32-bit guest D3D10/DXGI COM calls to 64-bit host DXVK (libdxvk_dxgi.so, libdxvk_d3d11.so, libdxvk_d3d10core.so)
// using DXVK's Host WSI backed by Android's ANativeWindow (VK_KHR_android_surface).

#include <vulkan/vulkan.h>
#include <windows.h>
#include <dxgi.h>
#include <d3d10.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dlfcn.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <dirent.h>
#include <time.h>
#include <android/log.h>
#include <android/native_window.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <cstring>
#include <algorithm>
#include "native/wsi/native_host.h"
#include "bc_transcode.h"

extern "C" {
#include "com32.h"
void *dmc4_get_vulkan_proc_addr(void);
void dmc4_set_gpu_turbo(int enable);
void rt_cpu_pin_little(void);
}

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "DMC4D3D10", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "DMC4D3D10", __VA_ARGS__)

// Compile-time checks for structs assumed identical between 32-bit and 64-bit ABIs
static_assert(sizeof(D3D10_BUFFER_DESC) == 20, "D3D10_BUFFER_DESC layout");
#define U_NOTIMPL ((uint32_t)0x80004001u)
static_assert(sizeof(D3D10_TEXTURE2D_DESC) == 44, "D3D10_TEXTURE2D_DESC layout");
static_assert(sizeof(D3D10_TEXTURE3D_DESC) == 36, "D3D10_TEXTURE3D_DESC layout");
static_assert(sizeof(D3D10_TEXTURE1D_DESC) == 32, "D3D10_TEXTURE1D_DESC layout");
static_assert(sizeof(D3D10_VIEWPORT) == 24, "D3D10_VIEWPORT layout");
static_assert(sizeof(D3D10_RECT) == 16, "D3D10_RECT layout");
static_assert(sizeof(D3D10_BOX) == 24, "D3D10_BOX layout");

// ---- Android ANativeWindow & FPS state ----
static std::mutex g_win_mu;
static ANativeWindow *g_android_window = nullptr;
static uint32_t g_panel_w = 1280, g_panel_h = 720;       // Raw physical panel dimensions (for GetDisplayModeList)
static uint32_t g_surf_geom_w = 1280, g_surf_geom_h = 720; // Active swapchain buffer geometry (aspect-matched)
static volatile float g_live_fps = 0.0f;
static volatile int64_t g_present_count = 0;
static uint32_t g_bb_w = 0, g_bb_h = 0, g_bb_msaa = 1;
static uint32_t g_perf_draws = 0, g_frame_draws = 0, g_perf_bufmaps = 0, g_perf_texmaps = 0, g_perf_updsub = 0;
static std::atomic<bool> g_cache_save_in_flight { false };
static uint32_t g_perf_state_skips = 0, g_perf_upd_skips = 0, g_perf_staging_bypasses = 0;
static uint32_t g_perf_prof_frames = 0;
static bool     g_prof_on = true;
static uint64_t g_perf_bufbytes = 0;
static uint64_t g_tk_map = 0, g_tk_upd = 0, g_tk_draw = 0, g_tk_set = 0, g_tk_pres = 0;

// ---- Live Graphics, Thermal & Mali Compatibility Options ----
static std::atomic<int> g_opt_fps_cap         { 0 }; // 0 = unlimited, 30, 40, 45, 50, 60, 120
static std::atomic<int> g_opt_aniso           { 0 }; // 0 = game default, 1 = off, 4, 8, 16
static std::atomic<int> g_opt_async_shaders   { 1 }; // 1 = async pipeline compilation (zero stutter)
static std::atomic<int> g_opt_mip_bias_tenths { 0 }; // -5..+10 -> -0.5..+1.0 MipLODBias
static std::atomic<int> g_opt_thermal_mode    { 1 }; // 0 = Cool, 1 = Balanced, 2 = Performance

// Runtime GPU probe state (detected once before DXVK init)
static bool     g_hw_bc_support   = true;
static bool     g_hw_astc_support = false;
static bool     g_hw_eac_support  = false;
static bool     g_gpu_is_mali          = false;
static bool     g_gpu_is_turnip        = false;
static bool     g_gpu_is_adreno_legacy = false;
static uint32_t g_gpu_vendor_id        = 0;
static char     g_gpu_info_str[256] = "Probing Vulkan GPU...";
static std::mutex g_gpu_info_mu;

// Live 1-second telemetry snapshot for Android HUD & System tab
static std::mutex g_snap_mu;
static float g_snap[12] = {}; // fps, fms, guest_ms, d3d_ms, pres_ms, bb_w, bb_h, draws, sh_done, sh_tot, sh_cached, cache_kb

// ---- 64 KiB mprotect + SIGSEGV dirty-chunk tracker for large WRITE_DISCARD buffers ----
// Eliminates copying 14 MB/frame of unused ring buffer bytes (typically only 100-600 KB are dirtied!).
static constexpr uint32_t DIRTY_CHUNK_SHIFT = 16;                  // 64 KiB (multiple of both 4KB & 16KB pages)
static constexpr uint32_t DIRTY_CHUNK_SIZE  = 1u << DIRTY_CHUNK_SHIFT;
static constexpr uint32_t DIRTY_MIN_BYTES   = 512u * 1024u;        // Track buffers >= 512 KB (682KB, 1MB, 2MB, 10MB)
static constexpr uint32_t DIRTY_MAX_CHUNKS  = 512u;                // Up to 32 MB per buffer
static constexpr uint32_t DIRTY_MAX_SLOTS   = 32u;

struct TrackedRegion {
    std::atomic<int> active { 0 };
    uintptr_t base = 0;
    uintptr_t end  = 0;
    uint32_t  nchunks = 0;
    uint64_t  dirty_bits[DIRTY_MAX_CHUNKS / 64] = {};
};
static TrackedRegion g_tracked[DIRTY_MAX_SLOTS];
static std::mutex    g_tracked_mu;
static std::atomic<uint32_t> g_perf_faults { 0 };

static inline uint64_t now_ns() {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Ultra-low-overhead cycle/counter read (~1-2 ns) for per-call D3D10 profiling
// (replaces 13,000+ clock_gettime() calls per frame!)
static inline __attribute__((always_inline)) uint64_t fast_ticks() {
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return now_ns();
#endif
}

// Sampled per-call profiler (1 of every 16 frames): eliminates ~25,000 serializing
// mrs cntvct_el0 reads/frame on ARM64 while keeping 1-second [perf] breakdowns accurate.
static inline __attribute__((always_inline)) uint64_t prof_begin() {
    return __builtin_expect(g_prof_on, 0) ? fast_ticks() : 0ull;
}
static inline __attribute__((always_inline)) void prof_end(uint64_t t0, uint64_t &acc) {
    if (__builtin_expect(t0 != 0ull, 0)) acc += fast_ticks() - t0;
}

static double tick_to_ms_factor() {
#if defined(__aarch64__)
    static double factor = 0.0;
    if (__builtin_expect(factor == 0.0, 0)) {
        uint64_t f = 0;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
        factor = f ? (1000.0 / (double)f) : 1e-6;
    }
    return factor;
#else
    return 1e-6;
#endif
}

extern "C" int dmc4_handle_dirty_page_fault(void *fault_addr) {
    uintptr_t a = (uintptr_t)fault_addr;
    for (uint32_t i = 0; i < DIRTY_MAX_SLOTS; i++) {
        if (g_tracked[i].active.load(std::memory_order_acquire) != 1) continue;
        uintptr_t base = g_tracked[i].base;
        uintptr_t end  = g_tracked[i].end;
        if (a >= base && a < end) {
            uint32_t chunk = (uint32_t)((a - base) >> DIRTY_CHUNK_SHIFT);
            if (chunk < g_tracked[i].nchunks) {
                void *page = (void *)(base + ((uintptr_t)chunk << DIRTY_CHUNK_SHIFT));
                mprotect(page, DIRTY_CHUNK_SIZE, PROT_READ | PROT_WRITE);
                __atomic_fetch_or(&g_tracked[i].dirty_bits[chunk >> 6],
                                  1ULL << (chunk & 63), __ATOMIC_RELEASE);
                g_perf_faults.fetch_add(1u, std::memory_order_relaxed);
                return 1;
            }
        }
    }
    return 0;
}

// ---- Redundant D3D10 state-binding filter (single-object + array slots, lock-free gen guard) ----
static std::atomic<uint32_t> g_scache_gen { 1 };

struct StateCache {
    static constexpr uint32_t INV = 0xFFFFFFFFu;
    uint32_t seen_gen = 0;
    uint32_t vs = INV, ps = INV, gs = INV, il = INV, rs = INV;
    uint32_t dss = INV, dss_ref = INV;
    uint32_t bs = INV, bs_mask = INV;
    float    bs_factor[4] = {};
    uint32_t ib = INV, ib_fmt = INV, ib_off = INV;
    uint32_t topo = INV;
    uint32_t vs_cb[16], ps_cb[16], gs_cb[16];
    uint32_t ps_smp[16], vs_smp[16], gs_smp[16];
    uint32_t ps_srv[128], vs_srv[16], gs_srv[16];
    uint32_t vb[32], vb_stride[32], vb_off[32];
    uint32_t nrtv = INV, rtv[8], dsv = INV;
    uint32_t nvp = INV;
    D3D10_VIEWPORT vp[16] = {};
    uint32_t nsc = INV;
    D3D10_RECT sc[16] = {};

    void invalidate() {
        vs = ps = gs = il = rs = dss = bs = ib = topo = INV;
        dss_ref = bs_mask = ib_fmt = ib_off = nrtv = dsv = nvp = nsc = INV;
        memset(bs_factor, 0, sizeof bs_factor);
        memset(rtv,    0xFF, sizeof rtv);
        memset(vs_cb,  0xFF, sizeof vs_cb);
        memset(ps_cb,  0xFF, sizeof ps_cb);
        memset(gs_cb,  0xFF, sizeof gs_cb);
        memset(ps_smp, 0xFF, sizeof ps_smp);
        memset(vs_smp, 0xFF, sizeof vs_smp);
        memset(gs_smp, 0xFF, sizeof gs_smp);
        memset(ps_srv, 0xFF, sizeof ps_srv);
        memset(vs_srv, 0xFF, sizeof vs_srv);
        memset(gs_srv, 0xFF, sizeof gs_srv);
        memset(vb,     0xFF, sizeof vb);
        memset(vb_stride, 0, sizeof vb_stride);
        memset(vb_off,    0, sizeof vb_off);
    }
    inline void invalidate_srvs() {
        memset(ps_srv, 0xFF, sizeof ps_srv);
        memset(vs_srv, 0xFF, sizeof vs_srv);
        memset(gs_srv, 0xFF, sizeof gs_srv);
    }
    inline void sync() {
        uint32_t gen = g_scache_gen.load(std::memory_order_relaxed);
        if (__builtin_expect(gen != seen_gen, 0)) {
            invalidate();
            seen_gen = gen;
        }
    }
};
static StateCache g_scache;

extern "C" void android_set_screen_size(int w, int h);

// Dynamic Android 11+/12+ ANativeWindow_setFrameRate hook to prevent LTPO 120Hz -> 60Hz drops!
typedef int32_t (*PFN_ANW_setFrameRate)(ANativeWindow *, float, int8_t);
typedef int32_t (*PFN_ANW_setFrameRateStrategy)(ANativeWindow *, float, int8_t, int8_t);
static void apply_android_window_frame_rate(ANativeWindow *win, int cap) {
    if (!win) return;
    static bool resolved = false;
    static PFN_ANW_setFrameRateStrategy fn_strat = nullptr;
    static PFN_ANW_setFrameRate fn_basic = nullptr;
    if (!resolved) {
        resolved = true;
        void *h = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) h = RTLD_DEFAULT;
        fn_strat = reinterpret_cast<PFN_ANW_setFrameRateStrategy>(
            dlsym(h, "ANativeWindow_setFrameRateWithChangeStrategy"));
        fn_basic = reinterpret_cast<PFN_ANW_setFrameRate>(
            dlsym(h, "ANativeWindow_setFrameRate"));
    }
    // Request 120 Hz for Unlimited / 120 / 40 / 45 / 50 FPS (avoids 60Hz LTPO lock & 60Hz judder);
    // request 60 Hz for 30 / 60 FPS caps.
    float hz = (cap == 30 || cap == 60) ? 60.0f : 120.0f;
    // compatibility = 1 (ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE)
    // changeStrategy = 1 (ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS)
    if (fn_strat)      fn_strat(win, hz, 1, 1);
    else if (fn_basic) fn_basic(win, hz, 1);
}

// Aspect-preserving swapchain geometry scaling: shrinks oversized high-DPI surfaces (e.g. 3000x2120 tablet
// or 2400x1080 phone) down to the exact aspect-matched resolution that fits bb_w x bb_h 1:1 pixel-sharp
// (e.g. 1280x904 on 3000x2120 at 720p -> 5.5x less GPU blit fillrate & 124 MB less VRAM!), while SurfaceFlinger's
// hardware display scaler upscales to native panel at zero GPU cost and zero aspect-ratio distortion.
static void sync_swapchain_surface_size_locked(uint32_t bb_w, uint32_t bb_h) {
    if (!g_android_window || bb_w == 0 || bb_h == 0 || g_panel_w == 0 || g_panel_h == 0)
        return;
    // Only apply while in matching landscape orientation
    if (g_panel_w < g_panel_h || bb_w < bb_h)
        return;

    uint32_t target_w = g_panel_w;
    uint32_t target_h = g_panel_h;
    if ((uint64_t)g_panel_w * bb_h >= (uint64_t)g_panel_h * bb_w) {
        // Panel is wider than game (e.g. 20:9 phone, pillarboxed): match game height 1:1
        if (g_panel_h > bb_h) {
            target_h = bb_h;
            target_w = (uint32_t)(((uint64_t)bb_h * g_panel_w + g_panel_h / 2) / g_panel_h);
            target_w = (target_w + 1u) & ~1u;
        }
    } else {
        // Panel is taller/squarer than game (e.g. 7:5 3000x2120 tablet, letterboxed): match game width 1:1
        if (g_panel_w > bb_w) {
            target_w = bb_w;
            target_h = (uint32_t)(((uint64_t)bb_w * g_panel_h + g_panel_w / 2) / g_panel_w);
            target_h = (target_h + 1u) & ~1u;
        }
    }
    if (target_w > g_panel_w) target_w = g_panel_w;
    if (target_h > g_panel_h) target_h = g_panel_h;
    if (target_w < bb_w) target_w = std::min(bb_w, g_panel_w);
    if (target_h < bb_h) target_h = std::min(bb_h, g_panel_h);

    if (target_w != g_surf_geom_w || target_h != g_surf_geom_h) {
        if (ANativeWindow_setBuffersGeometry(g_android_window, (int32_t)target_w, (int32_t)target_h, 0) == 0) {
            g_surf_geom_w = target_w;
            g_surf_geom_h = target_h;
            fprintf(stderr, "[vk-surf] setBuffersGeometry %ux%u (bb=%ux%u panel=%ux%u)\n",
                    target_w, target_h, bb_w, bb_h, g_panel_w, g_panel_h);
            fflush(stderr);
        }
    }
}

static void sync_swapchain_surface_size(uint32_t bb_w, uint32_t bb_h) {
    std::lock_guard<std::mutex> l(g_win_mu);
    sync_swapchain_surface_size_locked(bb_w, bb_h);
}

extern "C" void dmc4_set_android_window(ANativeWindow *win) {
    std::lock_guard<std::mutex> l(g_win_mu);
    g_android_window = win;
    if (win) {
        int32_t w = ANativeWindow_getWidth(win);
        int32_t h = ANativeWindow_getHeight(win);
        if (w > 0 && h > 0) {
            g_panel_w = (uint32_t)w;
            g_panel_h = (uint32_t)h;
            g_surf_geom_w = (uint32_t)w;
            g_surf_geom_h = (uint32_t)h;
            android_set_screen_size(w, h);
        }
        if (g_bb_w > 0 && g_bb_h > 0)
            sync_swapchain_surface_size_locked(g_bb_w, g_bb_h);
        apply_android_window_frame_rate(win, g_opt_fps_cap.load(std::memory_order_relaxed));
        LOGI("ANativeWindow bound: %p (panel=%ux%u surf=%ux%u)", (void *)win, g_panel_w, g_panel_h, g_surf_geom_w, g_surf_geom_h);
    } else {
        LOGI("ANativeWindow cleared");
    }
}

extern "C" float dmc4_get_live_fps(void) { return g_live_fps; }
extern "C" int64_t dmc4_get_present_count(void) { return g_present_count; }

namespace {

static void wsi_get_window_size(void *hwnd, uint32_t *w, uint32_t *h) {
    (void)hwnd;
    std::lock_guard<std::mutex> l(g_win_mu);
    if (w) *w = g_surf_geom_w;
    if (h) *h = g_surf_geom_h;
}

static void *wsi_get_native_window(void *hwnd) {
    (void)hwnd;
    std::lock_guard<std::mutex> l(g_win_mu);
    return (void *)g_android_window;
}

static int wsi_is_window(void *hwnd) {
    (void)hwnd;
    std::lock_guard<std::mutex> l(g_win_mu);
    return g_android_window != nullptr ? 1 : 0;
}

static int wsi_is_minimized(void *hwnd) {
    (void)hwnd;
    std::lock_guard<std::mutex> l(g_win_mu);
    return g_android_window == nullptr ? 1 : 0;
}

static void wsi_get_display(uint32_t *w, uint32_t *h, uint32_t *mhz) {
    uint32_t ww = 1920, hh = 1080;
    {
        std::lock_guard<std::mutex> l(g_win_mu);
        if (g_panel_w > 0 && g_panel_h > 0) { ww = g_panel_w; hh = g_panel_h; }
    }
    // Guarantee at least 1920x1080 so DMC4 SE's in-game PC Settings always offers up to 1080p
    if (ww < 1920) ww = 1920;
    if (hh < 1080) hh = 1080;
    if (w) *w = ww;
    if (h) *h = hh;
    if (mhz) *mhz = 60000;
}

static int wsi_set_fullscreen(void *hwnd, int fs) { (void)hwnd; (void)fs; return 1; }
static void wsi_resize_window(void *hwnd, uint32_t w, uint32_t h) { (void)hwnd; (void)w; (void)h; }

// ---- DXVK dynamic loader ----
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D10CoreCreateDevice)(IDXGIFactory *, IDXGIAdapter *, UINT, D3D_FEATURE_LEVEL, ID3D10Device **);
typedef void (*PFN_SetWsiCallbacks)(const DxvkHostWsiCallbacks *);
typedef void (*PFN_SetVkProcAddr)(void *);
typedef void (*PFN_DxvkGetShaderStats)(uint32_t *completed, uint32_t *total, uint32_t *compiled);
typedef void (*PFN_DxvkGetPrecompileStats)(uint32_t *completed, uint32_t *total, uint32_t *compiled, uint32_t *states);
typedef void (*PFN_DxvkSetStartupPrecompileMode)(int active);
typedef void (*PFN_DxvkSavePipelineCache)(void);
typedef void (*PFN_DxvkSetAsyncEnabled)(int enabled);
typedef int32_t (*PFN_DxvkGetTid)(void);

struct DxvkFns {
    bool loaded = false;
    PFN_CreateDXGIFactory1 create_factory1 = nullptr;
    PFN_D3D10CoreCreateDevice core_create_device = nullptr;
    PFN_DxvkGetShaderStats get_shader_stats = nullptr;
    PFN_DxvkGetPrecompileStats get_precompile_stats = nullptr;
    PFN_DxvkSetStartupPrecompileMode set_startup_precompile_mode = nullptr;
    PFN_DxvkSavePipelineCache save_pipeline_cache = nullptr;
    PFN_DxvkSetAsyncEnabled set_async_enabled = nullptr;
    PFN_DxvkGetTid get_cs_tid = nullptr;
    PFN_DxvkGetTid get_submit_tid = nullptr;
};
static DxvkFns g_dxvk;
static std::mutex g_dxvk_mu;

// Startup shader pre-compilation progress state (polled by MainActivity UI overlay)
// phase: 0=idle, 1=precompiling cached pipelines, 2=compiling initial boot shaders, 3=saving cache, 4=done
static std::atomic<int> g_startup_phase  { 0 };
static std::atomic<int> g_startup_done   { 0 };
static std::atomic<int> g_startup_total  { 0 };
static std::atomic<int> g_startup_states { 0 };
static std::atomic<int> g_startup_skip   { 0 };

static void run_startup_precompile_wait(int phase) {
    if (!g_dxvk.get_precompile_stats && !g_dxvk.get_shader_stats)
        return;

    auto query = [](uint32_t *done, uint32_t *tot, uint32_t *comp, uint32_t *states) {
        if (g_dxvk.get_precompile_stats) {
            g_dxvk.get_precompile_stats(done, tot, comp, states);
        } else if (g_dxvk.get_shader_stats) {
            g_dxvk.get_shader_stats(done, tot, comp);
            if (states) *states = 0;
        }
    };

    uint32_t done = 0, tot = 0, comp = 0, states = 0;
    query(&done, &tot, &comp, &states);
    if (tot == 0 || done >= tot)
        return;

    g_startup_phase.store(phase, std::memory_order_release);
    g_startup_done.store((int)done, std::memory_order_relaxed);
    g_startup_total.store((int)tot, std::memory_order_relaxed);
    g_startup_states.store((int)states, std::memory_order_relaxed);

    if (g_dxvk.set_startup_precompile_mode)
        g_dxvk.set_startup_precompile_mode(1);

    uint64_t t_start = now_ns();
    constexpr uint64_t MAX_WAIT_NS = 90000000000ull; // 90s safety limit
    while (!g_startup_skip.load(std::memory_order_acquire)) {
        query(&done, &tot, &comp, &states);
        g_startup_done.store((int)done, std::memory_order_relaxed);
        g_startup_total.store((int)tot, std::memory_order_relaxed);
        g_startup_states.store((int)states, std::memory_order_relaxed);
        if (done >= tot)
            break;
        if (now_ns() - t_start >= MAX_WAIT_NS)
            break;
        usleep(25000); // 25ms poll (zero busy-wait)
    }

    if (g_dxvk.set_startup_precompile_mode)
        g_dxvk.set_startup_precompile_mode(0);

    // Auto-save compiled pipeline cache + pipeline states + IR shader cache immediately!
    if (g_dxvk.save_pipeline_cache) {
        g_startup_phase.store(3, std::memory_order_release);
        g_dxvk.save_pipeline_cache();
        query(&done, &tot, &comp, &states);
        g_startup_done.store((int)done, std::memory_order_relaxed);
        g_startup_total.store((int)tot, std::memory_order_relaxed);
        g_startup_states.store((int)states, std::memory_order_relaxed);
    }

    double elapsed_ms = (double)(now_ns() - t_start) * 1e-6;
    fprintf(stderr, "[cache] Startup shader compile phase=%d finished %u/%u (compiled=%u states=%u) in %.0f ms%s\n",
            phase, done, tot, comp, states, elapsed_ms,
            g_startup_skip.load(std::memory_order_relaxed) ? " [skipped]" : "");
    fflush(stderr);
}

// ---- Android ADPF (APerformanceHintManager, API 33+ dynamic load) ----
// Tells MediaTek PowerHAL/FPSGO & Qualcomm PerfHAL our exact frame budget and actual CPU work duration
// for the entire render pipeline (main game thread + dxvk-cs + dxvk-submit + per-frame job workers),
// preventing DVFS clock collapse (e.g. Dimensity 8350 94->24 FPS drops) while saving power when FPS-capped.
struct APerformanceHintManager;
struct APerformanceHintSession;
typedef APerformanceHintManager *(*PFN_APerfHint_getManager)(void);
typedef APerformanceHintSession *(*PFN_APerfHint_createSession)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
typedef int (*PFN_APerfHint_updateTarget)(APerformanceHintSession *, int64_t);
typedef int (*PFN_APerfHint_reportActual)(APerformanceHintSession *, int64_t);
typedef int (*PFN_APerfHint_setThreads)(APerformanceHintSession *, const pid_t *, size_t);
typedef int (*PFN_APerfHint_setPreferPowerEfficiency)(APerformanceHintSession *, bool);
typedef void (*PFN_APerfHint_closeSession)(APerformanceHintSession *);

struct AdpfState {
    bool init_tried = false;
    bool available  = false;
    APerformanceHintManager *mgr = nullptr;
    APerformanceHintSession *session = nullptr;
    PFN_APerfHint_createSession create_session = nullptr;
    PFN_APerfHint_updateTarget  update_target  = nullptr;
    PFN_APerfHint_reportActual  report_actual  = nullptr;
    PFN_APerfHint_setThreads    set_threads    = nullptr;
    PFN_APerfHint_setPreferPowerEfficiency set_power_eff = nullptr;
    PFN_APerfHint_closeSession  close_session  = nullptr;
    int64_t last_target_ns = 0;
    int     last_pe_mode   = -1;
    size_t  thread_count   = 0;
};
static AdpfState g_adpf;

static int64_t adpf_calc_target_ns(int cap, int tmode) {
    // Leave generous burst headroom (72% Balanced / 62% Max Perf / 82% Cool) so Qualcomm/MediaTek
    // PerfHAL never downclocks CPU clusters to the edge of the frame budget and causes 38-47 FPS
    // sawtooth dips when combat draw calls suddenly spike from 500 -> 1500!
    if (cap > 0) {
        int64_t period = 1000000000LL / (int64_t)cap;
        int64_t pct = (tmode == 0) ? 82LL : (tmode == 2 ? 62LL : 72LL);
        return (period * pct) / 100LL;
    }
    if (tmode == 0) return 14000000LL; // Cool: ~60 FPS with headroom
    if (tmode == 2) return  7000000LL; // Performance: ~120 FPS with headroom
    return 9500000LL;                  // Balanced: ~95-100 FPS budget
}

static size_t adpf_collect_tids(int32_t out[8]) {
    size_t n = 0;
    auto push_unique = [&](int32_t tid) {
        if (tid <= 0 || n >= 8) return;
        for (size_t i = 0; i < n; i++) if (out[i] == tid) return;
        out[n++] = tid;
    };
    push_unique((int32_t)syscall(SYS_gettid));
    if (g_dxvk.get_cs_tid)     push_unique(g_dxvk.get_cs_tid());
    if (g_dxvk.get_submit_tid) push_unique(g_dxvk.get_submit_tid());
    int32_t workers[8] = {};
    int nw = rt_get_job_worker_tids(workers, 4);
    for (int i = 0; i < nw; i++) push_unique(workers[i]);
    return n;
}

static void adpf_on_frame_presented(int64_t work_ns, int cap, int tmode, int64_t frame_num, uint32_t frame_draws) {
    if (frame_num < 20) return; // Wait until DXVK + all DMC4 job workers have spawned (critical on Android 13 without setThreads!)
    int64_t target_ns = adpf_calc_target_ns(cap, tmode);

    if (!g_adpf.init_tried) {
        g_adpf.init_tried = true;
        void *h = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) h = RTLD_DEFAULT;
        auto fn_get_mgr = reinterpret_cast<PFN_APerfHint_getManager>(dlsym(h, "APerformanceHint_getManager"));
        g_adpf.create_session = reinterpret_cast<PFN_APerfHint_createSession>(dlsym(h, "APerformanceHint_createSession"));
        g_adpf.update_target  = reinterpret_cast<PFN_APerfHint_updateTarget>(dlsym(h, "APerformanceHint_updateTargetWorkDuration"));
        g_adpf.report_actual  = reinterpret_cast<PFN_APerfHint_reportActual>(dlsym(h, "APerformanceHint_reportActualWorkDuration"));
        g_adpf.set_threads    = reinterpret_cast<PFN_APerfHint_setThreads>(dlsym(h, "APerformanceHint_setThreads"));
        g_adpf.set_power_eff  = reinterpret_cast<PFN_APerfHint_setPreferPowerEfficiency>(dlsym(h, "APerformanceHint_setPreferPowerEfficiency"));
        g_adpf.close_session  = reinterpret_cast<PFN_APerfHint_closeSession>(dlsym(h, "APerformanceHint_closeSession"));

        if (fn_get_mgr && g_adpf.create_session && g_adpf.update_target && g_adpf.report_actual) {
            g_adpf.mgr = fn_get_mgr();
            if (g_adpf.mgr) {
                int32_t tids[8] = {};
                size_t ntids = adpf_collect_tids(tids);
                if (ntids > 0) {
                    g_adpf.session = g_adpf.create_session(g_adpf.mgr, tids, ntids, target_ns);
                    if (g_adpf.session) {
                        g_adpf.available = true;
                        g_adpf.last_target_ns = target_ns;
                        g_adpf.thread_count = ntids;
                        char tbuf[128] = {};
                        size_t pos = 0;
                        for (size_t i = 0; i < ntids && pos + 16 < sizeof(tbuf); i++) {
                            pos += (size_t)snprintf(tbuf + pos, sizeof(tbuf) - pos, "%s%d", i ? "," : "", tids[i]);
                        }
                        fprintf(stderr, "[adpf] session active (threads=%zu target=%.1fms tids=%s)\n",
                                ntids, (double)target_ns * 1e-6, tbuf);
                        LOGI("ADPF session active (threads=%zu target=%.1fms tids=%s)",
                             ntids, (double)target_ns * 1e-6, tbuf);
                    }
                }
            }
        }
        if (!g_adpf.available) {
            fprintf(stderr, "[adpf] unavailable on this device/API\n");
        }
    }

    if (!g_adpf.available || !g_adpf.session) return;

    // On Android 14+, update thread group once if additional worker threads spawned after frame 5
    if (g_adpf.set_threads && (frame_num == 30 || frame_num == 90)) {
        int32_t tids[8] = {};
        size_t ntids = adpf_collect_tids(tids);
        if (ntids > g_adpf.thread_count) {
            pid_t pids[8] = {};
            for (size_t i = 0; i < ntids; i++) pids[i] = (pid_t)tids[i];
            if (g_adpf.set_threads(g_adpf.session, pids, ntids) == 0) {
                g_adpf.thread_count = ntids;
                fprintf(stderr, "[adpf] updated session threads=%zu\n", ntids);
            }
        }
    }

    if (target_ns != g_adpf.last_target_ns) {
        if (g_adpf.update_target(g_adpf.session, target_ns) == 0)
            g_adpf.last_target_ns = target_ns;
    }

    if (g_adpf.set_power_eff) {
        // Only hint low-power efficiency mode when BOTH Cool mode AND capped <= 60 FPS;
        // never downclock PerfHAL when running 120 FPS / Unlimited!
        int want_pe = (tmode == 0 && cap > 0 && cap <= 60) ? 1 : 0;
        if (want_pe != g_adpf.last_pe_mode) {
            g_adpf.set_power_eff(g_adpf.session, want_pe != 0);
            g_adpf.last_pe_mode = want_pe;
        }
    }

    if (work_ns > 0 && work_ns < 250000000LL) {
        int64_t clamped = std::clamp<int64_t>(work_ns, 500000, 100000000);
        // During active 3D gameplay (draws >= 30), floor reported work at 65% of target so brief
        // quiet frames between combos don't make PerfHAL collapse Cortex-X4 clocks right before
        // the next heavy combat frame; menus (draws < 30) still report real low work to stay cool!
        if (frame_draws >= 30 && tmode != 0) {
            int64_t active_floor = (target_ns * 65LL) / 100LL;
            if (clamped < active_floor) clamped = active_floor;
        }
        g_adpf.report_actual(g_adpf.session, clamped);
    }
}

static PFN_vkGetInstanceProcAddr resolve_probe_vk_proc() {
    if (auto custom = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dmc4_get_vulkan_proc_addr()))
        return custom;
    static void *s_sys_vk = nullptr;
    if (!s_sys_vk)
        s_sys_vk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!s_sys_vk)
        return nullptr;
    return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(s_sys_vk, "vkGetInstanceProcAddr"));
}

static void probe_vulkan_gpu() {
    PFN_vkGetInstanceProcAddr get_proc = resolve_probe_vk_proc();
    if (!get_proc) {
        LOGE("Vulkan probe failed: vkGetInstanceProcAddr unavailable");
        return;
    }
    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get_proc(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!pfnCreateInstance) {
        LOGE("Vulkan probe failed: vkCreateInstance symbol missing");
        return;
    }
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "DMC4Recomp";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (pfnCreateInstance(&ci, nullptr, &inst) != VK_SUCCESS || !inst) {
        LOGE("Vulkan probe failed: vkCreateInstance error");
        return;
    }
    auto pfnEnumDevs  = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_proc(inst, "vkEnumeratePhysicalDevices"));
    auto pfnGetProps  = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get_proc(inst, "vkGetPhysicalDeviceProperties"));
    auto pfnGetFeats  = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(get_proc(inst, "vkGetPhysicalDeviceFeatures"));
    auto pfnGetFmt    = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(get_proc(inst, "vkGetPhysicalDeviceFormatProperties"));
    auto pfnDestroy   = reinterpret_cast<PFN_vkDestroyInstance>(get_proc(inst, "vkDestroyInstance"));

    uint32_t cnt = 0;
    if (pfnEnumDevs && pfnGetProps && pfnGetFeats && pfnGetFmt &&
        pfnEnumDevs(inst, &cnt, nullptr) == VK_SUCCESS && cnt > 0) {
        std::vector<VkPhysicalDevice> devs(cnt);
        if (pfnEnumDevs(inst, &cnt, devs.data()) == VK_SUCCESS && cnt > 0) {
            VkPhysicalDeviceProperties props = {};
            VkPhysicalDeviceFeatures feats = {};
            pfnGetProps(devs[0], &props);
            pfnGetFeats(devs[0], &feats);
            g_gpu_vendor_id = props.vendorID;
            g_hw_bc_support = (feats.textureCompressionBC == VK_TRUE);
            g_hw_astc_support = false;
            g_hw_eac_support  = false;
            if (!g_hw_bc_support) {
                auto fmtSampled = [&](VkFormat f) -> bool {
                    VkFormatProperties fp = {};
                    pfnGetFmt(devs[0], f, &fp);
                    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
                };
                if (feats.textureCompressionASTC_LDR == VK_TRUE &&
                    fmtSampled(VK_FORMAT_ASTC_4x4_UNORM_BLOCK) &&
                    fmtSampled(VK_FORMAT_ASTC_4x4_SRGB_BLOCK)) {
                    g_hw_astc_support = true;
                }
                if (feats.textureCompressionETC2 == VK_TRUE &&
                    fmtSampled(VK_FORMAT_EAC_R11_UNORM_BLOCK) &&
                    fmtSampled(VK_FORMAT_EAC_R11_SNORM_BLOCK) &&
                    fmtSampled(VK_FORMAT_EAC_R11G11_UNORM_BLOCK) &&
                    fmtSampled(VK_FORMAT_EAC_R11G11_SNORM_BLOCK)) {
                    g_hw_eac_support = true;
                }
            }
            bool is_turnip = (strstr(props.deviceName, "Turnip") != nullptr) ||
                             (strstr(props.deviceName, "turnip") != nullptr);
            g_gpu_is_turnip = is_turnip;
            g_gpu_is_mali = (props.vendorID == 0x13B5u) ||
                            (strstr(props.deviceName, "Mali") != nullptr) ||
                            (strstr(props.deviceName, "Immortalis") != nullptr);
            g_gpu_is_adreno_legacy = !is_turnip &&
                                     (props.vendorID == 0x5143u) &&
                                     (strstr(props.deviceName, "Adreno (TM) 8") == nullptr);
            uint32_t maj = VK_API_VERSION_MAJOR(props.apiVersion);
            uint32_t min = VK_API_VERSION_MINOR(props.apiVersion);
            const char *bc_tag = g_hw_bc_support ? "HW BC"
                : ((g_hw_astc_support && g_hw_eac_support) ? "ASTC+EAC"
                : (g_hw_astc_support ? "ASTC 4x4" : "SW BC1-5"));
            {
                std::lock_guard<std::mutex> gl(g_gpu_info_mu);
                snprintf(g_gpu_info_str, sizeof g_gpu_info_str, "%s (VK %u.%u, %s)",
                         props.deviceName, maj, min, bc_tag);
            }
            LOGI("Vulkan GPU: %s (vendor=0x%04x, VK %u.%u, hwBC=%d, astc=%d, eac=%d, mali=%d, turnip=%d)",
                 props.deviceName, props.vendorID, maj, min,
                 g_hw_bc_support ? 1 : 0, g_hw_astc_support ? 1 : 0, g_hw_eac_support ? 1 : 0,
                 g_gpu_is_mali ? 1 : 0, is_turnip ? 1 : 0);
            fprintf(stderr, "[vk] GPU: %s (vendor=0x%04x VK=%u.%u hwBC=%d astc=%d eac=%d mali=%d turnip=%d push=%u)\n",
                    props.deviceName, props.vendorID, maj, min,
                    g_hw_bc_support ? 1 : 0, g_hw_astc_support ? 1 : 0, g_hw_eac_support ? 1 : 0,
                    g_gpu_is_mali ? 1 : 0, is_turnip ? 1 : 0,
                    props.limits.maxPushConstantsSize);
        }
    }
    if (pfnDestroy) pfnDestroy(inst, nullptr);
}

static bool load_dxvk() {
    std::lock_guard<std::mutex> l(g_dxvk_mu);
    if (g_dxvk.loaded) return g_dxvk.create_factory1 && g_dxvk.core_create_device;
    g_dxvk.loaded = true;

    probe_vulkan_gpu();

    std::string cache_dir = std::string(rt_data_dir) + "/dxvk";
    mkdir(cache_dir.c_str(), 0755);
    setenv("DXVK_WSI_DRIVER", "Host", 1);
    setenv("DXVK_LOG_PATH", cache_dir.c_str(), 1);
    setenv("DXVK_LOG_LEVEL", "error", 1);
    setenv("DXVK_SHADER_CACHE_PATH", cache_dir.c_str(), 1);
    setenv("DXVK_STATE_CACHE_PATH", cache_dir.c_str(), 1);

    // Check if Vulkan pipeline cache already exists (warm cache needs fewer compiler threads -> cooler!)
    struct stat cst = {};
    bool warm_cache = (stat((cache_dir + "/vk_pipeline_cache.bin").c_str(), &cst) == 0 && cst.st_size > 65536);
    int tmode = g_opt_thermal_mode.load(std::memory_order_relaxed);
    bool hybrid_cpu = (rt_cpu_is_hybrid() != 0);
    // On hybrid CPUs (e.g. Dimensity 8350 4xA715 + 4xA510, SD 8s Gen 3 5+3), DXVK shader compiler
    // threads run on the idle efficiency cores at nice +10. Cap pre-Adreno-8xx QGLC to 2 compiler
    // threads to avoid Qualcomm LLVM compiler memory/thread contention while leaving an efficiency
    // core free for streaming I/O.
    int comp_threads = (tmode == 0 || g_gpu_is_adreno_legacy) ? 2
                     : (g_gpu_is_turnip ? (warm_cache ? 3 : 4)
                     : (warm_cache ? 2 : ((g_gpu_is_mali && hybrid_cpu) ? 3 : (tmode == 2 ? 4 : 3))));
    int max_latency  = (tmode == 0) ? 1 : 2;
    // Mesa Turnip natively supports vkUpdateDescriptorSetWithTemplate (faster on dxvk-cs across
    // 1,200+ draw calls/frame!); keep False on proprietary Qualcomm/Mali as a driver workaround.
    const char *upd_tpl = g_gpu_is_turnip ? "True" : "False";

    char dxvk_cfg[512];
    snprintf(dxvk_cfg, sizeof dxvk_cfg,
             "dxvk.tilerMode = True; "
             "dxvk.numCompilerThreads = %d; "
             "dxvk.tearFree = False; "
             "dxvk.latencySleep = False; "
             "dxvk.enableDescriptorBuffer = False; "
             "dxvk.enableDescriptorHeap = False; "
             "dxvk.enableUnifiedImageLayouts = False; "
             "dxvk.enableDescriptorUpdateTemplates = %s; "
             "d3d11.cachedDynamicResources = a; "
             "d3d11.relaxedBarriers = False; "
             "d3d11.relaxedGraphicsBarriers = False; "
             "dxgi.maxFrameLatency = %d; "
             "dxgi.syncInterval = 0",
             comp_threads, upd_tpl, max_latency);
    setenv("DXVK_CONFIG", dxvk_cfg, 1);
    LOGI("DXVK_CONFIG (tmode=%d warm=%d mali=%d): %s", tmode, warm_cache ? 1 : 0, g_gpu_is_mali ? 1 : 0, dxvk_cfg);

    void *h_dxgi = dlopen("libdxvk_dxgi.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h_dxgi) { LOGE("dlopen(libdxvk_dxgi.so) failed: %s", dlerror()); return false; }
    void *h_d3d11 = dlopen("libdxvk_d3d11.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h_d3d11) { LOGE("dlopen(libdxvk_d3d11.so) failed: %s", dlerror()); return false; }
    void *h_d3d10 = dlopen("libdxvk_d3d10core.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h_d3d10) { LOGE("dlopen(libdxvk_d3d10core.so) failed: %s", dlerror()); return false; }

    static DxvkHostWsiCallbacks cb = {};
    cb.version = 1;
    cb.get_window_size = wsi_get_window_size;
    cb.resize_window   = wsi_resize_window;
    cb.get_metal_layer = wsi_get_native_window;
    cb.is_window       = wsi_is_window;
    cb.is_minimized    = wsi_is_minimized;
    cb.get_display     = wsi_get_display;
    cb.set_fullscreen  = wsi_set_fullscreen;

    if (auto fn = reinterpret_cast<PFN_SetWsiCallbacks>(dlsym(h_dxgi, "dxvk_host_wsi_set_callbacks")))
        fn(&cb);
    if (auto fn = reinterpret_cast<PFN_SetWsiCallbacks>(dlsym(h_d3d11, "dxvk_host_wsi_set_callbacks")))
        fn(&cb);

    if (void *custom_vk_proc = dmc4_get_vulkan_proc_addr()) {
        if (auto fn = reinterpret_cast<PFN_SetVkProcAddr>(dlsym(h_dxgi, "dxvk_set_vulkan_proc_addr")))
            fn(custom_vk_proc);
        if (auto fn = reinterpret_cast<PFN_SetVkProcAddr>(dlsym(h_d3d11, "dxvk_set_vulkan_proc_addr")))
            fn(custom_vk_proc);
    }

    g_dxvk.create_factory1              = reinterpret_cast<PFN_CreateDXGIFactory1>(dlsym(h_dxgi, "CreateDXGIFactory1"));
    g_dxvk.core_create_device           = reinterpret_cast<PFN_D3D10CoreCreateDevice>(dlsym(h_d3d10, "D3D10CoreCreateDevice"));
    g_dxvk.get_shader_stats             = reinterpret_cast<PFN_DxvkGetShaderStats>(dlsym(h_d3d11, "dxvk_get_shader_stats"));
    g_dxvk.get_precompile_stats         = reinterpret_cast<PFN_DxvkGetPrecompileStats>(dlsym(h_d3d11, "dxvk_get_precompile_stats"));
    g_dxvk.set_startup_precompile_mode  = reinterpret_cast<PFN_DxvkSetStartupPrecompileMode>(dlsym(h_d3d11, "dxvk_set_startup_precompile_mode"));
    g_dxvk.save_pipeline_cache          = reinterpret_cast<PFN_DxvkSavePipelineCache>(dlsym(h_d3d11, "dxvk_save_pipeline_cache"));
    g_dxvk.set_async_enabled            = reinterpret_cast<PFN_DxvkSetAsyncEnabled>(dlsym(h_d3d11, "dxvk_set_async_enabled"));
    g_dxvk.get_cs_tid                   = reinterpret_cast<PFN_DxvkGetTid>(dlsym(h_d3d11, "dxvk_get_cs_tid"));
    g_dxvk.get_submit_tid               = reinterpret_cast<PFN_DxvkGetTid>(dlsym(h_d3d11, "dxvk_get_submit_tid"));
    if (g_dxvk.set_async_enabled)
        g_dxvk.set_async_enabled(g_opt_async_shaders.load(std::memory_order_relaxed));
    LOGI("DXVK loaded: CreateDXGIFactory1=%p D3D10CoreCreateDevice=%p async=%p",
         (void *)g_dxvk.create_factory1, (void *)g_dxvk.core_create_device, (void *)g_dxvk.set_async_enabled);
    return g_dxvk.create_factory1 && g_dxvk.core_create_device;
}

// ---- Wrapper table ----
enum class Cls {
    Device, SwapChain, Buffer, Tex1D, Tex2D, Tex3D,
    RTV, DSV, SRV, InputLayout, VS, PS, GS,
    BlendState, DepthStencilState, RasterizerState, SamplerState,
    Query, Multithread, DXGIDevice, DXGIAdapter, DXGIFactory, DXGIOutput
};

struct TexMapRec {
    uint32_t    subres;
    uint32_t    staging;
    void       *host_ptr;
    uint32_t    bytes;
    bool        writeback;
    // Software BC transcoding on Unmap (only when !g_hw_bc_support, e.g. Mali-G615)
    DXGI_FORMAT bc_fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t    mip_w = 0, mip_h = 0;
    uint32_t    src_pitch = 0, dst_pitch = 0;
    bool        bc_hw_compressed = false;
};

struct Wrap {
    ComObj    base;
    IUnknown *host;
    Cls       cls;
    // Buffer persistent staging & dirty-chunk tracking
    uint32_t  buf_size = 0;
    uint32_t  buf_usage = 0;
    uint32_t  buf_bind = 0;
    uint32_t  buf_staging = 0;
    uint32_t  buf_aligned_size = 0;   // non-zero if allocated via gvm_alloc (64 KiB aligned)
    int       tracked_slot = -1;      // index in g_tracked[] when using mprotect dirty tracking
    bool      buf_protected = false;  // true while chunks are PROT_READ
    uint8_t  *buf_shadow = nullptr;   // cached copy for dirty-chunk writeback on NO_OVERWRITE
    uint8_t  *cb_shadow = nullptr;    // cached copy for UpdateSubresource constant-buffer dirty-skip
    bool      cb_valid = false;
    void     *buf_mapped_host = nullptr;
    bool      buf_writeback = false;
    bool      buf_no_overwrite = false;
    bool      staging_cpu_shadow = false;      // STAGING buf copied from DYNAMIC in CPU RAM (zero GPU stall!)
    bool      staging_mapped_cpu_only = false; // STAGING buf mapped purely in CPU RAM (no DXVK Map/Unmap)
    // Software-transcoded BC texture metadata (non-UNKNOWN only on GPUs without HW textureCompressionBC)
    DXGI_FORMAT orig_bc_fmt = DXGI_FORMAT_UNKNOWN;
    bool        bc_hw_compressed = false; // true = HW ASTC 4x4 / EAC; false = SW RGBA8/R8/R8G8
    uint32_t    tex_w = 0, tex_h = 0, tex_d = 1, tex_mips = 1;
    // Texture active maps
    std::vector<TexMapRec> tex_maps;
};

static std::mutex g_mu;
static std::unordered_map<uint64_t, Wrap *> g_wraps; // keyed by ((uintptr_t)host ^ ((uint64_t)cls << 56))

static const ComClass *class_for(Cls k);

static uint64_t wrap_key(void *host, Cls k) {
    return (uint64_t)(uintptr_t)host ^ ((uint64_t)(uint8_t)k << 56);
}

static inline __attribute__((always_inline)) Wrap *unwrap_w(uint32_t g) {
    return g ? reinterpret_cast<Wrap *>(com_host_fast(g)) : nullptr;
}

template<typename T = void>
static inline __attribute__((always_inline)) T *unwrap(uint32_t g) {
    if (!g) return nullptr;
    Wrap *w = unwrap_w(g);
    if (__builtin_expect(!w, 0)) { LOGE("guest passed unknown COM ptr 0x%x", g); return nullptr; }
    return reinterpret_cast<T *>(w->host);
}

static uint32_t wrap(void *host, Cls k) {
    if (!host) return 0;
    std::lock_guard<std::mutex> l(g_mu);
    uint64_t key = wrap_key(host, k);
    auto it = g_wraps.find(key);
    if (it != g_wraps.end()) {
        return it->second->base.guest;
    }
    Wrap *w = new Wrap();
    w->host = static_cast<IUnknown *>(host);
    w->cls  = k;
    if (k == Cls::Buffer) {
        D3D10_BUFFER_DESC d = {};
        static_cast<ID3D10Buffer *>(host)->GetDesc(&d);
        w->buf_size  = d.ByteWidth;
        w->buf_usage = (uint32_t)d.Usage;
        w->buf_bind  = d.BindFlags;
    }
    uint32_t g = com_wrap(&w->base, class_for(k));
    g_wraps[key] = w;
    return g;
}

static void ensure_buf_staging(Wrap *w, bool want_tracked) {
    if (w->buf_staging) return;
    uint32_t sz = w->buf_size ? w->buf_size : 16u;
    if (want_tracked && sz >= DIRTY_MIN_BYTES && sz <= DIRTY_MAX_CHUNKS * DIRTY_CHUNK_SIZE) {
        uint32_t aligned = (sz + DIRTY_CHUNK_SIZE - 1u) & ~(DIRTY_CHUNK_SIZE - 1u);
        uint32_t ga = gvm_alloc(0, aligned, 1, 0x04 /* PAGE_READWRITE */);
        if (ga) {
            w->buf_staging = ga;
            w->buf_aligned_size = aligned;
            std::lock_guard<std::mutex> tl(g_tracked_mu);
            for (uint32_t i = 0; i < DIRTY_MAX_SLOTS; i++) {
                if (g_tracked[i].active.load(std::memory_order_relaxed) == 0) {
                    uintptr_t base = (uintptr_t)G2H(ga);
                    g_tracked[i].base    = base;
                    g_tracked[i].end     = base + aligned;
                    g_tracked[i].nchunks = aligned >> DIRTY_CHUNK_SHIFT;
                    memset(g_tracked[i].dirty_bits, 0, sizeof g_tracked[i].dirty_bits);
                    g_tracked[i].active.store(1, std::memory_order_release);
                    w->tracked_slot = (int)i;
                    break;
                }
            }
            return;
        }
    }
    w->buf_staging = gcalloc(1, sz);
}

static void unprotect_tracked(Wrap *w) {
    if (w->tracked_slot >= 0 && w->buf_protected && w->buf_aligned_size) {
        mprotect(G2H(w->buf_staging), w->buf_aligned_size, PROT_READ | PROT_WRITE);
        w->buf_protected = false;
    }
}

static uint32_t wrap_resource(ID3D10Resource *res) {
    if (!res) return 0;
    D3D10_RESOURCE_DIMENSION dim = D3D10_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    switch (dim) {
    case D3D10_RESOURCE_DIMENSION_BUFFER:    return wrap(res, Cls::Buffer);
    case D3D10_RESOURCE_DIMENSION_TEXTURE1D: return wrap(res, Cls::Tex1D);
    case D3D10_RESOURCE_DIMENSION_TEXTURE2D: return wrap(res, Cls::Tex2D);
    case D3D10_RESOURCE_DIMENSION_TEXTURE3D: return wrap(res, Cls::Tex3D);
    default: return wrap(res, Cls::Tex2D);
    }
}

static void forget(Wrap *w) {
    g_scache_gen.fetch_add(1u, std::memory_order_release);
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_wraps.erase(wrap_key(w->host, w->cls));
    }
    if (w->tracked_slot >= 0) {
        int slot = w->tracked_slot;
        w->tracked_slot = -1;
        {
            std::lock_guard<std::mutex> tl(g_tracked_mu);
            g_tracked[slot].active.store(0, std::memory_order_release);
        }
    }
    if (w->buf_staging) {
        if (w->buf_aligned_size) {
            mprotect(G2H(w->buf_staging), w->buf_aligned_size, PROT_READ | PROT_WRITE);
            gvm_free(w->buf_staging);
        } else {
            gfree(w->buf_staging);
        }
    }
    if (w->buf_shadow) free(w->buf_shadow);
    if (w->cb_shadow) free(w->cb_shadow);
    for (auto &m : w->tex_maps) if (m.staging) gfree(m.staging);
    com_unwrap_free(&w->base);
    delete w;
}

static bool guid_eq(const uint8_t *g, const GUID &id) {
    return g && memcmp(g, &id, 16) == 0;
}

static uint32_t m_QueryInterface(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    const uint8_t *riid = (const uint8_t *)gp(M(1));
    uint32_t ppv = M(2);
    if (!riid || !ppv) return E_POINTER;
    wr32(ppv, 0);

    struct Entry { GUID id; Cls cls; };
    static const Entry known[] = {
        { __uuidof(ID3D10Device),            Cls::Device },
        { __uuidof(ID3D10Multithread),       Cls::Multithread },
        { __uuidof(IDXGISwapChain),          Cls::SwapChain },
        { __uuidof(IDXGIDevice),             Cls::DXGIDevice },
        { __uuidof(IDXGIAdapter),            Cls::DXGIAdapter },
        { __uuidof(IDXGIFactory),            Cls::DXGIFactory },
        { __uuidof(IDXGIOutput),             Cls::DXGIOutput },
        { __uuidof(ID3D10Buffer),            Cls::Buffer },
        { __uuidof(ID3D10Texture1D),         Cls::Tex1D },
        { __uuidof(ID3D10Texture2D),         Cls::Tex2D },
        { __uuidof(ID3D10Texture3D),         Cls::Tex3D },
        { __uuidof(ID3D10RenderTargetView),  Cls::RTV },
        { __uuidof(ID3D10DepthStencilView),  Cls::DSV },
        { __uuidof(ID3D10ShaderResourceView),Cls::SRV },
        { __uuidof(ID3D10InputLayout),       Cls::InputLayout },
        { __uuidof(ID3D10VertexShader),      Cls::VS },
        { __uuidof(ID3D10PixelShader),       Cls::PS },
        { __uuidof(ID3D10GeometryShader),    Cls::GS },
        { __uuidof(ID3D10BlendState),        Cls::BlendState },
        { __uuidof(ID3D10DepthStencilState), Cls::DepthStencilState },
        { __uuidof(ID3D10RasterizerState),   Cls::RasterizerState },
        { __uuidof(ID3D10SamplerState),      Cls::SamplerState },
        { __uuidof(ID3D10Query),             Cls::Query },
    };

    if (guid_eq(riid, __uuidof(IUnknown))) {
        w->host->AddRef();
        wr32(ppv, w->base.guest);
        return S_OK;
    }
    if (guid_eq(riid, __uuidof(ID3D10Resource))) {
        ID3D10Resource *res = nullptr;
        HRESULT hr = w->host->QueryInterface(__uuidof(ID3D10Resource), (void **)&res);
        if (SUCCEEDED(hr) && res) wr32(ppv, wrap_resource(res));
        return (uint32_t)hr;
    }
    for (const auto &e : known) {
        if (guid_eq(riid, e.id)) {
            void *out = nullptr;
            HRESULT hr = w->host->QueryInterface(e.id, &out);
            if (SUCCEEDED(hr) && out) wr32(ppv, wrap(out, e.cls));
            return (uint32_t)hr;
        }
    }
    LOGI("QI unhandled {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
         *(const uint32_t *)riid, *(const uint16_t *)(riid+4), *(const uint16_t *)(riid+6),
         riid[8], riid[9], riid[10], riid[11], riid[12], riid[13], riid[14], riid[15]);
    return E_NOINTERFACE;
}

static uint32_t m_AddRef(CPU *, ComObj *self, const ComMethod *) {
    return reinterpret_cast<Wrap *>(self)->host->AddRef();
}

static uint32_t m_Release(CPU *, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    ULONG r = w->host->Release();
    if (r == 0) forget(w);
    return r;
}

#define D10_IUNKNOWN {"QueryInterface", 3, m_QueryInterface, 0}, {"AddRef", 1, m_AddRef, 0}, {"Release", 1, m_Release, 0}

// ---- Format helpers & Software BC1-BC5 -> RGBA8/R8/R8G8 transcoder (for Mali-G615 / non-BC GPUs) ----
static bool is_bc_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
        return true;
    default: return false;
    }
}

static DXGI_FORMAT bc_to_uncompressed_fmt(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC3_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC3_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_BC4_TYPELESS: return DXGI_FORMAT_R8_TYPELESS;
    case DXGI_FORMAT_BC4_UNORM:    return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_BC4_SNORM:    return DXGI_FORMAT_R8_SNORM;
    case DXGI_FORMAT_BC5_TYPELESS: return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_BC5_UNORM:    return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_BC5_SNORM:    return DXGI_FORMAT_R8G8_SNORM;
    default: return f;
    }
}

static uint32_t bc_uncompressed_bpp(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: return 1u;
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: return 2u;
    default: return 4u;
    }
}

static uint32_t bc_block_bytes(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
        return 8u;
    default:
        return 16u;
    }
}

static bool is_bc123_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        return true;
    default: return false;
    }
}

static bool is_bc45_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
        return true;
    default: return false;
    }
}

static inline bool bc_uses_hw_transcode(DXGI_FORMAT f) {
    if (g_hw_bc_support) return false;
    if (is_bc123_format(f)) return g_hw_astc_support;
    if (is_bc45_format(f))  return g_hw_eac_support;
    return false;
}

static inline uint32_t bc_hw_block_bytes(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
        return 8u;  // VK_FORMAT_EAC_R11_* (8 bytes / 4x4 block)
    default:
        return 16u; // VK_FORMAT_ASTC_4x4_* & VK_FORMAT_EAC_R11G11_* (16 bytes / 4x4 block)
    }
}

static void transcode_bc_surface_to_hw(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                                       const uint8_t *src, uint32_t src_pitch,
                                       uint8_t *dst, uint32_t dst_pitch) {
    if (!src || !dst || w == 0 || h == 0) return;
    uint32_t bx_cnt = std::max(1u, (w + 3u) >> 2);
    uint32_t by_cnt = std::max(1u, (h + 3u) >> 2);
    uint32_t src_blk = bc_block_bytes(fmt);
    uint32_t dst_blk = bc_hw_block_bytes(fmt);
    if (src_pitch < bx_cnt * src_blk) src_pitch = bx_cnt * src_blk;
    if (dst_pitch < bx_cnt * dst_blk) dst_pitch = bx_cnt * dst_blk;

    bool is_bc1 = (fmt == DXGI_FORMAT_BC1_TYPELESS || fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB);
    bool is_bc2 = (fmt == DXGI_FORMAT_BC2_TYPELESS || fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC2_UNORM_SRGB);
    bool is_bc3 = (fmt == DXGI_FORMAT_BC3_TYPELESS || fmt == DXGI_FORMAT_BC3_UNORM || fmt == DXGI_FORMAT_BC3_UNORM_SRGB);
    bool is_bc4 = (fmt == DXGI_FORMAT_BC4_TYPELESS || fmt == DXGI_FORMAT_BC4_UNORM || fmt == DXGI_FORMAT_BC4_SNORM);
    bool is_bc5 = (fmt == DXGI_FORMAT_BC5_TYPELESS || fmt == DXGI_FORMAT_BC5_UNORM || fmt == DXGI_FORMAT_BC5_SNORM);
    bool is_snorm = (fmt == DXGI_FORMAT_BC4_SNORM || fmt == DXGI_FORMAT_BC5_SNORM);

    for (uint32_t by = 0; by < by_cnt; by++) {
        const uint8_t *srow = src + (size_t)by * src_pitch;
        uint8_t *drow = dst + (size_t)by * dst_pitch;
        if (is_bc1) {
            for (uint32_t bx = 0; bx < bx_cnt; bx++)
                bc_transcode::transcode_bc1_block_to_astc(srow + (size_t)bx * 8u, drow + (size_t)bx * 16u);
        } else if (is_bc2 || is_bc3) {
            for (uint32_t bx = 0; bx < bx_cnt; bx++)
                bc_transcode::transcode_bc23_block_to_astc(srow + (size_t)bx * 16u, is_bc2, drow + (size_t)bx * 16u);
        } else if (is_bc4) {
            for (uint32_t bx = 0; bx < bx_cnt; bx++)
                bc_transcode::transcode_bc4_block_to_eac(srow + (size_t)bx * 8u, is_snorm, drow + (size_t)bx * 8u);
        } else if (is_bc5) {
            for (uint32_t bx = 0; bx < bx_cnt; bx++)
                bc_transcode::transcode_bc5_block_to_eac(srow + (size_t)bx * 16u, is_snorm, drow + (size_t)bx * 16u);
        }
    }
}

static inline void rgb565_to_rgb8(uint16_t c, uint8_t &r, uint8_t &g, uint8_t &b) {
    uint32_t r5 = (c >> 11) & 31u;
    uint32_t g6 = (c >> 5)  & 63u;
    uint32_t b5 =  c        & 31u;
    r = (uint8_t)((r5 << 3) | (r5 >> 2));
    g = (uint8_t)((g6 << 2) | (g6 >> 4));
    b = (uint8_t)((b5 << 3) | (b5 >> 2));
}

static inline void decode_bc4_block_u(const uint8_t *blk, uint8_t out[16]) {
    uint8_t a[8];
    a[0] = blk[0]; a[1] = blk[1];
    if (a[0] > a[1]) {
        a[2] = (uint8_t)((6u * a[0] + 1u * a[1] + 3u) / 7u);
        a[3] = (uint8_t)((5u * a[0] + 2u * a[1] + 3u) / 7u);
        a[4] = (uint8_t)((4u * a[0] + 3u * a[1] + 3u) / 7u);
        a[5] = (uint8_t)((3u * a[0] + 4u * a[1] + 3u) / 7u);
        a[6] = (uint8_t)((2u * a[0] + 5u * a[1] + 3u) / 7u);
        a[7] = (uint8_t)((1u * a[0] + 6u * a[1] + 3u) / 7u);
    } else {
        a[2] = (uint8_t)((4u * a[0] + 1u * a[1] + 2u) / 5u);
        a[3] = (uint8_t)((3u * a[0] + 2u * a[1] + 2u) / 5u);
        a[4] = (uint8_t)((2u * a[0] + 3u * a[1] + 2u) / 5u);
        a[5] = (uint8_t)((1u * a[0] + 4u * a[1] + 2u) / 5u);
        a[6] = 0u;
        a[7] = 255u;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= ((uint64_t)blk[2 + i]) << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = a[(bits >> (3 * i)) & 7u];
}

static inline void decode_bc4_block_s(const uint8_t *blk, uint8_t out[16]) {
    int8_t a[8];
    a[0] = (int8_t)blk[0]; a[1] = (int8_t)blk[1];
    if (a[0] > a[1]) {
        a[2] = (int8_t)((6 * a[0] + 1 * a[1]) / 7);
        a[3] = (int8_t)((5 * a[0] + 2 * a[1]) / 7);
        a[4] = (int8_t)((4 * a[0] + 3 * a[1]) / 7);
        a[5] = (int8_t)((3 * a[0] + 4 * a[1]) / 7);
        a[6] = (int8_t)((2 * a[0] + 5 * a[1]) / 7);
        a[7] = (int8_t)((1 * a[0] + 6 * a[1]) / 7);
    } else {
        a[2] = (int8_t)((4 * a[0] + 1 * a[1]) / 5);
        a[3] = (int8_t)((3 * a[0] + 2 * a[1]) / 5);
        a[4] = (int8_t)((2 * a[0] + 3 * a[1]) / 5);
        a[5] = (int8_t)((1 * a[0] + 4 * a[1]) / 5);
        a[6] = -128;
        a[7] = 127;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= ((uint64_t)blk[2 + i]) << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)a[(bits >> (3 * i)) & 7u];
}

static void decode_bc_surface(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                              const uint8_t *src, uint32_t src_pitch,
                              uint8_t *dst, uint32_t dst_pitch) {
    if (!src || !dst || w == 0 || h == 0) return;
    uint32_t bx_cnt = (w + 3u) >> 2;
    uint32_t by_cnt = (h + 3u) >> 2;
    uint32_t blk_sz = bc_block_bytes(fmt);
    if (src_pitch < bx_cnt * blk_sz) src_pitch = bx_cnt * blk_sz;

    bool is_bc1 = (fmt == DXGI_FORMAT_BC1_TYPELESS || fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB);
    bool is_bc2 = (fmt == DXGI_FORMAT_BC2_TYPELESS || fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC2_UNORM_SRGB);
    bool is_bc3 = (fmt == DXGI_FORMAT_BC3_TYPELESS || fmt == DXGI_FORMAT_BC3_UNORM || fmt == DXGI_FORMAT_BC3_UNORM_SRGB);
    bool is_bc4 = (fmt == DXGI_FORMAT_BC4_TYPELESS || fmt == DXGI_FORMAT_BC4_UNORM || fmt == DXGI_FORMAT_BC4_SNORM);
    bool is_bc5 = (fmt == DXGI_FORMAT_BC5_TYPELESS || fmt == DXGI_FORMAT_BC5_UNORM || fmt == DXGI_FORMAT_BC5_SNORM);
    bool is_snorm = (fmt == DXGI_FORMAT_BC4_SNORM || fmt == DXGI_FORMAT_BC5_SNORM);

    for (uint32_t by = 0; by < by_cnt; by++) {
        const uint8_t *srow = src + (size_t)by * src_pitch;
        uint32_t py0 = by << 2;
        uint32_t bh = std::min(4u, h - py0);
        for (uint32_t bx = 0; bx < bx_cnt; bx++) {
            const uint8_t *blk = srow + (size_t)bx * blk_sz;
            uint32_t px0 = bx << 2;
            uint32_t bw = std::min(4u, w - px0);

            if (is_bc1 || is_bc2 || is_bc3) {
                const uint8_t *cblk = is_bc1 ? blk : (blk + 8);
                uint16_t c0 = (uint16_t)(cblk[0] | (cblk[1] << 8));
                uint16_t c1 = (uint16_t)(cblk[2] | (cblk[3] << 8));
                uint32_t idx = (uint32_t)cblk[4] | ((uint32_t)cblk[5] << 8) |
                               ((uint32_t)cblk[6] << 16) | ((uint32_t)cblk[7] << 24);
                uint8_t pal[4][4];
                rgb565_to_rgb8(c0, pal[0][0], pal[0][1], pal[0][2]); pal[0][3] = 255;
                rgb565_to_rgb8(c1, pal[1][0], pal[1][1], pal[1][2]); pal[1][3] = 255;
                if (!is_bc1 || c0 > c1) {
                    pal[2][0] = (uint8_t)((2u * pal[0][0] + pal[1][0] + 1u) / 3u);
                    pal[2][1] = (uint8_t)((2u * pal[0][1] + pal[1][1] + 1u) / 3u);
                    pal[2][2] = (uint8_t)((2u * pal[0][2] + pal[1][2] + 1u) / 3u);
                    pal[2][3] = 255;
                    pal[3][0] = (uint8_t)((pal[0][0] + 2u * pal[1][0] + 1u) / 3u);
                    pal[3][1] = (uint8_t)((pal[0][1] + 2u * pal[1][1] + 1u) / 3u);
                    pal[3][2] = (uint8_t)((pal[0][2] + 2u * pal[1][2] + 1u) / 3u);
                    pal[3][3] = 255;
                } else {
                    pal[2][0] = (uint8_t)((pal[0][0] + pal[1][0]) >> 1);
                    pal[2][1] = (uint8_t)((pal[0][1] + pal[1][1]) >> 1);
                    pal[2][2] = (uint8_t)((pal[0][2] + pal[1][2]) >> 1);
                    pal[2][3] = 255;
                    pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
                }
                uint8_t alpha[16];
                if (is_bc2) {
                    for (int i = 0; i < 8; i++) {
                        uint8_t lo = blk[i] & 0x0Fu, hi = blk[i] >> 4;
                        alpha[2 * i]     = (uint8_t)((lo << 4) | lo);
                        alpha[2 * i + 1] = (uint8_t)((hi << 4) | hi);
                    }
                } else if (is_bc3) {
                    decode_bc4_block_u(blk, alpha);
                }
                for (uint32_t y = 0; y < bh; y++) {
                    uint8_t *dp = dst + (size_t)(py0 + y) * dst_pitch + (size_t)px0 * 4u;
                    for (uint32_t x = 0; x < bw; x++) {
                        uint32_t ti = y * 4u + x;
                        uint32_t ci = (idx >> (2u * ti)) & 3u;
                        dp[0] = pal[ci][0];
                        dp[1] = pal[ci][1];
                        dp[2] = pal[ci][2];
                        dp[3] = is_bc1 ? pal[ci][3] : alpha[ti];
                        dp += 4;
                    }
                }
            } else if (is_bc4) {
                uint8_t ch[16];
                if (is_snorm) decode_bc4_block_s(blk, ch);
                else          decode_bc4_block_u(blk, ch);
                for (uint32_t y = 0; y < bh; y++) {
                    uint8_t *dp = dst + (size_t)(py0 + y) * dst_pitch + px0;
                    for (uint32_t x = 0; x < bw; x++) dp[x] = ch[y * 4u + x];
                }
            } else if (is_bc5) {
                uint8_t rch[16], gch[16];
                if (is_snorm) { decode_bc4_block_s(blk, rch); decode_bc4_block_s(blk + 8, gch); }
                else          { decode_bc4_block_u(blk, rch); decode_bc4_block_u(blk + 8, gch); }
                for (uint32_t y = 0; y < bh; y++) {
                    uint8_t *dp = dst + (size_t)(py0 + y) * dst_pitch + (size_t)px0 * 2u;
                    for (uint32_t x = 0; x < bw; x++) {
                        uint32_t ti = y * 4u + x;
                        dp[0] = rch[ti]; dp[1] = gch[ti];
                        dp += 2;
                    }
                }
            }
        }
    }
}

static uint32_t calc_mip_count(uint32_t w, uint32_t h, uint32_t d, uint32_t req) {
    if (req > 0) return req;
    uint32_t m = std::max({w, h, d, 1u}), c = 1;
    while (m > 1) { m >>= 1; c++; }
    return c;
}

// Convert 32-bit DXGI_SWAP_CHAIN_DESC (60 bytes) <-> 64-bit DXGI_SWAP_CHAIN_DESC
static void scd_in(uint32_t g, DXGI_SWAP_CHAIN_DESC *h) {
    memset(h, 0, sizeof *h);
    h->BufferDesc.Width                   = rd32(g + 0);
    h->BufferDesc.Height                  = rd32(g + 4);
    h->BufferDesc.RefreshRate.Numerator   = rd32(g + 8);
    h->BufferDesc.RefreshRate.Denominator = rd32(g + 12);
    h->BufferDesc.Format                  = (DXGI_FORMAT)rd32(g + 16);
    h->BufferDesc.ScanlineOrdering        = (DXGI_MODE_SCANLINE_ORDER)rd32(g + 20);
    h->BufferDesc.Scaling                 = (DXGI_MODE_SCALING)rd32(g + 24);
    h->SampleDesc.Count                   = rd32(g + 28);
    h->SampleDesc.Quality                 = rd32(g + 32);
    h->BufferUsage                        = rd32(g + 36);
    h->BufferCount                        = rd32(g + 40);
    h->OutputWindow                       = (HWND)(uintptr_t)rd32(g + 44);
    h->Windowed                           = (BOOL)rd32(g + 48);
    h->SwapEffect                         = (DXGI_SWAP_EFFECT)rd32(g + 52);
    h->Flags                              = rd32(g + 56);
}

static void scd_out(const DXGI_SWAP_CHAIN_DESC *h, uint32_t g) {
    wr32(g + 0,  h->BufferDesc.Width);
    wr32(g + 4,  h->BufferDesc.Height);
    wr32(g + 8,  h->BufferDesc.RefreshRate.Numerator);
    wr32(g + 12, h->BufferDesc.RefreshRate.Denominator);
    wr32(g + 16, (uint32_t)h->BufferDesc.Format);
    wr32(g + 20, (uint32_t)h->BufferDesc.ScanlineOrdering);
    wr32(g + 24, (uint32_t)h->BufferDesc.Scaling);
    wr32(g + 28, h->SampleDesc.Count);
    wr32(g + 32, h->SampleDesc.Quality);
    wr32(g + 36, h->BufferUsage);
    wr32(g + 40, h->BufferCount);
    wr32(g + 44, (uint32_t)(uintptr_t)h->OutputWindow);
    wr32(g + 48, (uint32_t)h->Windowed);
    wr32(g + 52, (uint32_t)h->SwapEffect);
    wr32(g + 56, h->Flags);
}

static void convert_subres_in(uint32_t gptr, uint32_t count, std::vector<D3D10_SUBRESOURCE_DATA> &out) {
    out.resize(count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t p = gptr + i * 12;
        out[i].pSysMem          = gp(rd32(p + 0));
        out[i].SysMemPitch      = rd32(p + 4);
        out[i].SysMemSlicePitch = rd32(p + 8);
    }
}

// =====================================================================
// ID3D10DeviceChild / View / Resource shared helpers
// =====================================================================
static uint32_t dc_GetDevice(CPU *c, ComObj *self, const ComMethod *) {
    auto *dc = static_cast<ID3D10DeviceChild *>(reinterpret_cast<Wrap *>(self)->host);
    ID3D10Device *dev = nullptr;
    dc->GetDevice(&dev);
    if (M(1)) wr32(M(1), wrap(dev, Cls::Device));
    return 0;
}

static uint32_t res_GetType(CPU *c, ComObj *self, const ComMethod *) {
    auto *r = static_cast<ID3D10Resource *>(reinterpret_cast<Wrap *>(self)->host);
    D3D10_RESOURCE_DIMENSION dim = D3D10_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (M(1)) wr32(M(1), (uint32_t)dim);
    return 0;
}
static uint32_t res_SetEvictionPriority(CPU *c, ComObj *self, const ComMethod *) {
    static_cast<ID3D10Resource *>(reinterpret_cast<Wrap *>(self)->host)->SetEvictionPriority(M(1));
    return 0;
}
static uint32_t res_GetEvictionPriority(CPU *, ComObj *self, const ComMethod *) {
    return static_cast<ID3D10Resource *>(reinterpret_cast<Wrap *>(self)->host)->GetEvictionPriority();
}

static uint32_t view_GetResource(CPU *c, ComObj *self, const ComMethod *) {
    auto *v = static_cast<ID3D10View *>(reinterpret_cast<Wrap *>(self)->host);
    ID3D10Resource *res = nullptr;
    v->GetResource(&res);
    if (M(1)) wr32(M(1), wrap_resource(res));
    return 0;
}
static uint32_t srv_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    if (M(1)) static_cast<ID3D10ShaderResourceView *>(reinterpret_cast<Wrap *>(self)->host)->GetDesc((D3D10_SHADER_RESOURCE_VIEW_DESC *)G2H(M(1)));
    return 0;
}
static uint32_t rtv_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    if (M(1)) static_cast<ID3D10RenderTargetView *>(reinterpret_cast<Wrap *>(self)->host)->GetDesc((D3D10_RENDER_TARGET_VIEW_DESC *)G2H(M(1)));
    return 0;
}
static uint32_t dsv_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    if (M(1)) static_cast<ID3D10DepthStencilView *>(reinterpret_cast<Wrap *>(self)->host)->GetDesc((D3D10_DEPTH_STENCIL_VIEW_DESC *)G2H(M(1)));
    return 0;
}

// =====================================================================
// ID3D10Buffer
// =====================================================================
static uint32_t buf_Map(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *b = static_cast<ID3D10Buffer *>(w->host);
    D3D10_MAP mapType = (D3D10_MAP)M(1);
    UINT flags = M(2);
    uint32_t ppData = M(3);
    w->cb_valid = false;

    // Zero-stall fast path for STAGING buffers whose CPU mirror was copied from a DYNAMIC buffer
    // (fixes DMC4 SE's F_cdee20 per-frame CopyResource + Map(READ_WRITE) pipeline stall!).
    if (w->staging_cpu_shadow && mapType != D3D10_MAP_WRITE_DISCARD) {
        ensure_buf_staging(w, false);
        w->buf_mapped_host = nullptr;
        w->buf_writeback = false;
        w->buf_no_overwrite = false;
        w->staging_mapped_cpu_only = true;
        g_perf_bufmaps++;
        if (ppData) wr32(ppData, w->buf_staging);
        prof_end(t0, g_tk_map);
        return S_OK;
    }

    void *hptr = nullptr;
    HRESULT hr = b->Map(mapType, flags, &hptr);
    if (FAILED(hr)) { if (ppData) wr32(ppData, 0); prof_end(t0, g_tk_map); return (uint32_t)hr; }

    bool want_tracked = (mapType == D3D10_MAP_WRITE_DISCARD &&
                         w->buf_usage == D3D10_USAGE_DYNAMIC &&
                         w->buf_size >= DIRTY_MIN_BYTES);
    ensure_buf_staging(w, want_tracked);

    static int log_maps = 0;
    if (log_maps < 12 && w->buf_size >= 4096) {
        log_maps++;
        fprintf(stderr, "[buf] Map #%d size=%u KB type=%u usage=%u tracked=%d\n",
                log_maps, w->buf_size / 1024, (unsigned)mapType, w->buf_usage, w->tracked_slot >= 0 ? 1 : 0);
    }

    w->buf_mapped_host = hptr;
    w->buf_writeback = (mapType != D3D10_MAP_READ);
    w->buf_no_overwrite = (mapType == D3D10_MAP_WRITE_NO_OVERWRITE);
    w->staging_mapped_cpu_only = false;

    if (w->tracked_slot >= 0) {
        if (mapType == D3D10_MAP_WRITE_DISCARD) {
            if (!w->buf_protected) {
                memset(g_tracked[w->tracked_slot].dirty_bits, 0, sizeof g_tracked[w->tracked_slot].dirty_bits);
                mprotect(G2H(w->buf_staging), w->buf_aligned_size, PROT_READ);
                w->buf_protected = true;
            }
        } else {
            unprotect_tracked(w);
        }
    }

    if (w->buf_no_overwrite && !w->buf_shadow && w->buf_size >= 16384) {
        w->buf_shadow = (uint8_t *)malloc(w->buf_size);
        if (w->buf_shadow) memcpy(w->buf_shadow, G2H(w->buf_staging), w->buf_size);
    }
    if (mapType == D3D10_MAP_READ || mapType == D3D10_MAP_READ_WRITE) {
        unprotect_tracked(w);
        memcpy(G2H(w->buf_staging), hptr, w->buf_size);
    }
    g_perf_bufmaps++;
    if (ppData) wr32(ppData, w->buf_staging);
    prof_end(t0, g_tk_map);
    return S_OK;
}
static uint32_t buf_Unmap(CPU *, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    auto *w = reinterpret_cast<Wrap *>(self);
    if (w->staging_mapped_cpu_only) {
        w->staging_mapped_cpu_only = false;
        prof_end(t0, g_tk_map);
        return 0;
    }
    auto *b = static_cast<ID3D10Buffer *>(w->host);
    if (w->buf_mapped_host && w->buf_staging && w->buf_writeback) {
        uint8_t *src = (uint8_t *)G2H(w->buf_staging);
        uint8_t *dst = (uint8_t *)w->buf_mapped_host;
        if (w->tracked_slot >= 0 && w->buf_protected && !w->buf_no_overwrite) {
            // Copy ONLY the 64 KiB chunks actually touched by the guest since Map(WRITE_DISCARD)!
            TrackedRegion &tr = g_tracked[w->tracked_slot];
            uint32_t nchunks = tr.nchunks;
            uint32_t c = 0;
            while (c < nchunks) {
                uint64_t word = __atomic_load_n(&tr.dirty_bits[c >> 6], __ATOMIC_ACQUIRE);
                if (!word) { c = (c & ~63u) + 64u; continue; }
                uint32_t bit = c & 63u;
                if (!(word & (1ULL << bit))) { c++; continue; }
                uint32_t run_start = c;
                while (c < nchunks &&
                       (__atomic_load_n(&tr.dirty_bits[c >> 6], __ATOMIC_ACQUIRE) & (1ULL << (c & 63u)))) {
                    c++;
                }
                uint32_t run_end = c;
                uint32_t off = run_start << DIRTY_CHUNK_SHIFT;
                uint32_t end_b = std::min(w->buf_size, run_end << DIRTY_CHUNK_SHIFT);
                if (end_b > off) {
                    uint32_t len = end_b - off;
                    memcpy(dst + off, src + off, len);
                    g_perf_bufbytes += len;
                }
                mprotect(src + off, (size_t)(run_end - run_start) << DIRTY_CHUNK_SHIFT, PROT_READ);
            }
            memset(tr.dirty_bits, 0, sizeof tr.dirty_bits);
        } else if (w->buf_no_overwrite && w->buf_shadow && w->buf_size >= 16384) {
            const uint32_t CHUNK = 4096;
            for (uint32_t off = 0; off < w->buf_size; off += CHUNK) {
                uint32_t n = std::min(CHUNK, w->buf_size - off);
                if (memcmp(src + off, w->buf_shadow + off, n) != 0) {
                    memcpy(dst + off, src + off, n);
                    memcpy(w->buf_shadow + off, src + off, n);
                    g_perf_bufbytes += n;
                }
            }
        } else {
            memcpy(dst, src, w->buf_size);
            if (w->buf_shadow) memcpy(w->buf_shadow, src, w->buf_size);
            g_perf_bufbytes += w->buf_size;
        }
    }
    w->buf_mapped_host = nullptr;
    b->Unmap();
    prof_end(t0, g_tk_map);
    return 0;
}
static uint32_t buf_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *b = static_cast<ID3D10Buffer *>(reinterpret_cast<Wrap *>(self)->host);
    if (M(1)) b->GetDesc((D3D10_BUFFER_DESC *)G2H(M(1)));
    return 0;
}

// =====================================================================
// ID3D10Texture2D / 3D / 1D
// =====================================================================
static uint32_t tex2d_Map(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture2D *>(w->host);
    UINT subres = M(1); D3D10_MAP mt = (D3D10_MAP)M(2); UINT flags = M(3); uint32_t outp = M(4);
    D3D10_MAPPED_TEXTURE2D hm = {};
    HRESULT hr = t->Map(subres, mt, flags, &hm);
    if (FAILED(hr)) return (uint32_t)hr;
    D3D10_TEXTURE2D_DESC d = {}; t->GetDesc(&d);
    uint32_t mips = calc_mip_count(d.Width, d.Height, 1, d.MipLevels);
    uint32_t mip = subres % mips;
    uint32_t mw = std::max(1u, d.Width >> mip);
    uint32_t mh = std::max(1u, d.Height >> mip);
    if (__builtin_expect(w->orig_bc_fmt != DXGI_FORMAT_UNKNOWN, 0)) {
        uint32_t bx = std::max(1u, (mw + 3u) >> 2);
        uint32_t by = std::max(1u, (mh + 3u) >> 2);
        uint32_t bc_pitch = bx * bc_block_bytes(w->orig_bc_fmt);
        uint32_t bytes = bc_pitch * by;
        uint32_t stg = gmalloc(bytes ? bytes : 16);
        w->tex_maps.push_back({subres, stg, hm.pData, bytes, mt != D3D10_MAP_READ,
                               w->orig_bc_fmt, mw, mh, bc_pitch, hm.RowPitch, w->bc_hw_compressed});
        g_perf_texmaps++;
        if (outp) { wr32(outp + 0, stg); wr32(outp + 4, bc_pitch); }
        return S_OK;
    }
    uint32_t rows = is_bc_format(d.Format) ? std::max(1u, (mh + 3) / 4) : mh;
    uint32_t bytes = hm.RowPitch * rows;
    uint32_t stg = gmalloc(bytes ? bytes : 16);
    if (mt == D3D10_MAP_READ || mt == D3D10_MAP_READ_WRITE) memcpy(G2H(stg), hm.pData, bytes);
    w->tex_maps.push_back({subres, stg, hm.pData, bytes, mt != D3D10_MAP_READ,
                           DXGI_FORMAT_UNKNOWN, 0, 0, 0, 0, false});
    g_perf_texmaps++;
    if (outp) { wr32(outp + 0, stg); wr32(outp + 4, hm.RowPitch); }
    return S_OK;
}
static uint32_t tex2d_Unmap(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture2D *>(w->host);
    UINT subres = M(1);
    for (auto it = w->tex_maps.begin(); it != w->tex_maps.end(); ++it) {
        if (it->subres == subres) {
            if (it->writeback && it->host_ptr && it->staging) {
                if (__builtin_expect(it->bc_fmt != DXGI_FORMAT_UNKNOWN, 0)) {
                    if (it->bc_hw_compressed) {
                        transcode_bc_surface_to_hw(it->bc_fmt, it->mip_w, it->mip_h,
                                                   (const uint8_t *)G2H(it->staging), it->src_pitch,
                                                   (uint8_t *)it->host_ptr, it->dst_pitch);
                    } else {
                        decode_bc_surface(it->bc_fmt, it->mip_w, it->mip_h,
                                          (const uint8_t *)G2H(it->staging), it->src_pitch,
                                          (uint8_t *)it->host_ptr, it->dst_pitch);
                    }
                } else {
                    memcpy(it->host_ptr, G2H(it->staging), it->bytes);
                }
            }
            if (it->staging) gfree(it->staging);
            w->tex_maps.erase(it);
            break;
        }
    }
    t->Unmap(subres);
    return 0;
}
static uint32_t tex2d_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture2D *>(w->host);
    if (M(1)) {
        auto *out = (D3D10_TEXTURE2D_DESC *)G2H(M(1));
        t->GetDesc(out);
        if (__builtin_expect(w->orig_bc_fmt != DXGI_FORMAT_UNKNOWN, 0))
            out->Format = w->orig_bc_fmt;
    }
    return 0;
}

static uint32_t tex3d_Map(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture3D *>(w->host);
    UINT subres = M(1); D3D10_MAP mt = (D3D10_MAP)M(2); UINT flags = M(3); uint32_t outp = M(4);
    D3D10_MAPPED_TEXTURE3D hm = {};
    HRESULT hr = t->Map(subres, mt, flags, &hm);
    if (FAILED(hr)) return (uint32_t)hr;
    D3D10_TEXTURE3D_DESC d = {}; t->GetDesc(&d);
    uint32_t md = std::max(1u, d.Depth >> subres);
    uint32_t bytes = hm.DepthPitch * md;
    uint32_t stg = gmalloc(bytes ? bytes : 16);
    if (mt == D3D10_MAP_READ || mt == D3D10_MAP_READ_WRITE) memcpy(G2H(stg), hm.pData, bytes);
    w->tex_maps.push_back({subres, stg, hm.pData, bytes, mt != D3D10_MAP_READ});
    if (outp) { wr32(outp + 0, stg); wr32(outp + 4, hm.RowPitch); wr32(outp + 8, hm.DepthPitch); }
    return S_OK;
}
static uint32_t tex3d_Unmap(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture3D *>(w->host);
    UINT subres = M(1);
    for (auto it = w->tex_maps.begin(); it != w->tex_maps.end(); ++it) {
        if (it->subres == subres) {
            if (it->writeback && it->host_ptr && it->staging) memcpy(it->host_ptr, G2H(it->staging), it->bytes);
            if (it->staging) gfree(it->staging);
            w->tex_maps.erase(it);
            break;
        }
    }
    t->Unmap(subres);
    return 0;
}
static uint32_t tex3d_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    if (M(1)) {
        auto *out = (D3D10_TEXTURE3D_DESC *)G2H(M(1));
        static_cast<ID3D10Texture3D *>(w->host)->GetDesc(out);
        if (__builtin_expect(w->orig_bc_fmt != DXGI_FORMAT_UNKNOWN, 0))
            out->Format = w->orig_bc_fmt;
    }
    return 0;
}

static uint32_t tex1d_Map(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture1D *>(w->host);
    UINT subres = M(1); D3D10_MAP mt = (D3D10_MAP)M(2); UINT flags = M(3); uint32_t ppData = M(4);
    void *hptr = nullptr;
    HRESULT hr = t->Map(subres, mt, flags, &hptr);
    if (FAILED(hr)) return (uint32_t)hr;
    D3D10_TEXTURE1D_DESC d = {}; t->GetDesc(&d);
    uint32_t mips = calc_mip_count(d.Width, 1, 1, d.MipLevels);
    uint32_t bytes = std::max(1u, d.Width >> (subres % mips)) * 16;
    uint32_t stg = gmalloc(bytes);
    if (mt == D3D10_MAP_READ || mt == D3D10_MAP_READ_WRITE) memcpy(G2H(stg), hptr, bytes);
    w->tex_maps.push_back({subres, stg, hptr, bytes, mt != D3D10_MAP_READ});
    if (ppData) wr32(ppData, stg);
    return S_OK;
}
static uint32_t tex1d_Unmap(CPU *c, ComObj *self, const ComMethod *) {
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *t = static_cast<ID3D10Texture1D *>(w->host);
    UINT subres = M(1);
    for (auto it = w->tex_maps.begin(); it != w->tex_maps.end(); ++it) {
        if (it->subres == subres) {
            if (it->writeback && it->host_ptr && it->staging) memcpy(it->host_ptr, G2H(it->staging), it->bytes);
            if (it->staging) gfree(it->staging);
            w->tex_maps.erase(it);
            break;
        }
    }
    t->Unmap(subres);
    return 0;
}
static uint32_t tex1d_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    if (M(1)) static_cast<ID3D10Texture1D *>(reinterpret_cast<Wrap *>(self)->host)->GetDesc((D3D10_TEXTURE1D_DESC *)G2H(M(1)));
    return 0;
}

// =====================================================================
// ID3D10Query & ID3D10Multithread
// =====================================================================
static uint32_t qry_Begin(CPU *, ComObj *self, const ComMethod *) {
    static_cast<ID3D10Query *>(reinterpret_cast<Wrap *>(self)->host)->Begin(); return 0;
}
static uint32_t qry_End(CPU *, ComObj *self, const ComMethod *) {
    static_cast<ID3D10Query *>(reinterpret_cast<Wrap *>(self)->host)->End(); return 0;
}
static uint32_t qry_GetData(CPU *c, ComObj *self, const ComMethod *) {
    auto *q = static_cast<ID3D10Query *>(reinterpret_cast<Wrap *>(self)->host);
    return (uint32_t)q->GetData(gp(M(1)), M(2), M(3));
}
static uint32_t qry_GetDataSize(CPU *, ComObj *self, const ComMethod *) {
    return static_cast<ID3D10Query *>(reinterpret_cast<Wrap *>(self)->host)->GetDataSize();
}
static uint32_t qry_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    if (M(1)) static_cast<ID3D10Query *>(reinterpret_cast<Wrap *>(self)->host)->GetDesc((D3D10_QUERY_DESC *)G2H(M(1)));
    return 0;
}

static uint32_t mt_Enter(CPU *, ComObj *self, const ComMethod *) {
    static_cast<ID3D10Multithread *>(reinterpret_cast<Wrap *>(self)->host)->Enter(); return 0;
}
static uint32_t mt_Leave(CPU *, ComObj *self, const ComMethod *) {
    static_cast<ID3D10Multithread *>(reinterpret_cast<Wrap *>(self)->host)->Leave(); return 0;
}
static uint32_t mt_Set(CPU *c, ComObj *self, const ComMethod *) {
    return (uint32_t)static_cast<ID3D10Multithread *>(reinterpret_cast<Wrap *>(self)->host)->SetMultithreadProtected(M(1) != 0);
}
static uint32_t mt_Get(CPU *, ComObj *self, const ComMethod *) {
    return (uint32_t)static_cast<ID3D10Multithread *>(reinterpret_cast<Wrap *>(self)->host)->GetMultithreadProtected();
}

// =====================================================================
// IDXGISwapChain / IDXGIDevice / IDXGIAdapter / IDXGIFactory / IDXGIOutput
// =====================================================================
static uint32_t sc_Present(CPU *c, ComObj *self, const ComMethod *) {
    auto *sc = static_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    // Gate 2: On the very first frame, finish compiling all initial boot shaders (e.g. DMC4's
    // 842 startup shaders) and auto-save before gameplay/title rendering starts!
    static bool s_boot_shader_gate_done = false;
    if (__builtin_expect(!s_boot_shader_gate_done, 0)) {
        s_boot_shader_gate_done = true;
        if (!g_startup_skip.load(std::memory_order_acquire))
            run_startup_precompile_wait(2);
        g_startup_phase.store(4, std::memory_order_release);
    }

    uint64_t tp0 = fast_ticks();
    HRESULT hr = sc->Present(M(1), M(2));
    // Refresh D3D10 state cache once per frame (lock-free via generation bump)
    g_scache_gen.fetch_add(1u, std::memory_order_release);
    int cap = g_opt_fps_cap.load(std::memory_order_relaxed);
    int tmode = g_opt_thermal_mode.load(std::memory_order_relaxed);
    int64_t n = __atomic_add_fetch(&g_present_count, 1, __ATOMIC_RELAXED);
    if (g_prof_on) g_perf_prof_frames++;
    g_prof_on = ((n & 15) == 0);

    // Report actual CPU+Present frame work duration BEFORE FPS-cap sleep to Android ADPF
    static uint64_t prev_post_sleep_ns = 0;
    uint32_t cur_frame_draws = g_frame_draws;
    g_frame_draws = 0;
    uint64_t t_work_end = now_ns();
    if (prev_post_sleep_ns != 0 && t_work_end > prev_post_sleep_ns) {
        adpf_on_frame_presented((int64_t)(t_work_end - prev_post_sleep_ns), cap, tmode, n, cur_frame_draws);
    }

    // Optional user FPS cap (30 / 40 / 45 / 50 / 60 / 120) with ZERO busy-spin!
    // Uses absolute-time clock_nanosleep(TIMER_ABSTIME) so mobile CPU clusters drop voltage/clock
    // and enter deep idle C-states between frames instead of burning heat in a spin-loop.
    static int last_cap = 0;
    static uint64_t next_frame_ns = 0;
    if (cap != last_cap) {
        last_cap = cap;
        next_frame_ns = 0;
    }
    if (cap > 0) {
        uint64_t period_ns = 1000000000ull / (uint64_t)cap;
        uint64_t now_p = t_work_end;
        if (next_frame_ns == 0 || now_p > next_frame_ns + period_ns * 2) {
            next_frame_ns = now_p + period_ns;
        } else {
            if (now_p < next_frame_ns) {
                struct timespec ts;
                ts.tv_sec  = (time_t)(next_frame_ns / 1000000000ull);
                ts.tv_nsec = (long)(next_frame_ns % 1000000000ull);
                while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
            }
            next_frame_ns += period_ns;
        }
    }
    g_tk_pres += fast_ticks() - tp0;
    static uint64_t t0_ns = 0;
    static int64_t f0 = 0;
    uint64_t now = (cap > 0) ? now_ns() : t_work_end;
    prev_post_sleep_ns = now;
    if (t0_ns == 0) { t0_ns = now; f0 = n; }
    else {
        double dt = (double)(now - t0_ns) * 1e-9;
        if (dt >= 1.0) {
            int64_t df = n - f0;
            g_live_fps = (float)(df / dt);
            uint32_t sh_done = 0, sh_tot = 0, sh_comp = 0, sh_states = 0;
            if (g_dxvk.get_precompile_stats)
                g_dxvk.get_precompile_stats(&sh_done, &sh_tot, &sh_comp, &sh_states);
            else if (g_dxvk.get_shader_stats)
                g_dxvk.get_shader_stats(&sh_done, &sh_tot, &sh_comp);

            // Auto-save VkPipelineCache + pipeline_states.bin + DxvkShaderCache on a low-priority
            // efficiency-core thread, throttled to >=25 new pipelines & >=15s cooldown so FUSE I/O
            // and vkGetPipelineCacheData locks never cause mid-combat frame drops!
            // (App pause / exit / startup precompile still save immediately regardless of threshold.)
            static uint32_t last_saved_comp = 0;
            static uint32_t last_saved_states = 0;
            static uint64_t last_save_ns = 0;
            static uint32_t settle_ticks = 0;
            uint32_t delta_comp = (sh_comp > last_saved_comp) ? (sh_comp - last_saved_comp) : 0u;
            uint32_t delta_states = (sh_states > last_saved_states) ? (sh_states - last_saved_states) : 0u;
            bool big_batch = (delta_comp >= 25u || delta_states >= 25u);
            bool quiet_scene = (df > 0 && (g_perf_draws / (uint32_t)df) < 30u && (delta_comp > 0u || delta_states > 0u));
            bool cooldown_ok = (last_save_ns == 0 || (now - last_save_ns) >= 15000000000ull);
            if (g_dxvk.save_pipeline_cache
                && (big_batch || quiet_scene)
                && cooldown_ok
                && sh_done >= sh_tot
                && !g_cache_save_in_flight.load(std::memory_order_relaxed)) {
                if (++settle_ticks >= 3) {
                    if (!g_cache_save_in_flight.exchange(true, std::memory_order_acq_rel)) {
                        last_saved_comp = sh_comp;
                        last_saved_states = sh_states;
                        last_save_ns = now;
                        settle_ticks = 0;
                        auto save_fn = g_dxvk.save_pipeline_cache;
                        std::thread([save_fn]() {
                            rt_cpu_pin_little();
                            setpriority(PRIO_PROCESS, 0, 15);
                            save_fn();
                            g_cache_save_in_flight.store(false, std::memory_order_release);
                        }).detach();
                    }
                }
            } else {
                settle_ticks = 0;
            }

            static int perf_logs = 0;
            uint32_t faults = g_perf_faults.exchange(0u, std::memory_order_relaxed);
            if (df > 0) {
                double t2ms_all  = tick_to_ms_factor() / (double)df;
                double t2ms_prof = tick_to_ms_factor() / (double)(g_perf_prof_frames > 0 ? g_perf_prof_frames : (uint32_t)df);
                double fms = (dt * 1000.0) / (double)df;
                double mms = (double)g_tk_map  * t2ms_prof;
                double ums = (double)g_tk_upd  * t2ms_prof;
                double sms = (double)g_tk_set  * t2ms_prof;
                double dms = (double)g_tk_draw * t2ms_prof;
                double pms = (double)g_tk_pres * t2ms_all;
                double gms = fms - (mms + ums + sms + dms + pms);
                if (gms < 0.0) gms = 0.0;

                // Measure on-disk pipeline cache size once every 3s
                static float cached_kb = 0.0f;
                if ((perf_logs % 3) == 0 && rt_data_dir[0]) {
                    struct stat st;
                    std::string p = std::string(rt_data_dir) + "/dxvk/vk_pipeline_cache.bin";
                    cached_kb = (stat(p.c_str(), &st) == 0) ? ((float)st.st_size / 1024.0f) : 0.0f;
                }
                {
                    std::lock_guard<std::mutex> sl(g_snap_mu);
                    g_snap[0]  = g_live_fps;
                    g_snap[1]  = (float)fms;
                    g_snap[2]  = (float)gms;
                    g_snap[3]  = (float)(mms + ums + sms + dms);
                    g_snap[4]  = (float)pms;
                    g_snap[5]  = (float)g_bb_w;
                    g_snap[6]  = (float)g_bb_h;
                    g_snap[7]  = (float)(g_perf_draws / df);
                    g_snap[8]  = (float)sh_done;
                    g_snap[9]  = (float)sh_tot;
                    g_snap[10] = (float)sh_comp;
                    g_snap[11] = cached_kb;
                }

                if (perf_logs < 45 || (perf_logs % 3 == 0)) {
                    fprintf(stderr,
                            "[perf] fps=%.1f (%.1fms: map=%.1f upd=%.1f set=%.1f draw=%.1f pres=%.1f guest=%.1f) "
                            "bb=%ux%u draws=%u maps=%u(%.2fMB flt=%u stg=%u) upd=%u(skp=%u) skip=%u sh=%u/%u(%u)\n",
                            g_live_fps, fms, mms, ums, sms, dms, pms, gms,
                            g_bb_w, g_bb_h,
                            (unsigned)(g_perf_draws / df), (unsigned)(g_perf_bufmaps / df),
                            (double)g_perf_bufbytes / (double)df / (1024.0 * 1024.0),
                            (unsigned)(faults / df), (unsigned)(g_perf_staging_bypasses / df),
                            (unsigned)(g_perf_updsub / df), (unsigned)(g_perf_upd_skips / df),
                            (unsigned)(g_perf_state_skips / df),
                            sh_done, sh_tot, sh_comp);
                }
            }
            perf_logs++;
            g_perf_draws = g_perf_bufmaps = g_perf_texmaps = g_perf_updsub = 0;
            g_perf_state_skips = g_perf_upd_skips = g_perf_staging_bypasses = 0;
            g_perf_prof_frames = 0;
            g_perf_bufbytes = 0;
            g_tk_map = g_tk_upd = g_tk_draw = g_tk_set = g_tk_pres = 0;
            t0_ns = now; f0 = n;
        }
    }
    return (uint32_t)hr;
}
static uint32_t sc_GetBuffer(CPU *c, ComObj *self, const ComMethod *) {
    auto *sc = static_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    UINT buf = M(1); const uint8_t *riid = (const uint8_t *)gp(M(2)); uint32_t pp = M(3);
    if (!riid || !pp) return E_POINTER;
    wr32(pp, 0);
    ID3D10Texture2D *tex = nullptr;
    HRESULT hr = sc->GetBuffer(buf, __uuidof(ID3D10Texture2D), (void **)&tex);
    if (SUCCEEDED(hr) && tex) wr32(pp, wrap(tex, Cls::Tex2D));
    return (uint32_t)hr;
}
static uint32_t sc_SetFullscreenState(CPU *c, ComObj *self, const ComMethod *) {
    (void)c; (void)self; return S_OK; // Always full-screen ANativeWindow on Android
}
static uint32_t sc_GetFullscreenState(CPU *c, ComObj *self, const ComMethod *) {
    (void)self;
    if (M(1)) wr32(M(1), 0);
    if (M(2)) wr32(M(2), 0);
    return S_OK;
}
static uint32_t sc_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *sc = static_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_SWAP_CHAIN_DESC d = {};
    HRESULT hr = sc->GetDesc(&d);
    if (SUCCEEDED(hr) && M(1)) scd_out(&d, M(1));
    return (uint32_t)hr;
}
static uint32_t sc_ResizeBuffers(CPU *c, ComObj *self, const ComMethod *) {
    auto *sc = static_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    if (M(2) && M(3)) {
        g_bb_w = M(2);
        g_bb_h = M(3);
        sync_swapchain_surface_size(g_bb_w, g_bb_h);
    }
    return (uint32_t)sc->ResizeBuffers(M(1), M(2), M(3), (DXGI_FORMAT)M(4), M(5));
}
static uint32_t sc_ResizeTarget(CPU *c, ComObj *self, const ComMethod *) {
    auto *sc = static_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    return (uint32_t)sc->ResizeTarget((const DXGI_MODE_DESC *)gp(M(1)));
}
static uint32_t sc_GetContainingOutput(CPU *c, ComObj *self, const ComMethod *) {
    auto *sc = static_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    IDXGIOutput *out = nullptr;
    HRESULT hr = sc->GetContainingOutput(&out);
    if (SUCCEEDED(hr) && out && M(1)) wr32(M(1), wrap(out, Cls::DXGIOutput));
    return (uint32_t)hr;
}
static uint32_t dxgi_GetParent(CPU *c, ComObj *self, const ComMethod *) {
    auto *o = static_cast<IDXGIObject *>(reinterpret_cast<Wrap *>(self)->host);
    const uint8_t *riid = (const uint8_t *)gp(M(1)); uint32_t pp = M(2);
    if (!riid || !pp) return E_POINTER;
    wr32(pp, 0);
    if (guid_eq(riid, __uuidof(IDXGIAdapter))) {
        IDXGIAdapter *a = nullptr; HRESULT hr = o->GetParent(__uuidof(IDXGIAdapter), (void **)&a);
        if (SUCCEEDED(hr) && a) wr32(pp, wrap(a, Cls::DXGIAdapter)); return (uint32_t)hr;
    }
    if (guid_eq(riid, __uuidof(IDXGIFactory))) {
        IDXGIFactory *f = nullptr; HRESULT hr = o->GetParent(__uuidof(IDXGIFactory), (void **)&f);
        if (SUCCEEDED(hr) && f) wr32(pp, wrap(f, Cls::DXGIFactory)); return (uint32_t)hr;
    }
    return E_NOINTERFACE;
}
static uint32_t dxgidev_GetAdapter(CPU *c, ComObj *self, const ComMethod *) {
    auto *d = static_cast<IDXGIDevice *>(reinterpret_cast<Wrap *>(self)->host);
    IDXGIAdapter *a = nullptr; HRESULT hr = d->GetAdapter(&a);
    if (SUCCEEDED(hr) && a && M(1)) wr32(M(1), wrap(a, Cls::DXGIAdapter));
    return (uint32_t)hr;
}
static uint32_t adp_EnumOutputs(CPU *c, ComObj *self, const ComMethod *) {
    auto *a = static_cast<IDXGIAdapter *>(reinterpret_cast<Wrap *>(self)->host);
    IDXGIOutput *o = nullptr; HRESULT hr = a->EnumOutputs(M(1), &o);
    if (SUCCEEDED(hr) && o && M(2)) wr32(M(2), wrap(o, Cls::DXGIOutput));
    return (uint32_t)hr;
}
static uint32_t adp_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *a = static_cast<IDXGIAdapter *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_ADAPTER_DESC hd = {}; HRESULT hr = a->GetDesc(&hd);
    if (SUCCEEDED(hr) && M(1)) {
        // 32-bit DXGI_ADAPTER_DESC: WCHAR Description[128] (256B), 4 UINTs (16B), 3 SIZE_T (12B!), LUID (8B) = 292B
        uint32_t g = M(1);
        memcpy(G2H(g), hd.Description, 256);
        wr32(g + 256, hd.VendorId); wr32(g + 260, hd.DeviceId);
        wr32(g + 264, hd.SubSysId); wr32(g + 268, hd.Revision);
        wr32(g + 272, (uint32_t)std::min<size_t>(hd.DedicatedVideoMemory, 0x7FFFFFFFu));
        wr32(g + 276, (uint32_t)std::min<size_t>(hd.DedicatedSystemMemory, 0x7FFFFFFFu));
        wr32(g + 280, (uint32_t)std::min<size_t>(hd.SharedSystemMemory, 0x7FFFFFFFu));
        wr32(g + 284, hd.AdapterLuid.LowPart); wr32(g + 288, (uint32_t)hd.AdapterLuid.HighPart);
    }
    return (uint32_t)hr;
}
static uint32_t fac_EnumAdapters(CPU *c, ComObj *self, const ComMethod *) {
    auto *f = static_cast<IDXGIFactory *>(reinterpret_cast<Wrap *>(self)->host);
    IDXGIAdapter *a = nullptr; HRESULT hr = f->EnumAdapters(M(1), &a);
    if (SUCCEEDED(hr) && a && M(2)) wr32(M(2), wrap(a, Cls::DXGIAdapter));
    return (uint32_t)hr;
}
static uint32_t fac_MakeWindowAssociation(CPU *c, ComObj *self, const ComMethod *) {
    return (uint32_t)static_cast<IDXGIFactory *>(reinterpret_cast<Wrap *>(self)->host)
        ->MakeWindowAssociation((HWND)(uintptr_t)M(1), M(2));
}
static uint32_t out_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *o = static_cast<IDXGIOutput *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_OUTPUT_DESC hd = {};
    HRESULT hr = o->GetDesc(&hd);
    if (SUCCEEDED(hr) && M(1)) {
        // 32-bit DXGI_OUTPUT_DESC: WCHAR DeviceName[32] (64B), RECT DesktopCoordinates (16B),
        // BOOL AttachedToDesktop (4B), DXGI_MODE_ROTATION Rotation (4B), HMONITOR Monitor (4B) = 92B
        uint32_t g = M(1);
        memcpy(G2H(g), hd.DeviceName, 64);
        wr32(g + 64, (uint32_t)hd.DesktopCoordinates.left);
        wr32(g + 68, (uint32_t)hd.DesktopCoordinates.top);
        wr32(g + 72, (uint32_t)std::max<LONG>(hd.DesktopCoordinates.right, 1920));
        wr32(g + 76, (uint32_t)std::max<LONG>(hd.DesktopCoordinates.bottom, 1080));
        wr32(g + 80, (uint32_t)hd.AttachedToDesktop);
        wr32(g + 84, (uint32_t)hd.Rotation);
        wr32(g + 88, (uint32_t)(uintptr_t)hd.Monitor);
    }
    return (uint32_t)hr;
}
static uint32_t out_GetDisplayModeList(CPU *c, ComObj *self, const ComMethod *) {
    auto *o = static_cast<IDXGIOutput *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_FORMAT fmt = (DXGI_FORMAT)M(1);
    UINT flags = M(2);
    UINT *pNum = (UINT *)gp(M(3));
    DXGI_MODE_DESC *pDesc = (DXGI_MODE_DESC *)gp(M(4));
    if (!pNum) return (uint32_t)E_INVALIDARG;

    // Query base DXVK modes and merge mobile-friendly 16:9 cool resolutions (540p / 576p / 648p / 720p / 900p / 1080p)
    UINT baseCount = 0;
    HRESULT hr = o->GetDisplayModeList(fmt, flags, &baseCount, nullptr);
    if (FAILED(hr)) return (uint32_t)hr;
    std::vector<DXGI_MODE_DESC> modes(baseCount);
    if (baseCount > 0) {
        hr = o->GetDisplayModeList(fmt, flags, &baseCount, modes.data());
        if (FAILED(hr)) return (uint32_t)hr;
        modes.resize(baseCount);
    }

    static const uint32_t kExtraRes[][2] = {
        {  854,  480 }, // 480p 16:9 (ultra-cool / midrange Mali)
        {  960,  540 }, // 540p 16:9 (44% less GPU power than 720p!)
        { 1024,  576 }, // 576p 16:9
        { 1152,  648 }, // 648p 16:9 (19% less GPU power than 720p)
        { 1280,  720 }, // 720p 16:9
        { 1600,  900 }, // 900p 16:9
        { 1920, 1080 }, // 1080p 16:9
    };
    for (const auto &r : kExtraRes) {
        bool exists = false;
        for (const auto &m : modes) {
            if (m.Width == r[0] && m.Height == r[1]) { exists = true; break; }
        }
        if (!exists) {
            DXGI_MODE_DESC md = {};
            md.Width = r[0];
            md.Height = r[1];
            md.RefreshRate.Numerator = 60;
            md.RefreshRate.Denominator = 1;
            md.Format = fmt;
            md.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
            md.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
            modes.push_back(md);
        }
    }
    std::sort(modes.begin(), modes.end(), [](const DXGI_MODE_DESC &a, const DXGI_MODE_DESC &b) {
        if (a.Width != b.Width) return a.Width < b.Width;
        return a.Height < b.Height;
    });

    if (!pDesc) {
        *pNum = (UINT)modes.size();
        return S_OK;
    }
    UINT n = std::min<UINT>(*pNum, (UINT)modes.size());
    memcpy(pDesc, modes.data(), n * sizeof(DXGI_MODE_DESC));
    *pNum = n;
    static int logged = 0;
    if (logged < 2) {
        logged++;
        uint32_t maxW = 0, maxH = 0;
        for (UINT i = 0; i < n; i++) {
            if (pDesc[i].Width > maxW) maxW = pDesc[i].Width;
            if (pDesc[i].Height > maxH) maxH = pDesc[i].Height;
        }
        fprintf(stderr, "[dxgi] GetDisplayModeList(fmt=%u) -> %u modes (540p..%ux%u)\n",
                (unsigned)fmt, n, maxW, maxH);
    }
    return S_OK;
}
static uint32_t out_FindClosestMatchingMode(CPU *c, ComObj *self, const ComMethod *) {
    auto *o = static_cast<IDXGIOutput *>(reinterpret_cast<Wrap *>(self)->host);
    return (uint32_t)o->FindClosestMatchingMode((const DXGI_MODE_DESC *)gp(M(1)), (DXGI_MODE_DESC *)gp(M(2)), unwrap<IUnknown>(M(3)));
}

// =====================================================================
// ID3D10Device (all 98 vtable slots!)
// =====================================================================
template<typename T>
static inline __attribute__((always_inline)) void unwrap_array(uint32_t gptr, uint32_t n, T **out) {
    if (!gptr) {
        for (uint32_t i = 0; i < n; i++) out[i] = nullptr;
        return;
    }
    const uint32_t *src = (const uint32_t *)G2H(gptr);
    for (uint32_t i = 0; i < n; i++) out[i] = unwrap<T>(src[i]);
}
template<typename T>
static void wrap_array_out(T **in, uint32_t n, uint32_t gptr, Cls k) {
    if (!gptr) return;
    for (uint32_t i = 0; i < n; i++) wr32(gptr + i * 4, wrap(in[i], k));
}

// Returns true if all slots [start .. start+n) already match the cache; otherwise updates cache
// and trims [start, n, gptr] to the minimal changed sub-range to cut DXVK binding overhead!
static inline bool cache_diff_obj_array(uint32_t *cache, uint32_t cap,
                                        UINT &start, UINT &n, uint32_t &gptr) {
    if (start >= cap || n == 0) return false;
    if (start + n > cap) n = cap - start;
    g_scache.sync();
    const uint32_t *src = gptr ? (const uint32_t *)G2H(gptr) : nullptr;
    UINT first = n, last = 0;
    for (UINT i = 0; i < n; i++) {
        uint32_t v = src ? src[i] : 0u;
        if (cache[start + i] != v) {
            cache[start + i] = v;
            if (first == n) first = i;
            last = i;
        }
    }
    if (first == n) return true;
    start += first;
    n = last - first + 1u;
    if (gptr) gptr += first * 4u;
    return false;
}

#define DEV static_cast<ID3D10Device *>(reinterpret_cast<Wrap *>(self)->host)

static uint32_t d_VSSetConstantBuffers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 16u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.vs_cb, 16u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10Buffer *a[16]; unwrap_array(gp_arr, n, a);
    DEV->VSSetConstantBuffers(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_PSSetShaderResources(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 128u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.ps_srv, 128u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10ShaderResourceView *a[128]; unwrap_array(gp_arr, n, a);
    DEV->PSSetShaderResources(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_PSSetShader(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1);
    if (g_scache.ps == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    g_scache.ps = g;
    DEV->PSSetShader(unwrap<ID3D10PixelShader>(g));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_PSSetSamplers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 16u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.ps_smp, 16u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10SamplerState *a[16]; unwrap_array(gp_arr, n, a);
    DEV->PSSetSamplers(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_VSSetShader(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1);
    if (g_scache.vs == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    g_scache.vs = g;
    DEV->VSSetShader(unwrap<ID3D10VertexShader>(g));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_DrawIndexed(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    g_perf_draws++; g_frame_draws++; DEV->DrawIndexed(M(1), M(2), (INT)M(3));
    prof_end(t0, g_tk_draw);
    return 0;
}
static uint32_t d_Draw(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    g_perf_draws++; g_frame_draws++; DEV->Draw(M(1), M(2));
    prof_end(t0, g_tk_draw);
    return 0;
}
static uint32_t d_PSSetConstantBuffers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 16u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.ps_cb, 16u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10Buffer *a[16]; unwrap_array(gp_arr, n, a);
    DEV->PSSetConstantBuffers(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_IASetInputLayout(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1);
    if (g_scache.il == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    g_scache.il = g;
    DEV->IASetInputLayout(unwrap<ID3D10InputLayout>(g));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_IASetVertexBuffers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 32u);
    uint32_t gp_bufs = M(3), gp_strides = M(4), gp_offsets = M(5);
    const UINT *strides = (const UINT *)gp(gp_strides);
    const UINT *offsets = (const UINT *)gp(gp_offsets);
    if (start < 32u && n > 0) {
        g_scache.sync();
        UINT cnt = std::min(n, 32u - start);
        const uint32_t *src = gp_bufs ? (const uint32_t *)G2H(gp_bufs) : nullptr;
        UINT first = cnt, last = 0;
        for (UINT i = 0; i < cnt; i++) {
            uint32_t bg = src ? src[i] : 0u;
            uint32_t st = strides ? strides[i] : 0u;
            uint32_t of = offsets ? offsets[i] : 0u;
            if (g_scache.vb[start + i] != bg || g_scache.vb_stride[start + i] != st || g_scache.vb_off[start + i] != of) {
                g_scache.vb[start + i] = bg;
                g_scache.vb_stride[start + i] = st;
                g_scache.vb_off[start + i] = of;
                if (first == cnt) first = i;
                last = i;
            }
        }
        if (first == cnt) { g_perf_state_skips++; return 0; }
        start += first;
        n = last - first + 1u;
        if (gp_bufs) gp_bufs += first * 4u;
        if (strides) strides += first;
        if (offsets) offsets += first;
    }
    uint64_t t0 = prof_begin();
    ID3D10Buffer *a[32]; unwrap_array(gp_bufs, n, a);
    DEV->IASetVertexBuffers(start, n, gp_bufs ? a : nullptr, strides, offsets);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_IASetIndexBuffer(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1), fmt = M(2), off = M(3);
    if (g_scache.ib == g && g_scache.ib_fmt == fmt && g_scache.ib_off == off) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = prof_begin();
    g_scache.ib = g; g_scache.ib_fmt = fmt; g_scache.ib_off = off;
    DEV->IASetIndexBuffer(unwrap<ID3D10Buffer>(g), (DXGI_FORMAT)fmt, off);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_DrawIndexedInstanced(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    g_perf_draws++; g_frame_draws++; DEV->DrawIndexedInstanced(M(1), M(2), M(3), (INT)M(4), M(5));
    prof_end(t0, g_tk_draw); return 0;
}
static uint32_t d_DrawInstanced(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    g_perf_draws++; g_frame_draws++; DEV->DrawInstanced(M(1), M(2), M(3), M(4));
    prof_end(t0, g_tk_draw); return 0;
}
static uint32_t d_GSSetConstantBuffers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 16u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.gs_cb, 16u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10Buffer *a[16]; unwrap_array(gp_arr, n, a);
    DEV->GSSetConstantBuffers(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_GSSetShader(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1);
    if (g_scache.gs == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    g_scache.gs = g;
    DEV->GSSetShader(unwrap<ID3D10GeometryShader>(g));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_IASetPrimitiveTopology(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t t = M(1);
    if (g_scache.topo == t) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    g_scache.topo = t;
    DEV->IASetPrimitiveTopology((D3D10_PRIMITIVE_TOPOLOGY)t);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_VSSetShaderResources(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 128u); uint32_t gp_arr = M(3);
    if (start + n <= 16u && cache_diff_obj_array(g_scache.vs_srv, 16u, start, n, gp_arr)) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = prof_begin();
    ID3D10ShaderResourceView *a[128]; unwrap_array(gp_arr, n, a);
    DEV->VSSetShaderResources(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_VSSetSamplers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 16u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.vs_smp, 16u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10SamplerState *a[16]; unwrap_array(gp_arr, n, a);
    DEV->VSSetSamplers(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_SetPredication(CPU *c, ComObj *self, const ComMethod *) {
    DEV->SetPredication(unwrap<ID3D10Predicate>(M(1)), M(2) != 0); return 0;
}
static uint32_t d_GSSetShaderResources(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 128u); uint32_t gp_arr = M(3);
    if (start + n <= 16u && cache_diff_obj_array(g_scache.gs_srv, 16u, start, n, gp_arr)) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = prof_begin();
    ID3D10ShaderResourceView *a[128]; unwrap_array(gp_arr, n, a);
    DEV->GSSetShaderResources(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_GSSetSamplers(CPU *c, ComObj *self, const ComMethod *) {
    UINT start = M(1), n = std::min(M(2), 16u); uint32_t gp_arr = M(3);
    if (cache_diff_obj_array(g_scache.gs_smp, 16u, start, n, gp_arr)) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    ID3D10SamplerState *a[16]; unwrap_array(gp_arr, n, a);
    DEV->GSSetSamplers(start, n, gp_arr ? a : nullptr);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_OMSetRenderTargets(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    UINT n = std::min(M(1), 8u);
    uint32_t gp_rtvs = M(2), g_dsv = M(3);
    const uint32_t *src = gp_rtvs ? (const uint32_t *)G2H(gp_rtvs) : nullptr;
    bool same = (g_scache.nrtv == n && g_scache.dsv == g_dsv);
    for (UINT i = 0; i < n; i++) {
        uint32_t v = src ? src[i] : 0u;
        if (g_scache.rtv[i] != v) { same = false; g_scache.rtv[i] = v; }
    }
    if (same) { g_perf_state_skips++; return 0; }
    g_scache.nrtv = n;
    g_scache.dsv = g_dsv;
    uint64_t t0 = prof_begin();
    // D3D10 implicitly unbinds any SRV aliasing a newly bound RTV/DSV
    g_scache.invalidate_srvs();
    ID3D10RenderTargetView *a[8]; unwrap_array(gp_rtvs, n, a);
    DEV->OMSetRenderTargets(n, gp_rtvs ? a : nullptr, unwrap<ID3D10DepthStencilView>(g_dsv));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_OMSetBlendState(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1), mask = M(3);
    const FLOAT *bf = (const FLOAT *)gp(M(2));
    float f0 = bf ? bf[0] : 1.f, f1 = bf ? bf[1] : 1.f, f2 = bf ? bf[2] : 1.f, f3 = bf ? bf[3] : 1.f;
    if (g_scache.bs == g && g_scache.bs_mask == mask &&
        g_scache.bs_factor[0] == f0 && g_scache.bs_factor[1] == f1 &&
        g_scache.bs_factor[2] == f2 && g_scache.bs_factor[3] == f3) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = prof_begin();
    g_scache.bs = g; g_scache.bs_mask = mask;
    g_scache.bs_factor[0] = f0; g_scache.bs_factor[1] = f1;
    g_scache.bs_factor[2] = f2; g_scache.bs_factor[3] = f3;
    DEV->OMSetBlendState(unwrap<ID3D10BlendState>(g), bf, mask);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_OMSetDepthStencilState(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1), ref = M(2);
    if (g_scache.dss == g && g_scache.dss_ref == ref) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = prof_begin();
    g_scache.dss = g; g_scache.dss_ref = ref;
    DEV->OMSetDepthStencilState(unwrap<ID3D10DepthStencilState>(g), ref);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_SOSetTargets(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(1), 4u); ID3D10Buffer *a[4]; unwrap_array(M(2), n, a);
    DEV->SOSetTargets(n, M(2) ? a : nullptr, (const UINT *)gp(M(3))); return 0;
}
static uint32_t d_DrawAuto(CPU *, ComObj *self, const ComMethod *) { DEV->DrawAuto(); return 0; }
static uint32_t d_RSSetState(CPU *c, ComObj *self, const ComMethod *) {
    g_scache.sync();
    uint32_t g = M(1);
    if (g_scache.rs == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = prof_begin();
    g_scache.rs = g;
    DEV->RSSetState(unwrap<ID3D10RasterizerState>(g));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_RSSetViewports(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = M(1);
    const D3D10_VIEWPORT *vps = (const D3D10_VIEWPORT *)gp(M(2));
    if (n <= 16u) {
        g_scache.sync();
        if (g_scache.nvp == n && (n == 0 || (vps && memcmp(g_scache.vp, vps, n * sizeof(D3D10_VIEWPORT)) == 0))) {
            g_perf_state_skips++; return 0;
        }
        g_scache.nvp = n;
        if (n > 0 && vps) memcpy(g_scache.vp, vps, n * sizeof(D3D10_VIEWPORT));
    } else {
        g_scache.nvp = StateCache::INV;
    }
    uint64_t t0 = prof_begin();
    DEV->RSSetViewports(n, vps);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_RSSetScissorRects(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = M(1);
    const D3D10_RECT *rects = (const D3D10_RECT *)gp(M(2));
    if (n <= 16u) {
        g_scache.sync();
        if (g_scache.nsc == n && (n == 0 || (rects && memcmp(g_scache.sc, rects, n * sizeof(D3D10_RECT)) == 0))) {
            g_perf_state_skips++; return 0;
        }
        g_scache.nsc = n;
        if (n > 0 && rects) memcpy(g_scache.sc, rects, n * sizeof(D3D10_RECT));
    } else {
        g_scache.nsc = StateCache::INV;
    }
    uint64_t t0 = prof_begin();
    DEV->RSSetScissorRects(n, rects);
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_CopySubresourceRegion(CPU *c, ComObj *self, const ComMethod *) {
    Wrap *dw = unwrap_w(M(1));
    if (dw) dw->cb_valid = false;
    DEV->CopySubresourceRegion(dw ? static_cast<ID3D10Resource *>(dw->host) : nullptr, M(2), M(3), M(4), M(5),
                               unwrap<ID3D10Resource>(M(6)), M(7), (const D3D10_BOX *)gp(M(8)));
    return 0;
}
static uint32_t d_CopyResource(CPU *c, ComObj *self, const ComMethod *) {
    Wrap *dw = unwrap_w(M(1));
    Wrap *sw = unwrap_w(M(2));
    if (dw) dw->cb_valid = false;
    if (dw && sw && dw->cls == Cls::Buffer && sw->cls == Cls::Buffer && dw->buf_size == sw->buf_size) {
        // Fast path A: STAGING <- DYNAMIC (Capcom F_cdee20 readback before Map(READ_WRITE))
        // GPU can never write to a DYNAMIC buffer, so sw->buf_staging is already 100% exact!
        if (dw->buf_usage == D3D10_USAGE_STAGING && sw->buf_usage == D3D10_USAGE_DYNAMIC) {
            uint64_t t0 = prof_begin();
            ensure_buf_staging(sw, false);
            ensure_buf_staging(dw, false);
            memcpy(G2H(dw->buf_staging), G2H(sw->buf_staging), dw->buf_size);
            dw->staging_cpu_shadow = true;
            g_perf_staging_bypasses++;
            prof_end(t0, g_tk_map);
            return 0;
        }
        // Fast path B: DYNAMIC <- CPU-shadowed STAGING (Capcom F_cdbdc0 upload on Unlock)
        // Upload asynchronously via WRITE_DISCARD instead of synchronous CopyResource!
        if (sw->staging_cpu_shadow && dw->buf_usage == D3D10_USAGE_DYNAMIC) {
            uint64_t t0 = prof_begin();
            ensure_buf_staging(dw, false);
            unprotect_tracked(dw);
            memcpy(G2H(dw->buf_staging), G2H(sw->buf_staging), dw->buf_size);
            auto *db = static_cast<ID3D10Buffer *>(dw->host);
            void *hptr = nullptr;
            if (SUCCEEDED(db->Map(D3D10_MAP_WRITE_DISCARD, 0, &hptr)) && hptr) {
                memcpy(hptr, G2H(dw->buf_staging), dw->buf_size);
                db->Unmap();
                g_perf_bufbytes += dw->buf_size;
            }
            prof_end(t0, g_tk_map);
            return 0;
        }
        // Fallback safety: if a CPU-shadowed staging buffer is copied to a non-DYNAMIC buffer, flush it first
        if (sw->staging_cpu_shadow) {
            auto *sb = static_cast<ID3D10Buffer *>(sw->host);
            void *hptr = nullptr;
            if (SUCCEEDED(sb->Map(D3D10_MAP_WRITE, 0, &hptr)) && hptr) {
                memcpy(hptr, G2H(sw->buf_staging), sw->buf_size);
                sb->Unmap();
            }
            sw->staging_cpu_shadow = false;
        }
    }
    if (dw && dw->cls == Cls::Buffer) dw->staging_cpu_shadow = false;
    DEV->CopyResource(dw ? static_cast<ID3D10Resource *>(dw->host) : nullptr,
                      sw ? static_cast<ID3D10Resource *>(sw->host) : nullptr);
    return 0;
}
static uint32_t d_UpdateSubresource(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    uint32_t g_dst = M(1), subres = M(2), g_box = M(3), g_src = M(4);
    Wrap *w = unwrap_w(g_dst);
    const void *src_ptr = gp(g_src);
    // Bit-exact Constant Buffer dirty-skip: avoids DXVK lock + staging alloc + CS push for unchanged CBs!
    if (w && w->cls == Cls::Buffer && (w->buf_bind & D3D10_BIND_CONSTANT_BUFFER) &&
        subres == 0 && g_box == 0 && src_ptr && w->buf_size > 0 && w->buf_size <= 65536u) {
        if (!w->cb_shadow) {
            void *p = nullptr;
            if (posix_memalign(&p, 16, w->buf_size) == 0) w->cb_shadow = (uint8_t *)p;
            else w->cb_shadow = (uint8_t *)malloc(w->buf_size);
        }
        if (w->cb_shadow) {
            if (w->cb_valid && memcmp(w->cb_shadow, src_ptr, w->buf_size) == 0) {
                g_perf_upd_skips++;
                prof_end(t0, g_tk_upd);
                return 0;
            }
            memcpy(w->cb_shadow, src_ptr, w->buf_size);
            w->cb_valid = true;
        }
    }
    // BC1-BC5 transcode on UpdateSubresource for Mali/mobile GPUs without HW textureCompressionBC
    if (__builtin_expect(w && w->orig_bc_fmt != DXGI_FORMAT_UNKNOWN && src_ptr != nullptr, 0)) {
        const auto *box = (const D3D10_BOX *)gp(g_box);
        uint32_t mips = std::max(1u, w->tex_mips);
        uint32_t mip = subres % mips;
        uint32_t mw = std::max(1u, w->tex_w >> mip);
        uint32_t mh = std::max(1u, w->tex_h >> mip);
        uint32_t md = std::max(1u, w->tex_d >> mip);
        uint32_t rw = box ? (box->right - box->left) : mw;
        uint32_t rh = box ? (box->bottom - box->top) : mh;
        uint32_t rd = box ? (box->back - box->front) : md;
        uint32_t spitch = M(5), sslice = M(6);
        uint32_t dpitch = 0, dslice = 0;
        std::vector<uint8_t> decoded;
        if (w->bc_hw_compressed) {
            uint32_t bx = std::max(1u, (rw + 3u) >> 2);
            uint32_t by = std::max(1u, (rh + 3u) >> 2);
            dpitch = bx * bc_hw_block_bytes(w->orig_bc_fmt);
            dslice = dpitch * by;
            decoded.resize((size_t)dslice * std::max(1u, rd));
            for (uint32_t z = 0; z < std::max(1u, rd); z++) {
                transcode_bc_surface_to_hw(w->orig_bc_fmt, rw, rh,
                                           (const uint8_t *)src_ptr + (size_t)z * sslice, spitch,
                                           decoded.data() + (size_t)z * dslice, dpitch);
            }
        } else {
            uint32_t bpp = bc_uncompressed_bpp(w->orig_bc_fmt);
            dpitch = rw * bpp;
            dslice = dpitch * rh;
            decoded.resize((size_t)dslice * std::max(1u, rd));
            for (uint32_t z = 0; z < std::max(1u, rd); z++) {
                decode_bc_surface(w->orig_bc_fmt, rw, rh,
                                  (const uint8_t *)src_ptr + (size_t)z * sslice, spitch,
                                  decoded.data() + (size_t)z * dslice, dpitch);
            }
        }
        g_perf_updsub++;
        DEV->UpdateSubresource(static_cast<ID3D10Resource *>(w->host), subres,
                               box, decoded.data(), dpitch, dslice);
        prof_end(t0, g_tk_upd);
        return 0;
    }
    g_perf_updsub++;
    DEV->UpdateSubresource(w ? static_cast<ID3D10Resource *>(w->host) : nullptr, subres,
                           (const D3D10_BOX *)gp(g_box), src_ptr, M(5), M(6));
    prof_end(t0, g_tk_upd);
    return 0;
}
static uint32_t d_ClearRenderTargetView(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    DEV->ClearRenderTargetView(unwrap<ID3D10RenderTargetView>(M(1)), (const FLOAT *)gp(M(2)));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_ClearDepthStencilView(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    DEV->ClearDepthStencilView(unwrap<ID3D10DepthStencilView>(M(1)), M(2), MF(3), (UINT8)(M(4) & 0xFF));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_GenerateMips(CPU *c, ComObj *self, const ComMethod *) {
    DEV->GenerateMips(unwrap<ID3D10ShaderResourceView>(M(1))); return 0;
}
static uint32_t d_ResolveSubresource(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    DEV->ResolveSubresource(unwrap<ID3D10Resource>(M(1)), M(2), unwrap<ID3D10Resource>(M(3)), M(4), (DXGI_FORMAT)M(5));
    prof_end(t0, g_tk_set); return 0;
}
static uint32_t d_OMGetRenderTargets(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(1), 8u); ID3D10RenderTargetView *a[8] = {}; ID3D10DepthStencilView *dsv = nullptr;
    DEV->OMGetRenderTargets(n, M(2) ? a : nullptr, M(3) ? &dsv : nullptr);
    wrap_array_out(a, n, M(2), Cls::RTV);
    if (M(3)) wr32(M(3), wrap(dsv, Cls::DSV));
    return 0;
}
static uint32_t d_RSGetViewports(CPU *c, ComObj *self, const ComMethod *) {
    DEV->RSGetViewports((UINT *)gp(M(1)), (D3D10_VIEWPORT *)gp(M(2))); return 0;
}
static uint32_t d_RSGetScissorRects(CPU *c, ComObj *self, const ComMethod *) {
    DEV->RSGetScissorRects((UINT *)gp(M(1)), (D3D10_RECT *)gp(M(2))); return 0;
}
static uint32_t d_GetDeviceRemovedReason(CPU *, ComObj *self, const ComMethod *) { return (uint32_t)DEV->GetDeviceRemovedReason(); }
static uint32_t d_ClearState(CPU *, ComObj *self, const ComMethod *) { g_scache.invalidate(); DEV->ClearState(); return 0; }
static uint32_t d_Flush(CPU *, ComObj *self, const ComMethod *) {
    uint64_t t0 = prof_begin();
    DEV->Flush();
    prof_end(t0, g_tk_set); return 0;
}

static uint32_t d_CreateBuffer(CPU *c, ComObj *self, const ComMethod *) {
    const auto *desc = (const D3D10_BUFFER_DESC *)gp(M(1));
    D3D10_SUBRESOURCE_DATA init = {};
    if (M(2)) { init.pSysMem = gp(rd32(M(2))); init.SysMemPitch = rd32(M(2)+4); init.SysMemSlicePitch = rd32(M(2)+8); }
    ID3D10Buffer *out = nullptr;
    HRESULT hr = DEV->CreateBuffer(desc, M(2) ? &init : nullptr, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) {
        uint32_t g = wrap(out, Cls::Buffer);
        wr32(M(3), g);
        if (desc && desc->Usage == D3D10_USAGE_DYNAMIC && M(2) && init.pSysMem && desc->ByteWidth > 0) {
            if (Wrap *w = unwrap_w(g)) {
                ensure_buf_staging(w, false);
                memcpy(G2H(w->buf_staging), init.pSysMem, desc->ByteWidth);
            }
        }
    }
    return (uint32_t)hr;
}
static uint32_t d_CreateTexture1D(CPU *c, ComObj *self, const ComMethod *) {
    const auto *desc = (const D3D10_TEXTURE1D_DESC *)gp(M(1));
    std::vector<D3D10_SUBRESOURCE_DATA> init;
    if (M(2) && desc) {
        uint32_t n = calc_mip_count(desc->Width, 1, 1, desc->MipLevels) * std::max(1u, desc->ArraySize);
        convert_subres_in(M(2), n, init);
    }
    ID3D10Texture1D *out = nullptr;
    HRESULT hr = DEV->CreateTexture1D(desc, M(2) ? init.data() : nullptr, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::Tex1D));
    return (uint32_t)hr;
}
static uint32_t d_CreateTexture2D(CPU *c, ComObj *self, const ComMethod *) {
    const auto *desc = (const D3D10_TEXTURE2D_DESC *)gp(M(1));
    D3D10_TEXTURE2D_DESC mod = {};
    const D3D10_TEXTURE2D_DESC *use_desc = desc;
    bool need_bc = (__builtin_expect(!g_hw_bc_support, 0) && desc && is_bc_format(desc->Format));
    bool hw_comp = need_bc && bc_uses_hw_transcode(desc->Format);
    std::vector<D3D10_SUBRESOURCE_DATA> init;
    std::vector<std::vector<uint8_t>> dec_bufs;
    uint32_t mips = desc ? calc_mip_count(desc->Width, desc->Height, 1, desc->MipLevels) : 1u;
    uint32_t arr  = desc ? std::max(1u, desc->ArraySize) : 1u;
    if (need_bc && !hw_comp) {
        mod = *desc;
        mod.Format = bc_to_uncompressed_fmt(desc->Format);
        use_desc = &mod;
    }
    if (M(2) && desc) {
        uint32_t n = mips * arr;
        convert_subres_in(M(2), n, init);
        if (need_bc) {
            dec_bufs.resize(n);
            for (uint32_t a = 0; a < arr; a++) {
                for (uint32_t m = 0; m < mips; m++) {
                    uint32_t idx = a * mips + m;
                    uint32_t mw = std::max(1u, desc->Width >> m);
                    uint32_t mh = std::max(1u, desc->Height >> m);
                    if (hw_comp) {
                        uint32_t bx = std::max(1u, (mw + 3u) >> 2);
                        uint32_t by = std::max(1u, (mh + 3u) >> 2);
                        uint32_t dpitch = bx * bc_hw_block_bytes(desc->Format);
                        dec_bufs[idx].resize((size_t)dpitch * by);
                        transcode_bc_surface_to_hw(desc->Format, mw, mh,
                                                   (const uint8_t *)init[idx].pSysMem, init[idx].SysMemPitch,
                                                   dec_bufs[idx].data(), dpitch);
                        init[idx].pSysMem = dec_bufs[idx].data();
                        init[idx].SysMemPitch = dpitch;
                        init[idx].SysMemSlicePitch = dpitch * by;
                    } else {
                        uint32_t bpp = bc_uncompressed_bpp(desc->Format);
                        uint32_t dpitch = mw * bpp;
                        dec_bufs[idx].resize((size_t)dpitch * mh);
                        decode_bc_surface(desc->Format, mw, mh,
                                          (const uint8_t *)init[idx].pSysMem, init[idx].SysMemPitch,
                                          dec_bufs[idx].data(), dpitch);
                        init[idx].pSysMem = dec_bufs[idx].data();
                        init[idx].SysMemPitch = dpitch;
                        init[idx].SysMemSlicePitch = dpitch * mh;
                    }
                }
            }
        }
    }
    ID3D10Texture2D *out = nullptr;
    HRESULT hr = DEV->CreateTexture2D(use_desc, M(2) ? init.data() : nullptr, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) {
        uint32_t g = wrap(out, Cls::Tex2D);
        wr32(M(3), g);
        if (need_bc) {
            if (Wrap *w = unwrap_w(g)) {
                w->orig_bc_fmt = desc->Format;
                w->bc_hw_compressed = hw_comp;
                w->tex_w = desc->Width;
                w->tex_h = desc->Height;
                w->tex_d = 1u;
                w->tex_mips = mips;
            }
        }
    }
    return (uint32_t)hr;
}
static uint32_t d_CreateTexture3D(CPU *c, ComObj *self, const ComMethod *) {
    const auto *desc = (const D3D10_TEXTURE3D_DESC *)gp(M(1));
    D3D10_TEXTURE3D_DESC mod = {};
    const D3D10_TEXTURE3D_DESC *use_desc = desc;
    bool need_bc = (__builtin_expect(!g_hw_bc_support, 0) && desc && is_bc_format(desc->Format));
    bool hw_comp = need_bc && bc_uses_hw_transcode(desc->Format);
    std::vector<D3D10_SUBRESOURCE_DATA> init;
    std::vector<std::vector<uint8_t>> dec_bufs;
    uint32_t mips = desc ? calc_mip_count(desc->Width, desc->Height, desc->Depth, desc->MipLevels) : 1u;
    if (need_bc && !hw_comp) {
        mod = *desc;
        mod.Format = bc_to_uncompressed_fmt(desc->Format);
        use_desc = &mod;
    }
    if (M(2) && desc) {
        convert_subres_in(M(2), mips, init);
        if (need_bc) {
            dec_bufs.resize(mips);
            for (uint32_t m = 0; m < mips; m++) {
                uint32_t mw = std::max(1u, desc->Width >> m);
                uint32_t mh = std::max(1u, desc->Height >> m);
                uint32_t md = std::max(1u, desc->Depth >> m);
                if (hw_comp) {
                    uint32_t bx = std::max(1u, (mw + 3u) >> 2);
                    uint32_t by = std::max(1u, (mh + 3u) >> 2);
                    uint32_t dpitch = bx * bc_hw_block_bytes(desc->Format);
                    uint32_t dslice = dpitch * by;
                    dec_bufs[m].resize((size_t)dslice * md);
                    for (uint32_t z = 0; z < md; z++) {
                        transcode_bc_surface_to_hw(desc->Format, mw, mh,
                                                   (const uint8_t *)init[m].pSysMem + (size_t)z * init[m].SysMemSlicePitch,
                                                   init[m].SysMemPitch,
                                                   dec_bufs[m].data() + (size_t)z * dslice, dpitch);
                    }
                    init[m].pSysMem = dec_bufs[m].data();
                    init[m].SysMemPitch = dpitch;
                    init[m].SysMemSlicePitch = dslice;
                } else {
                    uint32_t bpp = bc_uncompressed_bpp(desc->Format);
                    uint32_t dpitch = mw * bpp;
                    uint32_t dslice = dpitch * mh;
                    dec_bufs[m].resize((size_t)dslice * md);
                    for (uint32_t z = 0; z < md; z++) {
                        decode_bc_surface(desc->Format, mw, mh,
                                          (const uint8_t *)init[m].pSysMem + (size_t)z * init[m].SysMemSlicePitch,
                                          init[m].SysMemPitch,
                                          dec_bufs[m].data() + (size_t)z * dslice, dpitch);
                    }
                    init[m].pSysMem = dec_bufs[m].data();
                    init[m].SysMemPitch = dpitch;
                    init[m].SysMemSlicePitch = dslice;
                }
            }
        }
    }
    ID3D10Texture3D *out = nullptr;
    HRESULT hr = DEV->CreateTexture3D(use_desc, M(2) ? init.data() : nullptr, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) {
        uint32_t g = wrap(out, Cls::Tex3D);
        wr32(M(3), g);
        if (need_bc) {
            if (Wrap *w = unwrap_w(g)) {
                w->orig_bc_fmt = desc->Format;
                w->bc_hw_compressed = hw_comp;
                w->tex_w = desc->Width;
                w->tex_h = desc->Height;
                w->tex_d = desc->Depth;
                w->tex_mips = mips;
            }
        }
    }
    return (uint32_t)hr;
}
static uint32_t d_CreateShaderResourceView(CPU *c, ComObj *self, const ComMethod *) {
    const auto *in_desc = (const D3D10_SHADER_RESOURCE_VIEW_DESC *)gp(M(2));
    D3D10_SHADER_RESOURCE_VIEW_DESC mod = {};
    const D3D10_SHADER_RESOURCE_VIEW_DESC *use_desc = in_desc;
    if (__builtin_expect(!g_hw_bc_support && in_desc && is_bc_format(in_desc->Format) && !bc_uses_hw_transcode(in_desc->Format), 0)) {
        mod = *in_desc;
        mod.Format = bc_to_uncompressed_fmt(in_desc->Format);
        use_desc = &mod;
    }
    ID3D10ShaderResourceView *out = nullptr;
    HRESULT hr = DEV->CreateShaderResourceView(unwrap<ID3D10Resource>(M(1)), use_desc, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::SRV));
    return (uint32_t)hr;
}
static uint32_t d_CreateRenderTargetView(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10RenderTargetView *out = nullptr;
    HRESULT hr = DEV->CreateRenderTargetView(unwrap<ID3D10Resource>(M(1)), (const D3D10_RENDER_TARGET_VIEW_DESC *)gp(M(2)), M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::RTV));
    return (uint32_t)hr;
}
static uint32_t d_CreateDepthStencilView(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10DepthStencilView *out = nullptr;
    HRESULT hr = DEV->CreateDepthStencilView(unwrap<ID3D10Resource>(M(1)), (const D3D10_DEPTH_STENCIL_VIEW_DESC *)gp(M(2)), M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::DSV));
    return (uint32_t)hr;
}
static uint32_t d_CreateInputLayout(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t gdescs = M(1), n = M(2);
    std::vector<D3D10_INPUT_ELEMENT_DESC> hdescs(n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t p = gdescs + i * 28;
        hdescs[i].SemanticName         = (LPCSTR)gp(rd32(p + 0));
        hdescs[i].SemanticIndex        = rd32(p + 4);
        hdescs[i].Format               = (DXGI_FORMAT)rd32(p + 8);
        hdescs[i].InputSlot            = rd32(p + 12);
        hdescs[i].AlignedByteOffset    = rd32(p + 16);
        hdescs[i].InputSlotClass       = (D3D10_INPUT_CLASSIFICATION)rd32(p + 20);
        hdescs[i].InstanceDataStepRate = rd32(p + 24);
    }
    ID3D10InputLayout *out = nullptr;
    HRESULT hr = DEV->CreateInputLayout(hdescs.data(), n, gp(M(3)), (SIZE_T)M(4), M(5) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(5)) wr32(M(5), wrap(out, Cls::InputLayout));
    return (uint32_t)hr;
}
static uint32_t d_CreateVertexShader(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10VertexShader *out = nullptr;
    HRESULT hr = DEV->CreateVertexShader(gp(M(1)), (SIZE_T)M(2), M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::VS));
    return (uint32_t)hr;
}
static uint32_t d_CreateGeometryShader(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10GeometryShader *out = nullptr;
    HRESULT hr = DEV->CreateGeometryShader(gp(M(1)), (SIZE_T)M(2), M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::GS));
    return (uint32_t)hr;
}
static uint32_t d_CreatePixelShader(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10PixelShader *out = nullptr;
    HRESULT hr = DEV->CreatePixelShader(gp(M(1)), (SIZE_T)M(2), M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::PS));
    return (uint32_t)hr;
}
static uint32_t d_CreateBlendState(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10BlendState *out = nullptr;
    HRESULT hr = DEV->CreateBlendState((const D3D10_BLEND_DESC *)gp(M(1)), M(2) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(2)) wr32(M(2), wrap(out, Cls::BlendState));
    return (uint32_t)hr;
}
static uint32_t d_CreateDepthStencilState(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10DepthStencilState *out = nullptr;
    HRESULT hr = DEV->CreateDepthStencilState((const D3D10_DEPTH_STENCIL_DESC *)gp(M(1)), M(2) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(2)) wr32(M(2), wrap(out, Cls::DepthStencilState));
    return (uint32_t)hr;
}
static uint32_t d_CreateRasterizerState(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10RasterizerState *out = nullptr;
    HRESULT hr = DEV->CreateRasterizerState((const D3D10_RASTERIZER_DESC *)gp(M(1)), M(2) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(2)) wr32(M(2), wrap(out, Cls::RasterizerState));
    return (uint32_t)hr;
}
static uint32_t d_CreateSamplerState(CPU *c, ComObj *self, const ComMethod *) {
    const auto *in_desc = (const D3D10_SAMPLER_DESC *)gp(M(1));
    D3D10_SAMPLER_DESC mod = {};
    const D3D10_SAMPLER_DESC *use_desc = in_desc;
    int aniso = g_opt_aniso.load(std::memory_order_relaxed);
    int mip_t = g_opt_mip_bias_tenths.load(std::memory_order_relaxed);
    bool mali_clamp = (in_desc && aniso == 0 && g_gpu_is_mali && !g_hw_bc_support &&
                       in_desc->Filter == D3D10_FILTER_ANISOTROPIC);
    if (in_desc && (aniso > 0 || mip_t != 0 || mali_clamp)) {
        mod = *in_desc;
        if (aniso == 1) {
            if (mod.Filter == D3D10_FILTER_ANISOTROPIC) mod.Filter = D3D10_FILTER_MIN_MAG_MIP_LINEAR;
            mod.MaxAnisotropy = 1;
        } else if (aniso > 1) {
            if (mod.Filter == D3D10_FILTER_MIN_MAG_MIP_LINEAR || mod.Filter == D3D10_FILTER_ANISOTROPIC) {
                mod.Filter = D3D10_FILTER_ANISOTROPIC;
                mod.MaxAnisotropy = (UINT)std::min(aniso, 16);
            }
        } else if (mali_clamp) {
            // On Mali GPUs without HW BC1-5 compression, textures are uncompressed RGBA8 (4-8x bandwidth).
            // Cap game-default anisotropy to cut L2 texture cache pressure with no noticeable quality loss.
            int tmode = g_opt_thermal_mode.load(std::memory_order_relaxed);
            UINT cap_a = (tmode == 0) ? 2u : (tmode == 2 ? 8u : 4u);
            if (mod.MaxAnisotropy > cap_a) mod.MaxAnisotropy = cap_a;
        }
        if (mip_t != 0 && (mod.Filter == D3D10_FILTER_MIN_MAG_MIP_LINEAR || mod.Filter == D3D10_FILTER_ANISOTROPIC)) {
            mod.MipLODBias += (float)mip_t * 0.1f;
        }
        use_desc = &mod;
    }
    ID3D10SamplerState *out = nullptr;
    HRESULT hr = DEV->CreateSamplerState(use_desc, M(2) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(2)) wr32(M(2), wrap(out, Cls::SamplerState));
    return (uint32_t)hr;
}
static uint32_t d_CreateQuery(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10Query *out = nullptr;
    HRESULT hr = DEV->CreateQuery((const D3D10_QUERY_DESC *)gp(M(1)), M(2) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(2)) wr32(M(2), wrap(out, Cls::Query));
    return (uint32_t)hr;
}
static uint32_t d_CheckFormatSupport(CPU *c, ComObj *self, const ComMethod *) {
    DXGI_FORMAT fmt = (DXGI_FORMAT)M(1);
    if (__builtin_expect(!g_hw_bc_support && is_bc_format(fmt) && !bc_uses_hw_transcode(fmt), 0))
        fmt = bc_to_uncompressed_fmt(fmt);
    return (uint32_t)DEV->CheckFormatSupport(fmt, (UINT *)gp(M(2)));
}
static uint32_t d_CheckMultisampleQualityLevels(CPU *c, ComObj *self, const ComMethod *) {
    return (uint32_t)DEV->CheckMultisampleQualityLevels((DXGI_FORMAT)M(1), M(2), (UINT *)gp(M(3)));
}
static uint32_t d_GetCreationFlags(CPU *, ComObj *self, const ComMethod *) { return DEV->GetCreationFlags(); }

// =====================================================================
// Vtable tables
// =====================================================================
static const ComMethod device_m[] = {
    D10_IUNKNOWN,
    {"VSSetConstantBuffers", 4, d_VSSetConstantBuffers, 0},       // 3
    {"PSSetShaderResources", 4, d_PSSetShaderResources, 0},       // 4
    {"PSSetShader", 2, d_PSSetShader, 0},                         // 5
    {"PSSetSamplers", 4, d_PSSetSamplers, 0},                     // 6
    {"VSSetShader", 2, d_VSSetShader, 0},                         // 7
    {"DrawIndexed", 4, d_DrawIndexed, 0},                         // 8
    {"Draw", 3, d_Draw, 0},                                       // 9
    {"PSSetConstantBuffers", 4, d_PSSetConstantBuffers, 0},       // 10
    {"IASetInputLayout", 2, d_IASetInputLayout, 0},               // 11
    {"IASetVertexBuffers", 6, d_IASetVertexBuffers, 0},           // 12
    {"IASetIndexBuffer", 4, d_IASetIndexBuffer, 0},               // 13
    {"DrawIndexedInstanced", 6, d_DrawIndexedInstanced, 0},       // 14
    {"DrawInstanced", 5, d_DrawInstanced, 0},                     // 15
    {"GSSetConstantBuffers", 4, d_GSSetConstantBuffers, 0},       // 16
    {"GSSetShader", 2, d_GSSetShader, 0},                         // 17
    {"IASetPrimitiveTopology", 2, d_IASetPrimitiveTopology, 0},   // 18
    {"VSSetShaderResources", 4, d_VSSetShaderResources, 0},       // 19
    {"VSSetSamplers", 4, d_VSSetSamplers, 0},                     // 20
    {"SetPredication", 3, d_SetPredication, 0},                   // 21
    {"GSSetShaderResources", 4, d_GSSetShaderResources, 0},       // 22
    {"GSSetSamplers", 4, d_GSSetSamplers, 0},                     // 23
    {"OMSetRenderTargets", 4, d_OMSetRenderTargets, 0},           // 24
    {"OMSetBlendState", 4, d_OMSetBlendState, 0},                 // 25
    {"OMSetDepthStencilState", 3, d_OMSetDepthStencilState, 0},   // 26
    {"SOSetTargets", 4, d_SOSetTargets, 0},                       // 27
    {"DrawAuto", 1, d_DrawAuto, 0},                               // 28
    {"RSSetState", 2, d_RSSetState, 0},                           // 29
    {"RSSetViewports", 3, d_RSSetViewports, 0},                   // 30
    {"RSSetScissorRects", 3, d_RSSetScissorRects, 0},             // 31
    {"CopySubresourceRegion", 9, d_CopySubresourceRegion, 0},     // 32
    {"CopyResource", 3, d_CopyResource, 0},                       // 33
    {"UpdateSubresource", 7, d_UpdateSubresource, 0},             // 34
    {"ClearRenderTargetView", 3, d_ClearRenderTargetView, 0},     // 35
    {"ClearDepthStencilView", 5, d_ClearDepthStencilView, 0},     // 36
    {"GenerateMips", 2, d_GenerateMips, 0},                       // 37
    {"ResolveSubresource", 6, d_ResolveSubresource, 0},           // 38
    {"VSGetConstantBuffers", 4, nullptr, 0},                      // 39
    {"PSGetShaderResources", 4, nullptr, 0},                      // 40
    {"PSGetShader", 2, nullptr, 0},                               // 41
    {"PSGetSamplers", 4, nullptr, 0},                             // 42
    {"VSGetShader", 2, nullptr, 0},                               // 43
    {"PSGetConstantBuffers", 4, nullptr, 0},                      // 44
    {"IAGetInputLayout", 2, nullptr, 0},                          // 45
    {"IAGetVertexBuffers", 6, nullptr, 0},                        // 46
    {"IAGetIndexBuffer", 4, nullptr, 0},                          // 47
    {"GSGetConstantBuffers", 4, nullptr, 0},                      // 48
    {"GSGetShader", 2, nullptr, 0},                               // 49
    {"IAGetPrimitiveTopology", 2, nullptr, 0},                    // 50
    {"VSGetShaderResources", 4, nullptr, 0},                      // 51
    {"VSGetSamplers", 4, nullptr, 0},                             // 52
    {"GetPredication", 3, nullptr, 0},                            // 53
    {"GSGetShaderResources", 4, nullptr, 0},                      // 54
    {"GSGetSamplers", 4, nullptr, 0},                             // 55
    {"OMGetRenderTargets", 4, d_OMGetRenderTargets, 0},           // 56
    {"OMGetBlendState", 4, nullptr, 0},                           // 57
    {"OMGetDepthStencilState", 3, nullptr, 0},                    // 58
    {"SOGetTargets", 4, nullptr, 0},                              // 59
    {"RSGetState", 2, nullptr, 0},                                // 60
    {"RSGetViewports", 3, d_RSGetViewports, 0},                   // 61
    {"RSGetScissorRects", 3, d_RSGetScissorRects, 0},             // 62
    {"GetDeviceRemovedReason", 1, d_GetDeviceRemovedReason, 0},   // 63
    {"SetExceptionMode", 2, nullptr, 0},                          // 64
    {"GetExceptionMode", 1, nullptr, 0},                          // 65
    {"GetPrivateData", 4, nullptr, U_NOTIMPL},                    // 66
    {"SetPrivateData", 4, nullptr, 0},                            // 67
    {"SetPrivateDataInterface", 3, nullptr, 0},                   // 68
    {"ClearState", 1, d_ClearState, 0},                           // 69
    {"Flush", 1, d_Flush, 0},                                     // 70
    {"CreateBuffer", 4, d_CreateBuffer, 0},                       // 71
    {"CreateTexture1D", 4, d_CreateTexture1D, 0},                 // 72
    {"CreateTexture2D", 4, d_CreateTexture2D, 0},                 // 73
    {"CreateTexture3D", 4, d_CreateTexture3D, 0},                 // 74
    {"CreateShaderResourceView", 4, d_CreateShaderResourceView, 0},// 75
    {"CreateRenderTargetView", 4, d_CreateRenderTargetView, 0},   // 76
    {"CreateDepthStencilView", 4, d_CreateDepthStencilView, 0},   // 77
    {"CreateInputLayout", 6, d_CreateInputLayout, 0},             // 78
    {"CreateVertexShader", 4, d_CreateVertexShader, 0},           // 79
    {"CreateGeometryShader", 4, d_CreateGeometryShader, 0},       // 80
    {"CreateGeometryShaderWithStreamOutput", 7, nullptr, U_NOTIMPL},// 81
    {"CreatePixelShader", 4, d_CreatePixelShader, 0},             // 82
    {"CreateBlendState", 3, d_CreateBlendState, 0},               // 83
    {"CreateDepthStencilState", 3, d_CreateDepthStencilState, 0}, // 84
    {"CreateRasterizerState", 3, d_CreateRasterizerState, 0},     // 85
    {"CreateSamplerState", 3, d_CreateSamplerState, 0},           // 86
    {"CreateQuery", 3, d_CreateQuery, 0},                         // 87
    {"CreatePredicate", 3, nullptr, U_NOTIMPL},                   // 88
    {"CreateCounter", 3, nullptr, U_NOTIMPL},                     // 89
    {"CheckFormatSupport", 3, d_CheckFormatSupport, 0},           // 90
    {"CheckMultisampleQualityLevels", 4, d_CheckMultisampleQualityLevels, 0}, // 91
    {"CheckCounterInfo", 2, nullptr, 0},                          // 92
    {"CheckCounter", 10, nullptr, U_NOTIMPL},                     // 93
    {"GetCreationFlags", 1, d_GetCreationFlags, 0},               // 94
    {"OpenSharedResource", 4, nullptr, U_NOTIMPL},                // 95
    {"SetTextFilterSize", 3, nullptr, 0},                         // 96
    {"GetTextFilterSize", 3, nullptr, 0},                         // 97
};

static const ComMethod swapchain_m[] = {
    D10_IUNKNOWN,
    {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL},
    {"GetParent", 3, dxgi_GetParent, 0}, {"GetDevice", 3, nullptr, U_NOTIMPL},
    {"Present", 3, sc_Present, 0}, {"GetBuffer", 4, sc_GetBuffer, 0},
    {"SetFullscreenState", 3, sc_SetFullscreenState, 0}, {"GetFullscreenState", 3, sc_GetFullscreenState, 0},
    {"GetDesc", 2, sc_GetDesc, 0}, {"ResizeBuffers", 6, sc_ResizeBuffers, 0}, {"ResizeTarget", 2, sc_ResizeTarget, 0},
    {"GetContainingOutput", 2, sc_GetContainingOutput, 0}, {"GetFrameStatistics", 2, nullptr, U_NOTIMPL}, {"GetLastPresentCount", 2, nullptr, U_NOTIMPL},
};

static const ComMethod buf_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetType", 2, res_GetType, 0}, {"SetEvictionPriority", 2, res_SetEvictionPriority, 0}, {"GetEvictionPriority", 1, res_GetEvictionPriority, 0},
    {"Map", 4, buf_Map, 0}, {"Unmap", 1, buf_Unmap, 0}, {"GetDesc", 2, buf_GetDesc, 0},
};
static const ComMethod tex2d_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetType", 2, res_GetType, 0}, {"SetEvictionPriority", 2, res_SetEvictionPriority, 0}, {"GetEvictionPriority", 1, res_GetEvictionPriority, 0},
    {"Map", 5, tex2d_Map, 0}, {"Unmap", 2, tex2d_Unmap, 0}, {"GetDesc", 2, tex2d_GetDesc, 0},
};
static const ComMethod tex3d_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetType", 2, res_GetType, 0}, {"SetEvictionPriority", 2, res_SetEvictionPriority, 0}, {"GetEvictionPriority", 1, res_GetEvictionPriority, 0},
    {"Map", 5, tex3d_Map, 0}, {"Unmap", 2, tex3d_Unmap, 0}, {"GetDesc", 2, tex3d_GetDesc, 0},
};
static const ComMethod tex1d_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetType", 2, res_GetType, 0}, {"SetEvictionPriority", 2, res_SetEvictionPriority, 0}, {"GetEvictionPriority", 1, res_GetEvictionPriority, 0},
    {"Map", 5, tex1d_Map, 0}, {"Unmap", 2, tex1d_Unmap, 0}, {"GetDesc", 2, tex1d_GetDesc, 0},
};
static const ComMethod rtv_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetResource", 2, view_GetResource, 0}, {"GetDesc", 2, rtv_GetDesc, 0},
};
static const ComMethod dsv_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetResource", 2, view_GetResource, 0}, {"GetDesc", 2, dsv_GetDesc, 0},
};
static const ComMethod srv_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetResource", 2, view_GetResource, 0}, {"GetDesc", 2, srv_GetDesc, 0},
};
static const ComMethod child_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"GetDesc", 2, nullptr, 0},
};
static const ComMethod query_m[] = {
    D10_IUNKNOWN,
    {"GetDevice", 2, dc_GetDevice, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL}, {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0},
    {"Begin", 1, qry_Begin, 0}, {"End", 1, qry_End, 0}, {"GetData", 4, qry_GetData, 0}, {"GetDataSize", 1, qry_GetDataSize, 0}, {"GetDesc", 2, qry_GetDesc, 0},
};
static const ComMethod mt_m[] = {
    D10_IUNKNOWN,
    {"Enter", 1, mt_Enter, 0}, {"Leave", 1, mt_Leave, 0}, {"SetMultithreadProtected", 2, mt_Set, 0}, {"GetMultithreadProtected", 1, mt_Get, 0},
};
static const ComMethod dxgidev_m[] = {
    D10_IUNKNOWN,
    {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL},
    {"GetParent", 3, dxgi_GetParent, 0}, {"GetAdapter", 2, dxgidev_GetAdapter, 0},
    {"CreateSurface", 6, nullptr, U_NOTIMPL}, {"QueryResourceResidency", 4, nullptr, 0},
    {"SetGPUThreadPriority", 2, nullptr, 0}, {"GetGPUThreadPriority", 2, nullptr, 0},
};
static const ComMethod adp_m[] = {
    D10_IUNKNOWN,
    {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL},
    {"GetParent", 3, dxgi_GetParent, 0}, {"EnumOutputs", 3, adp_EnumOutputs, 0},
    {"GetDesc", 2, adp_GetDesc, 0}, {"CheckInterfaceSupport", 3, nullptr, S_OK},
};
static const ComMethod fac_m[] = {
    D10_IUNKNOWN,
    {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL},
    {"GetParent", 3, dxgi_GetParent, 0}, {"EnumAdapters", 3, fac_EnumAdapters, 0},
    {"MakeWindowAssociation", 3, fac_MakeWindowAssociation, 0}, {"GetWindowAssociation", 2, nullptr, 0},
    {"CreateSwapChain", 4, nullptr, U_NOTIMPL}, {"CreateSoftwareAdapter", 3, nullptr, U_NOTIMPL},
};
static const ComMethod out_m[] = {
    D10_IUNKNOWN,
    {"SetPrivateData", 4, nullptr, 0}, {"SetPrivateDataInterface", 3, nullptr, 0}, {"GetPrivateData", 4, nullptr, U_NOTIMPL},
    {"GetParent", 3, dxgi_GetParent, 0}, {"GetDesc", 2, out_GetDesc, 0},
    {"GetDisplayModeList", 5, out_GetDisplayModeList, 0}, {"FindClosestMatchingMode", 4, out_FindClosestMatchingMode, 0},
    {"WaitForVBlank", 1, nullptr, 0}, {"TakeOwnership", 3, nullptr, 0}, {"ReleaseOwnership", 1, nullptr, 0},
    {"GetGammaControlCapabilities", 2, nullptr, U_NOTIMPL}, {"SetGammaControl", 2, nullptr, 0}, {"GetGammaControl", 2, nullptr, U_NOTIMPL},
    {"SetDisplaySurface", 2, nullptr, 0}, {"GetDisplaySurfaceData", 2, nullptr, U_NOTIMPL}, {"GetFrameStatistics", 2, nullptr, U_NOTIMPL},
};

#define CLS(var, nm, arr) static ComClass var = {nm, (int)(sizeof(arr)/sizeof((arr)[0])), arr, 0, nullptr}
CLS(c_dev, "ID3D10Device", device_m);
CLS(c_sc, "IDXGISwapChain", swapchain_m);
CLS(c_buf, "ID3D10Buffer", buf_m);
CLS(c_t1d, "ID3D10Texture1D", tex1d_m);
CLS(c_t2d, "ID3D10Texture2D", tex2d_m);
CLS(c_t3d, "ID3D10Texture3D", tex3d_m);
CLS(c_rtv, "ID3D10RenderTargetView", rtv_m);
CLS(c_dsv, "ID3D10DepthStencilView", dsv_m);
CLS(c_srv, "ID3D10ShaderResourceView", srv_m);
CLS(c_il,  "ID3D10InputLayout", child_m);
CLS(c_vs,  "ID3D10VertexShader", child_m);
CLS(c_ps,  "ID3D10PixelShader", child_m);
CLS(c_gs,  "ID3D10GeometryShader", child_m);
CLS(c_bs,  "ID3D10BlendState", child_m);
CLS(c_dss, "ID3D10DepthStencilState", child_m);
CLS(c_rs,  "ID3D10RasterizerState", child_m);
CLS(c_ss,  "ID3D10SamplerState", child_m);
CLS(c_qry, "ID3D10Query", query_m);
CLS(c_mt,  "ID3D10Multithread", mt_m);
CLS(c_ddev,"IDXGIDevice", dxgidev_m);
CLS(c_adp, "IDXGIAdapter", adp_m);
CLS(c_fac, "IDXGIFactory", fac_m);
CLS(c_out, "IDXGIOutput", out_m);

static const ComClass *class_for(Cls k) {
    switch (k) {
    case Cls::Device: return &c_dev; case Cls::SwapChain: return &c_sc;
    case Cls::Buffer: return &c_buf; case Cls::Tex1D: return &c_t1d;
    case Cls::Tex2D:  return &c_t2d; case Cls::Tex3D: return &c_t3d;
    case Cls::RTV: return &c_rtv; case Cls::DSV: return &c_dsv; case Cls::SRV: return &c_srv;
    case Cls::InputLayout: return &c_il; case Cls::VS: return &c_vs; case Cls::PS: return &c_ps; case Cls::GS: return &c_gs;
    case Cls::BlendState: return &c_bs; case Cls::DepthStencilState: return &c_dss;
    case Cls::RasterizerState: return &c_rs; case Cls::SamplerState: return &c_ss;
    case Cls::Query: return &c_qry; case Cls::Multithread: return &c_mt;
    case Cls::DXGIDevice: return &c_ddev; case Cls::DXGIAdapter: return &c_adp;
    case Cls::DXGIFactory: return &c_fac; case Cls::DXGIOutput: return &c_out;
    }
    return &c_dev;
}

} // namespace

extern "C" {

SHIM(d3d10_D3D10CreateDeviceAndSwapChain, 8) {
    uint32_t gAdapter = ARG(0), drvType = ARG(1), flags = ARG(3), sdkVer = ARG(4);
    uint32_t gScd = ARG(5), ppSwapChain = ARG(6), ppDevice = ARG(7);
    if (ppSwapChain) wr32(ppSwapChain, 0);
    if (ppDevice) wr32(ppDevice, 0);

    LOGI("D3D10CreateDeviceAndSwapChain(adapter=0x%x drv=%u flags=0x%x sdk=%u)", gAdapter, drvType, flags, sdkVer);
    if (!load_dxvk()) return (uint32_t)E_FAIL;

    IDXGIFactory *factory = nullptr;
    HRESULT hr = g_dxvk.create_factory1(__uuidof(IDXGIFactory), (void **)&factory);
    if (FAILED(hr) || !factory) { LOGE("CreateDXGIFactory1 failed: 0x%x", (uint32_t)hr); return (uint32_t)hr; }

    IDXGIAdapter *adapter = unwrap<IDXGIAdapter>(gAdapter);
    bool own_adapter = false;
    if (!adapter) {
        hr = factory->EnumAdapters(0, &adapter);
        if (FAILED(hr) || !adapter) { factory->Release(); LOGE("EnumAdapters(0) failed: 0x%x", (uint32_t)hr); return (uint32_t)hr; }
        own_adapter = true;
    }

    ID3D10Device *dev = nullptr;
    hr = g_dxvk.core_create_device(factory, adapter, flags, D3D_FEATURE_LEVEL_10_0, &dev);
    if (own_adapter) adapter->Release();
    if (FAILED(hr) || !dev) { factory->Release(); LOGE("D3D10CoreCreateDevice failed: 0x%x", (uint32_t)hr); return (uint32_t)hr; }

    // Gate 1: If DxvkPipelineManager queued previously recorded pipelines from pipeline_states.bin,
    // pre-compile all of them right now at full multi-core speed BEFORE gameplay starts & auto-save!
    g_startup_skip.store(0, std::memory_order_release);
    run_startup_precompile_wait(1);

    // Double-check DXVK's actual BC / remapped ASTC & EAC format support so bridge and DXVK always agree!
    if (g_hw_bc_support) {
        UINT bc1_sup = 0;
        if (FAILED(dev->CheckFormatSupport(DXGI_FORMAT_BC1_UNORM, &bc1_sup)) || !(bc1_sup & D3D10_FORMAT_SUPPORT_TEXTURE2D)) {
            g_hw_bc_support = false;
            LOGI("DXVK CheckFormatSupport(BC1) unsupported -> SW BC1-BC5 transcoder active");
        }
    } else {
        if (g_hw_astc_support) {
            UINT bc1_sup = 0;
            if (FAILED(dev->CheckFormatSupport(DXGI_FORMAT_BC1_UNORM, &bc1_sup)) || !(bc1_sup & D3D10_FORMAT_SUPPORT_TEXTURE2D)) {
                g_hw_astc_support = false;
                LOGI("DXVK ASTC remap unavailable -> falling back to SW RGBA8 BC1-3 decode");
            }
        }
        if (g_hw_eac_support) {
            UINT bc4_sup = 0;
            if (FAILED(dev->CheckFormatSupport(DXGI_FORMAT_BC4_UNORM, &bc4_sup)) || !(bc4_sup & D3D10_FORMAT_SUPPORT_TEXTURE2D)) {
                g_hw_eac_support = false;
                LOGI("DXVK EAC remap unavailable -> falling back to SW R8/R8G8 BC4-5 decode");
            }
        }
    }

    IDXGISwapChain *sc = nullptr;
    if (gScd && ppSwapChain) {
        DXGI_SWAP_CHAIN_DESC scd = {};
        scd_in(gScd, &scd);
        scd.Windowed = TRUE;
        g_bb_w = scd.BufferDesc.Width; g_bb_h = scd.BufferDesc.Height; g_bb_msaa = scd.SampleDesc.Count;
        sync_swapchain_surface_size(g_bb_w, g_bb_h);
        fprintf(stderr, "[d3d10] SwapChain %ux%u fmt=%u bufs=%u msaa=%u\n",
                g_bb_w, g_bb_h, (uint32_t)scd.BufferDesc.Format, scd.BufferCount, g_bb_msaa);
        hr = factory->CreateSwapChain(dev, &scd, &sc);
        if (FAILED(hr) || !sc) {
            dev->Release(); factory->Release();
            LOGE("CreateSwapChain failed: 0x%x", (uint32_t)hr);
            return (uint32_t)hr;
        }
    }
    factory->Release();

    if (ppDevice) wr32(ppDevice, wrap(dev, Cls::Device));
    if (ppSwapChain && sc) wr32(ppSwapChain, wrap(sc, Cls::SwapChain));
    LOGI("D3D10CreateDeviceAndSwapChain OK: dev=%p sc=%p", (void *)dev, (void *)sc);
    return S_OK;
}

SHIM(d3d10_D3D10ReflectShader, 3) {
    static int once;
    if (!once++) LOGI("D3D10ReflectShader called (len=%u) -> U_NOTIMPL", ARG(1));
    if (ARG(2)) wr32(ARG(2), 0);
    return (uint32_t)U_NOTIMPL;
}

SHIM(d3d10_D3D10DisassembleShader, 5) {
    static int once;
    if (!once++) LOGI("D3D10DisassembleShader called -> U_NOTIMPL");
    if (ARG(4)) wr32(ARG(4), 0);
    return (uint32_t)U_NOTIMPL;
}

// ---- Live Shader Stats, Telemetry & Display Options bridge for Android UI ----
void dmc4_get_shader_progress(int *completed, int *total, int *compiled) {
    uint32_t d = 0, t = 0, c = 0;
    if (g_dxvk.get_shader_stats)
        g_dxvk.get_shader_stats(&d, &t, &c);
    if (completed) *completed = (int)d;
    if (total)     *total     = (int)t;
    if (compiled)  *compiled  = (int)c;
}

void dmc4_get_startup_shader_state(int out[4]) {
    if (!out) return;
    out[0] = g_startup_phase.load(std::memory_order_acquire);
    out[1] = g_startup_done.load(std::memory_order_relaxed);
    out[2] = g_startup_total.load(std::memory_order_relaxed);
    out[3] = g_startup_states.load(std::memory_order_relaxed);
}

void dmc4_skip_startup_shaders(void) {
    g_startup_skip.store(1, std::memory_order_release);
}

void dmc4_get_perf_snapshot(float out[12]) {
    if (!out) return;
    std::lock_guard<std::mutex> sl(g_snap_mu);
    memcpy(out, g_snap, sizeof g_snap);
}

void dmc4_set_display_options(int fpsCap, int maxAniso, int mipBiasTenths, int asyncShaders) {
    g_opt_fps_cap.store(fpsCap, std::memory_order_relaxed);
    g_opt_aniso.store(maxAniso, std::memory_order_relaxed);
    g_opt_mip_bias_tenths.store(mipBiasTenths, std::memory_order_relaxed);
    g_opt_async_shaders.store(asyncShaders ? 1 : 0, std::memory_order_relaxed);
    if (g_dxvk.set_async_enabled)
        g_dxvk.set_async_enabled(asyncShaders ? 1 : 0);
    {
        std::lock_guard<std::mutex> l(g_win_mu);
        if (g_android_window)
            apply_android_window_frame_rate(g_android_window, fpsCap);
    }
}

void dmc4_set_thermal_mode(int mode) {
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    g_opt_thermal_mode.store(mode, std::memory_order_relaxed);
    dmc4_set_gpu_turbo(mode == 2 ? 1 : 0);
}

void dmc4_get_gpu_info(char *out, size_t cap) {
    if (!out || cap == 0) return;
    std::lock_guard<std::mutex> gl(g_gpu_info_mu);
    snprintf(out, cap, "%s", g_gpu_info_str);
}

void dmc4_save_shader_cache_now(void) {
    if (g_dxvk.save_pipeline_cache && !g_cache_save_in_flight.exchange(true, std::memory_order_acq_rel)) {
        auto save_fn = g_dxvk.save_pipeline_cache;
        std::thread([save_fn]() {
            rt_cpu_pin_little();
            setpriority(PRIO_PROCESS, 0, 10);
            save_fn();
            g_cache_save_in_flight.store(false, std::memory_order_release);
        }).detach();
    }
}

void dmc4_clear_shader_cache(void) {
    std::string dir = std::string(rt_data_dir) + "/dxvk";
    DIR *dp = opendir(dir.c_str());
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        std::string full = dir + "/" + de->d_name;
        unlink(full.c_str());
    }
    closedir(dp);
    LOGI("Cleared DXVK shader & pipeline cache at %s", dir.c_str());
}

} // extern "C"
