#include <initializer_list>
#include <string>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <android_linker_ns.h>
#include <android/dlext.h>
#include <android/log.h>
#include "kgsl.h"
#include "hook_impl_params.h"
#include "hook_impl.h"

#define TAG "hook_impl"
#define LOGI(fmt, ...) __android_log_print(ANDROID_LOG_INFO, TAG, fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) __android_log_print(ANDROID_LOG_WARN, TAG, fmt, ##__VA_ARGS__)
#define LOGE(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, TAG, fmt, ##__VA_ARGS__)

const HookImplParams *hook_params; //!< Bunch of info needed to load/patch the driver
int (*gsl_memory_alloc_pure_sym)(uint32_t, uint32_t, void *);
int (*gsl_memory_alloc_pure_64_sym)(uint64_t, uint32_t, void *);
int (*gsl_memory_free_pure_sym)(void *);
int kgsl_fd;

using gsl_memory_alloc_pure_t = decltype(gsl_memory_alloc_pure_sym);
using gsl_memory_alloc_pure_64_t = decltype(gsl_memory_alloc_pure_64_sym);
using gsl_memory_free_pure_t = decltype(gsl_memory_free_pure_sym);

__attribute__((visibility("default"))) void init_hook_param(const void *param) {
    hook_params = reinterpret_cast<const HookImplParams *>(param);

    if (!hook_params) {
        LOGE("init_hook_param: Received NULL hook_params!");
        return;
    }
}

__attribute__((visibility("default"))) void init_gsl(void *alloc, void *alloc64, void *free) {
    gsl_memory_alloc_pure_sym = reinterpret_cast<gsl_memory_alloc_pure_t>(alloc);
    gsl_memory_alloc_pure_64_sym = reinterpret_cast<gsl_memory_alloc_pure_64_t>(alloc64);
    gsl_memory_free_pure_sym = reinterpret_cast<gsl_memory_free_pure_t>(free);
}

static void adreno_trace(const char *fmt, ...) {
    char msg[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    LOGI("%s", msg);
    fprintf(stderr, "[dm] [adrenotools] %s\n", msg);
    fflush(stderr);
    static pthread_mutex_t tr_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&tr_mu);
    const char *prev = getenv("NX_ADRENOTOOLS_TRACE");
    char buf[1024];
    if (prev && *prev) {
        size_t plen = strlen(prev);
        if (plen < sizeof buf - 4)
            snprintf(buf, sizeof buf, "%s | %s", prev, msg);
        else
            snprintf(buf, sizeof buf, "%s", prev);
    } else {
        snprintf(buf, sizeof buf, "%s", msg);
    }
    setenv("NX_ADRENOTOOLS_TRACE", buf, 1);
    pthread_mutex_unlock(&tr_mu);
}

