// The readiness check's Vulkan facts (vk_android.h nxhost_vk_readiness): what the device and the driver the game would run on report, for the launcher to compare with
// the host's own needs and the game profile's req rows (android/app Readiness.java; android/README.md "Readiness check"). Its own instance, made and destroyed here, on the
// same driver the replay loads (DM_VK_DRIVER through vka_driver_open, else the system's libvulkan.so) and the same physical device (the first, as vka_dev.c takes).
// PEANUTS: a temporary device checks guest-buffer mapping and is destroyed before the replay's own vka_init. Nothing here decides: the facts are "key=value" lines
// whose keys the profiles' readiness.tsv rows name (dm/games/README.md "Readiness rows"), and a key the driver does not report is simply absent (it reads as missing)
#if defined(__ANDROID__)
#include "vka.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <android/hardware_buffer.h>
#include <linux/dma-buf.h>
#include "vka_fd_alias.h"
#include "../../peanuts/peanuts_memory_probe.h"   // PEANUTS: probe actual guest-buffer remaps (#47)

typedef struct { char *p; int n, at; } outbuf;
static void put(outbuf *o, const char *fmt, ...) {
    if (o->at >= o->n - 1) return;
    va_list ap; va_start(ap, fmt);
    int w = vsnprintf(o->p + o->at, (size_t)(o->n - o->at), fmt, ap);
    va_end(ap);
    if (w > 0) o->at = o->at + w < o->n - 1 ? o->at + w : o->n - 1;
}
static void put_str(outbuf *o, const char *key, const char *s) {   // a driver string on one line: no newline or '=' trouble for the parser (it splits at the first '=')
    char c[512]; size_t i = 0;
    for (; s && s[i] && i + 1 < sizeof c; i++) c[i] = s[i] == '\n' || s[i] == '\r' ? ' ' : s[i];
    c[i] = 0; put(o, "%s=%s\n", key, c);
}
static void put_ver(outbuf *o, const char *key, uint32_t v) { put(o, "%s=%u.%u.%u\n", key, VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v)); }

// The extensions a requirement or the report may name; each one present is "ext.<name>=1"
static const char *const k_exts[] = {
    VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
    VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, VK_KHR_ROBUSTNESS_2_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME,
    VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
    VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_MESH_SHADER_EXTENSION_NAME, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
    VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, "VK_QCOM_queue_perf_hint",
};

// Extra formats whose optimalTilingFeatures help verify BCn, depth/stencil, and uncompressed fallbacks
static const struct { const char *name; VkFormat f; } k_extra_fmt[] = {
    {"bc1_rgb", VK_FORMAT_BC1_RGB_UNORM_BLOCK}, {"bc1_rgba", VK_FORMAT_BC1_RGBA_UNORM_BLOCK}, {"bc2", VK_FORMAT_BC2_UNORM_BLOCK},
    {"bc3", VK_FORMAT_BC3_UNORM_BLOCK}, {"bc4", VK_FORMAT_BC4_UNORM_BLOCK}, {"bc5", VK_FORMAT_BC5_UNORM_BLOCK},
    {"bc6h", VK_FORMAT_BC6H_UFLOAT_BLOCK}, {"bc7", VK_FORMAT_BC7_UNORM_BLOCK}, {"d24s8", VK_FORMAT_D24_UNORM_S8_UINT},
    {"d32s8", VK_FORMAT_D32_SFLOAT_S8_UINT}, {"r8_unorm", VK_FORMAT_R8_UNORM}, {"r8g8_unorm", VK_FORMAT_R8G8_UNORM},
    {"rgba8_srgb", VK_FORMAT_R8G8B8A8_SRGB}, {"rgba16f", VK_FORMAT_R16G16B16A16_SFLOAT},
};

static uint32_t pick_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, const VkMemoryPropertyFlags *want, size_t nwant, VkMemoryPropertyFlags *out_flags) {
    for (size_t w = 0; w < nwant; w++)
        for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
            if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want[w]) == want[w]) {
                if (out_flags) *out_flags = mp->memoryTypes[i].propertyFlags;
                return i;
            }
    if (out_flags) *out_flags = 0;
    return UINT32_MAX;
}

static void dmabuf_sync(int fd, __u64 flags) {
    struct dma_buf_sync s = {.flags = flags};
    (void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

static __thread sigjmp_buf g_pjb;
static __thread volatile sig_atomic_t g_parmed, g_psig;
static struct sigaction g_old_segv, g_old_bus;
static int g_psig_installed;

static void probe_sig_handler(int sig, siginfo_t *si, void *uc) {
    if (g_parmed) {
        g_parmed = 0;
        g_psig = sig;
        siglongjmp(g_pjb, sig);
    }
    const struct sigaction *old = (sig == SIGBUS) ? &g_old_bus : &g_old_segv;
    if ((old->sa_flags & SA_SIGINFO) && old->sa_sigaction) {
        old->sa_sigaction(sig, si, uc);
        return;
    }
    if (!(old->sa_flags & SA_SIGINFO) && old->sa_handler && old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
        return;
    }
    struct sigaction dfl = {0};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    raise(sig);
}

static void probe_sig_install(void) {
    if (g_psig_installed) return;
    struct sigaction sa = {0};
    sa.sa_sigaction = probe_sig_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &g_old_segv) == 0 && sigaction(SIGBUS, &sa, &g_old_bus) == 0)
        g_psig_installed = 1;
}

static void probe_sig_restore(void) {
    if (!g_psig_installed) return;
    sigaction(SIGSEGV, &g_old_segv, NULL);
    sigaction(SIGBUS, &g_old_bus, NULL);
    g_psig_installed = 0;
}

static int safe_zero_u32(volatile uint32_t *p, size_t nw) {
    int s = sigsetjmp(g_pjb, 1);
    if (s) { g_parmed = 0; return -s; }
    g_parmed = 1;
    for (size_t i = 0; i < nw; i++) p[i] = 0;
    g_parmed = 0;
    return 0;
}

static int safe_write_xor(volatile uint32_t *p, size_t nw, uint32_t key) {
    int s = sigsetjmp(g_pjb, 1);
    if (s) { g_parmed = 0; return -s; }
    g_parmed = 1;
    for (size_t i = 0; i < nw; i++) p[i] = (uint32_t)i ^ key;
    g_parmed = 0;
    return 0;
}

static int safe_verify_eq(volatile uint32_t *p, size_t nw, uint32_t val) {
    int s = sigsetjmp(g_pjb, 1);
    if (s) { g_parmed = 0; return -s; }
    g_parmed = 1;
    int cnt = 0;
    for (size_t i = 0; i < nw; i++) cnt += (p[i] == val);
    g_parmed = 0;
    return cnt;
}

static int safe_rw_xor(volatile uint32_t *p, size_t nw, uint32_t key) {
    int s = sigsetjmp(g_pjb, 1);
    if (s) { g_parmed = 0; return -s; }
    g_parmed = 1;
    for (size_t i = 0; i < nw; i++) p[i] = (uint32_t)i ^ key;
    int ok = 1;
    for (size_t i = 0; i < nw; i++) if (p[i] != ((uint32_t)i ^ key)) { ok = 0; break; }
    g_parmed = 0;
    return ok;
}

