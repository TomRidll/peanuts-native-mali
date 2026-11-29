# Peanuts Native — Mali Edition (`v0.1.9-mali-v19`)

Fork maintained by **NeeKinG**, based on upstream [`igawa6/peanuts-native`](https://github.com/igawa6/peanuts-native) tag **`v0.1.9-1`** (commit `21d8242`).

This fork adds bring-up compatibility, rendering correctness fixes, and TBDR Vulkan performance optimizations for **ARM Mali / MediaTek Dimensity** devices using either the **system Android Vulkan driver** or **[PanVK for Mali on `kbase` (Switch & CSF Edition)](https://gitlab.com/pixel-king-group/mali-panvk)**.

---

## Key Mali / Dimensity Changes

1. **Guest Address Memory Aliasing without `VK_EXT_map_memory_placed`:**
   * Implemented GPU-coherent **`AHardwareBuffer` dmabuf aliasing** with 64 MiB slabs (`V.fd_alias = 2`, `DM_VK_AHB_ALIAS` / `DM_VK_AHB_SLAB`) in `vka_fd_alias.h`, `vka_mem.c`, `vka_dev.c`, `vka_readiness.c`, and `Readiness.java`.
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
4. **ARM Mali TBDR, UBO Bloom & PanVK Support (`v17`–`v19`):**
   * Tuned chunking for Mali TBDR (`DM_VK_CHUNK=400`, `DM_VK_CHUNK_PASS=0`) to avoid mid-pass G-buffer store/reload overhead.
   * **Early GMEM32 compute skip** before pass close and without emitting trailing full barriers (`vka_dispatch_early_skip`).
   * **Cross-pass deferred inline UB updates (`DM_VK_UB_DEFER_CROSS_PASS=1` default on ARM Mali & PanVK)** with buffer-stage-scoped flush barriers and hardened texture/TBUF hazard checks.
   * **Scoped pass-end & clear barriers (`DM_VK_RP_SCOPED_BAR=1` default on ARM Mali & PanVK)** with deferred vertex-stage tracking (`vka_rp_barrier` / `vka_rp_vs_settle`) to improve vertex/tiler vs fragment overlap.
   * **Deferred UBO Bloom filter (`vka_draw.c`):** expanded deferred UBO cache (`UB_MC = 128`) with a 256-bit 64 KiB-page Bloom filter (`UB.pbm[4]`) for fast overlap checks (`size <= 131072`).
   * **Automatic `VK_DRIVER_ID_MESA_PANVK` TBDR defaults:** automatically enables the Mali TBDR & encoder optimizations (`CHUNK=400`, `CHUNK_PASS=0`, `RP_SCOPED_BAR=1`, `UB_DEFER_CROSS_PASS=1`, `SKIP_CS_GMEM32=1`, `ASTC_UNORM8=1`, `BATCH=4096/SPIN=80`) on custom PanVK builds (such as [`pixel-king-group/mali-panvk`](https://gitlab.com/pixel-king-group/mali-panvk)) while keeping proprietary ARM-only workarounds (`DM_VK_MALI_NO_AFBC`, `DM_VK_MALI_KEEP_RTVIEW`) disabled on PanVK.
   * Additional replay tuning: non-push graphics descriptor-set dedup (`DM_VK_SET_DEDUP`), `PRECISE` occlusion-query early close (`oq_report_ahead`), balanced encoder spin/batch (`vka_enc.c`), and SDK 34 CPU-only ADPF target (`16.67 ms`, `DM_VK_ADPF_CAP_PCT=50`).
   * **User-controlled CPU core placement:** `Native_pinThreads` (*Use fast cores* in app settings) is left untouched so users on any Mali/Dimensity phone can freely toggle Prime/big core pinning according to their thermal budget.

---

## Tested Hardware & Observed Results

Tested on **Anbernic RG557** (MediaTek Dimensity 8300 / `MT6897`, Mali-G615 MC6 driver `v1.r44p1`, 8 GB RAM, Android 14 / SDK 34) running *The Legend of Zelda: Breath of the Wild* (`01007EF00011E000` v1.6.0, native 720p handheld, 1x resolution):

* **Stock Mali — Turbo mode:** **`30.20 fps`** (`min 30.00`), GPU p50 `~12.9–13.0 ms`, `7.508 W` measured sustained battery draw, `0` driver/game `[RED]` errors.
* **Stock Mali — Balanced mode (`cpu_mode=1`):**
  * Interiors: **`30.00 fps`** median.
  * Heavy outdoors (`>= 3200` draws): **`25.8–26.3 fps`** (up to `27.0–27.5 fps` in `>= 4000`-draw vistas), with **`DM_VK_ASTC_UNORM8=1` saving `2.00 ms` GPU busy p50 (`31.60 -> 29.60 ms`) and `8.15 ms` p90 (`58.75 -> 50.60 ms`)** and clean image output.
  * Note: In Balanced mode, turning **Use fast cores** OFF reduces power draw and skin temperature spikes (`~6.29 W -> ~5.12 W`, `Thermal Status 3 -> 2` when excluding `cpu7` from replay) on GPU-bound scenes.
* **Custom PanVK ([`pixel-king-group/mali-panvk`](https://gitlab.com/pixel-king-group/mali-panvk)) — Balanced mode:** **`23.5–23.8 fps`** (`24` overlay), `4.0` submits/frame (up from `20 fps` / `30.8` submits/frame without TBDR defaults), clean visuals, `0` `kbase` errors.

---

## Installing Alongside Official Peanuts Native

Public builds from this fork use:
* **Application ID:** `dev.nxnative.android.mali`
* **App Label:** `Peanuts Mali`
* **Supported Profiles:** All **87** titles from Peanuts Native `0.1.9` (`gradle.properties`)
* Because it uses the `.mali` application ID suffix, it can be installed alongside the official `Peanuts Native` release without overwriting it. Builds from `v18` onward share the same release signing certificate and can be updated in place without losing saves or shader/pipeline caches.

### APK Verification (`peanuts-mali-0.1.9-v19.apk`)

* **Version:** `0.1.9-mali-v19` (`versionCode=19`)
* **APK SHA-256:** `904f29f5ca6844798963777e32948995fa412222dd357f1054941f810a407179`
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
  -PnxVersion=0.1.9-mali-v19 -PnxVersionCode=19
```

---

## Credits & License

* **Upstream & Original Authors:** All core emulation/binary-rewriting, NVN→Vulkan translation, Android frontend, game profiles, and base Vulkan architecture belong to **[igawa6/peanuts-native](https://github.com/igawa6/peanuts-native)**, **[Banana Native](https://git.eden-emu.dev/moceure/BananaNative)** (moceure), **[nxnative](https://github.com/seedds/nxnative)** (seedds), **[nx2android](https://github.com/shirai91/nx2android)**, **Swap2-Native contributors**, **EddizEge**, and every contributor listed in [`README.md`](README.md).
* **Mali-G615 / Dimensity Port & Optimizations:** **NeeKinG** (`pixel-king-group/peanuts-native-mali`).
* **License:** See [`LICENSE`](LICENSE), [`README.md`](README.md) (`GPL-3.0-or-later`), [`android/NOTICE.md`](android/NOTICE.md), and `dm/third_party/README.md`.