__attribute__((visibility("default"))) void *hook_android_dlopen_ext(const char *filename, int flags, const android_dlextinfo *extinfo) {
    auto fallback{[&]() {
        LOGI("hook_android_dlopen_ext: falling back!");
        return android_dlopen_ext(filename, flags, extinfo);
    }};

    adreno_trace("dlopen_ext: %s (flags=%#x)", filename ? filename : "(null)", flags);

    // Intercept vendor Vulkan HALs (including Mali/MediaTek variants) without catching libvulkan.so itself
    bool is_vk_hal = filename && !strstr(filename, "libvulkan.so") &&
        (strstr(filename, "vulkan.") || strstr(filename, "libvulkan_") || strstr(filename, "libGLES_mali"));
    if (!is_vk_hal)
        return android_dlopen_ext(filename, flags, extinfo);

    if (!extinfo || extinfo->library_namespace == nullptr || !(extinfo->flags & ANDROID_DLEXT_USE_NAMESPACE)) {
        adreno_trace("hook failed: namespace not supplied (%s)", filename);
        setenv("NX_ADRENOTOOLS_ERR", "namespace not supplied", 1);
        return fallback();
    }

    // customDriverDir will be empty if ADRENOTOOLS_DRIVER_CUSTOM isn't set therefore it's fine to have either way
    auto driverNs{android_create_namespace(filename, hook_params->customDriverDir.c_str(),
                                           hook_params->hookLibDir.c_str(), ANDROID_NAMESPACE_TYPE_SHARED,
                                           nullptr, extinfo->library_namespace)};
    if (!driverNs) {
        adreno_trace("hook failed: android_create_namespace returned null (%s)", filename);
        setenv("NX_ADRENOTOOLS_ERR", "android_create_namespace failed", 1);
        return fallback();
    }

    // We depend on libandroid which is unlikely to be in the supplied driver namespace so we have to link it over
    android_link_namespaces(driverNs, nullptr, "libandroid.so");

    // Preload ourself, a new instance will be created since we have different linker ancestory
    // If we don't preload we get a weird issue where despite being in NEEDED of the hook lib the hook's symbols will overwrite ours and cause an infinite loop
    auto hookImpl{linkernsbypass_namespace_dlopen("libhook_impl.so", RTLD_NOW, driverNs)};
    if (!hookImpl) {
        const char *eh = dlerror();
        adreno_trace("preload libhook_impl.so in driverNs failed: %s", eh ? eh : "null");
        setenv("NX_ADRENOTOOLS_ERR", eh ? eh : "libhook_impl preload failed", 1);
        return fallback();
    }

    // Pass parameters to ourself
    auto initHookParam{reinterpret_cast<void (*)(const void *)>(dlsym(hookImpl, "init_hook_param"))};
    if (!initHookParam) {
        adreno_trace("init_hook_param not found in driverNs libhook_impl.so");
        return fallback();
    }

    initHookParam(hook_params);

    if (hook_params->featureFlags & ADRENOTOOLS_DRIVER_FILE_REDIRECT) {
        if (!linkernsbypass_namespace_dlopen("libfile_redirect_hook.so", RTLD_GLOBAL, driverNs)) {
            adreno_trace("hook failed: libfile_redirect_hook.so");
            return fallback();
        }

        LOGI("hook_android_dlopen_ext: applied libfile_redirect_hook");
    }

    // Use our new namespace to load the vulkan driver
    auto newExtinfo{*extinfo};
    newExtinfo.library_namespace = driverNs;

    if (hook_params->featureFlags & ADRENOTOOLS_DRIVER_GPU_MAPPING_IMPORT) {
        if (!linkernsbypass_namespace_dlopen("libgsl_alloc_hook.so", RTLD_GLOBAL, driverNs)) {
            LOGI("hook_android_dlopen_ext: hook failed: failed to apply libgsl_alloc_hook!");
            return fallback();
        }

        auto libgslHandle{android_dlopen_ext("vkbgsl.so", RTLD_NOW, &newExtinfo)};
        if (!libgslHandle) {
            libgslHandle = android_dlopen_ext("notgsl.so", RTLD_NOW, &newExtinfo);
            if (!libgslHandle)
                libgslHandle = android_dlopen_ext("libgsl.so", RTLD_NOW, &newExtinfo);
        }

        if (libgslHandle) {
            gsl_memory_alloc_pure_sym = reinterpret_cast<decltype(gsl_memory_alloc_pure_sym)>(dlsym(libgslHandle, "gsl_memory_alloc_pure"));
            gsl_memory_alloc_pure_64_sym = reinterpret_cast<decltype(gsl_memory_alloc_pure_64_sym)>(dlsym(libgslHandle, "gsl_memory_alloc_pure_64"));
            gsl_memory_free_pure_sym = reinterpret_cast<decltype(gsl_memory_free_pure_sym)>(dlsym(libgslHandle, "gsl_memory_free_pure"));
            if ((gsl_memory_alloc_pure_sym || gsl_memory_alloc_pure_64_sym) && gsl_memory_free_pure_sym) {
                auto initGsl{reinterpret_cast<void (*)(gsl_memory_alloc_pure_t, gsl_memory_alloc_pure_64_t, gsl_memory_free_pure_t)>(dlsym(hookImpl, "init_gsl"))};
                if (!initGsl)
                    return fallback();

                initGsl(gsl_memory_alloc_pure_sym, gsl_memory_alloc_pure_64_sym, gsl_memory_free_pure_sym);
                LOGI("hook_android_dlopen_ext: applied libgsl_alloc_hook");
                hook_params->nextGpuMapping->gpu_addr = ADRENOTOOLS_GPU_MAPPING_SUCCEEDED_MAGIC;
            }
        }

        if (!((gsl_memory_alloc_pure_sym || gsl_memory_alloc_pure_64_sym) && gsl_memory_free_pure_sym))
            LOGI("hook_android_dlopen_ext: hook failed: failed to apply libgsl_alloc_hook!");
    }

    // TODO: If there is already an instance of a Vulkan driver loaded hooks won't be applied, this will only be the case for skiavk generally
    // To fix this we would need to search /proc/self/maps for the file to a loaded instance of the library in order to read it to patch the soname and load it uniquely
    if (hook_params->featureFlags & ADRENOTOOLS_DRIVER_CUSTOM) {
        std::string full = hook_params->customDriverDir + hook_params->customDriverName;
        std::string lastErr;
        int attempt = 1;
        adreno_trace("attempt1 custom: %s", full.c_str());
        void *handle{android_dlopen_ext(hook_params->customDriverName.c_str(), flags, &newExtinfo)};
        if (!handle) {
            const char *e1 = dlerror();
            lastErr = e1 ? e1 : "null";
            adreno_trace("attempt1 failed: %s", lastErr.c_str());
            attempt = 2;
            linkernsbypass_link_namespace_to_default_all_libs(driverNs);
            handle = android_dlopen_ext(hook_params->customDriverName.c_str(), flags, &newExtinfo);
        }
        if (!handle) {
            const char *e2 = dlerror();
            lastErr = e2 ? e2 : "null";
            adreno_trace("attempt2 (+default) failed: %s", lastErr.c_str());
            attempt = 3;
            std::string permitted = hook_params->customDriverDir + ":" + hook_params->hookLibDir +
                                    ":/vendor/lib64:/vendor/lib64/hw:/vendor/lib64/egl:/system/lib64:/odm/lib64";
            auto driverNs2{android_create_namespace_escape(
                "adrenotools-custom-escape",
                hook_params->customDriverDir.c_str(),
                hook_params->hookLibDir.c_str(),
                ANDROID_NAMESPACE_TYPE_SHARED,
                permitted.c_str(),
                nullptr)};
            if (driverNs2) {
                linkernsbypass_link_namespace_to_default_all_libs(driverNs2);
                if (extinfo->library_namespace)
                    android_link_namespaces_all_libs(driverNs2, extinfo->library_namespace);
                auto hi2{linkernsbypass_namespace_dlopen("libhook_impl.so", RTLD_NOW, driverNs2)};
                if (hi2) {
                    auto init2{reinterpret_cast<void (*)(const void *)>(dlsym(hi2, "init_hook_param"))};
                    if (init2) init2(hook_params);
                }
                auto ext2{*extinfo};
                ext2.library_namespace = driverNs2;
                handle = android_dlopen_ext(hook_params->customDriverName.c_str(), flags, &ext2);
                if (!handle) {
                    const char *e3 = dlerror();
                    lastErr = e3 ? e3 : "null";
                    adreno_trace("attempt3 (escape+sphal) failed: %s", lastErr.c_str());
                    attempt = 4;
                    handle = android_dlopen_ext(full.c_str(), flags, &ext2);
                    if (!handle) {
                        const char *e4 = dlerror();
                        lastErr = e4 ? e4 : "null";
                    }
                }
            } else {
                lastErr = "android_create_namespace_escape returned null";
                adreno_trace("attempt3 skipped: %s", lastErr.c_str());
            }
        }
        if (handle) {
            setenv("NX_ADRENOTOOLS_LOADED", full.c_str(), 1);
            unsetenv("NX_ADRENOTOOLS_ERR");
            adreno_trace("loaded custom driver OK (attempt %d): %s", attempt, full.c_str());
            return handle;
        }
        setenv("NX_ADRENOTOOLS_ERR", lastErr.empty() ? "dlopen failed" : lastErr.c_str(), 1);
        adreno_trace("custom load failed (%s) -> fallback to %s", lastErr.empty() ? "null" : lastErr.c_str(), filename);
        return fallback();
    } else {
        LOGI("hook_android_dlopen_ext: loading default driver: %s", filename);
        return android_dlopen_ext(filename, flags, &newExtinfo);
    }
}