// Tests bidirectional GPU<->CPU visibility through an aliased mapping over test_buf; returns 1 when raw (unsynced) CPU reads/writes are coherent with the GPU
static int probe_gpu_coherence(PFN_vkGetDeviceProcAddr gdpa, const VkPhysicalDeviceMemoryProperties *mp, VkDevice dev, uint32_t qf,
                               VkBuffer test_buf, volatile uint32_t *alias_ptr, size_t n, int dmabuf_fd, char *why, size_t whyn) {
    if (!gdpa || !test_buf || !alias_ptr || (n & 3)) { snprintf(why, whyn, "invalid coherence probe arguments"); return 0; }
#define PD(fn) PFN_##fn p_##fn = (PFN_##fn)gdpa(dev, #fn);
    PD(vkGetDeviceQueue) PD(vkCreateCommandPool) PD(vkDestroyCommandPool) PD(vkAllocateCommandBuffers) PD(vkResetCommandBuffer)
    PD(vkBeginCommandBuffer) PD(vkEndCommandBuffer) PD(vkCreateFence) PD(vkDestroyFence) PD(vkWaitForFences) PD(vkResetFences)
    PD(vkCreateBuffer) PD(vkDestroyBuffer) PD(vkGetBufferMemoryRequirements) PD(vkAllocateMemory) PD(vkFreeMemory)
    PD(vkBindBufferMemory) PD(vkMapMemory) PD(vkUnmapMemory) PD(vkCmdFillBuffer) PD(vkCmdCopyBuffer) PD(vkCmdPipelineBarrier) PD(vkQueueSubmit)
#undef PD
    if (!p_vkGetDeviceQueue || !p_vkCreateCommandPool || !p_vkDestroyCommandPool || !p_vkAllocateCommandBuffers || !p_vkResetCommandBuffer ||
        !p_vkBeginCommandBuffer || !p_vkEndCommandBuffer || !p_vkCreateFence || !p_vkDestroyFence || !p_vkWaitForFences || !p_vkResetFences ||
        !p_vkCreateBuffer || !p_vkDestroyBuffer || !p_vkGetBufferMemoryRequirements || !p_vkAllocateMemory || !p_vkFreeMemory ||
        !p_vkBindBufferMemory || !p_vkMapMemory || !p_vkUnmapMemory || !p_vkCmdFillBuffer || !p_vkCmdCopyBuffer || !p_vkCmdPipelineBarrier || !p_vkQueueSubmit) {
        snprintf(why, whyn, "missing command/queue entry points");
        return 0;
    }
    VkQueue q = VK_NULL_HANDLE; p_vkGetDeviceQueue(dev, qf, 0, &q);
    if (!q) { snprintf(why, whyn, "vkGetDeviceQueue returned NULL (qf %u)", qf); return 0; }
    VkBuffer sb = VK_NULL_HANDLE; VkDeviceMemory sm = VK_NULL_HANDLE; void *spv = NULL; volatile uint32_t *sp = NULL;
    VkCommandPool cp = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fe = VK_NULL_HANDLE;
    VkResult r = VK_SUCCESS; const char *phase = "init";
    const size_t nw = n / 4;
    int gpu_raw = -1, cpu_raw = -1, gpu_sync = -1, cpu_sync = -1, fault_sig = 0;

    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    phase = "create staging"; if ((r = p_vkCreateBuffer(dev, &bi, NULL, &sb))) goto done;
    VkMemoryRequirements mr = {0}; p_vkGetBufferMemoryRequirements(dev, sb, &mr);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags want[2] = {hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, hv};
    uint32_t st = pick_mem_type(mp, mr.memoryTypeBits, want, 2, NULL);
    phase = "staging memType"; if (st == UINT32_MAX) { r = VK_ERROR_FEATURE_NOT_PRESENT; goto done; }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = st};
    phase = "alloc staging"; if ((r = p_vkAllocateMemory(dev, &ai, NULL, &sm))) goto done;
    phase = "bind staging"; if ((r = p_vkBindBufferMemory(dev, sb, sm, 0))) goto done;
    phase = "map staging";
    if ((r = p_vkMapMemory(dev, sm, 0, VK_WHOLE_SIZE, 0, &spv))) goto done;
    if (!spv) { r = VK_ERROR_MEMORY_MAP_FAILED; goto done; }
    sp = (volatile uint32_t *)spv;
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qf};
    phase = "create pool"; if ((r = p_vkCreateCommandPool(dev, &pi, NULL, &cp))) goto done;
    VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    phase = "alloc cb"; if ((r = p_vkAllocateCommandBuffers(dev, &ca, &cb))) goto done;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    phase = "create fence"; if ((r = p_vkCreateFence(dev, &fi, NULL, &fe))) goto done;

    // Raw pass 0 (GPU fill -> CPU alias read) and raw pass 1 (CPU alias write -> GPU copy)
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0) {
            phase = "raw0 zero"; int z = safe_zero_u32(alias_ptr, nw);
            if (z < 0) { fault_sig = -z; goto done; }
        } else {
            phase = "raw1 write"; int w = safe_write_xor(alias_ptr, nw, 0x3c3c5a5au);
            if (w < 0) { fault_sig = -w; goto done; }
            for (size_t i = 0; i < nw; i++) sp[i] = 0;
        }
        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        p_vkResetCommandBuffer(cb, 0);
        phase = "begin cb"; if ((r = p_vkBeginCommandBuffer(cb, &cbi))) goto done;
        if (pass == 0) p_vkCmdFillBuffer(cb, test_buf, 0, n, 0xa5a5a5a5u);
        else { VkBufferCopy c = {0, 0, n}; p_vkCmdCopyBuffer(cb, test_buf, sb, 1, &c); }
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
        p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        phase = "end cb"; if ((r = p_vkEndCommandBuffer(cb))) goto done;
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        p_vkResetFences(dev, 1, &fe);
        phase = "submit"; if ((r = p_vkQueueSubmit(q, 1, &si, fe))) goto done;
        phase = "wait fence"; if ((r = p_vkWaitForFences(dev, 1, &fe, VK_TRUE, 2000000000ull))) goto done;
        if (pass == 0) {
            phase = "raw0 read"; int cnt = safe_verify_eq(alias_ptr, nw, 0xa5a5a5a5u);
            if (cnt < 0) { fault_sig = -cnt; goto done; }
            gpu_raw = cnt;
        } else {
            int cnt = 0;
            for (size_t i = 0; i < nw; i++) cnt += (sp[i] == ((uint32_t)i ^ 0x3c3c5a5au));
            cpu_raw = cnt;
        }
    }

    // If raw failed and we have a dma-buf fd, check whether explicit DMA_BUF_IOCTL_SYNC restores coherence
    if (dmabuf_fd >= 0 && (gpu_raw != (int)nw || cpu_raw != (int)nw)) {
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 0) {
                dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
                phase = "sync0 zero"; int z = safe_zero_u32(alias_ptr, nw);
                dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
                if (z < 0) { fault_sig = -z; goto done; }
            } else {
                dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
                phase = "sync1 write"; int w = safe_write_xor(alias_ptr, nw, 0x5a5a3c3cu);
                dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
                if (w < 0) { fault_sig = -w; goto done; }
                for (size_t i = 0; i < nw; i++) sp[i] = 0;
            }
            VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            p_vkResetCommandBuffer(cb, 0);
            if ((r = p_vkBeginCommandBuffer(cb, &cbi))) goto done;
            if (pass == 0) p_vkCmdFillBuffer(cb, test_buf, 0, n, 0xa5a5a5a5u);
            else { VkBufferCopy c = {0, 0, n}; p_vkCmdCopyBuffer(cb, test_buf, sb, 1, &c); }
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
            p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            if ((r = p_vkEndCommandBuffer(cb))) goto done;
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            p_vkResetFences(dev, 1, &fe);
            if ((r = p_vkQueueSubmit(q, 1, &si, fe)) || (r = p_vkWaitForFences(dev, 1, &fe, VK_TRUE, 2000000000ull))) goto done;
            if (pass == 0) {
                dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
                phase = "sync0 read"; int cnt = safe_verify_eq(alias_ptr, nw, 0xa5a5a5a5u);
                dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
                if (cnt < 0) { fault_sig = -cnt; goto done; }
                gpu_sync = cnt;
            } else {
                int cnt = 0;
                for (size_t i = 0; i < nw; i++) cnt += (sp[i] == ((uint32_t)i ^ 0x5a5a3c3cu));
                cpu_sync = cnt;
            }
        }
    }

done:
    if (fe) p_vkDestroyFence(dev, fe, NULL);
    if (cp) p_vkDestroyCommandPool(dev, cp, NULL);
    if (spv) p_vkUnmapMemory(dev, sm);
    if (sb) p_vkDestroyBuffer(dev, sb, NULL);
    if (sm) p_vkFreeMemory(dev, sm, NULL);
    if (fault_sig) { snprintf(why, whyn, "faulted (sig %d) at %s", fault_sig, phase); return 0; }
    if (r) { snprintf(why, whyn, "failed at %s (%d)", phase, r); return 0; }
    int ok = gpu_raw == (int)nw && cpu_raw == (int)nw;
    if (ok) snprintf(why, whyn, "coherent raw (gpu=%d/%zu cpu=%d/%zu)", gpu_raw, nw, cpu_raw, nw);
    else if (dmabuf_fd >= 0) snprintf(why, whyn, "raw gpu=%d/%zu cpu=%d/%zu; sync gpu=%d/%zu cpu=%d/%zu", gpu_raw, nw, cpu_raw, nw, gpu_sync, nw, cpu_sync, nw);
    else snprintf(why, whyn, "not coherent (gpu=%d/%zu cpu=%d/%zu)", gpu_raw, nw, cpu_raw, nw);
    return ok;
}

// Formats whose sparse residency decides how large sparse texture arrays are made (vka_tex.c: a format without it gets a dense image, capped by DM_VK_SPARSE_DENSE_MB)
static const struct { const char *name; VkFormat f; } k_sparse_fmt[] = {
    {"rgba8", VK_FORMAT_R8G8B8A8_UNORM}, {"rgba16f", VK_FORMAT_R16G16B16A16_SFLOAT}, {"bc1", VK_FORMAT_BC1_RGBA_UNORM_BLOCK}, {"bc6h", VK_FORMAT_BC6H_UFLOAT_BLOCK},
    {"bc7", VK_FORMAT_BC7_UNORM_BLOCK}, {"astc4x4", VK_FORMAT_ASTC_4x4_UNORM_BLOCK}, {"astc8x8", VK_FORMAT_ASTC_8x8_UNORM_BLOCK},
};

// PEANUTS: a temporary device probes guest-buffer remaps, including advertised support (#47), and the exported-alias fallback.
// Unadvertised placed maps remain supported (vka_dev.c vka_placed_probe: Qualcomm 512.863).
static int placed_memory_probe(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, uint32_t qf, int map2_ext, int fd_ext, int advertised, outbuf *o, int *fd_alias) {
    const char *e = getenv("DM_VK_PLACED_PROBE"); int try_placed = !e || strcmp(e, "0");
#define I(f) PFN_##f f = (PFN_##f)gipa(inst, #f);
    I(vkCreateDevice) I(vkGetDeviceProcAddr) I(vkGetPhysicalDeviceMemoryProperties)
    I(vkGetPhysicalDeviceFeatures2)
#undef I
    if (!vkCreateDevice || !vkGetDeviceProcAddr || !vkGetPhysicalDeviceMemoryProperties) { put(o, "memory.placedUsable=0\nmemory.placedProbe=missing device entry points\n"); return 0; }   // PEANUTS
    float prio = 1; VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &prio};
    const char *exts[3]; uint32_t next = 0;   // PEANUTS: enable placed maps when advertised
    if (map2_ext) exts[next++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
    if (fd_ext) exts[next++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
    if (advertised) exts[next++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;   // PEANUTS
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};   // PEANUTS
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    bda.pNext = advertised ? &placed : NULL;   // PEANUTS: query and enable advertised placed-map features
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &bda};
    if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(pd, &features);
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &bda, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                             .enabledExtensionCount = next, .ppEnabledExtensionNames = exts};
    VkDevice dev; if (vkCreateDevice(pd, &dci, NULL, &dev)) { put(o, "memory.placedUsable=0\nmemory.placedProbe=device creation failed\n"); return 0; }   // PEANUTS: do not pass an untested advertised feature
