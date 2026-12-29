# Devil May Cry 4 Special Edition Recomp — Android (ARM64 / Vulkan)

An unofficial **Android (`arm64-v8a` / Vulkan)** static recompilation port of ***Devil May Cry 4 Special Edition*** (GOG DRM-free PC release), built on top of the Win32 static recompilation pipeline from [NightSightProductions/RE1-Remake-Recomp](https://github.com/NightSightProductions/RE1-Remake-Recomp) / `Recomp-Framework` and **DXVK 3.1.1**.

Instead of emulating x86 at runtime, all 36,404 functions in the 32-bit Windows executable (`DevilMayCry4SpecialEdition.exe`) are statically lifted to C, compiled natively with `-O3` for Android ARM64, and bridged from Direct3D 10 to Vulkan via a custom mobile-tuned DXVK 3.1.1 backend.

> **Disclaimer:** This is an unofficial community project and is not affiliated with or endorsed by Capcom. **You must supply your own legal copy of Devil May Cry 4 Special Edition (GOG):** no game executables, lifted game code (`gen/`), or game assets (`nativeDX10/`) are included in this repository.

---

## Key Features

- **Native ARM64 Static Recompilation:** 36,404 lifted x86 functions compiled with `-O3 -fno-math-errno -ffp-contract=fast`, plus native ARM64 CRT hooks (`native.txt`) for `memset`, `memcpy`, `memmove`, `strstr`, `wcsstr`, `strrchr`, `sinf`, `cosf`, `sin`, `cos`, `pow`, and `atan2`.
- **Direct3D 10 → Vulkan Bridge (`src/android/d3d10_bridge.cpp`):**
  - Full 32→64-bit D3D10/DXGI COM bridge targeting **DXVK 3.1.1** over Host WSI (`VK_KHR_android_surface`).
  - **Mobile TBDR tuning:** `dxvk.tilerMode = True`, `d3d11.cachedDynamicResources = a` (exploiting Adreno unified cached RAM), `relaxedBarriers`, `relaxedGraphicsBarriers`, descriptor update templates, and `VK_SUBOPTIMAL_KHR` handling for Android landscape pre-transforms.
  - **Zero-stall staging mirror:** Eliminates MT Framework's per-frame `CopyResource` + `Map(READ_WRITE)` GPU/CS pipeline stall on dynamic vertex/index buffers.
  - **64 KiB `mprotect` + `SIGSEGV` dirty-chunk tracking:** Avoids copying untouched bytes across large `WRITE_DISCARD` ring buffers (10 MB / 2 MB / 1 MB / 682 KB).
  - **Redundant state-binding filter:** Skips duplicate single-object D3D10 state calls (`VS`/`PS`/`GS`, `InputLayout`, `Blend`/`DepthStencil`/`Rasterizer`, `IndexBuffer`, `Topology`).
- **Persistent Vulkan Pipeline Cache & Async Shader Compiler (`patches/dxvk-android.patch`):**
  - On-disk `VkPipelineCache` (`dxvk/vk_pipeline_cache.bin`) for mobile GPUs without `VK_EXT_graphics_pipeline_library`.
  - Background async pipeline compilation (4 worker threads) to prevent combat stutters.
  - Live non-blocking top-center *"Compiling Shaders..."* HUD pill + Settings toggle and cache reset button.
- **Full-featured Android UI (`android_pkg/src/com/dmc4recomp/android/MainActivity.java`):**
  - Unlocks in-game PC display resolutions up to **1920×1080** (`GetSystemMetrics`, `IDXGIOutput::GetDesc`, `GetDisplayModeList`).
  - Live **FPS Counter**, **FPS Limiter** (`30 / 60 / 120 / Max`), **Anisotropic Filtering**, and **Async Shader Compilation** controls.
  - **Two separate touch control styles** (each with its own saved drag-and-drop layout):
    - **Classic (Xbox):** Standard `A/B/X/Y` + `LB/RB/LT/RT` layout.
    - **Modern (Action Icons):** Dark-glass glowing circular action buttons with vector icons (`ATK` Sword, `STYLE` Devil Bringer, `JUMP`, `GUN`, `LOCK`, `REV`, `DT`, `SWAP`, `CAM`, `TAUNT`, `PAUSE`) arranged in a right-thumb combat arc.
  - Physical XInput gamepad support with auto-hide touch overlay and `Hold Lock` / `Toggle Lock` / `Slide Lock->Atk` target helpers.
  - Offline Steam API shim (`framework/win32/runtime/steam32.c`), WMV3/WMAPRO cutscene decoding via FFmpeg, and XAudio2 via AAudio.

---

## Performance

Tested on **Snapdragon 8s Gen 4 (Adreno 825)**:
- Menus / Loading: **120+ FPS**
- Cutscenes & Mission 1 Combat (Nero vs Dante): **60–90 FPS** (up from 30–38 FPS before the staging stall fix, dirty-chunk tracker, native CRT math hooks, `-O3`, and async Vulkan pipeline cache).

---

## Repository Layout

| Path | Description |
| --- | --- |
| `src/android/d3d10_bridge.cpp` | 32→64-bit D3D10/DXGI COM bridge, dirty-chunk tracker, state cache, shader stats & live perf profiler |
| `src/android/dmc4_entry.c` | Android `NativeActivity` entry point, crash/dirty-page signal handler, JNI bridge, gamepad input |
| `src/android/android_platform.c` | Android platform shim (display modes up to 1080p, merged touch + physical XInput pad) |
| `android_pkg/` | Android manifest, resources, and `MainActivity.java` (UI, shader HUD, Classic & Modern Action touch controls) |
| `framework/win32/runtime/` | Win32 / CRT / User32 / Kernel32 / Steam32 / COM32 / WMV / XAudio2 runtime shims |
| `patches/dxvk-android.patch` | Patch against DXVK 3.1.1 adding Host WSI Android surface, `VK_SUBOPTIMAL_KHR`, persistent `VkPipelineCache`, and async pipeline compilation |
| `native.txt` | Native ARM64 CRT hook addresses for `recomp_w32.py` |
| `scripts/build_dmc4_apk.sh` | Compiles lifted `gen/*.c`, Win32 runtime, Android bridge, Java/DEX, bundles DXVK `.so`s, and signs `DMC4Recomp-arm64.apk` |

---

## Setup & Building

### Prerequisites
- Linux / WSL2 with Python 3, `meson`, `ninja`, `javac`, and Android SDK/NDK (`ndk/27.2.12479018`, `build-tools/35.0.0`, `platforms/android-35`).
- Cross-compiled FFmpeg static libs in `build/android_ffmpeg/`.
- DXVK 3.1.1 source in `framework/third_party/dxvk` with `patches/dxvk-android.patch` applied, built into `build/dxvk-android/`.
- Your legal GOG copy of `DevilMayCry4SpecialEdition.exe` placed at `orig.exe`.

### Build Steps
```bash
# 1. Statically lift the executable into gen/
python3 framework/win32/tools/recomp_w32.py orig.exe gen --native native.txt

# 2. Build and sign the ARM64 APK
bash scripts/build_dmc4_apk.sh
```

### On Device
1. Install `DMC4Recomp-arm64.apk`.
2. Copy `DevilMayCry4SpecialEdition.exe` and the `nativeDX10/` folder from your legal GOG install into a folder on your phone.
3. Grant **All Files Access**, pick that folder in the app launcher, and play!

---

## Credits
- [NightSightProductions/RE1-Remake-Recomp](https://github.com/NightSightProductions/RE1-Remake-Recomp) & `Recomp-Framework` for the static recompilation toolchain and Win32 runtime base.
- [DXVK](https://github.com/doitsujin/dxvk) for Direct3D 10/11-to-Vulkan translation.
- [FFmpeg](https://ffmpeg.org/) for WMV3/WMAPRO cutscene decoding.