__attribute__((visibility("default"))) void *hook_android_load_sphal_library(const char *filename, int flags) {
    adreno_trace("load_sphal: %s (flags=%#x)", filename ? filename : "(null)", flags);

    // https://android.googlesource.com/platform/system/core/+/master/libvndksupport/linker.cpp
    for (const char *name : {"sphal", "vendor", "default"}) {
        if (auto vendorNs{android_get_exported_namespace(name)}) {
            android_dlextinfo dlextinfo{
                .flags = ANDROID_DLEXT_USE_NAMESPACE,
                .library_namespace = vendorNs,
            };

            return hook_android_dlopen_ext(filename, flags, &dlextinfo);
        }
    }

    adreno_trace("load_sphal: no sphal/vendor/default namespace exported");
    return nullptr;
}

struct android_hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    void *methods;
    void *dso;
    uint64_t reserved[25];
};

static void *load_custom_hw_vulkan_module(void) {
    void *h = hook_android_load_sphal_library("hw/vulkan.custom.so", RTLD_NOW);
    if (!h || !getenv("NX_ADRENOTOOLS_LOADED")) return nullptr;
    auto *hmi = reinterpret_cast<android_hw_module_t *>(dlsym(h, "HMI"));
    if (hmi && hmi->tag == 0x48574d54u && hmi->id && !strcmp(hmi->id, "vulkan")) {
        hmi->dso = h;
        adreno_trace("hw_get_module: custom HMI OK");
        return hmi;
    }
    adreno_trace("hw_get_module: custom HMI missing or mismatched");
    return nullptr;
}