#define D(f) PFN_##f f = (PFN_##f)vkGetDeviceProcAddr(dev, #f);
    D(vkDestroyDevice)   // PEANUTS: the shared probe loads allocation functions below
#undef D
    PFN_vkMapMemory2KHR map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(dev, "vkMapMemory2KHR");
    if (!map2) map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(dev, "vkMapMemory2");
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(dev, "vkUnmapMemory2KHR");
    if (!unmap2) unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(dev, "vkUnmapMemory2");
    int ok = 0;
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type;   // PEANUTS: selected with the guest-memory preferences below
    put(o, "placed.probe.map2Available=%d\n", map2 && unmap2 ? 1 : 0);
    // PEANUTS begin: use the same guest buffer usage, memory type and remap/readback as launch.
    vka_fns probe = {.vkMapMemory2KHR = map2, .vkUnmapMemory2KHR = unmap2};
#define PROBE_LOAD(fn) probe.fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn);
    PROBE_LOAD(vkCreateBuffer) PROBE_LOAD(vkDestroyBuffer) PROBE_LOAD(vkGetBufferMemoryRequirements) PROBE_LOAD(vkBindBufferMemory)
    PROBE_LOAD(vkAllocateMemory) PROBE_LOAD(vkFreeMemory) PROBE_LOAD(vkMapMemory) PROBE_LOAD(vkUnmapMemory)
#undef PROBE_LOAD
    // Match vka_dev.c's cached/device-local preference instead of taking the first host-visible type.
    const VkMemoryPropertyFlags want[] = {hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, hv};
    type = ~0u;
    for (size_t w = 0; w < sizeof want / sizeof *want && type == ~0u; w++)
        for (uint32_t i = 0; i < mp.memoryTypeCount && type == ~0u; i++) if ((mp.memoryTypes[i].propertyFlags & want[w]) == want[w]) type = i;
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT pp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
    PFN_vkGetPhysicalDeviceProperties2 props = (PFN_vkGetPhysicalDeviceProperties2)gipa(inst, "vkGetPhysicalDeviceProperties2");
    if (advertised && props) { VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pp}; props(pd, &p); }
    char why[160] = "placed probe disabled";
    if ((advertised || try_placed) && (!advertised || placed.memoryMapPlaced))
        ok = peanuts_placed_probe(&probe, dev, type, bda.bufferDeviceAddress, pp.minPlacedMemoryMapAlignment, why, sizeof why);
    put(o, "memory.placedUsable=%d\nmemory.placedProbe=%s\n", ok, why);
    // PEANUTS end
    if (!ok && fd_ext && vka_fd_enabled()) {
        PFN_vkGetPhysicalDeviceExternalBufferProperties gep = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(inst, "vkGetPhysicalDeviceExternalBufferProperties");
        if (!gep) gep = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(inst, "vkGetPhysicalDeviceExternalBufferPropertiesKHR");
        vka_fns f = {.vkGetPhysicalDeviceExternalBufferProperties = gep};
#define FD_LOAD(fn) f.fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn);
        FD_LOAD(vkCreateBuffer) FD_LOAD(vkDestroyBuffer) FD_LOAD(vkGetBufferMemoryRequirements) FD_LOAD(vkBindBufferMemory)
        FD_LOAD(vkAllocateMemory) FD_LOAD(vkFreeMemory) FD_LOAD(vkMapMemory) FD_LOAD(vkUnmapMemory) FD_LOAD(vkGetMemoryFdKHR)
#undef FD_LOAD
        char fd_why[160]; *fd_alias = vka_fd_probe(&f, pd, dev, &mp, bda.bufferDeviceAddress, fd_why, sizeof fd_why);
        put(o, "memory.fdAlias=%d\nmemory.fdAliasProbe=%s\n", *fd_alias, fd_why);
        if (*fd_alias) {
            const size_t gn = 65536;
            vka_fd_memory ex;
            int gpu_ok = 0;
            char gpu_why[160] = "not run";
            VkResult gr = vka_fd_create(&f, pd, dev, &mp, gn, bda.bufferDeviceAddress, &ex);
            if (gr) {
                snprintf(gpu_why, sizeof gpu_why, "export allocation failed (%d)", gr);
            } else {
                void *at = mmap(NULL, gn, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (at == MAP_FAILED) {
                    snprintf(gpu_why, sizeof gpu_why, "reservation mmap failed (errno %d)", errno);
                } else {
                    void *al = mmap(at, gn, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ex.fd, 0);
                    if (al == MAP_FAILED) snprintf(gpu_why, sizeof gpu_why, "alias mmap failed (errno %d)", errno);
                    else gpu_ok = probe_gpu_coherence(vkGetDeviceProcAddr, &mp, dev, qf, ex.buf, (volatile uint32_t *)al, gn, -1, gpu_why, sizeof gpu_why);
                    munmap(at, gn);
                }
                vka_fd_destroy(&f, dev, &ex);
            }
            put(o, "memory.fdAliasGpuCoherent=%d\nmemory.fdAliasGpuProbe=%s\n", gpu_ok, gpu_why);
        }
    }
    if (vkDestroyDevice) vkDestroyDevice(dev, NULL);
    return ok;
}

static void dmabuf_alias_probe(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, uint32_t qf, int fd_ext, int dmabuf_ext, outbuf *o) {
    if (!fd_ext || !dmabuf_ext) {
        put(o, "memory.dmaBufAlias=0\nmemory.dmaBufGpuCoherent=0\nmemory.dmaBufProbe=missing VK_KHR_external_memory_fd or VK_EXT_external_memory_dma_buf\n");
        return;
    }
#define I(f) PFN_##f f = (PFN_##f)gipa(inst, #f);
    I(vkCreateDevice) I(vkGetDeviceProcAddr) I(vkGetPhysicalDeviceMemoryProperties) I(vkGetPhysicalDeviceFeatures2)
#undef I
    PFN_vkGetPhysicalDeviceExternalBufferProperties gep = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(inst, "vkGetPhysicalDeviceExternalBufferProperties");
    if (!gep) gep = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(inst, "vkGetPhysicalDeviceExternalBufferPropertiesKHR");
    if (!vkCreateDevice || !vkGetDeviceProcAddr || !vkGetPhysicalDeviceMemoryProperties || !gep) {
        put(o, "memory.dmaBufAlias=0\nmemory.dmaBufGpuCoherent=0\nmemory.dmaBufProbe=missing entry points\n");
        return;
    }
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &bda};
    if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(pd, &features);

    VkBufferUsageFlags usage = vka_guest_usage(bda.bufferDeviceAddress);
    VkPhysicalDeviceExternalBufferInfo qi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .usage = usage, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkExternalBufferProperties ep = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    gep(pd, &qi, &ep);
    if (!(ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
        put(o, "memory.dmaBufAlias=0\nmemory.dmaBufGpuCoherent=0\nmemory.dmaBufProbe=not exportable (features=%#x compat=%#x)\n",
            (unsigned)ep.externalMemoryProperties.externalMemoryFeatures, (unsigned)ep.externalMemoryProperties.compatibleHandleTypes);
        return;
    }

    float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &prio};
    const char *exts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = bda.bufferDeviceAddress ? &bda : NULL, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts};
    VkDevice dev = VK_NULL_HANDLE; VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
    if (r || !dev) {
        put(o, "memory.dmaBufAlias=0\nmemory.dmaBufGpuCoherent=0\nmemory.dmaBufProbe=vkCreateDevice failed (%d)\n", r);
        return;
    }
    PFN_vkDestroyDevice p_vkDestroyDevice = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(dev, "vkDestroyDevice");
#define D(fn) PFN_##fn p_##fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn);
    D(vkCreateBuffer) D(vkDestroyBuffer) D(vkGetBufferMemoryRequirements) D(vkBindBufferMemory)
    D(vkAllocateMemory) D(vkFreeMemory) D(vkMapMemory) D(vkUnmapMemory) D(vkGetMemoryFdKHR)
