<!-- Copyright © 2026 Arm Limited.
SPDX-License-Identifier: MIT -->

# Game Engine Integration Guide

Everything you need to integrate **Better FSR3 Android** (FSR 3.1.4 temporal upscaling, Optical Flow, Frame Interpolation, and `FfxmFramePacer`) into a Vulkan engine or Android app.

---

## 1. Consuming the SDK (CMake)

Install from source (or unpack a CI release archive):

```bash
cmake -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-35 \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF
cmake --build build
cmake --install build --prefix ./arm-asr-sdk
```

Link against the exported `arm_asr::` targets:

```cmake
find_package(ArmASR 3.1.4 REQUIRED)
target_link_libraries(my_engine PRIVATE arm_asr::api arm_asr::backend)
```

- Headers are installed under `<prefix>/include` (`<host/ffxm_fsr3upscaler.h>`, `<host/ffxm_opticalflow.h>`, `<host/ffxm_frameinterpolation.h>`, `<host/ffxm_frame_pacer.h>`, `<host/backends/vk/ffxm_vk.h>`).
- **Prebuilt shaders** are enabled by default (`FFXM_USE_PREBUILT_SHADERS=ON`). To recompile all 13 FSR3 / Optical Flow / Frame Interpolation passes from GLSL on Linux, macOS, or Windows without `FidelityFX_SC.exe`, pass `-DFFXM_USE_PREBUILT_SHADERS=OFF -DFFXM_USE_GLSL_SHADERS=ON` (uses `tools/compile_glsl_shaders.py` + `glslc`).

---

## 2. Vulkan Hardware Requirements

Verify these device features before creating a context (see [`samples/android/app/src/main/cpp/vk_context.cpp`](../samples/android/app/src/main/cpp/vk_context.cpp)):

- **Vulkan 1.1 + `VK_KHR_spirv_1_4`**, or **Vulkan 1.2+**
- **`VK_KHR_shader_float16_int8`** (`shaderFloat16 = VK_TRUE`)
  - Context creation checks `caps.fp16Supported` and cleanly returns `FFXM_ERROR_UNSUPPORTED_DEVICE` (with full rollback) on devices without hardware FP16.
- **`VK_KHR_16bit_storage`** (`storageBuffer16BitAccess = VK_TRUE`)
- **Storage image support** (`VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT`):
  - `R32_SFLOAT`, `R16G16_SFLOAT`, `R32_UINT`, `R16G16B16A16_SFLOAT`, `R8_UNORM`, `R8G8B8A8_UNORM`, `R16_SFLOAT`, `R32G32B32A32_SFLOAT`
- **Optional:** `VK_SUBGROUP_FEATURE_QUAD_BIT` in compute stages enables `FFXM_FSR3UPSCALER_ENABLE_SPD_QUADS` (automatically falls back to shared memory when unsupported).

### Pipeline Cache Persistence

Pass an existing `VkPipelineCache` through `VkDeviceContext::pipelineCache` when creating the backend device so compiled compute pipelines survive across app launches and avoid first-frame hitching.

### Context Memory & Allocation

- `FfxmFsr3UpscalerContext`, `FfxmOpticalflowContext`, and `FfxmFrameInterpolationContext` are large opaque structs (especially on Android where `wchar_t` is 4 bytes). **Always allocate them on the heap** (`std::make_unique` / `new`), never on a thread stack.
- Size your scratch buffer with `ffxmGetScratchMemorySizeVK(physicalDevice, maxContexts)`.

---

## 3. Input Resource Contracts

| Input | Format | Resolution | Required | Notes |
|---|---|---|---|---|
| `color` | `RGBA8_UNORM` (LDR) or `RGBA16F` (HDR) | `renderSize` | Yes | Set `FFXM_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE` for linear HDR input. |
| `depth` | `R32_SFLOAT` | `renderSize` | Yes | Set `FFXM_FSR3UPSCALER_ENABLE_DEPTH_INVERTED` if using reverse-Z (near = 1, far = 0). |
| `motionVectors` | `R16G16_SFLOAT` | `renderSize` (or `upscaleSize`) | Yes | Current → previous pixel displacement scaled by `motionVectorScale`. Set `FFXM_FSR3UPSCALER_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS` if at display res. |
| `reactive` | `R8_UNORM` | `renderSize` | Optional | Marks particles, foliage, translucency. Can be generated with `ffxmFsr3UpscalerContextGenerateReactiveMask`. |
| `transparencyAndComposition` | `R8_UNORM` | `renderSize` | Optional | Alpha/special object composition mask. |
| `exposure` | `R32_SFLOAT` (1×1) | `1×1` | Optional | Omit when using `FFXM_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE`. |
| `output` | `RGBA8_UNORM` or `RGBA16F` | `upscaleSize` | Yes | Must include `VK_IMAGE_USAGE_STORAGE_BIT`. |

### Shared Resources (Upscaler → Frame Generation)

