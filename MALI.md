# Peanuts Native — Mali Edition (`v0.1.10-mali-v20`)

Fork maintained by **NeeKinG**, based on upstream [`igawa6/peanuts-native`](https://github.com/igawa6/peanuts-native) tag **`v0.1.10-1`** (commit `ee7947e`).

This fork adds bring-up compatibility, rendering correctness fixes, and TBDR Vulkan / CPU replay optimizations for **ARM Mali / MediaTek Dimensity** devices using either the **system Android Vulkan driver** or **[PanVK for Mali on `kbase` (Switch & CSF Edition)](https://gitlab.com/pixel-king-group/mali-panvk)**.

---

## Key Mali / Dimensity Changes

1. **Guest Address Memory Aliasing without `VK_EXT_map_memory_placed`:**
   * Implemented GPU-coherent **`AHardwareBuffer` dmabuf aliasing** with 64 MiB slabs (`V.fd_alias = 2`, `DM_VK_AHB_ALIAS` / `DM_VK_AHB_SLAB`) in `vka_fd_alias.h`, `vka_mem.c` (`NLC = 4096`), `vka_dev.c`, `vka_readiness.c`, and `Readiness.java`.
   * Allows Android 13+ Mali devices to pass readiness checks and run directly on the system Vulkan driver (`MaliDriver.java`).
2. **BCn Texture Decoding & Direct `BC1/2/3/7 -> ASTC 4x4` Transcoding:**
   * Mali-G615 does not support hardware BC1–BC7 texture formats.
   * Added CPU decoding (`bc_decoder.cpp/.h`, `vka_bc_decode.cpp/.h`) for `BC4`/`BC5`/`BC6H` and direct CPU transcoding of `BC1`/`BC2`/`BC3`/`BC7` to `VK_FORMAT_ASTC_4x4_UNORM_BLOCK` / `_SRGB_BLOCK` (`vka_bc_astc.cpp`), drastically cutting memory footprint and bandwidth compared to full `RGBA8` expansion (toggleable via `DM_VK_BC_ASTC=0` / `DM_VK_BC_DECODE=0`).
   * Added GPU compute fallback (`bc_decode.comp`, `bc_to_astc.comp`, `vka_bc_decode_spv.h`, `vka_bc_to_astc_spv.h`) for shadow copies and GPU-written BCn regions (`bc_flush_shadow_view`, `bc_flush_shadow_astc`).
   * Enabled `VK_EXT_astc_decode_mode` (`R8G8B8A8_UNORM`) by default on ARM Mali for `VK_FORMAT_ASTC_4x4_UNORM_BLOCK` views (`DM_VK_ASTC_UNORM8`, toggleable with `DM_VK_ASTC_UNORM8=0`), avoiding unnecessary FP16 ASTC decode cost without affecting `_SRGB_BLOCK` views.
3. **ARM Mali Driver Correctness Fixes:**
   * **Arm Erratum 3786926 workaround (`DM_VK_MALI_KEEP_RTVIEW=1` default on ARM Mali):** retains dynamic-rendering `VkImageView` handles used as `vkCmdBeginRendering` attachments (`vka_rt_view` / `views_destroy` in `vka_tex.c`, `vka_draw.c`, `vka_exec.c`) while still freeing `VkImage` and device memory normally.
   * **Selective AFBC disable via `VK_EXT_image_compression_control` (`DM_VK_MALI_NO_AFBC=1` default on ARM Mali):** disables AFBC on packed 10-bit formats (e.g. `A2B10G10R10` / `VkFormat 64`) and cross-layout mutable images to prevent Mali `r44p1` color/block artifacts while keeping AFBC active elsewhere (`DM_VK_MALI_NO_AFBC=2` disables AFBC on all uncompressed images).
   * **`NEAREST` sampler fallback on non-linear-filterable formats (`vka_samp_id_rec`)** and `DM_VK_NANSCAN` / `DM_VK_TEX_STATS` descriptor fallback when `VK_KHR_push_descriptor` is unavailable (`vka_nanscan.c`).
   * **Custom / PanVK driver loader diagnostics & Mali HAL hooks** (`dm/third_party/libadrenotools`, `vka_driver.c`).
4. **ARM Mali TBDR, Deferred UBO Snapshots & CPU Draw-Path Optimizations (`v17`–`v20`):**
   * **Rebased onto Peanuts Native `v0.1.10-1`** (153 supported titles, updated shader translator `v-67daf7a35f16`, upstream `DM_VK_VIN_SKIP` / `DM_VK_VB_FILTER` / descriptor dedup).
   * **Deferred UBO Cache, Bloom & L2 Snapshot Cache (`vka_ub_defer.h`, `vka_draw.c`, `vka_tex.c`):**
     * Expanded deferred UBO shadow memo (`VKA_UBM_N = 64` with `O(1)` 128-bucket chained hash preserving FIFO eviction), `VKA_UBL_N = 512`, and 4 KiB-page Bloom `pmask`.
     * Lock-free `g_gwnonupd` / `vka_tex_gw_nonupd_may_hit()` + per-submission `UB.sub_q` eliminating slow-path readbacks (`0` slow misses).
     * 16-slot cached base snapshot cache (`UB.snap[16]`) avoiding repeated uncached AHB DMA-BUF `memcpy` reads (`~99.6%` hit rate), cutting `sets: writes` from `2.87 us` down to `0.74–0.93 us/draw`.
   * **Draw-Path Hot-Loop Optimization (`vka_draw.c`):**
     * Per-submission caching of `VKA_ENV` hot switches in `vka_draw_sub_begin()`.
     * Single-pass `prep_draw_walk()` combining `tex_masks_stage()`, pending-image dry checks, and walk summary flags (`has_writes`, `has_gmem_map`, `has_buf_tex`, `has_tex`, `has_buf`) over active stages (`g_wk.active_st`), accelerating `draw_writes()`, `bar_hazard()`, `depth_sampled()`, and `ub_hazard()`.
     * Cached 16-stream `ub_hazard` check (`g_ub_vb`), removal of redundant `rt_same()`, and partial `vka_gkey` zeroing (`offsetof(vka_gkey, va)`) on vertex-input cache hits.
   * **ARM Mali / PanVK TBDR Defaults:** `DM_VK_CHUNK=2000` (reduced from `400` to `2` queue parts/frame, saving CPU, GPU span, and power), `DM_VK_CHUNK_PASS=0`, `DM_VK_RP_SCOPED_BAR=1` (`vka_rp_vs_*`), `DM_VK_UB_DEFER_CROSS_PASS=1`, `DM_VK_SKIP_CS_GMEM32=1`, `DM_VK_SET_DEDUP=1`, `DM_VK_ADPF_CAP_PCT=50`, `vka_enc.c` (`BATCH=4096`/`SPIN=80`), and automatic `VK_DRIVER_ID_MESA_PANVK` TBDR defaults.
   * **User-controlled CPU core placement:** `Native_pinThreads` (*Use fast cores* in app settings) is left untouched so users on any Mali/Dimensity phone can freely toggle Prime/big core pinning according to their thermal budget.

---

## Tested Hardware & Observed Results

Tested on **Anbernic RG557** (MediaTek Dimensity 8300 / `MT6897`, Mali-G615 MC6 driver `v1.r44p1`, 8 GB RAM, Android 14 / SDK 34, unplugged battery telemetry) running *The Legend of Zelda: Breath of the Wild* (`01007EF00011E000` v1.6.0, native 720p handheld, 1x resolution, shaders `v-67daf7a35f16`):

* **Stock Mali — Game mode (`cpu_mode=2`, default settings):** **`29.27 fps`** average (`28.9–29.7` across 8 windows), GPU p50 `21.21 ms`, span p50 `31.31 ms`, replay recording `11.29 ms`, **`6.586 W`** average battery draw, CPU/GPU `73.5 °C`, `0` `[RED]` errors.
* **Stock Mali — Balanced mode (`cpu_mode=1`, default settings):** **`27.99 fps`** average (up from `24.61 fps` in `v0.1.10` initial bring-up), GPU p50 `22.34 ms`, span p50 `32.88 ms`, **`6.101 W`**, CPU/GPU `68.9 °C`, `0` `[RED]` errors.
* **Stock Mali — Turbo mode (`cpu_mode=3`, default settings):** **`30.18 fps`** locked (`30.0–30.2`), GPU p50 `12.89 ms` (p90 `13.72 ms`), replay recording **`8.86 ms`** (`2.76 us/draw`, down from `~14.9 ms` in initial `0.1.10`), **`8.050 W`**, `0` `[RED]` errors.

---

## Installing Alongside Official Peanuts Native

Public builds from this fork use:
* **Application ID:** `dev.nxnative.android.mali`
* **App Label:** `Peanuts Mali`
* **Supported Profiles:** All **153** titles from Peanuts Native `0.1.10-1` (`gradle.properties`)
* Because it uses the `.mali` application ID suffix, it can be installed alongside the official `Peanuts Native` release without overwriting it. Builds from `v18` onward share the same release signing certificate (`peanuts-mali-release.jks`) and can be updated in place without losing saves or shader/pipeline caches.

### APK Verification (`peanuts-mali-0.1.10-v20.apk`)

* **Version:** `0.1.10-mali-v20` (`versionCode=20`)
* **APK SHA-256:** `bb99ae3571ecdb27167d2cd8007c704bbc5c8b459325b865999173e6ca1a6386`
* **Signing Certificate DN:** `CN=Peanuts Mali, OU=NeeKinG, O=Pixel King Group`
* **Certificate SHA-256:** `74a15f47da2f6b6b2749d154af61a00755cfc0c19b70a79d383ff174e2d9f832`

---

## Building from Source

Follow the upstream Android build instructions with NDK `30.0.16248370` (or the default in `android/app/build.gradle`), CMake `3.31.6`, and a prepared packer stage (`-PnxPackStage`):

```bash
cd android/app
./gradlew apk \
  -PnxApp=peanuts -PnxAppId=mali -PnxLabel="Peanuts Mali" \
  -PnxNdkVersion=30.0.16248370 -PnxCmakeVersion=3.31.6 \
  -PnxPackStage=/path/to/peanuts-stage/stage \
  -PnxVersion=0.1.10-mali-v20 -PnxVersionCode=20
```

---

## Credits & License

* **Upstream & Original Authors:** All core emulation/binary-rewriting, NVN→Vulkan translation, Android frontend, game profiles, and base Vulkan architecture belong to **[igawa6/peanuts-native](https://github.com/igawa6/peanuts-native)**, **[Banana Native](https://git.eden-emu.dev/moceure/BananaNative)** (moceure), **[nxnative](https://github.com/seedds/nxnative)** (seedds), **[nx2android](https://github.com/shirai91/nx2android)**, **Swap2-Native contributors**, **EddizEge**, and every contributor listed in [`README.md`](README.md).
* **Mali-G615 / Dimensity Port & Optimizations:** **NeeKinG** (`pixel-king-group/peanuts-native-mali`).
* **License:** See [`LICENSE`](LICENSE), [`README.md`](README.md) (`GPL-3.0-or-later`), [`android/NOTICE.md`](android/NOTICE.md), and `dm/third_party/README.md`.