#undef D
    const size_t n = 65536;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void *mapped = NULL; int fd = -1;
    void *at = MAP_FAILED; void *al = MAP_FAILED;
    int cpu_ok = 0, gpu_ok = 0; const char *phase = "entry points";
    VkMemoryPropertyFlags mt_flags = 0; uint32_t mt_idx = UINT32_MAX;
    char gpu_why[160] = "not run", probe_why[256] = "";
    if (!p_vkCreateBuffer || !p_vkDestroyBuffer || !p_vkGetBufferMemoryRequirements || !p_vkBindBufferMemory ||
        !p_vkAllocateMemory || !p_vkFreeMemory || !p_vkMapMemory || !p_vkUnmapMemory || !p_vkGetMemoryFdKHR) {
        r = VK_ERROR_EXTENSION_NOT_PRESENT; goto out;
    }
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkExternalMemoryBufferCreateInfo eci = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eci, .size = n, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    phase = "create buffer"; if ((r = p_vkCreateBuffer(dev, &bi, NULL, &buf))) goto out;
    VkMemoryRequirements mr = {0}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags want[] = {hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv};
    mt_idx = pick_mem_type(&mp, mr.memoryTypeBits, want, sizeof want / sizeof *want, &mt_flags);
    phase = "memType"; if (mt_idx == UINT32_MAX) { r = VK_ERROR_FEATURE_NOT_PRESENT; goto out; }
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = bda.bufferDeviceAddress ? &af : NULL, .buffer = buf};
    VkExportMemoryAllocateInfo ex = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ex, .allocationSize = mr.size, .memoryTypeIndex = mt_idx};
    phase = "alloc"; if ((r = p_vkAllocateMemory(dev, &ai, NULL, &mem))) goto out;
    phase = "bind"; if ((r = p_vkBindBufferMemory(dev, buf, mem, 0))) goto out;
    phase = "vkMapMemory"; if ((r = p_vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &mapped))) goto out;
    if (!mapped) { r = VK_ERROR_MEMORY_MAP_FAILED; goto out; }
    VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    phase = "vkGetMemoryFdKHR"; if ((r = p_vkGetMemoryFdKHR(dev, &gi, &fd)) || fd < 0) goto out;
    at = mmap(NULL, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    phase = "reserve va"; if (at == MAP_FAILED) { snprintf(probe_why, sizeof probe_why, "reserve mmap failed (errno %d)", errno); goto out; }
    al = mmap(at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    phase = "fixed mmap"; if (al == MAP_FAILED) { snprintf(probe_why, sizeof probe_why, "dma-buf fixed mmap failed (errno %d)", errno); goto out; }
    volatile uint32_t *orig = mapped, *alias = al;
    cpu_ok = 1;
    for (size_t i = 0; i < n / 4; i++) orig[i] = (uint32_t)i ^ 0x5eed1234u;
    for (size_t i = 0; i < n / 4; i++) if (alias[i] != ((uint32_t)i ^ 0x5eed1234u)) { cpu_ok = 0; break; }
    for (size_t i = 0; i < n / 4; i++) alias[i] = (uint32_t)i ^ 0xc0ffee00u;
    int mp_ok = mprotect((char *)al + 4096, 4096, PROT_READ) == 0 && mprotect((char *)al + 4096, 4096, PROT_READ | PROT_WRITE) == 0;
    if (!mp_ok) cpu_ok = 0;
    if (cpu_ok) for (size_t i = 0; i < n / 4; i++) if (orig[i] != ((uint32_t)i ^ 0xc0ffee00u) || alias[i] != orig[i]) { cpu_ok = 0; break; }
    if (cpu_ok) gpu_ok = probe_gpu_coherence(vkGetDeviceProcAddr, &mp, dev, qf, buf, alias, n, fd, gpu_why, sizeof gpu_why);
    snprintf(probe_why, sizeof probe_why, "cpuAlias=%d mprotect=%d mt=%u(flags=%#x) gpu: %s", cpu_ok, mp_ok, mt_idx, (unsigned)mt_flags, gpu_why);

out:
    if (at != MAP_FAILED) munmap(at, n);
    if (fd >= 0) close(fd);
    if (mapped && p_vkUnmapMemory) p_vkUnmapMemory(dev, mem);
    if (buf && p_vkDestroyBuffer) p_vkDestroyBuffer(dev, buf, NULL);
    if (mem && p_vkFreeMemory) p_vkFreeMemory(dev, mem, NULL);
    if (p_vkDestroyDevice) p_vkDestroyDevice(dev, NULL);
    if (!probe_why[0]) snprintf(probe_why, sizeof probe_why, "failed at %s (%d)", phase, r);
    put(o, "memory.dmaBufAlias=%d\nmemory.dmaBufGpuCoherent=%d\nmemory.dmaBufProbe=%s\n", cpu_ok, gpu_ok, probe_why);
}

static void vma_info_for(void *addr, uintptr_t *out_lo, uintptr_t *out_hi, char *out, size_t n) {
    if (out_lo) *out_lo = 0;
    if (out_hi) *out_hi = 0;
    if (!out || !n) return;
    out[0] = 0;
    if (!addr) { snprintf(out, n, "null"); return; }
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) { snprintf(out, n, "maps-unreadable"); return; }
    uintptr_t p = (uintptr_t)addr;
    char ln[512];
    while (fgets(ln, sizeof ln, f)) {
        unsigned long a = 0, b = 0;
        if (sscanf(ln, "%lx-%lx", &a, &b) == 2 && p >= a && p < b) {
            if (out_lo) *out_lo = (uintptr_t)a;
            if (out_hi) *out_hi = (uintptr_t)b;
            size_t j = 0, lim = n - 1 < 120 ? n - 1 : 120;
            for (size_t i = 0; ln[i] && ln[i] != '\n' && ln[i] != '\r' && j < lim; i++)
                out[j++] = (ln[i] == '=') ? ':' : ln[i];
            out[j] = 0;
            break;
        }
    }
    fclose(f);
    if (!out[0]) snprintf(out, n, "not-found(%p)", addr);
}

static void mremap_vkmap_probe(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, uint32_t qf, outbuf *o) {
#define I(f) PFN_##f f = (PFN_##f)gipa(inst, #f);
    I(vkCreateDevice) I(vkGetDeviceProcAddr) I(vkGetPhysicalDeviceMemoryProperties) I(vkGetPhysicalDeviceFeatures2)
#undef I
    PFN_vkGetPhysicalDeviceExternalBufferProperties gep = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(inst, "vkGetPhysicalDeviceExternalBufferProperties");
    if (!gep) gep = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(inst, "vkGetPhysicalDeviceExternalBufferPropertiesKHR");
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &bda};
    if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(pd, &features);
    VkBufferUsageFlags usage = vka_guest_usage(bda.bufferDeviceAddress);
    if (gep) {
        VkExternalBufferProperties ep = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        VkPhysicalDeviceExternalBufferInfo qi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .usage = usage, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
        gep(pd, &qi, &ep);
        put(o, "memory.opaqueFdProps=features=%#x compat=%#x\n", (unsigned)ep.externalMemoryProperties.externalMemoryFeatures, (unsigned)ep.externalMemoryProperties.compatibleHandleTypes);
        memset(&ep, 0, sizeof ep); ep.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
        qi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
        gep(pd, &qi, &ep);
        put(o, "memory.ahbExtProps=features=%#x compat=%#x\n", (unsigned)ep.externalMemoryProperties.externalMemoryFeatures, (unsigned)ep.externalMemoryProperties.compatibleHandleTypes);
    }
    if (!vkCreateDevice || !vkGetDeviceProcAddr || !vkGetPhysicalDeviceMemoryProperties) {
        put(o, "memory.vkMremap.coherent.ok=0\nmemory.vkMremap.coherent.probe=missing entry points\n");
        return;
    }
    float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = bda.bufferDeviceAddress ? &bda : NULL, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    VkDevice dev = VK_NULL_HANDLE; VkResult dr = vkCreateDevice(pd, &dci, NULL, &dev);
    if (dr || !dev) {
        put(o, "memory.vkMremap.coherent.ok=0\nmemory.vkMremap.coherent.probe=vkCreateDevice failed (%d)\n", dr);
        return;
    }
    PFN_vkDestroyDevice p_vkDestroyDevice = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(dev, "vkDestroyDevice");
#define D(fn) PFN_##fn p_##fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn);
    D(vkCreateBuffer) D(vkDestroyBuffer) D(vkGetBufferMemoryRequirements) D(vkBindBufferMemory)
    D(vkAllocateMemory) D(vkFreeMemory) D(vkMapMemory) D(vkUnmapMemory)
