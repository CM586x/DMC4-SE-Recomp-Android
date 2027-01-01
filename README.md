# Devil May Cry 4 Special Edition Recomp — Android (ARM64 / Vulkan)

An unofficial **Android (`arm64-v8a` / Vulkan)** static recompilation port of ***Devil May Cry 4 Special Edition*** (GOG DRM-free PC release), built on top of the Win32 static recompilation pipeline from [NightSightProductions/RE1-Remake-Recomp](https://github.com/NightSightProductions/RE1-Remake-Recomp) / `Recomp-Framework` and **DXVK 3.1.1**.

Instead of emulating x86 at runtime, all 36,404 functions in the 32-bit Windows executable (`DevilMayCry4SpecialEdition.exe`) are statically lifted to C, compiled natively with `-O3` for Android ARM64, and bridged from Direct3D 10 to Vulkan via a custom mobile-tuned DXVK 3.1.1 backend.

> **Disclaimer:** This is an unofficial community project and is not affiliated with or endorsed by Capcom. **You must supply your own legal copy of Devil May Cry 4 Special Edition (GOG):** no game executables, lifted game code (`gen/`), or game assets (`nativeDX10/`) are included in this repository.

---

## Key Features

- **Native ARM64 Static Recompilation:** 36,404 lifted x86 functions compiled with `-O3 -fno-math-errno -ffp-contract=fast`, plus native ARM64 CRT hooks (`native.txt`) for `memset`, `memcpy`, `memmove`, `strstr`, `wcsstr`, `strrchr`, `sinf`, `cosf`, `sin`, `cos`, `pow`, and `atan2`.
- **Direct3D 10 → Vulkan Bridge (`src/android/d3d10_bridge.cpp`):**
  - Full 32→64-bit D3D10/DXGI COM bridge targeting **DXVK 3.1.1** over Host WSI (`VK_KHR_android_surface`).
  - **Mobile TBDR & driver tuning:** `dxvk.tilerMode = True`, `d3d11.cachedDynamicResources = a`, single universal queue (`q=0/0`), descriptor update templates on Turnip, disabled GPL on Android (so async + startup pre-compile run properly), and `VK_SUBOPTIMAL_KHR` handling.
  - **Hardware-accelerated BC1–BC5 transcoding (`src/android/bc_transcode.h`):** ASTC 4×4 / EAC / software fallback so Mali GPUs (Dimensity 8350 / 8400) run smoothly without hardware BCn support.
  - **Aspect-preserving swapchain scaling:** Scales oversized panels (e.g. `3000×2120` tablets / `2400×1080` phones) to match backbuffer height/width 1:1 with zero distortion and far lower fillrate/VRAM.
  - **Zero-stall staging mirror:** Eliminates MT Framework's per-frame `CopyResource` + `Map(READ_WRITE)` GPU/CS pipeline stall on dynamic vertex/index buffers.
  - **64 KiB `mprotect` + `SIGSEGV` dirty-chunk tracking:** Avoids copying untouched bytes across large `WRITE_DISCARD` ring buffers (10 MB / 2 MB / 1 MB / 682 KB).
  - **Redundant state-binding filter:** Skips duplicate D3D10 state calls and trims `IASetVertexBuffers` / array binds to changed slot ranges.
- **Custom Vulkan Driver Loader (`src/android/vulkan_driver_loader.cpp`):**
  - Lazily loads **Mesa Turnip / AdrenoTools `.zip`** drivers via [`bylaws/libadrenotools`](https://github.com/bylaws/libadrenotools) (only when a custom driver is selected; zero hooking overhead on System Driver).
  - In-app `.zip` importer on **both** the Setup screen and **Menu → System → Custom Vulkan Driver**, with safe automatic fallback to the System Driver and KGSL turbo support in **Max Perf** mode.
- **Persistent Vulkan Pipeline Cache & Async Shader Compiler (`patches/dxvk-android.patch`):**
  - On-disk `VkPipelineCache` (`dxvk/vk_pipeline_cache.bin`) + startup pre-compilation screen before gameplay starts.
  - Background async pipeline compilation to prevent combat stutters, with throttled low-priority efficiency-core auto-save (`>=25` new pipelines, `15s` cooldown).
  - Live non-blocking top-center *"Compiling Shaders..."* HUD pill + Settings toggle and cache reset button.
- **Full-featured Android UI (`android_pkg/src/com/dmc4recomp/android/MainActivity.java`):**
  - 4-tab unified overlay menu (**Performance**, **Visuals & Audio**, **Controls**, **System**) with live telemetry HUD (`Off / FPS / Compact / Full`).
  - Unlocks in-game PC display resolutions up to **1920×1080** (`GetSystemMetrics`, `IDXGIOutput::GetDesc`, `GetDisplayModeList`).
  - **FPS Limiter** (`30 / 40 / 45 / 50 / 60 / 120 / Max`), **Thermal & Power Profiles** (`Cool / Balanced / Max Perf`) with **Android ADPF** pacing & flagship prime-core isolation, **Anisotropic Filtering**, **Mip LOD Bias**, **Audio Volume**, and **Async Shader Compilation** toggles.
  - **Two separate touch control styles** (each with its own saved drag-and-drop layout):
    - **Classic (Xbox):** Standard `A/B/X/Y` + `LB/RB/LT/RT` layout.
    - **Modern (Action Icons):** Dark-glass glowing circular action buttons with vector icons (`ATK` Sword, `STYLE` Devil Bringer, `JUMP`, `GUN`, `LOCK`, `REV`, `DT`, `SWAP`, `CAM`, `TAUNT`, `PAUSE`) arranged in a right-thumb combat arc.
  - Right screen-drag camera mode (hides right analog stick) with dedicated **Right Screen-Drag Speed** slider (`50–500%`), expanded **Camera Sensitivity** (`50–300%`), physical XInput gamepad support with auto-hide touch overlay, and `Hold Lock` / `Toggle Lock` / `Slide Lock->Atk` target helpers.
  - Offline Steam API shim (`framework/win32/runtime/steam32.c`), WMV3/WMAPRO cutscene decoding via FFmpeg, and XAudio2 via AAudio.

---

## Tested Devices & Performance

| Device SoC / GPU | Performance | Notes |
| --- | --- | --- |
| **Snapdragon 8 Elite** (Adreno 830) | **120 FPS** | Confirmed on latest build |
| **Snapdragon 8s Gen 4** (Adreno 825) | **120 FPS stable** | 720p High |
| **Dimensity 8400** (Mali) | **90+ FPS** | ASTC/EAC BC transcoding |
| **Dimensity 8350** (Mali-G615 MC6) | **90+ FPS** | ASTC/EAC BC transcoding |
| **Snapdragon 8s Gen 3** (Adreno 735) | **80+ FPS** | Tested with Mesa Turnip v27.0.0-R4 |

*(Testing on other SoCs? Open an issue with your chipset, driver, FPS, and `<game_folder>/dmc4.log`!)*

---

## Repository Layout

| Path | Description |
| --- | --- |
| `src/android/d3d10_bridge.cpp` | 32→64-bit D3D10/DXGI COM bridge, dirty-chunk tracker, state cache, ADPF, swapchain scaling & perf profiler |
| `src/android/bc_transcode.h` | BC1–BC5 to ASTC 4×4 / EAC / software transcoder for Mali & non-BC GPUs |
| `src/android/vulkan_driver_loader.cpp` | Lazy `libadrenotools` custom Vulkan driver (`.zip` / Turnip) loader & verifier |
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
- [libadrenotools](https://github.com/bylaws/libadrenotools) for custom Vulkan driver loading on Snapdragon/Adreno devices.
- [FFmpeg](https://ffmpeg.org/) for WMV3/WMAPRO cutscene decoding.
