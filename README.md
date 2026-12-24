<!-- Copyright © 2024-2026 Arm Limited.
Copyright © 2024 Advanced Micro Devices, Inc.
SPDX-License-Identifier: MIT -->

# Better FSR3 Android

An open-source hobby/engineering project bringing **AMD FidelityFX™ Super Resolution (FSR) 3.1.4** — temporal upscaling, optical flow, and frame interpolation — to **Android Vulkan**, built on top of [Arm ASR](https://github.com/arm/accuracy-super-resolution-generic-library)'s lightweight mobile runtime.

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSES/MIT.txt)
[![Vulkan 1.1+](https://img.shields.io/badge/Vulkan-1.1%2B%20%7C%20SPIR--V%201.4-red.svg)](https://www.vulkan.org/)
[![Android NDK r29](https://img.shields.io/badge/NDK-r29%20(API%2035)-green.svg)](https://developer.android.com/ndk)
[![Precision: FP16](https://img.shields.io/badge/Precision-Explicit%20fp16-orange.svg)](#vulkan-requirements)

> Independent community project — not affiliated with, endorsed by, or supported by Arm, AMD, or Qualcomm.

---

## Why This Exists

Desktop FSR 3.1 expects a heavyweight framework and DX12/desktop-class hardware. Meanwhile, Arm ASR proved you can run a clean temporal upscaler on mobile Vulkan with a single compact backend file and explicit FP16 SPIR-V shaders.

This repo is an ongoing effort to mash those two ideas together and actually measure everything on real phones — no guesswork, no skipping verification, and raw CSV/JSON telemetry checked right into `artifacts/`.

## What's Inside Right Now

- **FSR 3.1.4 Temporal Upscaler** (`src/components/fsr3upscaler/`): All 7 compute passes (`PrepareInputs`, `LumaPyramid`, `ShadingChangePyramid`, `ShadingChange`, `PrepareReactivity`, `LumaInstability`, `Accumulate`) plus the 4 clear ops, using Halton(2,3) jitter and reverse-Z depth.
- **FP16 Quality Presets**: `Native AA`, `Quality`, `Balanced`, `Performance`, and `Ultra Performance` (`FfxmFsr3UpscalerQualityMode`). The lower presets switch `Accumulate` to a faster 5-tap cross (`+`) kernel, and `Ultra Performance` skips `LumaInstability` altogether.
- **Optical Flow & Frame Interpolation** (`src/components/opticalflow/`, `src/components/frameinterpolation/`): Experimental compute kernels, prebuilt shader blobs, 1/4-res 4-level optical flow pyramid, disocclusion inpainting, and Android sample integration. Still actively tuned and tested separately via `test_frame_generation`.
- **Lean Vulkan Backend** (`src/backends/vk/ffxm_vk.cpp`): Standalone Vulkan backend behind a 15-callback `FfxmInterface` vtable, with prebuilt explicit-FP16 SPIR-V 1.4 blobs so you don't need Windows-only `FidelityFX_SC.exe` to build.
- **Hardened GPU Profiler** (`samples/common/gpu_profiler.h`): Non-blocking Vulkan timestamp queries that discard any incomplete frame instead of substituting `0.0 ms`.
- **Test Samples & Suites**: Android NativeActivity sample (`samples/android/`), Win32 sample (`samples/windows/`), unit/contract tests (`test_milestone2`), and automated image quality + frame-gen tests (`test_image_quality`).

> **What this is *not*:** This is an engine-level SDK and testbed — not a mod/injection layer for arbitrary commercial Android games.

---

## Headline Numbers (Real Phones)

Isolated **GPU compute time** for FSR 3.1.4 upscaling (not end-to-end game FPS), measured via non-blocking Vulkan timestamp queries.

**Controlled comparison (`1200×540 → 2400×1080`, 2.00×, `useLut: true`, 1,500 frames/device):**

| Metric | Xiaomi Mi 11X (Adreno 650) | POCO F6 (Adreno 735) | Speedup |
|---|---:|---:|---:|
| **Total FSR 3.1.4** | **19.25 ms** | **8.59 ms** | **2.24×** |
| `Accumulate` (~71–73% of total) | 14.11 ms | 6.07 ms | 2.33× |
| `PrepareInputs` | 2.20 ms | 1.01 ms | 2.17× |
| `PrepareReactivity` | 1.12 ms | 0.60 ms | 1.85× |

**Recent 1080p FP16 tuning on Adreno 735 (`960×540 → 1920×1080`):**
- Streamlined 9-tap FP16 `Accumulate`: **4.69 ms** boost / **5.93 ms** sustained (down from 5.27 / 6.66 ms).
- 5-tap cross (`+`) preset (`Balanced` / `Performance` / `Ultra Performance`): **3.39 ms** boost / **4.29 ms** sustained (**7.78 ms** total FSR3 sustained, **9.78 ms** with FrameGen).

See [`docs/benchmarks.md`](docs/benchmarks.md) for the full 11-row pass breakdown, profiler invariants, ADB benchmark commands, and the POCO F6 ~5 Hz preemption spike notes.

---

## How It Fits Together

```mermaid
flowchart TD
    App["Android / Win32 Sample<br>(main.cpp + scene.cpp)"] --> Wrapper["Upscaler Wrapper & GPU Profiler<br>(fsr3_upscaler.cpp / gpu_profiler.h)"]
    Wrapper --> API["Public Host API<br>(ffxm_fsr3upscaler.h / frameinterpolation / opticalflow)"]
    API --> Core["Runtime Components<br>(fsr3upscaler / opticalflow / frameinterpolation)"]
    Core --> VTable["FfxmInterface VTable (15 callbacks)"]
    VTable --> VK["Lean Vulkan Backend<br>(ffxm_vk.cpp + prebuilt FP16 SPIR-V blobs)"]
    VK --> GPU["Mobile GPU (Adreno / Mali)<br>+ Non-blocking Timestamp Queries"]
```

---

## Quick Start

### Build & Run the Android Sample

```bash
cd samples/android
./gradlew :app:assembleDebug

adb install -r app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n com.arm.asr.sample/android.app.NativeActivity
adb logcat -s ArmASR
```

You should see `First FSR 3.1.4 frame dispatched successfully` along with your GPU name, timestamp period, and capability gate output.

Optional runtime quality preset flag:
```bash
adb shell setprop debug.fsr3.quality balanced  # native | quality | balanced | performance | ultra
```

### Build Static Libraries (CMake / Android arm64)

```bash
cmake -B build/android-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-35 \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF

cmake --build build/android-arm64
```

### Run Host Tests (Windows / MSVC)

```powershell
cmake -B build -A x64 `
  -DFFXM_REMOVE_ARM_ASR_VK_STANDALONE_BACKEND=OFF `
  -DFFXM_USE_PREBUILT_SHADERS=ON `
  -DFFXM_VKLOADER_VOLK=OFF `
  -DBUILD_TESTING=ON

cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# Run only frame generation & optical flow checks:
ctest --test-dir build -C Release -R "^test_frame_generation$" --output-on-failure
```

---

## Vulkan Requirements

Checked at startup in `samples/android/app/src/main/cpp/vk_context.cpp`:
- **Vulkan 1.1 + `VK_KHR_spirv_1_4`**, or Vulkan 1.2+
- **`VK_KHR_shader_float16_int8`** (`shaderFloat16 = VK_TRUE`) — no FP32 fallback blobs
- **`VK_KHR_16bit_storage`** (`storageBuffer16BitAccess = VK_TRUE`)
- Storage image support for `R32_SFLOAT`, `R16G16_SFLOAT`, `R32_UINT`, `R16G16B16A16_SFLOAT`, `R8_UNORM`, `R8G8B8A8_UNORM`, `R16_SFLOAT`, `R32G32B32A32_SFLOAT`
- **Target ABI:** `arm64-v8a` on real hardware (SwiftShader emulators don't expose `shaderFloat16`)

Toolchain: Android NDK r29 (or r27+), SDK 35, OpenJDK 17/21, CMake 3.22.1+, Ninja 1.11+.

---

## Project Layout

| Path | What's there |
|---|---|
| [`include/host/`](include/host/) | Public C/C++ APIs (`ffxm_fsr3upscaler.h`, `ffxm_frameinterpolation.h`, `ffxm_opticalflow.h`, `ffxm_gpu_timestamps.h`) |
| [`include/gpu/`](include/gpu/) | Shared CPU/GPU shader headers and resource definitions |
| [`src/components/`](src/components/) | `fsr3upscaler/`, `opticalflow/`, `frameinterpolation/`, and upstream `fsr2/` |
| [`src/backends/vk/`](src/backends/vk/) | Standalone Vulkan backend (`ffxm_vk.cpp`), GLSL shaders, and shader build scripts |
| [`src/backends/shared/blob_accessors/`](src/backends/shared/blob_accessors/) | Prebuilt SPIR-V blobs and permutation lookup tables |
| [`samples/common/`](samples/common/) | Shared scene renderer, upscaler wrapper, swapchain sync, and GPU profiler |
| [`samples/android/`](samples/android/) | Android NativeActivity Gradle project |
| [`samples/windows/`](samples/windows/) | Win32 x64 MSVC sample |
| [`tests/`](tests/) | `test_milestone2.cpp` (contracts & profiler) and `test_image_quality.cpp` (PSNR/SSIM + framegen) |
| [`tools/`](tools/) | Benchmark runners, anomaly analyzers, and shader helpers |
| [`docs/`](docs/) | [`integration.md`](docs/integration.md), [`benchmarks.md`](docs/benchmarks.md), [`FSR3_PORT_PLAN.md`](docs/FSR3_PORT_PLAN.md), [`MASTER_EXECUTION_PLAN.md`](docs/MASTER_EXECUTION_PLAN.md) |
| [`artifacts/`](artifacts/) | Raw CSV/JSON telemetry datasets and reports |

---

## Roadmap

- [x] FSR 3.1.4 upscaler core wired into the `ffxm` runtime
- [x] Transactional resource lifecycle + physical Vulkan validation sample
- [x] Controlled Adreno 650 vs. Adreno 735 benchmarks & hardened profiler
- [x] Automated image quality suite (`test_image_quality`)
- [x] FP16 `Accumulate` tuning + 5-tap quality presets
- [x] Initial Optical Flow & Frame Interpolation compute passes + Android wiring
- [ ] Perfetto / ftrace capture to confirm the POCO F6 ~5 Hz preemption spike hypothesis
- [ ] Test on more mobile GPUs (Arm Immortalis / Mali-G720, Samsung Xclipse)
- [ ] Further ALU / occupancy experiments and TBDR subpass comparisons

---

## License & Credits

Licensed under the **MIT License** — see [LICENSES/MIT.txt](LICENSES/MIT.txt).

Huge thanks to the upstream projects that make this possible:
- **Arm Limited** — [Arm ASR Generic Library](https://github.com/arm/accuracy-super-resolution-generic-library) for the mobile Vulkan backend and runtime architecture.
- **AMD** — [FidelityFX™ SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) for FSR 3.1.4, Lanczos reconstruction, SPD, optical flow, and frame interpolation.
- **Khronos Group** — Vulkan specs, headers, and `spirv-val`.

Arm®, Arm Accuracy Super Resolution™, AMD®, FidelityFX™, FSR™, Qualcomm®, Snapdragon®, Adreno®, Android™, and Vulkan® are trademarks of their respective owners.