#undef D
    if (!p_vkCreateBuffer || !p_vkDestroyBuffer || !p_vkGetBufferMemoryRequirements || !p_vkBindBufferMemory ||
        !p_vkAllocateMemory || !p_vkFreeMemory || !p_vkMapMemory || !p_vkUnmapMemory) {
        if (p_vkDestroyDevice) p_vkDestroyDevice(dev, NULL);
        put(o, "memory.vkMremap.coherent.ok=0\nmemory.vkMremap.coherent.probe=missing device buffer fns\n");
        return;
    }
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t prev_mt = UINT32_MAX;
    const size_t n = 65536;
    for (int pass = 0; pass < 2; pass++) {
        const char *tag = pass == 0 ? "coherent" : "cached";
        const VkMemoryPropertyFlags want0[] = {hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv};
        const VkMemoryPropertyFlags want1[] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT};
        VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
        void *orig = NULL, *at = MAP_FAILED, *mv = MAP_FAILED;
        VkMemoryPropertyFlags mt_flags = 0; uint32_t mt_idx = UINT32_MAX;
        VkResult r = VK_SUCCESS; const char *phase = "create buffer";
        int ok = 0, gpu_ok = 0, mp_ok = 0, move_back = 0;
        char vma[128] = "", gpu_why[160] = "not run", probe[320] = "";

        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        if ((r = p_vkCreateBuffer(dev, &bi, NULL, &buf))) goto next_pass;
        VkMemoryRequirements mr = {0}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
        mt_idx = pick_mem_type(&mp, mr.memoryTypeBits, pass == 0 ? want0 : want1, 2, &mt_flags);
        if (mt_idx == UINT32_MAX) { snprintf(probe, sizeof probe, "no matching memType"); goto next_pass; }
        if (pass == 1 && mt_idx == prev_mt) { snprintf(probe, sizeof probe, "skipped (same mt=%u as coherent)", mt_idx); goto next_pass; }
        if (pass == 0) prev_mt = mt_idx;

        VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = bda.bufferDeviceAddress ? &af : NULL, .allocationSize = mr.size, .memoryTypeIndex = mt_idx};
        phase = "alloc"; if ((r = p_vkAllocateMemory(dev, &ai, NULL, &mem))) goto next_pass;
        phase = "bind"; if ((r = p_vkBindBufferMemory(dev, buf, mem, 0))) goto next_pass;
        phase = "vkMapMemory"; if ((r = p_vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &orig))) goto next_pass;
        if (!orig) { r = VK_ERROR_MEMORY_MAP_FAILED; goto next_pass; }
        uintptr_t vlo = 0, vhi = 0;
        vma_info_for(orig, &vlo, &vhi, vma, sizeof vma);
        if (vlo == 0 || vlo != (uintptr_t)orig || (vhi - vlo) != n) {
            snprintf(probe, sizeof probe, "skip-mremap(off=%llu vmaLen=%llu) mt=%u(flags=%#x) vma: %s",
                     vlo ? (unsigned long long)((uintptr_t)orig - vlo) : 0ull,
                     vlo ? (unsigned long long)(vhi - vlo) : 0ull, mt_idx, (unsigned)mt_flags, vma);
            goto next_pass;
        }

        at = mmap(NULL, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (at == MAP_FAILED) { snprintf(probe, sizeof probe, "reserve mmap failed (errno %d) mt=%u(flags=%#x) vma: %s", errno, mt_idx, (unsigned)mt_flags, vma); goto next_pass; }
        mv = mremap(orig, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, at);
        if (mv == MAP_FAILED || mv != at) {
            int err = mv == MAP_FAILED ? errno : 0;
            if (mv != MAP_FAILED) { munmap(mv, n); mv = MAP_FAILED; }
            munmap(at, n); at = MAP_FAILED;
            snprintf(probe, sizeof probe, "mremap failed (errno %d) mt=%u(flags=%#x) vma: %s", err, mt_idx, (unsigned)mt_flags, vma);
            goto next_pass;
        }
        at = MAP_FAILED;   // mv owns [at, at + n) now
        volatile uint32_t *w = (volatile uint32_t *)mv;
        int rwr = safe_rw_xor(w, n / 4, 0x5eed1234u);
        int rw_ok = rwr > 0;
        mp_ok = mprotect((char *)mv + 4096, 4096, PROT_READ) == 0 && mprotect((char *)mv + 4096, 4096, PROT_READ | PROT_WRITE) == 0;
        if (rw_ok && mp_ok) gpu_ok = probe_gpu_coherence(vkGetDeviceProcAddr, &mp, dev, qf, buf, w, n, -1, gpu_why, sizeof gpu_why);
        else if (rwr < 0) snprintf(gpu_why, sizeof gpu_why, "cpu faulted (sig %d)", -rwr);
        void *bk = mremap(mv, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, orig);
        if (bk == orig) {
            move_back = 1;
            mv = MAP_FAILED;
        } else {
            move_back = 0;
            munmap(mv, n);
            mv = MAP_FAILED;
            orig = NULL;   // do not vkUnmapMemory on an unmapped address
        }
        ok = rw_ok && mp_ok;
        snprintf(probe, sizeof probe, "rw=%d mprotect=%d moveBack=%d mt=%u(flags=%#x) gpu: %s vma: %s",
                 rw_ok, mp_ok, move_back, mt_idx, (unsigned)mt_flags, gpu_why, vma);

    next_pass:
        if (at != MAP_FAILED) munmap(at, n);
        if (mv != MAP_FAILED) munmap(mv, n);
        if (orig) p_vkUnmapMemory(dev, mem);
        if (buf) p_vkDestroyBuffer(dev, buf, NULL);
        if (mem) p_vkFreeMemory(dev, mem, NULL);
        if (!probe[0]) snprintf(probe, sizeof probe, "failed at %s (%d)", phase, r);
        put(o, "memory.vkMremap.%s.ok=%d\n", tag, ok);
        if (ok) put(o, "memory.vkMremap.%s.gpuCoherent=%d\n", tag, gpu_ok);
        put(o, "memory.vkMremap.%s.probe=%s\n", tag, probe);
    }
    if (p_vkDestroyDevice) p_vkDestroyDevice(dev, NULL);
}

static void dmaheap_import_probe(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, uint32_t qf, int fd_ext, int dmabuf_ext, outbuf *o) {
    struct rg_dma_heap_alloc { uint64_t len; uint32_t fd; uint32_t fd_flags; uint64_t heap_flags; };
#define RG_DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct rg_dma_heap_alloc)
    if (!fd_ext || !dmabuf_ext) {
        put(o, "memory.dmaHeapUsable=0\nmemory.dmaHeapGpuCoherent=0\nmemory.dmaHeap.status=missing VK_KHR_external_memory_fd or VK_EXT_external_memory_dma_buf\n");
        return;
    }
#define I(f) PFN_##f f = (PFN_##f)gipa(inst, #f);
    I(vkCreateDevice) I(vkGetDeviceProcAddr) I(vkGetPhysicalDeviceMemoryProperties) I(vkGetPhysicalDeviceFeatures2)
#undef I
    if (!vkCreateDevice || !vkGetDeviceProcAddr || !vkGetPhysicalDeviceMemoryProperties) {
        put(o, "memory.dmaHeapUsable=0\nmemory.dmaHeapGpuCoherent=0\nmemory.dmaHeap.status=missing entry points\n");
        return;
    }
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &bda};
    if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(pd, &features);

    float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &prio};
    const char *exts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = bda.bufferDeviceAddress ? &bda : NULL, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts};
    VkDevice dev = VK_NULL_HANDLE; VkResult dr = vkCreateDevice(pd, &dci, NULL, &dev);
    if (dr || !dev) {
        put(o, "memory.dmaHeapUsable=0\nmemory.dmaHeapGpuCoherent=0\nmemory.dmaHeap.status=vkCreateDevice failed (%d)\n", dr);
        return;
    }
    PFN_vkDestroyDevice p_vkDestroyDevice = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(dev, "vkDestroyDevice");
#define D(fn) PFN_##fn p_##fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn);
    D(vkCreateBuffer) D(vkDestroyBuffer) D(vkGetBufferMemoryRequirements) D(vkBindBufferMemory)
    D(vkAllocateMemory) D(vkFreeMemory) D(vkGetMemoryFdPropertiesKHR)
#undef D
    if (!p_vkCreateBuffer || !p_vkDestroyBuffer || !p_vkGetBufferMemoryRequirements || !p_vkBindBufferMemory ||
        !p_vkAllocateMemory || !p_vkFreeMemory || !p_vkGetMemoryFdPropertiesKHR) {
        if (p_vkDestroyDevice) p_vkDestroyDevice(dev, NULL);
        put(o, "memory.dmaHeapUsable=0\nmemory.dmaHeapGpuCoherent=0\nmemory.dmaHeap.status=missing dma-buf import entry points\n");
        return;
    }
    static const struct { const char *name, *path; } heaps[] = {
        {"system_uncached", "/dev/dma_heap/system-uncached"},
        {"system", "/dev/dma_heap/system"},
        {"mtk_mm_uncached", "/dev/dma_heap/mtk_mm-uncached"},
        {"mtk_mm", "/dev/dma_heap/mtk_mm"},
    };
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const size_t n = 65536;
    int any_usable = 0, any_coherent = 0;

    for (size_t h = 0; h < sizeof heaps / sizeof *heaps; h++) {
        int hfd = open(heaps[h].path, O_RDWR | O_CLOEXEC);
        if (hfd < 0) {
            put(o, "memory.dmaHeap.%s=open failed (errno %d)\n", heaps[h].name, errno);
            continue;
        }
        struct rg_dma_heap_alloc req = {.len = n, .fd_flags = O_RDWR | O_CLOEXEC};
        if (ioctl(hfd, RG_DMA_HEAP_IOCTL_ALLOC, &req) < 0) {
            int err = errno;
            close(hfd);
            put(o, "memory.dmaHeap.%s=ioctl alloc failed (errno %d)\n", heaps[h].name, err);
            continue;
        }
        close(hfd);
        int dmabuf_fd = (int)req.fd, imp_fd = -1;
        void *at = MAP_FAILED, *al = MAP_FAILED;
        VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
        VkResult r = VK_SUCCESS; const char *phase = "reserve va";
        int ok = 0, mp_ok = 0, ded_used = 0, gpu_ok = 0;
        uint32_t bits = 0, mt_idx = UINT32_MAX; VkMemoryPropertyFlags mt_flags = 0;
        char gpu_why[160] = "not run", detail[280] = "";

        at = mmap(NULL, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (at == MAP_FAILED) { snprintf(detail, sizeof detail, "reserve mmap failed (errno %d)", errno); goto next_heap; }
        al = mmap(at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dmabuf_fd, 0);
        if (al == MAP_FAILED || al != at) { snprintf(detail, sizeof detail, "fixed mmap failed (errno %d)", al == MAP_FAILED ? errno : 0); goto next_heap; }
        mp_ok = mprotect((char *)al + 4096, 4096, PROT_READ) == 0 && mprotect((char *)al + 4096, 4096, PROT_READ | PROT_WRITE) == 0;

        VkExternalMemoryBufferCreateInfo eci = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eci, .size = n, .usage = vka_guest_usage(bda.bufferDeviceAddress), .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        phase = "create buffer"; if ((r = p_vkCreateBuffer(dev, &bi, NULL, &buf))) goto next_heap;
        VkMemoryRequirements mr = {0}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
        VkMemoryFdPropertiesKHR fdp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        phase = "fd props"; if ((r = p_vkGetMemoryFdPropertiesKHR(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dmabuf_fd, &fdp))) goto next_heap;
        bits = fdp.memoryTypeBits & mr.memoryTypeBits;
        const VkMemoryPropertyFlags want[] = {hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0};
        mt_idx = pick_mem_type(&mp, bits, want, sizeof want / sizeof *want, &mt_flags);
        phase = "memType"; if (mt_idx == UINT32_MAX) { r = VK_ERROR_FEATURE_NOT_PRESENT; goto next_heap; }

        imp_fd = dup(dmabuf_fd);
        phase = "dup"; if (imp_fd < 0) { snprintf(detail, sizeof detail, "dup failed (errno %d)", errno); goto next_heap; }
        VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = bda.bufferDeviceAddress ? &af : NULL, .buffer = buf};
        VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = imp_fd};
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = mr.size, .memoryTypeIndex = mt_idx};
        phase = "alloc ded";
        r = p_vkAllocateMemory(dev, &ai, NULL, &mem);
        if (!r) {
            ded_used = 1;
            imp_fd = -1;   // Vulkan took ownership of imp_fd on VK_SUCCESS
        } else {
            imp.pNext = bda.bufferDeviceAddress ? &af : NULL;
            phase = "alloc nonded";
            if ((r = p_vkAllocateMemory(dev, &ai, NULL, &mem))) goto next_heap;
            imp_fd = -1;
        }
        phase = "bind"; if ((r = p_vkBindBufferMemory(dev, buf, mem, 0))) goto next_heap;
        gpu_ok = probe_gpu_coherence(vkGetDeviceProcAddr, &mp, dev, qf, buf, (volatile uint32_t *)al, n, dmabuf_fd, gpu_why, sizeof gpu_why);
        ok = mp_ok;
        if (ok) any_usable = 1;
        if (ok && gpu_ok) any_coherent = 1;
        snprintf(detail, sizeof detail, "ok=%d mprotect=%d mt=%u(flags=%#x bits=%#x) ded=%d gpuCoherent=%d gpu: %s",
                 ok, mp_ok, mt_idx, (unsigned)mt_flags, (unsigned)bits, ded_used, gpu_ok, gpu_why);

    next_heap:
        if (imp_fd >= 0) close(imp_fd);
        if (at != MAP_FAILED) munmap(at, n);
        if (dmabuf_fd >= 0) close(dmabuf_fd);
        if (buf) p_vkDestroyBuffer(dev, buf, NULL);
        if (mem) p_vkFreeMemory(dev, mem, NULL);
        if (!detail[0]) snprintf(detail, sizeof detail, "failed at %s (%d) bits=%#x mt=%u", phase, r, (unsigned)bits, mt_idx);
        put(o, "memory.dmaHeap.%s=%s\n", heaps[h].name, detail);
    }
    if (p_vkDestroyDevice) p_vkDestroyDevice(dev, NULL);
    put(o, "memory.dmaHeapUsable=%d\nmemory.dmaHeapGpuCoherent=%d\n", any_usable, any_coherent);