static void *real_libhardware(void) {
    static void *hw_lib = nullptr;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        hw_lib = dlopen("/system/lib64/libhardware.so", RTLD_LAZY | RTLD_LOCAL);
        if (!hw_lib) hw_lib = dlopen("libhardware.so", RTLD_LAZY | RTLD_LOCAL);
    }
    return hw_lib;
}

__attribute__((visibility("default"))) int hook_hw_get_module(const char *id, const void **module) {
    adreno_trace("hw_get_module: id=%s", id ? id : "(null)");
    if (id && !strcmp(id, "vulkan") && module && hook_params && (hook_params->featureFlags & ADRENOTOOLS_DRIVER_CUSTOM)) {
        if (void *hmi = load_custom_hw_vulkan_module()) {
            *module = hmi;
            return 0;
        }
    }
    using fn_t = int (*)(const char *, const void **);
    void *hw = real_libhardware();
    auto real_fn = hw ? reinterpret_cast<fn_t>(dlsym(hw, "hw_get_module")) : nullptr;
    return real_fn ? real_fn(id, module) : -2;
}

__attribute__((visibility("default"))) int hook_hw_get_module_by_class(const char *class_id, const char *inst, const void **module) {
    adreno_trace("hw_get_module_by_class: class=%s inst=%s", class_id ? class_id : "(null)", inst ? inst : "(null)");
    if (class_id && !strcmp(class_id, "vulkan") && !inst && module && hook_params && (hook_params->featureFlags & ADRENOTOOLS_DRIVER_CUSTOM)) {
        if (void *hmi = load_custom_hw_vulkan_module()) {
            *module = hmi;
            return 0;
        }
    }
    using fn_t = int (*)(const char *, const char *, const void **);
    void *hw = real_libhardware();
    auto real_fn = hw ? reinterpret_cast<fn_t>(dlsym(hw, "hw_get_module_by_class")) : nullptr;
    return real_fn ? real_fn(class_id, inst, module) : -2;
}

