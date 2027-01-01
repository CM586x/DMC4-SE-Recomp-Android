// Custom Vulkan Driver loader for DMC4 SE on Android (arm64-v8a)
// Uses bylaws/libadrenotools (loaded lazily via libadrenotools.so ONLY when a custom driver is selected,
// so System Driver users on Mali / Dimensity / stock Adreno incur zero linker-namespace hooking).

#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <android/log.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "DMC4VkDrv", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "DMC4VkDrv", __VA_ARGS__)

namespace {

constexpr int kAdrenotoolsDriverCustom = 1 << 0;

using PfnAdrenotoolsOpenLibvulkan = void *(*)(
    int dlopenMode,
    int featureFlags,
    const char *tmpLibDir,
    const char *hookLibDir,
    const char *customDriverDir,
    const char *customDriverName,
    const char *fileRedirectDir,
    void **userMappingHandle);

using PfnAdrenotoolsSetTurbo = void (*)(bool turbo);

std::mutex g_drv_mu;
std::string g_hook_dir;
std::string g_tmp_dir;
std::string g_custom_dir;
std::string g_custom_lib;
std::string g_custom_label;
std::string g_driver_status = "System Driver";
bool g_initialized = false;
PFN_vkGetInstanceProcAddr g_custom_proc = nullptr;
PfnAdrenotoolsSetTurbo g_fn_set_turbo = nullptr;
int g_want_gpu_turbo = 0;

bool verify_vk_proc(PFN_vkGetInstanceProcAddr get_proc, std::string &out_gpu_name, std::string &out_err) {
    if (!get_proc) {
        out_err = "missing vkGetInstanceProcAddr";
        return false;
    }
    auto fn_create = reinterpret_cast<PFN_vkCreateInstance>(get_proc(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!fn_create) {
        out_err = "missing vkCreateInstance";
        return false;
    }
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "DMC4RecompProbe";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;

    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = fn_create(&ci, nullptr, &inst);
    if (vr != VK_SUCCESS || !inst) {
        char eb[64];
        snprintf(eb, sizeof eb, "vkCreateInstance=%d", int(vr));
        out_err = eb;
        return false;
    }

    auto fn_enum = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_proc(inst, "vkEnumeratePhysicalDevices"));
    auto fn_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get_proc(inst, "vkGetPhysicalDeviceProperties"));
    auto fn_destroy = reinterpret_cast<PFN_vkDestroyInstance>(get_proc(inst, "vkDestroyInstance"));

    bool ok = false;
    uint32_t cnt = 0;
    if (fn_enum && fn_enum(inst, &cnt, nullptr) == VK_SUCCESS && cnt > 0) {
        std::vector<VkPhysicalDevice> devs(cnt);
        if (fn_enum(inst, &cnt, devs.data()) == VK_SUCCESS && cnt > 0) {
            if (fn_props) {
                VkPhysicalDeviceProperties props = {};
                fn_props(devs[0], &props);
                out_gpu_name = props.deviceName;
            }
            ok = true;
        }
    }
    if (!ok) {
        out_err = "0 Vulkan devices (incompatible GPU or missing deps)";
    }
    if (fn_destroy) {
        fn_destroy(inst, nullptr);
    }
    return ok;
}

} // namespace