#undef RG_DMA_HEAP_IOCTL_ALLOC
}

typedef struct { int version; int numFds; int numInts; int data[]; } vka_native_handle_t;
typedef const vka_native_handle_t *(*vka_ahb_get_handle_fn)(const AHardwareBuffer *);

static void ahb_probe_one(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, uint32_t qf, int foreign_ext,
                          vka_ahb_get_handle_fn get_handle, const char *tag, uint64_t cpu_usage, outbuf *o,
                          int *out_ok, int *out_gpu_ok, char *out_summary, size_t out_summary_n) {
    *out_ok = 0; *out_gpu_ok = 0; snprintf(out_summary, out_summary_n, "not run");
    const size_t n = 65536;
    AHardwareBuffer_Desc desc = {
        .width = (uint32_t)n, .height = 1, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_BLOB,
        .usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | cpu_usage,
    };
    AHardwareBuffer *ahb = NULL;
    int aerr = AHardwareBuffer_allocate(&desc, &ahb);
    if (aerr || !ahb) {
        snprintf(out_summary, out_summary_n, "AHardwareBuffer_allocate failed (%d)", aerr);
        put(o, "memory.ahb.%s.fds=alloc failed (%d)\nmemory.ahb.%s.lock=skipped\nmemory.ahb.%s.mremap=skipped\n", tag, aerr, tag, tag);
        return;
    }
    const vka_native_handle_t *nh = get_handle(ahb);
    if (!nh || nh->version != 12 || nh->numFds < 0 || nh->numFds > 16) {
        snprintf(out_summary, out_summary_n, "invalid AHB native_handle");
        put(o, "memory.ahb.%s.fds=invalid(ver=%d fds=%d)\nmemory.ahb.%s.lock=skipped\nmemory.ahb.%s.mremap=skipped\n",
            tag, nh ? nh->version : -1, nh ? nh->numFds : -1, tag, tag);
        AHardwareBuffer_release(ahb);
        return;
    }

#define I(f) PFN_##f f = (PFN_##f)gipa(inst, #f);
    I(vkCreateDevice) I(vkGetDeviceProcAddr) I(vkGetPhysicalDeviceMemoryProperties) I(vkGetPhysicalDeviceFeatures2)
#undef I
    if (!vkCreateDevice || !vkGetDeviceProcAddr || !vkGetPhysicalDeviceMemoryProperties) {
        AHardwareBuffer_release(ahb);
        snprintf(out_summary, out_summary_n, "missing device entry points");
        return;
    }
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &bda};
    if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(pd, &features);

    float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &prio};
    const char *exts[2]; uint32_t next = 0;
    exts[next++] = VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME;
    if (foreign_ext) exts[next++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = bda.bufferDeviceAddress ? &bda : NULL, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = next, .ppEnabledExtensionNames = exts};
    VkDevice dev = VK_NULL_HANDLE; VkResult dr = vkCreateDevice(pd, &dci, NULL, &dev);
    if (dr || !dev) {
        AHardwareBuffer_release(ahb);
        snprintf(out_summary, out_summary_n, "vkCreateDevice failed (%d)", dr);
        return;
    }
    PFN_vkDestroyDevice p_vkDestroyDevice = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(dev, "vkDestroyDevice");
#define D(fn) PFN_##fn p_##fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn);
    D(vkCreateBuffer) D(vkDestroyBuffer) D(vkGetBufferMemoryRequirements) D(vkBindBufferMemory)
    D(vkAllocateMemory) D(vkFreeMemory) D(vkGetAndroidHardwareBufferPropertiesANDROID)
#undef D
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = VK_SUCCESS; const char *phase = "entry points";
    VkMemoryPropertyFlags mt_flags = 0; uint32_t mt_idx = UINT32_MAX, bits = 0;
    VkAndroidHardwareBufferPropertiesANDROID ap = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};

    if (!p_vkCreateBuffer || !p_vkDestroyBuffer || !p_vkGetBufferMemoryRequirements || !p_vkBindBufferMemory ||
        !p_vkAllocateMemory || !p_vkFreeMemory || !p_vkGetAndroidHardwareBufferPropertiesANDROID) {
        r = VK_ERROR_EXTENSION_NOT_PRESENT; goto done;
    }
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkExternalMemoryBufferCreateInfo eci = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eci, .size = n, .usage = vka_guest_usage(bda.bufferDeviceAddress), .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    phase = "create buffer"; if ((r = p_vkCreateBuffer(dev, &bi, NULL, &buf))) goto done;
    VkMemoryRequirements mr = {0}; p_vkGetBufferMemoryRequirements(dev, buf, &mr);
    phase = "ahb props"; if ((r = p_vkGetAndroidHardwareBufferPropertiesANDROID(dev, ahb, &ap))) goto done;
    bits = ap.memoryTypeBits & mr.memoryTypeBits;
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags want[] = {hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0};
    mt_idx = pick_mem_type(&mp, bits, want, sizeof want / sizeof *want, &mt_flags);
    phase = "memType"; if (mt_idx == UINT32_MAX) { r = VK_ERROR_FEATURE_NOT_PRESENT; goto done; }
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = bda.bufferDeviceAddress ? &af : NULL, .buffer = buf};
    VkImportAndroidHardwareBufferInfoANDROID imp = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .pNext = &ded, .buffer = ahb};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = ap.allocationSize, .memoryTypeIndex = mt_idx};
    phase = "alloc import"; if ((r = p_vkAllocateMemory(dev, &ai, NULL, &mem))) goto done;
    phase = "bind"; if ((r = p_vkBindBufferMemory(dev, buf, mem, 0))) goto done;

    // 1) Inspect all native_handle fds (up to 4) and test MAP_SHARED / MAP_SHARED|MAP_FIXED only when fd size >= n
    put(o, "memory.ahb.%s.fds=numFds:%d numInts:%d mt:%u(flags:%#x bits:%#x alloc:%llu)",
        tag, nh->numFds, nh->numInts, mt_idx, (unsigned)mt_flags, (unsigned)bits, (unsigned long long)ap.allocationSize);
    for (int i = 0; i < nh->numFds && i < 4; i++) {
        int fd = nh->data[i];
        int fl = fd >= 0 ? fcntl(fd, F_GETFL) : -1;
        off_t sz = -1;
        if (fd >= 0) {
            off_t cur = lseek(fd, 0, SEEK_CUR);
            off_t end = lseek(fd, 0, SEEK_END);
            if (end >= 0) {
                sz = end;
                (void)lseek(fd, cur >= 0 ? cur : 0, SEEK_SET);
            } else {
                struct stat st;
                if (fstat(fd, &st) == 0) sz = st.st_size;
            }
        }
        char linkp[64], target[96] = "unreadable";
        if (fd >= 0) {
            snprintf(linkp, sizeof linkp, "/proc/self/fd/%d", fd);
            ssize_t rl = readlink(linkp, target, sizeof target - 1);
            if (rl > 0) {
                target[rl] = 0;
                for (ssize_t k = 0; k < rl; k++) if (target[k] == '=' || target[k] == '\n') target[k] = ':';
            }
        }
        if (fd < 0 || sz < (off_t)n) {
            put(o, " [fd%d=%d fl=%#x sz=%lld link=%s skipped(small)]", i, fd, fl, (long long)sz, target);
            continue;
        }
        void *m0 = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        int e0 = m0 == MAP_FAILED ? errno : 0;
        if (m0 != MAP_FAILED) munmap(m0, n);
        void *at = mmap(NULL, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void *mf = (at != MAP_FAILED) ? mmap(at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) : MAP_FAILED;
        int ef = mf == MAP_FAILED ? errno : (mf != at ? EINVAL : 0);
        int f_mp = 0, f_gpu = 0; char f_why[128] = "";
        if (mf != MAP_FAILED && mf == at) {
            f_mp = mprotect((char *)mf + 4096, 4096, PROT_READ) == 0 && mprotect((char *)mf + 4096, 4096, PROT_READ | PROT_WRITE) == 0;
            f_gpu = probe_gpu_coherence(vkGetDeviceProcAddr, &mp, dev, qf, buf, (volatile uint32_t *)mf, n, fd, f_why, sizeof f_why);
            if (f_mp && !*out_ok) {
                *out_ok = 1; *out_gpu_ok = f_gpu;
                snprintf(out_summary, out_summary_n, "%s fd[%d] ok=1 mprotect=%d gpuCoherent=%d gpu: %s", tag, i, f_mp, f_gpu, f_why);
            }
        }
        if (at != MAP_FAILED) munmap(at, n);
        put(o, " [fd%d=%d fl=%#x sz=%lld link=%s m0=%d/%d mf=%d/%d mp=%d gpu=%d %s]",
            i, fd, fl, (long long)sz, target, m0 != MAP_FAILED, e0, mf == at, ef, f_mp, f_gpu, f_why);
    }
    put(o, "\n");

done:
    if (buf && p_vkDestroyBuffer) p_vkDestroyBuffer(dev, buf, NULL);
    if (mem && p_vkFreeMemory) p_vkFreeMemory(dev, mem, NULL);
    if (p_vkDestroyDevice) p_vkDestroyDevice(dev, NULL);
    AHardwareBuffer_release(ahb);
    if (r) {
        snprintf(out_summary, out_summary_n, "%s failed at %s (%d)", tag, phase, r);
        put(o, "memory.ahb.%s.error=failed at %s (%d)\n", tag, phase, r);
    }
}