Query `ffxmFsr3UpscalerGetSharedResourceDescriptions(&ctx, &sharedDescs)` and allocate:
- `dilatedDepth` (`R32_SFLOAT`, `maxRenderSize`, `UAV | SRV`)
- `dilatedMotionVectors` (`R16G16_SFLOAT`, `maxRenderSize`, `UAV | SRV`)
- `reconstructedPrevNearestDepth` (`R32_UINT`, `maxRenderSize`, `UAV | SRV`)

Mark these `FFXM_RESOURCE_FLAGS_UNDEFINED` on the first frame / reset frame.

### Jitter Sign Convention

- Generate Halton(2, 3) sub-pixel offsets in **render-resolution pixels**: `jitterX = Halton(i, 2) - 0.5f`, `jitterY = Halton(i, 3) - 0.5f`.
- If your projection matrix shades at `pixel + jitter`, pass **negated** `jitterOffset = { -jitterX, -jitterY }` to `FfxmFsr3UpscalerDispatchDescription` so `fSrcUnjitteredPos = (iSrcInputPos + 0.5) - Jitter()` aligns with your unjittered motion vectors.

### Dynamic Resolution Scaling

Create the context once with `maxRenderSize` and `maxUpscaleSize`, then vary `dispatchDesc.renderSize` (≤ `maxRenderSize`) per frame without recreating the context or setting `reset = true`.

### Resource Layouts & States

- Pass inputs in `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` (`FFXM_RESOURCE_STATE_COMPUTE_READ`).
- Pass UAV outputs and shared resources in `VK_IMAGE_LAYOUT_GENERAL` (`FFXM_RESOURCE_STATE_UNORDERED_ACCESS`).
- On `reset = true` (camera cut, scene load, startup), set `dispatchDesc.reset = true` so temporal history is discarded cleanly.

---

## 4. Quality Presets

Set `FfxmFsr3UpscalerContextDescription::qualityMode`:

| Preset | Scale Factor | `Accumulate` Kernel | `LumaInstability` Pass |
|---|---:|---|---|
| `NATIVEAA` | 1.0× | 9-tap FP16 | Enabled |
| `QUALITY` | 1.5× | 9-tap FP16 | Enabled |
| `BALANCED` | 1.7× | 5-tap cross (`+`) FP16 | Enabled |
| `PERFORMANCE` | 2.0× | 5-tap cross (`+`) FP16 | Enabled |
| `ULTRA_PERFORMANCE` | 3.0× | 5-tap cross (`+`) FP16 | Skipped |

---

## 5. Frame Generation & `FfxmFramePacer`

1. Dispatch `ffxmOpticalflowContextDispatch` at full color input (internally builds a 1/4-res 4-level luminance pyramid).
2. Dispatch `ffxmFrameInterpolationContextDispatch` using the same `dilatedDepth`, `dilatedMotionVectors`, and `reconstructedPrevNearestDepth` emitted by the upscaler.
   - For SDR bandwidth savings on mobile, pass `FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER` and/or `FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT` (mutually exclusive with `FFXM_FRAMEINTERPOLATION_ENABLE_HDR`).
3. Present real + interpolated frames through `FfxmFramePacer` (`include/host/ffxm_frame_pacer.h`):
   - `FFXM_FRAME_PACING_MODE_MONOTONIC` — portable clock fallback.
   - `FFXM_FRAME_PACING_MODE_DISPLAY_TIMING` — locks to actual `VK_GOOGLE_display_timing` present feedback.
   - `FFXM_FRAME_PACING_MODE_CHOREOGRAPHER` — Android `AChoreographer` / Swappy callback-driven VSYNC pacing.
   - When `dropWhenFull = true`, real frames evict queued interpolated frames rather than dropping real frames.

---

## 6. Community Testing Checklist (Mali / Immortalis / Xclipse / Adreno)

If you test a release APK on a physical device we don't have yet:

```bash
adb install -r app-debug.apk
adb logcat -c
adb shell am start -n com.arm.asr.sample/android.app.NativeActivity
adb logcat -s ArmASR > arm_asr_log.txt
```

Optional runtime switches to try:
```bash
adb shell setprop debug.fsr3.quality balanced   # native | quality | balanced | performance | ultra
adb shell setprop debug.fsr3.framegen 1         # 0 | 1
adb shell setprop debug.fsr3.output rgba8       # rgba16f | rgba8
adb shell setprop debug.fsr3.spd_quads 1        # 0 | 1
```

Please include in any issue report:
1. Device model, SoC, GPU name, Android version, and Vulkan driver string (printed at startup in `arm_asr_log.txt`).
2. Whether `First FSR 3.1.4 frame dispatched successfully` appears.
3. Selected `FSR3 pyramid reduction` path (`subgroup quads` vs `shared-memory`).
4. Any Vulkan errors, visual artifacts, or crashes (with the attached log).
