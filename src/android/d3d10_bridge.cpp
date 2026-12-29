// Direct3D 10 / DXGI bridge for DMC4 Special Edition on Android (arm64-v8a):
// Bridges 32-bit guest D3D10/DXGI COM calls to 64-bit host DXVK (libdxvk_dxgi.so, libdxvk_d3d11.so, libdxvk_d3d10core.so)
// using DXVK's Host WSI backed by Android's ANativeWindow (VK_KHR_android_surface).

#include <windows.h>
#include <dxgi.h>
#include <d3d10.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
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

extern "C" {
#include "com32.h"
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
static uint32_t g_win_w = 1280, g_win_h = 720;
static volatile float g_live_fps = 0.0f;
static volatile int64_t g_present_count = 0;
static uint32_t g_bb_w = 0, g_bb_h = 0, g_bb_msaa = 1;
static uint32_t g_perf_draws = 0, g_perf_bufmaps = 0, g_perf_texmaps = 0, g_perf_updsub = 0;
static uint32_t g_perf_state_skips = 0, g_perf_staging_bypasses = 0;
static uint64_t g_perf_bufbytes = 0;
static uint64_t g_ns_map = 0, g_ns_upd = 0, g_ns_draw = 0, g_ns_set = 0, g_ns_pres = 0;

// ---- Live Graphics & Shader Options ----
static std::atomic<int> g_opt_fps_cap       { 0 }; // 0 = unlimited, 30, 60, 120
static std::atomic<int> g_opt_aniso         { 0 }; // 0 = game default, 1..16
static std::atomic<int> g_opt_async_shaders { 1 }; // 1 = async pipeline compilation (zero stutter)
static std::atomic<int> g_opt_shadow_max    { 0 }; // reserved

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

// ---- Redundant D3D10 state-binding filter (safe single-object slots only) ----
struct StateCache {
    uint32_t vs = 0, ps = 0, gs = 0, il = 0, rs = 0;
    uint32_t dss = 0, dss_ref = 0;
    uint32_t bs = 0, bs_mask = 0;
    float    bs_factor[4] = {};
    uint32_t ib = 0, ib_fmt = 0, ib_off = 0;
    uint32_t topo = 0;
    bool     valid = false;
    void invalidate() {
        vs = ps = gs = il = rs = dss = bs = ib = topo = 0;
        dss_ref = bs_mask = ib_fmt = ib_off = 0;
        memset(bs_factor, 0, sizeof bs_factor);
        valid = false;
    }
    void forget_obj(uint32_t g) {
        if (!g) return;
        if (vs == g) vs = 0;
        if (ps == g) ps = 0;
        if (gs == g) gs = 0;
        if (il == g) il = 0;
        if (rs == g) rs = 0;
        if (dss == g) { dss = 0; dss_ref = ~0u; }
        if (bs == g) { bs = 0; bs_mask = ~0u; }
        if (ib == g) { ib = 0; ib_fmt = ~0u; ib_off = ~0u; }
    }
};
static StateCache g_scache;

extern "C" void android_set_screen_size(int w, int h);

extern "C" void dmc4_set_android_window(ANativeWindow *win) {
    std::lock_guard<std::mutex> l(g_win_mu);
    g_android_window = win;
    if (win) {
        int32_t w = ANativeWindow_getWidth(win);
        int32_t h = ANativeWindow_getHeight(win);
        if (w > 0 && h > 0) {
            g_win_w = (uint32_t)w;
            g_win_h = (uint32_t)h;
            android_set_screen_size(w, h);
        }
        LOGI("ANativeWindow bound: %p (%ux%u)", (void *)win, g_win_w, g_win_h);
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
    if (g_android_window) {
        int32_t aw = ANativeWindow_getWidth(g_android_window);
        int32_t ah = ANativeWindow_getHeight(g_android_window);
        if (aw > 0 && ah > 0) { g_win_w = (uint32_t)aw; g_win_h = (uint32_t)ah; }
    }
    if (w) *w = g_win_w;
    if (h) *h = g_win_h;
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
    wsi_get_window_size(nullptr, &ww, &hh);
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
typedef void (*PFN_DxvkGetShaderStats)(uint32_t *completed, uint32_t *total, uint32_t *compiled);
typedef void (*PFN_DxvkSavePipelineCache)(void);
typedef void (*PFN_DxvkSetAsyncEnabled)(int enabled);

struct DxvkFns {
    bool loaded = false;
    PFN_CreateDXGIFactory1 create_factory1 = nullptr;
    PFN_D3D10CoreCreateDevice core_create_device = nullptr;
    PFN_DxvkGetShaderStats get_shader_stats = nullptr;
    PFN_DxvkSavePipelineCache save_pipeline_cache = nullptr;
    PFN_DxvkSetAsyncEnabled set_async_enabled = nullptr;
};
static DxvkFns g_dxvk;
static std::mutex g_dxvk_mu;

static bool load_dxvk() {
    std::lock_guard<std::mutex> l(g_dxvk_mu);
    if (g_dxvk.loaded) return g_dxvk.create_factory1 && g_dxvk.core_create_device;
    g_dxvk.loaded = true;

    std::string cache_dir = std::string(rt_data_dir) + "/dxvk";
    mkdir(cache_dir.c_str(), 0755);
    setenv("DXVK_WSI_DRIVER", "Host", 1);
    setenv("DXVK_LOG_PATH", cache_dir.c_str(), 1);
    setenv("DXVK_LOG_LEVEL", "error", 1);
    setenv("DXVK_SHADER_CACHE_PATH", cache_dir.c_str(), 1);
    setenv("DXVK_STATE_CACHE_PATH", cache_dir.c_str(), 1);
    // DXVK 3.1.1 mobile TBDR (Adreno 825) optimizations:
    // - dxvk.tilerMode = True: tile-based GPU render pass & memory optimizations
    // - d3d11.cachedDynamicResources = a: use Adreno's HOST_CACHED unified RAM for dynamic buffers
    // - d3d11.relaxedBarriers/relaxedGraphicsBarriers = True: keep GMEM render passes intact
    // - dxgi.maxFrameLatency = 2, dxgi.syncInterval = 0, dxvk.latencySleep = False, tearFree = False
    // - dxvk.numCompilerThreads = 4: fast parallel async shader compilation on 8-core Snapdragon
    setenv("DXVK_CONFIG",
           "dxvk.tilerMode = True; "
           "dxvk.numCompilerThreads = 4; "
           "dxvk.tearFree = False; "
           "dxvk.latencySleep = False; "
           "dxvk.enableDescriptorUpdateTemplates = True; "
           "d3d11.cachedDynamicResources = a; "
           "d3d11.relaxedBarriers = True; "
           "d3d11.relaxedGraphicsBarriers = True; "
           "dxgi.maxFrameLatency = 2; "
           "dxgi.syncInterval = 0", 1);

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

    g_dxvk.create_factory1     = reinterpret_cast<PFN_CreateDXGIFactory1>(dlsym(h_dxgi, "CreateDXGIFactory1"));
    g_dxvk.core_create_device  = reinterpret_cast<PFN_D3D10CoreCreateDevice>(dlsym(h_d3d10, "D3D10CoreCreateDevice"));
    g_dxvk.get_shader_stats    = reinterpret_cast<PFN_DxvkGetShaderStats>(dlsym(h_d3d11, "dxvk_get_shader_stats"));
    g_dxvk.save_pipeline_cache = reinterpret_cast<PFN_DxvkSavePipelineCache>(dlsym(h_d3d11, "dxvk_save_pipeline_cache"));
    g_dxvk.set_async_enabled   = reinterpret_cast<PFN_DxvkSetAsyncEnabled>(dlsym(h_d3d11, "dxvk_set_async_enabled"));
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
    uint32_t subres;
    uint32_t staging;
    void    *host_ptr;
    uint32_t bytes;
    bool     writeback;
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
    void     *buf_mapped_host = nullptr;
    bool      buf_writeback = false;
    bool      buf_no_overwrite = false;
    bool      staging_cpu_shadow = false;      // STAGING buf copied from DYNAMIC in CPU RAM (zero GPU stall!)
    bool      staging_mapped_cpu_only = false; // STAGING buf mapped purely in CPU RAM (no DXVK Map/Unmap)
    // Texture active maps
    std::vector<TexMapRec> tex_maps;
};

static std::mutex g_mu;
static std::unordered_map<uint64_t, Wrap *> g_wraps; // keyed by ((uintptr_t)host ^ ((uint64_t)cls << 56))

static const ComClass *class_for(Cls k);

static uint64_t wrap_key(void *host, Cls k) {
    return (uint64_t)(uintptr_t)host ^ ((uint64_t)(uint8_t)k << 56);
}

static Wrap *unwrap_w(uint32_t g) { return g ? reinterpret_cast<Wrap *>(com_host(g)) : nullptr; }

template<typename T = void>
static T *unwrap(uint32_t g) {
    if (!g) return nullptr;
    Wrap *w = unwrap_w(g);
    if (!w) { LOGE("guest passed unknown COM ptr 0x%x", g); return nullptr; }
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
    g_scache.forget_obj(w->base.guest);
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

// ---- Format helper for Texture Map staging size ----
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
    uint64_t t0 = now_ns();
    auto *w = reinterpret_cast<Wrap *>(self);
    auto *b = static_cast<ID3D10Buffer *>(w->host);
    D3D10_MAP mapType = (D3D10_MAP)M(1);
    UINT flags = M(2);
    uint32_t ppData = M(3);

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
        g_ns_map += now_ns() - t0;
        return S_OK;
    }

    void *hptr = nullptr;
    HRESULT hr = b->Map(mapType, flags, &hptr);
    if (FAILED(hr)) { if (ppData) wr32(ppData, 0); g_ns_map += now_ns() - t0; return (uint32_t)hr; }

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
    g_ns_map += now_ns() - t0;
    return S_OK;
}
static uint32_t buf_Unmap(CPU *, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    auto *w = reinterpret_cast<Wrap *>(self);
    if (w->staging_mapped_cpu_only) {
        w->staging_mapped_cpu_only = false;
        g_ns_map += now_ns() - t0;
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
    g_ns_map += now_ns() - t0;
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
    uint32_t mh = std::max(1u, d.Height >> mip);
    uint32_t rows = is_bc_format(d.Format) ? std::max(1u, (mh + 3) / 4) : mh;
    uint32_t bytes = hm.RowPitch * rows;
    uint32_t stg = gmalloc(bytes ? bytes : 16);
    if (mt == D3D10_MAP_READ || mt == D3D10_MAP_READ_WRITE) memcpy(G2H(stg), hm.pData, bytes);
    w->tex_maps.push_back({subres, stg, hm.pData, bytes, mt != D3D10_MAP_READ});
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
            if (it->writeback && it->host_ptr && it->staging)
                memcpy(it->host_ptr, G2H(it->staging), it->bytes);
            if (it->staging) gfree(it->staging);
            w->tex_maps.erase(it);
            break;
        }
    }
    t->Unmap(subres);
    return 0;
}
static uint32_t tex2d_GetDesc(CPU *c, ComObj *self, const ComMethod *) {
    auto *t = static_cast<ID3D10Texture2D *>(reinterpret_cast<Wrap *>(self)->host);
    if (M(1)) t->GetDesc((D3D10_TEXTURE2D_DESC *)G2H(M(1)));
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
    if (M(1)) static_cast<ID3D10Texture3D *>(reinterpret_cast<Wrap *>(self)->host)->GetDesc((D3D10_TEXTURE3D_DESC *)G2H(M(1)));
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
    uint64_t tp0 = now_ns();
    HRESULT hr = sc->Present(M(1), M(2));
    // Optional user FPS cap (smooth pacing & cooler thermals)
    int cap = g_opt_fps_cap.load(std::memory_order_relaxed);
    if (cap > 0) {
        static uint64_t next_frame_ns = 0;
        uint64_t period_ns = 1000000000ull / (uint64_t)cap;
        uint64_t now_p = now_ns();
        if (next_frame_ns == 0 || now_p > next_frame_ns + period_ns * 2)
            next_frame_ns = now_p + period_ns;
        else {
            if (now_p < next_frame_ns) {
                uint64_t wait_ns = next_frame_ns - now_p;
                struct timespec req = { (time_t)(wait_ns / 1000000000ull), (long)(wait_ns % 1000000000ull) };
                nanosleep(&req, nullptr);
            }
            next_frame_ns += period_ns;
        }
    }
    g_ns_pres += now_ns() - tp0;
    int64_t n = __atomic_add_fetch(&g_present_count, 1, __ATOMIC_RELAXED);
    static uint64_t t0_ns = 0;
    static int64_t f0 = 0;
    uint64_t now = now_ns();
    if (t0_ns == 0) { t0_ns = now; f0 = n; }
    else {
        double dt = (double)(now - t0_ns) * 1e-9;
        if (dt >= 1.0) {
            int64_t df = n - f0;
            g_live_fps = (float)(df / dt);
            uint32_t sh_done = 0, sh_tot = 0, sh_comp = 0;
            if (g_dxvk.get_shader_stats)
                g_dxvk.get_shader_stats(&sh_done, &sh_tot, &sh_comp);

            // Persist VkPipelineCache asynchronously once compilation settles
            static uint32_t last_saved_comp = 0;
            static uint32_t settle_ticks = 0;
            if (g_dxvk.save_pipeline_cache && sh_comp > last_saved_comp && sh_done >= sh_tot) {
                if (++settle_ticks >= 3) {
                    last_saved_comp = sh_comp;
                    settle_ticks = 0;
                    auto save_fn = g_dxvk.save_pipeline_cache;
                    std::thread([save_fn]() { save_fn(); }).detach();
                }
            } else {
                settle_ticks = 0;
            }

            static int perf_logs = 0;
            uint32_t faults = g_perf_faults.exchange(0u, std::memory_order_relaxed);
            if (df > 0 && (perf_logs < 45 || (perf_logs % 3 == 0))) {
                double fms = (dt * 1000.0) / (double)df;
                double mms = (double)g_ns_map  / (double)df * 1e-6;
                double ums = (double)g_ns_upd  / (double)df * 1e-6;
                double sms = (double)g_ns_set  / (double)df * 1e-6;
                double dms = (double)g_ns_draw / (double)df * 1e-6;
                double pms = (double)g_ns_pres / (double)df * 1e-6;
                double gms = fms - (mms + ums + sms + dms + pms);
                fprintf(stderr,
                        "[perf] fps=%.1f (%.1fms: map=%.1f upd=%.1f set=%.1f draw=%.1f pres=%.1f guest=%.1f) "
                        "bb=%ux%u draws=%u maps=%u(%.2fMB flt=%u stg=%u) upd=%u skip=%u sh=%u/%u(%u)\n",
                        g_live_fps, fms, mms, ums, sms, dms, pms, gms,
                        g_bb_w, g_bb_h,
                        (unsigned)(g_perf_draws / df), (unsigned)(g_perf_bufmaps / df),
                        (double)g_perf_bufbytes / (double)df / (1024.0 * 1024.0),
                        (unsigned)(faults / df), (unsigned)(g_perf_staging_bypasses / df),
                        (unsigned)(g_perf_updsub / df), (unsigned)(g_perf_state_skips / df),
                        sh_done, sh_tot, sh_comp);
            }
            perf_logs++;
            g_perf_draws = g_perf_bufmaps = g_perf_texmaps = g_perf_updsub = 0;
            g_perf_state_skips = g_perf_staging_bypasses = 0;
            g_perf_bufbytes = 0;
            g_ns_map = g_ns_upd = g_ns_draw = g_ns_set = g_ns_pres = 0;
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
    if (M(2) && M(3)) { g_bb_w = M(2); g_bb_h = M(3); }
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
    UINT *pNum = (UINT *)gp(M(3));
    DXGI_MODE_DESC *pDesc = (DXGI_MODE_DESC *)gp(M(4));
    HRESULT hr = o->GetDisplayModeList((DXGI_FORMAT)M(1), M(2), pNum, pDesc);
    static int logged = 0;
    if (SUCCEEDED(hr) && pDesc && pNum && logged < 2) {
        logged++;
        uint32_t maxW = 0, maxH = 0;
        for (UINT i = 0; i < *pNum; i++) {
            if (pDesc[i].Width > maxW) maxW = pDesc[i].Width;
            if (pDesc[i].Height > maxH) maxH = pDesc[i].Height;
        }
        fprintf(stderr, "[dxgi] GetDisplayModeList(fmt=%u) -> %u modes (max %ux%u)\n",
                M(1), *pNum, maxW, maxH);
    }
    return (uint32_t)hr;
}
static uint32_t out_FindClosestMatchingMode(CPU *c, ComObj *self, const ComMethod *) {
    auto *o = static_cast<IDXGIOutput *>(reinterpret_cast<Wrap *>(self)->host);
    return (uint32_t)o->FindClosestMatchingMode((const DXGI_MODE_DESC *)gp(M(1)), (DXGI_MODE_DESC *)gp(M(2)), unwrap<IUnknown>(M(3)));
}

// =====================================================================
// ID3D10Device (all 98 vtable slots!)
// =====================================================================
template<typename T>
static void unwrap_array(uint32_t gptr, uint32_t n, T **out) {
    for (uint32_t i = 0; i < n; i++) out[i] = gptr ? unwrap<T>(rd32(gptr + i * 4)) : nullptr;
}
template<typename T>
static void wrap_array_out(T **in, uint32_t n, uint32_t gptr, Cls k) {
    if (!gptr) return;
    for (uint32_t i = 0; i < n; i++) wr32(gptr + i * 4, wrap(in[i], k));
}

#define DEV static_cast<ID3D10Device *>(reinterpret_cast<Wrap *>(self)->host)

static uint32_t d_VSSetConstantBuffers(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    UINT n = std::min(M(2), 16u); ID3D10Buffer *a[16]; unwrap_array(M(3), n, a);
    DEV->VSSetConstantBuffers(M(1), n, M(3) ? a : nullptr);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_PSSetShaderResources(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    UINT n = std::min(M(2), 128u); ID3D10ShaderResourceView *a[128]; unwrap_array(M(3), n, a);
    DEV->PSSetShaderResources(M(1), n, M(3) ? a : nullptr);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_PSSetShader(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1);
    if (g_scache.valid && g_scache.ps == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = now_ns();
    g_scache.ps = g; g_scache.valid = true;
    DEV->PSSetShader(unwrap<ID3D10PixelShader>(g));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_PSSetSamplers(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    UINT n = std::min(M(2), 16u); ID3D10SamplerState *a[16]; unwrap_array(M(3), n, a);
    DEV->PSSetSamplers(M(1), n, M(3) ? a : nullptr);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_VSSetShader(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1);
    if (g_scache.valid && g_scache.vs == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = now_ns();
    g_scache.vs = g; g_scache.valid = true;
    DEV->VSSetShader(unwrap<ID3D10VertexShader>(g));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_DrawIndexed(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    g_perf_draws++; DEV->DrawIndexed(M(1), M(2), (INT)M(3));
    g_ns_draw += now_ns() - t0;
    return 0;
}
static uint32_t d_Draw(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    g_perf_draws++; DEV->Draw(M(1), M(2));
    g_ns_draw += now_ns() - t0;
    return 0;
}
static uint32_t d_PSSetConstantBuffers(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    UINT n = std::min(M(2), 16u); ID3D10Buffer *a[16]; unwrap_array(M(3), n, a);
    DEV->PSSetConstantBuffers(M(1), n, M(3) ? a : nullptr);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_IASetInputLayout(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1);
    if (g_scache.valid && g_scache.il == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = now_ns();
    g_scache.il = g; g_scache.valid = true;
    DEV->IASetInputLayout(unwrap<ID3D10InputLayout>(g));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_IASetVertexBuffers(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    UINT n = std::min(M(2), 32u); ID3D10Buffer *a[32]; unwrap_array(M(3), n, a);
    DEV->IASetVertexBuffers(M(1), n, M(3) ? a : nullptr, (const UINT *)gp(M(4)), (const UINT *)gp(M(5)));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_IASetIndexBuffer(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1), fmt = M(2), off = M(3);
    if (g_scache.valid && g_scache.ib == g && g_scache.ib_fmt == fmt && g_scache.ib_off == off) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = now_ns();
    g_scache.ib = g; g_scache.ib_fmt = fmt; g_scache.ib_off = off; g_scache.valid = true;
    DEV->IASetIndexBuffer(unwrap<ID3D10Buffer>(g), (DXGI_FORMAT)fmt, off);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_DrawIndexedInstanced(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    g_perf_draws++; DEV->DrawIndexedInstanced(M(1), M(2), M(3), (INT)M(4), M(5));
    g_ns_draw += now_ns() - t0; return 0;
}
static uint32_t d_DrawInstanced(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    g_perf_draws++; DEV->DrawInstanced(M(1), M(2), M(3), M(4));
    g_ns_draw += now_ns() - t0; return 0;
}
static uint32_t d_GSSetConstantBuffers(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    UINT n = std::min(M(2), 16u); ID3D10Buffer *a[16]; unwrap_array(M(3), n, a);
    DEV->GSSetConstantBuffers(M(1), n, M(3) ? a : nullptr);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_GSSetShader(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1);
    if (g_scache.valid && g_scache.gs == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = now_ns();
    g_scache.gs = g; g_scache.valid = true;
    DEV->GSSetShader(unwrap<ID3D10GeometryShader>(g));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_IASetPrimitiveTopology(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t t = M(1);
    if (g_scache.valid && g_scache.topo == t) { g_perf_state_skips++; return 0; }
    uint64_t t0 = now_ns();
    g_scache.topo = t; g_scache.valid = true;
    DEV->IASetPrimitiveTopology((D3D10_PRIMITIVE_TOPOLOGY)t);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_VSSetShaderResources(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(2), 128u); ID3D10ShaderResourceView *a[128]; unwrap_array(M(3), n, a);
    DEV->VSSetShaderResources(M(1), n, M(3) ? a : nullptr); return 0;
}
static uint32_t d_VSSetSamplers(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(2), 16u); ID3D10SamplerState *a[16]; unwrap_array(M(3), n, a);
    DEV->VSSetSamplers(M(1), n, M(3) ? a : nullptr); return 0;
}
static uint32_t d_SetPredication(CPU *c, ComObj *self, const ComMethod *) {
    DEV->SetPredication(unwrap<ID3D10Predicate>(M(1)), M(2) != 0); return 0;
}
static uint32_t d_GSSetShaderResources(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(2), 128u); ID3D10ShaderResourceView *a[128]; unwrap_array(M(3), n, a);
    DEV->GSSetShaderResources(M(1), n, M(3) ? a : nullptr); return 0;
}
static uint32_t d_GSSetSamplers(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(2), 16u); ID3D10SamplerState *a[16]; unwrap_array(M(3), n, a);
    DEV->GSSetSamplers(M(1), n, M(3) ? a : nullptr); return 0;
}
static uint32_t d_OMSetRenderTargets(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(1), 8u); ID3D10RenderTargetView *a[8]; unwrap_array(M(2), n, a);
    DEV->OMSetRenderTargets(n, M(2) ? a : nullptr, unwrap<ID3D10DepthStencilView>(M(3))); return 0;
}
static uint32_t d_OMSetBlendState(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1), mask = M(3);
    const FLOAT *bf = (const FLOAT *)gp(M(2));
    float f0 = bf ? bf[0] : 1.f, f1 = bf ? bf[1] : 1.f, f2 = bf ? bf[2] : 1.f, f3 = bf ? bf[3] : 1.f;
    if (g_scache.valid && g_scache.bs == g && g_scache.bs_mask == mask &&
        g_scache.bs_factor[0] == f0 && g_scache.bs_factor[1] == f1 &&
        g_scache.bs_factor[2] == f2 && g_scache.bs_factor[3] == f3) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = now_ns();
    g_scache.bs = g; g_scache.bs_mask = mask;
    g_scache.bs_factor[0] = f0; g_scache.bs_factor[1] = f1;
    g_scache.bs_factor[2] = f2; g_scache.bs_factor[3] = f3;
    g_scache.valid = true;
    DEV->OMSetBlendState(unwrap<ID3D10BlendState>(g), bf, mask);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_OMSetDepthStencilState(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1), ref = M(2);
    if (g_scache.valid && g_scache.dss == g && g_scache.dss_ref == ref) {
        g_perf_state_skips++; return 0;
    }
    uint64_t t0 = now_ns();
    g_scache.dss = g; g_scache.dss_ref = ref; g_scache.valid = true;
    DEV->OMSetDepthStencilState(unwrap<ID3D10DepthStencilState>(g), ref);
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_SOSetTargets(CPU *c, ComObj *self, const ComMethod *) {
    UINT n = std::min(M(1), 4u); ID3D10Buffer *a[4]; unwrap_array(M(2), n, a);
    DEV->SOSetTargets(n, M(2) ? a : nullptr, (const UINT *)gp(M(3))); return 0;
}
static uint32_t d_DrawAuto(CPU *, ComObj *self, const ComMethod *) { DEV->DrawAuto(); return 0; }
static uint32_t d_RSSetState(CPU *c, ComObj *self, const ComMethod *) {
    uint32_t g = M(1);
    if (g_scache.valid && g_scache.rs == g) { g_perf_state_skips++; return 0; }
    uint64_t t0 = now_ns();
    g_scache.rs = g; g_scache.valid = true;
    DEV->RSSetState(unwrap<ID3D10RasterizerState>(g));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_RSSetViewports(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    DEV->RSSetViewports(M(1), (const D3D10_VIEWPORT *)gp(M(2)));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_RSSetScissorRects(CPU *c, ComObj *self, const ComMethod *) {
    uint64_t t0 = now_ns();
    DEV->RSSetScissorRects(M(1), (const D3D10_RECT *)gp(M(2)));
    g_ns_set += now_ns() - t0; return 0;
}
static uint32_t d_CopySubresourceRegion(CPU *c, ComObj *self, const ComMethod *) {
    DEV->CopySubresourceRegion(unwrap<ID3D10Resource>(M(1)), M(2), M(3), M(4), M(5),
                               unwrap<ID3D10Resource>(M(6)), M(7), (const D3D10_BOX *)gp(M(8)));
    return 0;
}
static uint32_t d_CopyResource(CPU *c, ComObj *self, const ComMethod *) {
    Wrap *dw = unwrap_w(M(1));
    Wrap *sw = unwrap_w(M(2));
    if (dw && sw && dw->cls == Cls::Buffer && sw->cls == Cls::Buffer && dw->buf_size == sw->buf_size) {
        // Fast path A: STAGING <- DYNAMIC (Capcom F_cdee20 readback before Map(READ_WRITE))
        // GPU can never write to a DYNAMIC buffer, so sw->buf_staging is already 100% exact!
        if (dw->buf_usage == D3D10_USAGE_STAGING && sw->buf_usage == D3D10_USAGE_DYNAMIC) {
            uint64_t t0 = now_ns();
            ensure_buf_staging(sw, false);
            ensure_buf_staging(dw, false);
            memcpy(G2H(dw->buf_staging), G2H(sw->buf_staging), dw->buf_size);
            dw->staging_cpu_shadow = true;
            g_perf_staging_bypasses++;
            g_ns_map += now_ns() - t0;
            return 0;
        }
        // Fast path B: DYNAMIC <- CPU-shadowed STAGING (Capcom F_cdbdc0 upload on Unlock)
        // Upload asynchronously via WRITE_DISCARD instead of synchronous CopyResource!
        if (sw->staging_cpu_shadow && dw->buf_usage == D3D10_USAGE_DYNAMIC) {
            uint64_t t0 = now_ns();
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
            g_ns_map += now_ns() - t0;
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
    uint64_t t0 = now_ns();
    g_perf_updsub++;
    DEV->UpdateSubresource(unwrap<ID3D10Resource>(M(1)), M(2), (const D3D10_BOX *)gp(M(3)),
                           gp(M(4)), M(5), M(6));
    g_ns_upd += now_ns() - t0;
    return 0;
}
static uint32_t d_ClearRenderTargetView(CPU *c, ComObj *self, const ComMethod *) {
    DEV->ClearRenderTargetView(unwrap<ID3D10RenderTargetView>(M(1)), (const FLOAT *)gp(M(2))); return 0;
}
static uint32_t d_ClearDepthStencilView(CPU *c, ComObj *self, const ComMethod *) {
    DEV->ClearDepthStencilView(unwrap<ID3D10DepthStencilView>(M(1)), M(2), MF(3), (UINT8)(M(4) & 0xFF)); return 0;
}
static uint32_t d_GenerateMips(CPU *c, ComObj *self, const ComMethod *) {
    DEV->GenerateMips(unwrap<ID3D10ShaderResourceView>(M(1))); return 0;
}
static uint32_t d_ResolveSubresource(CPU *c, ComObj *self, const ComMethod *) {
    DEV->ResolveSubresource(unwrap<ID3D10Resource>(M(1)), M(2), unwrap<ID3D10Resource>(M(3)), M(4), (DXGI_FORMAT)M(5));
    return 0;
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
static uint32_t d_Flush(CPU *, ComObj *self, const ComMethod *) { DEV->Flush(); return 0; }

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
    std::vector<D3D10_SUBRESOURCE_DATA> init;
    if (M(2) && desc) {
        uint32_t n = calc_mip_count(desc->Width, desc->Height, 1, desc->MipLevels) * std::max(1u, desc->ArraySize);
        convert_subres_in(M(2), n, init);
    }
    ID3D10Texture2D *out = nullptr;
    HRESULT hr = DEV->CreateTexture2D(desc, M(2) ? init.data() : nullptr, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::Tex2D));
    return (uint32_t)hr;
}
static uint32_t d_CreateTexture3D(CPU *c, ComObj *self, const ComMethod *) {
    const auto *desc = (const D3D10_TEXTURE3D_DESC *)gp(M(1));
    std::vector<D3D10_SUBRESOURCE_DATA> init;
    if (M(2) && desc) {
        uint32_t n = calc_mip_count(desc->Width, desc->Height, desc->Depth, desc->MipLevels);
        convert_subres_in(M(2), n, init);
    }
    ID3D10Texture3D *out = nullptr;
    HRESULT hr = DEV->CreateTexture3D(desc, M(2) ? init.data() : nullptr, M(3) ? &out : nullptr);
    if (SUCCEEDED(hr) && M(3)) wr32(M(3), wrap(out, Cls::Tex3D));
    return (uint32_t)hr;
}
static uint32_t d_CreateShaderResourceView(CPU *c, ComObj *self, const ComMethod *) {
    ID3D10ShaderResourceView *out = nullptr;
    HRESULT hr = DEV->CreateShaderResourceView(unwrap<ID3D10Resource>(M(1)), (const D3D10_SHADER_RESOURCE_VIEW_DESC *)gp(M(2)), M(3) ? &out : nullptr);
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
    if (in_desc && aniso > 0) {
        mod = *in_desc;
        if (aniso == 1) {
            if (mod.Filter == D3D10_FILTER_ANISOTROPIC) mod.Filter = D3D10_FILTER_MIN_MAG_MIP_LINEAR;
            mod.MaxAnisotropy = 1;
        } else {
            if (mod.Filter == D3D10_FILTER_MIN_MAG_MIP_LINEAR || mod.Filter == D3D10_FILTER_ANISOTROPIC) {
                mod.Filter = D3D10_FILTER_ANISOTROPIC;
                mod.MaxAnisotropy = (UINT)std::min(aniso, 16);
            }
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
    return (uint32_t)DEV->CheckFormatSupport((DXGI_FORMAT)M(1), (UINT *)gp(M(2)));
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

    IDXGISwapChain *sc = nullptr;
    if (gScd && ppSwapChain) {
        DXGI_SWAP_CHAIN_DESC scd = {};
        scd_in(gScd, &scd);
        scd.Windowed = TRUE;
        g_bb_w = scd.BufferDesc.Width; g_bb_h = scd.BufferDesc.Height; g_bb_msaa = scd.SampleDesc.Count;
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

// ---- Live Shader Stats & Graphics Options bridge for Android UI ----
void dmc4_get_shader_progress(int *completed, int *total, int *compiled) {
    uint32_t d = 0, t = 0, c = 0;
    if (g_dxvk.get_shader_stats)
        g_dxvk.get_shader_stats(&d, &t, &c);
    if (completed) *completed = (int)d;
    if (total)     *total     = (int)t;
    if (compiled)  *compiled  = (int)c;
}

void dmc4_set_graphics_options(int fpsCap, int maxAniso, int asyncShaders, int shadowMax) {
    g_opt_fps_cap.store(fpsCap, std::memory_order_relaxed);
    g_opt_aniso.store(maxAniso, std::memory_order_relaxed);
    g_opt_async_shaders.store(asyncShaders ? 1 : 0, std::memory_order_relaxed);
    g_opt_shadow_max.store(shadowMax, std::memory_order_relaxed);
    if (g_dxvk.set_async_enabled)
        g_dxvk.set_async_enabled(asyncShaders ? 1 : 0);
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