static void ahb_alias_probe(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, uint32_t qf, int ahb_ext, int foreign_ext, outbuf *o) {
    if (!ahb_ext) {
        put(o, "memory.ahbAlias=0\nmemory.ahbGpuCoherent=0\nmemory.ahbProbe=missing VK_ANDROID_external_memory_android_hardware_buffer\n");
        return;
    }
    vka_ahb_get_handle_fn get_handle = (vka_ahb_get_handle_fn)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle");
    if (!get_handle) {
        void *la = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
        if (la) get_handle = (vka_ahb_get_handle_fn)dlsym(la, "AHardwareBuffer_getNativeHandle");
    }
    if (!get_handle) {
        put(o, "memory.ahbAlias=0\nmemory.ahbGpuCoherent=0\nmemory.ahbProbe=missing AHardwareBuffer_getNativeHandle\n");
        return;
    }
    int ok1 = 0, g1 = 0;
    char s1[256] = "";
    ahb_probe_one(gipa, inst, pd, qf, foreign_ext, get_handle, "rarely",
                  AHARDWAREBUFFER_USAGE_CPU_READ_RARELY | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY, o, &ok1, &g1, s1, sizeof s1);
    put(o, "memory.ahbAlias=%d\nmemory.ahbGpuCoherent=%d\nmemory.ahbProbe=%s\n", ok1, ok1 && g1, s1);
}

__attribute__((visibility("default"))) int nxhost_vk_readiness(char *buf, int n) {
    if (!buf || n < 64) return -1;
    outbuf o = {buf, n, 0}; buf[0] = 0;
    void *lib = vka_driver_open();   // the custom driver when DM_VK_DRIVER names one (opened once per process: the replay gets the same library)
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    PFN_vkGetInstanceProcAddr gipa = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr") : NULL;
    if (!gipa) { put(&o, "error=no Vulkan library (libvulkan.so)\n"); return 1; }
    put_str(&o, "driver.custom", vka_driver_tag() ? vka_driver_tag() : "");
#define G(f) PFN_##f f = (PFN_##f)gipa(NULL, #f);
    G(vkCreateInstance) G(vkEnumerateInstanceVersion)
#undef G
    uint32_t api = VK_API_VERSION_1_0; if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&api);
    put_ver(&o, "vk.instance", api);
    if (!vkCreateInstance) { put(&o, "error=no vkCreateInstance\n"); return 1; }
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "nxnative readiness", .pEngineName = "nxnative",
                            .apiVersion = api >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : api >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai};
    VkInstance inst; VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r) { put(&o, "error=vkCreateInstance returned %d\n", r); return 1; }
#define I(f) PFN_##f f = (PFN_##f)gipa(inst, #f);
    I(vkDestroyInstance) I(vkEnumeratePhysicalDevices) I(vkGetPhysicalDeviceProperties) I(vkGetPhysicalDeviceProperties2) I(vkGetPhysicalDeviceFeatures2)
    I(vkGetPhysicalDeviceMemoryProperties) I(vkGetPhysicalDeviceQueueFamilyProperties) I(vkEnumerateDeviceExtensionProperties)
    I(vkGetPhysicalDeviceImageFormatProperties) I(vkGetPhysicalDeviceSparseImageFormatProperties) I(vkGetPhysicalDeviceFormatProperties)
#undef I
    uint32_t npd = 1; VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (!vkEnumeratePhysicalDevices || vkEnumeratePhysicalDevices(inst, &npd, &pd) < 0 || !npd || !pd) {
        put(&o, "error=no Vulkan physical device\n"); if (vkDestroyInstance) vkDestroyInstance(inst, NULL); return 1; }
    VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd, &p);
    put_str(&o, "gpu.name", p.deviceName);
    put(&o, "gpu.vendor=%#x\ngpu.device=%#x\ndriver.version=%#x\n", p.vendorID, p.deviceID, p.driverVersion);
    put_ver(&o, "vk.api", p.apiVersion);
    const int v12 = p.apiVersion >= VK_API_VERSION_1_2, v13 = p.apiVersion >= VK_API_VERSION_1_3;

    // Extensions
    uint32_t nde = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &nde, NULL);
    VkExtensionProperties *de = calloc(nde ? nde : 1, sizeof *de); vkEnumerateDeviceExtensionProperties(pd, NULL, &nde, de);
    int mesh = 0, placed = 0, map2_ext = 0, fd_ext = 0, dmabuf_ext = 0, ahb_ext = 0, foreign_ext = 0;
    for (size_t k = 0; k < sizeof k_exts / sizeof *k_exts; k++)
        for (uint32_t i = 0; i < nde; i++) if (!strcmp(de[i].extensionName, k_exts[k])) {
            put(&o, "ext.%s=1\n", k_exts[k]);
            if (!strcmp(k_exts[k], VK_EXT_MESH_SHADER_EXTENSION_NAME)) mesh = 1;
            if (!strcmp(k_exts[k], VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME)) placed = 1;
            if (!strcmp(k_exts[k], VK_KHR_MAP_MEMORY_2_EXTENSION_NAME)) map2_ext = 1;
            if (!strcmp(k_exts[k], VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) fd_ext = 1;
            if (!strcmp(k_exts[k], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) dmabuf_ext = 1;
            if (!strcmp(k_exts[k], VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) ahb_ext = 1;
            if (!strcmp(k_exts[k], VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) foreign_ext = 1;
            break;
        }
    put(&o, "ext.count=%u\next.all=", nde);
    for (uint32_t i = 0; i < nde; i++) {
        char ename[VK_MAX_EXTENSION_NAME_SIZE]; size_t j = 0;
        for (; de[i].extensionName[j] && j + 1 < sizeof ename; j++) {
            char c = de[i].extensionName[j];
            ename[j] = (c == '\n' || c == '\r' || c == '=' || c == ' ') ? '_' : c;
        }
        ename[j] = 0;
        put(&o, "%s%s", i ? " " : "", ename);
    }
    put(&o, "\n");
    free(de);

    // Locate the first graphics+compute queue family for probes (vka_dev.c uses the same selection)
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq ? nq : 1, sizeof *qp); vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    uint32_t qf = UINT32_MAX; for (uint32_t i = 0; i < nq && qf == UINT32_MAX; i++) if ((qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) qf = i;
    int qsparse = qf < nq && (qp[qf].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT);
    free(qp);
    uint32_t probe_qf = qf != UINT32_MAX ? qf : 0;

    // Placed maps the driver has but does not advertise count as present (the replay uses them the same way: vka_dev.c)
    int fd_alias = 0, placed_ok = placed_memory_probe(gipa, inst, pd, probe_qf, map2_ext, fd_ext, placed, &o, &fd_alias);   // PEANUTS: probe advertised drivers too
    int placed_hidden = !placed && placed_ok;   // PEANUTS
    if (placed_hidden) put(&o, "ext.%s=1\next.%s=1\nplaced.unadvertised=1\n", VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME);
    if (!placed_ok && !fd_alias) ahb_alias_probe(gipa, inst, pd, probe_qf, ahb_ext, foreign_ext, &o);
    (void)dmabuf_ext;

    // Driver identity (1.2 core) and the 1.1 / 1.3 properties the requirements may name
    if (v12 && vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceVulkan13Properties p13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceVulkan11Properties p11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = v13 ? &p13 : NULL};
        VkPhysicalDeviceMeshShaderPropertiesEXT pms = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT, .pNext = &p11};
        VkPhysicalDeviceDriverProperties pdr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = mesh ? (void *)&pms : (void *)&p11};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pdr};
        vkGetPhysicalDeviceProperties2(pd, &p2);
        put(&o, "driver.id=%d\n", (int)pdr.driverID);
        put_str(&o, "driver.name", pdr.driverName); put_str(&o, "driver.info", pdr.driverInfo);
        put(&o, "driver.conformance=%u.%u.%u.%u\n", pdr.conformanceVersion.major, pdr.conformanceVersion.minor, pdr.conformanceVersion.subminor, pdr.conformanceVersion.patch);
        put(&o, "limit.subgroupSize=%u\nlimit.subgroupStages=%#x\n", p11.subgroupSize, p11.subgroupSupportedStages);
        if (v13) put(&o, "limit.minSubgroupSize=%u\nlimit.maxSubgroupSize=%u\n", p13.minSubgroupSize, p13.maxSubgroupSize);
        if (mesh) put(&o, "limit.maxMeshSharedMemorySize=%u\nlimit.maxTaskSharedMemorySize=%u\n", pms.maxMeshSharedMemorySize, pms.maxTaskSharedMemorySize);
    }
    const VkPhysicalDeviceLimits *L = &p.limits;
    put(&o, "limit.maxComputeSharedMemorySize=%u\nlimit.maxImageDimension2D=%u\nlimit.maxImageArrayLayers=%u\nlimit.maxStorageBufferRange=%u\n"
            "limit.maxPerStageDescriptorSampledImages=%u\nlimit.maxPerStageDescriptorStorageImages=%u\nlimit.maxBoundDescriptorSets=%u\nlimit.maxMemoryAllocationCount=%u\n"
            "limit.sparseAddressSpaceMiB=%llu\n",
        L->maxComputeSharedMemorySize, L->maxImageDimension2D, L->maxImageArrayLayers, L->maxStorageBufferRange, L->maxPerStageDescriptorSampledImages,
        L->maxPerStageDescriptorStorageImages, L->maxBoundDescriptorSets, L->maxMemoryAllocationCount, (unsigned long long)(L->sparseAddressSpaceSize >> 20));

    // Features: core 1.0 by name, then the 1.2 / 1.3 ones the replay requires or uses, and the extensions' own
    VkPhysicalDeviceMeshShaderFeaturesEXT fms = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT fmp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    void *chain = NULL;   // only the structures this device's version and extensions define