__attribute__((visibility("default"))) FILE *hook_fopen(const char *filename, const char *mode) {
    if (!strncmp("/proc", filename, 5) || !strncmp("/sys", filename, 4)) {
        LOGI("hook_fopen: passthrough: %s", filename);
        return fopen(filename, mode);
    }

    auto replacement{hook_params->fileRedirectDir + filename};
    LOGI("hook_fopen: %s -> %s", filename, replacement.c_str());

    return fopen(replacement.c_str(), mode);
}

static constexpr uintptr_t GslMemDescImportedPrivMagic{0xdeadb33f};
struct GslMemDesc {
    void *hostptr;
    uint64_t gpuaddr;
    uint64_t size;
    uint64_t flags;
    uintptr_t priv;
};

__attribute__((visibility("default"))) int hook_gsl_memory_alloc_pure_64(uint64_t size, uint32_t flags, void *memDesc) {
    auto gslMemDesc{reinterpret_cast<GslMemDesc *>(memDesc)};
    if (hook_params->nextGpuMapping && hook_params->nextGpuMapping->size == size && (hook_params->nextGpuMapping->flags & flags) == hook_params->nextGpuMapping->flags) {
        auto &nextMapping{*hook_params->nextGpuMapping};

        gslMemDesc->hostptr = nextMapping.host_ptr;
        gslMemDesc->gpuaddr = nextMapping.gpu_addr;
        gslMemDesc->size = nextMapping.size;
        gslMemDesc->flags = nextMapping.flags;
        gslMemDesc->priv = GslMemDescImportedPrivMagic;
        hook_params->nextGpuMapping->size = 0;
        hook_params->nextGpuMapping->gpu_addr = ADRENOTOOLS_GPU_MAPPING_SUCCEEDED_MAGIC;
        return 0;
    } else {
        if (gsl_memory_alloc_pure_64_sym)
            return gsl_memory_alloc_pure_64_sym(size, flags, gslMemDesc);
        else
            return gsl_memory_alloc_pure_sym((uint32_t)size, flags, gslMemDesc);
    }
}

__attribute__((visibility("default"))) int hook_gsl_memory_free_pure(void *memDesc) {
    auto gslMemDesc{reinterpret_cast<GslMemDesc *>(memDesc)};

    if (gslMemDesc->priv == GslMemDescImportedPrivMagic) {
        if (!kgsl_fd)
            kgsl_fd = open("/dev/kgsl-3d0", O_RDWR);

        kgsl_gpumem_get_info info{
            .gpuaddr = gslMemDesc->gpuaddr
        };

        if (ioctl(kgsl_fd, IOCTL_KGSL_GPUMEM_GET_INFO, &info) < 0) {
            LOGI("IOCTL_KGSL_GPUMEM_GET_INFO failed");
            return 0;
        }

        kgsl_gpuobj_free args{
            .id = info.id,
        };

        if (ioctl(kgsl_fd, IOCTL_KGSL_GPUOBJ_FREE, &args) < 0)
            LOGI("IOCTL_KGSL_GPUOBJ_FREE failed");

        return 0;
    } else {
        return gsl_memory_free_pure_sym(memDesc);
    }
}