extern "C" {

void dmc4_set_custom_vulkan_driver(
    const char *hookDir,
    const char *tmpDir,
    const char *driverDir,
    const char *driverLib,
    const char *driverLabel) {
    std::lock_guard<std::mutex> l(g_drv_mu);
    g_hook_dir     = hookDir     ? hookDir     : "";
    g_tmp_dir      = tmpDir      ? tmpDir      : "";
    g_custom_dir   = driverDir   ? driverDir   : "";
    g_custom_lib   = driverLib   ? driverLib   : "";
    g_custom_label = driverLabel ? driverLabel : "";

    if (!g_custom_dir.empty() && g_custom_dir.back() != '/')
        g_custom_dir.push_back('/');

    if (!g_initialized) {
        if (!g_custom_dir.empty() && !g_custom_lib.empty()) {
            const std::string &lbl = g_custom_label.empty() ? g_custom_lib : g_custom_label;
            g_driver_status = "Custom: " + lbl + " (Pending)";
        } else {
            g_driver_status = "System Driver";
        }
    }
    LOGI("Configured Vulkan driver: dir='%s' lib='%s' label='%s' hookDir='%s'",
         g_custom_dir.c_str(), g_custom_lib.c_str(), g_custom_label.c_str(), g_hook_dir.c_str());
}

__attribute__((visibility("default")))
void *dmc4_get_vulkan_proc_addr(void) {
    std::lock_guard<std::mutex> l(g_drv_mu);
    if (g_initialized)
        return reinterpret_cast<void *>(g_custom_proc);
    g_initialized = true;

    if (g_custom_dir.empty() || g_custom_lib.empty()) {
        g_driver_status = "System Driver";
        return nullptr;
    }

    const std::string label = g_custom_label.empty() ? g_custom_lib : g_custom_label;
    const std::string full_so = g_custom_dir + g_custom_lib;
    struct stat st = {};
    if (stat(full_so.c_str(), &st) != 0) {
        g_driver_status = "System Fallback (missing " + g_custom_lib + ")";
        fprintf(stderr, "[vk-drv] Custom driver file missing: %s -> using System Driver\n", full_so.c_str());
        LOGE("Custom driver missing: %s", full_so.c_str());
        return nullptr;
    }

    if (g_hook_dir.empty()) {
        g_driver_status = "System Fallback (empty hookLibDir)";
        fprintf(stderr, "[vk-drv] hookLibDir is empty -> using System Driver\n");
        return nullptr;
    }

    if (!g_tmp_dir.empty())
        mkdir(g_tmp_dir.c_str(), 0755);

    void *h_at = dlopen("libadrenotools.so", RTLD_NOW | RTLD_LOCAL);
    if (!h_at) {
        const char *err = dlerror();
        g_driver_status = std::string("System Fallback (adrenotools load error)");
        fprintf(stderr, "[vk-drv] dlopen(libadrenotools.so) failed: %s -> using System Driver\n", err ? err : "unknown");
        LOGE("dlopen(libadrenotools.so) failed: %s", err ? err : "unknown");
        return nullptr;
    }

    auto fn_open = reinterpret_cast<PfnAdrenotoolsOpenLibvulkan>(dlsym(h_at, "adrenotools_open_libvulkan"));
    if (!fn_open) {
        g_driver_status = "System Fallback (missing adrenotools symbol)";
        fprintf(stderr, "[vk-drv] dlsym(adrenotools_open_libvulkan) failed -> using System Driver\n");
        return nullptr;
    }
    g_fn_set_turbo = reinterpret_cast<PfnAdrenotoolsSetTurbo>(dlsym(h_at, "adrenotools_set_turbo"));

    fprintf(stderr, "[vk-drv] Loading custom Vulkan driver: %s (%s%s)\n",
            label.c_str(), g_custom_dir.c_str(), g_custom_lib.c_str());
    fflush(stderr);

    void *vk_handle = fn_open(
        RTLD_NOW,
        kAdrenotoolsDriverCustom,
        g_tmp_dir.empty() ? nullptr : g_tmp_dir.c_str(),
        g_hook_dir.c_str(),
        g_custom_dir.c_str(),
        g_custom_lib.c_str(),
        nullptr,
        nullptr);

    if (!vk_handle) {
        g_driver_status = "System Fallback (adrenotools open failed)";
        fprintf(stderr, "[vk-drv] adrenotools_open_libvulkan returned NULL -> using System Driver\n");
        LOGE("adrenotools_open_libvulkan failed for %s", full_so.c_str());
        return nullptr;
    }

    auto proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk_handle, "vkGetInstanceProcAddr"));
    std::string gpu_name, verify_err;
    if (!verify_vk_proc(proc, gpu_name, verify_err)) {
        g_driver_status = "System Fallback (" + verify_err + ")";
        fprintf(stderr, "[vk-drv] Custom driver '%s' verification failed (%s) -> using System Driver\n",
                label.c_str(), verify_err.c_str());
        LOGE("Custom driver verification failed: %s", verify_err.c_str());
        return nullptr;
    }

    g_custom_proc = proc;
    g_driver_status = "Custom: " + label + " (Active)";
    if (g_fn_set_turbo && g_want_gpu_turbo)
        g_fn_set_turbo(true);
    fprintf(stderr, "[vk-drv] Custom Vulkan driver ACTIVE: %s -> GPU: %s\n",
            label.c_str(), gpu_name.empty() ? "unknown" : gpu_name.c_str());
    fflush(stderr);
    LOGI("Custom Vulkan driver ACTIVE: %s -> %s", label.c_str(), gpu_name.c_str());
    return reinterpret_cast<void *>(g_custom_proc);
}

void dmc4_set_gpu_turbo(int enable) {
    std::lock_guard<std::mutex> l(g_drv_mu);
    g_want_gpu_turbo = enable ? 1 : 0;
    if (g_fn_set_turbo)
        g_fn_set_turbo(enable != 0);
}

void dmc4_get_vulkan_driver_status(char *out, size_t cap) {
    if (!out || cap == 0) return;
    std::lock_guard<std::mutex> l(g_drv_mu);
    snprintf(out, cap, "%s", g_driver_status.c_str());
}

} // extern "C"