#define LINK(on, st) if (on) { (st).pNext = chain; chain = &(st); }
    LINK(mesh, fms) LINK(placed, fmp) LINK(v13, f13) LINK(v12, f12) LINK(v12, f11)
#undef LINK
    f2.pNext = chain;
    if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(pd, &f2);
    const VkPhysicalDeviceFeatures *F = &f2.features;
#define B(name, v) put(&o, "feature." name "=%d\n", (v) ? 1 : 0);
    B("geometryShader", F->geometryShader) B("tessellationShader", F->tessellationShader) B("textureCompressionBC", F->textureCompressionBC)
    B("textureCompressionASTC_LDR", F->textureCompressionASTC_LDR) B("textureCompressionETC2", F->textureCompressionETC2) B("shaderInt64", F->shaderInt64)
    B("shaderInt16", F->shaderInt16) B("shaderFloat64", F->shaderFloat64) B("shaderStorageImageReadWithoutFormat", F->shaderStorageImageReadWithoutFormat)
    B("shaderStorageImageWriteWithoutFormat", F->shaderStorageImageWriteWithoutFormat) B("shaderStorageImageExtendedFormats", F->shaderStorageImageExtendedFormats)
    B("shaderImageGatherExtended", F->shaderImageGatherExtended) B("dualSrcBlend", F->dualSrcBlend) B("logicOp", F->logicOp) B("depthClamp", F->depthClamp)
    B("fillModeNonSolid", F->fillModeNonSolid) B("multiViewport", F->multiViewport) B("imageCubeArray", F->imageCubeArray) B("independentBlend", F->independentBlend)
    B("sparseBinding", F->sparseBinding) B("sparseResidencyBuffer", F->sparseResidencyBuffer) B("sparseResidencyImage2D", F->sparseResidencyImage2D)
    B("sparseResidencyImage3D", F->sparseResidencyImage3D) B("sparseResidencyAliased", F->sparseResidencyAliased)
    if (v12) {
        B("shaderDrawParameters", f11.shaderDrawParameters) B("storageBuffer16BitAccess", f11.storageBuffer16BitAccess)
        B("timelineSemaphore", f12.timelineSemaphore) B("bufferDeviceAddress", f12.bufferDeviceAddress) B("runtimeDescriptorArray", f12.runtimeDescriptorArray)
        B("descriptorBindingPartiallyBound", f12.descriptorBindingPartiallyBound) B("descriptorBindingSampledImageUpdateAfterBind", f12.descriptorBindingSampledImageUpdateAfterBind)
        B("shaderFloat16", f12.shaderFloat16) B("storageBuffer8BitAccess", f12.storageBuffer8BitAccess) B("scalarBlockLayout", f12.scalarBlockLayout)
        B("drawIndirectCount", f12.drawIndirectCount)
    }
    if (v13) { B("dynamicRendering", f13.dynamicRendering) B("synchronization2", f13.synchronization2) B("subgroupSizeControl", f13.subgroupSizeControl) }
    if (placed) B("memoryMapPlaced", fmp.memoryMapPlaced)
    if (placed_hidden) B("memoryMapPlaced", 1)
    if (mesh) { B("meshShader", fms.meshShader) B("taskShader", fms.taskShader) }
#undef B

    // Queues: the replay's one queue is the first family with graphics and compute (vka_dev.c); sparse binds go to the same queue
    put(&o, "queue.graphicsCompute=%d\nqueue.sparseBinding=%d\n", qf != UINT32_MAX, qsparse);
    // Sparse residency images as the replay takes them (vka_dev.c V.sparse_res): binding, 2D residency, the standard block shape, strict non-resident reads, on the queue
    const VkPhysicalDeviceSparseProperties *sp = &p.sparseProperties;
    put(&o, "sparse.standard2DBlockShape=%d\nsparse.nonResidentStrict=%d\n", sp->residencyStandard2DBlockShape ? 1 : 0, sp->residencyNonResidentStrict ? 1 : 0);
    int sres = F->sparseBinding && F->sparseResidencyImage2D && sp->residencyStandard2DBlockShape && sp->residencyNonResidentStrict && qsparse;
    put(&o, "sparse.residencyImages=%d\n", sres ? 1 : 0);
    // Per format: can a sparse residency 2D array image be made (sampled, uploaded to), as vka_tex.c asks before it makes one
    for (size_t k = 0; k < sizeof k_sparse_fmt / sizeof *k_sparse_fmt; k++) {
        VkFormat f = k_sparse_fmt[k].f; VkFormatProperties fp = {0};
        if (vkGetPhysicalDeviceFormatProperties) vkGetPhysicalDeviceFormatProperties(pd, f, &fp);
        put(&o, "format.%s=%d\n", k_sparse_fmt[k].name, (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) ? 1 : 0);
        uint32_t ns = 0;
        if (sres && vkGetPhysicalDeviceImageFormatProperties && vkGetPhysicalDeviceSparseImageFormatProperties) {
            VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; VkImageFormatProperties ip;
            if (!vkGetPhysicalDeviceImageFormatProperties(pd, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT, &ip))
                vkGetPhysicalDeviceSparseImageFormatProperties(pd, f, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT, u, VK_IMAGE_TILING_OPTIMAL, &ns, NULL);
        }
        put(&o, "sparse.format.%s=%d\n", k_sparse_fmt[k].name, ns ? 1 : 0);
    }
    // Memory: the device-local heaps (on a phone, the system's RAM the GPU shares)
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint64_t local = 0; for (uint32_t i = 0; i < mp.memoryHeapCount; i++) if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) local += mp.memoryHeaps[i].size;
    put(&o, "memory.deviceLocalMiB=%llu\nmemory.typeCount=%u\n", (unsigned long long)(local >> 20), mp.memoryTypeCount);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        uint32_t h = mp.memoryTypes[i].heapIndex;
        uint64_t hmb = h < mp.memoryHeapCount ? (mp.memoryHeaps[h].size >> 20) : 0;
        put(&o, "memory.type.%u=flags=%#x heap=%u sizeMiB=%llu\n", i, (unsigned)mp.memoryTypes[i].propertyFlags, h, (unsigned long long)hmb);
    }
    for (size_t k = 0; k < sizeof k_extra_fmt / sizeof *k_extra_fmt; k++) {
        VkFormatProperties fp = {0};
        if (vkGetPhysicalDeviceFormatProperties) vkGetPhysicalDeviceFormatProperties(pd, k_extra_fmt[k].f, &fp);
        put(&o, "format.extra.%s=%#x\n", k_extra_fmt[k].name, (unsigned)fp.optimalTilingFeatures);
    }
    vkDestroyInstance(inst, NULL);
    return 0;
}
#endif
