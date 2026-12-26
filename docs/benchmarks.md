<!-- Copyright © 2024-2026 Arm Limited.
Copyright © 2024 Advanced Micro Devices, Inc.
SPDX-License-Identifier: MIT -->

# GPU Benchmarks & Profiling Notes

Detailed hardware telemetry, profiling invariants, and anomaly notes moved out of the main README so the front page stays readable.

All raw CSVs, JSON summaries, and profiler logs live under [`artifacts/gpu-profiling/`](../artifacts/gpu-profiling/).

---

## Controlled Comparison: Adreno 650 vs. Adreno 735 (1200×540 → 2400×1080)

Identical binary artifacts were measured across both physical Android devices:

- **Workload**: FSR 3.1.4 upscaling from **1200 × 540** (render) to **2400 × 1080** (display), **2.00× ratio**
- **Shader permutation**: `0x00000085` (`useLut: true`, 8 SRV textures)
- **Binary identity**: Byte-identical APK (`SHA-256: 905ce086f4115c9c3c037add49da29b1503a2d4ae6519b800aecfadba6bc5b14`)
- **Protocol**: 3 independent runs per device; 200 warmup frames discarded; 500 measured frames collected per run (**1,500 measured frames per device**)
- **Measurement method**: Non-blocking Vulkan GPU timestamp queries (`vkGetQueryPoolResults`)

| Parameter | Xiaomi Mi 11X | POCO F6 |
|---|---|---|
| **SoC** | Qualcomm Snapdragon 870 (`SM8250`) | Qualcomm Snapdragon 8s Gen 3 (`SM8635`) |
| **GPU** | Adreno 650 | Adreno 735 |
| **Clock** | 670 MHz (sustained active) | Dynamic DVFS (active) |
| **Vulkan API** | 1.1.295 | 1.3.128 |
| **Vulkan Driver** | `0.512.530` | `0.762.1` |
| **Android Version** | Android 17 (API 37) | Android 16 (API 36) |
| **Timestamp Period** | 52.0833 ns/tick (48 valid bits) | 52.0833 ns/tick (48 valid bits) |
| **Thermal State** | Normal (34.7°C → 35.2°C) | Normal (37.1°C → 37.8°C) |

> These are isolated **GPU compute durations** for the FSR 3.1.4 upscaler passes — not end-to-end game framerates. The comparison holds binary and workload constant, though the two phones run different Android versions and driver baselines.

### Per-Pass Median Breakdown

Full raw datasets: [`artifacts/gpu-profiling/controlled-comparison/`](../artifacts/gpu-profiling/controlled-comparison/).

| Stage / Operation | Type | Mi 11X (Adreno 650) ms | POCO F6 (Adreno 735) ms | Speedup % | Ratio | Mi 11X % | POCO F6 % |
|---|---|---:|---:|---:|---:|---:|---:|
| **TOTAL FSR 3.1.4 GPU TIME** | **Total** | **19.2500** | **8.5851** | **55.40%** | **2.24×** | **100.00%** | **100.00%** |
| `PrepareInputs` | Compute Pass | 2.1998 | 1.0121 | 53.99% | 2.17× | 11.43% | 11.79% |
| `LumaPyramid` | Compute Pass | 0.2740 | 0.1569 | 42.74% | 1.75× | 1.42% | 1.83% |
| `ShadingChangePyramid` | Compute Pass | 0.7132 | 0.3834 | 46.24% | 1.86× | 3.70% | 4.47% |
| `ShadingChange` | Compute Pass | 0.0602 | 0.0466 | 22.59% | 1.29× | 0.31% | 0.54% |
| `PrepareReactivity` | Compute Pass | 1.1199 | 0.6040 | 46.07% | 1.85× | 5.82% | 7.04% |
| `LumaInstability` | Compute Pass | 0.6164 | 0.2693 | 56.31% | 2.29× | 3.20% | 3.14% |
| `Accumulate` | Compute Pass | **14.1102** | **6.0660** | **57.01%** | **2.33×** | **73.30%** | **70.66%** |
| `ClearReconstructedDepth` | Clear Job | 0.0867 | 0.0189 | 78.20% | 4.59× | 0.45% | 0.22% |
| `ClearSpdAtomicCounterInitial` | Clear Job | 0.0029 | 0.0019 | 34.48% | 1.53× | 0.02% | 0.02% |
| `ClearSpdMips` | Clear Job | 0.0438 | 0.0132 | 69.86% | 3.32× | 0.23% | 0.15% |
| `ClearSpdAtomicCounterSecondary` | Clear Job | 0.0044 | 0.0046 | -4.55% | 0.96× | 0.02% | 0.05% |

**Aggregate frame distribution:**
- **Xiaomi Mi 11X (Adreno 650):** Median `19.250 ms` | Mean `19.268 ms` | P95 `19.507 ms` | P99 `19.645 ms` | StdDev `0.133 ms`
- **POCO F6 (Adreno 735):** Median `8.585 ms` | Mean `8.628 ms` | P95 `8.915 ms` | P99 `9.507 ms` | StdDev `0.193 ms`

### Reconciliation with Historical Baseline

An earlier Mi 11X baseline (`artifacts/gpu-profiling/mi11x/fsr3_mi11x_diagnostic.json`) recorded **24.24 ms** total with `Accumulate` at **18.11 ms**. Enabling precomputed Lanczos lookup tables (`useLut: true`, permutation `0x85`) dropped `Accumulate` from 18.11 ms to **14.11 ms** — a **22.1%** pass speedup solely from cutting LUT math. Both datasets are kept in the repo.

---

## Recent 1080p Optimization Notes (Adreno 735, 960×540 → 1920×1080)

From recent commits on `main` (`498da45` and `08e210c`), targeting **960×540 → 1920×1080**:
- Streamlining the FP16 `Accumulate` kernel (unrolling the 3×3 neighborhood in row strips without `bFlip` branches/local arrays, FP16 RGB→YCoCg, and deferring history/luma/depth/lock loads until after the upsample + rectification box) dropped 9-tap `Accumulate` from **5.27 ms → 4.69 ms** boost (**6.66 ms → 5.93 ms** sustained).
- Adding quality presets mirroring Arm ASR (`Quality`, `Balanced`, `Performance`, `Ultra Performance`) switched `Balanced`/`Performance`/`Ultra Performance` to a 5-tap cross (`+`) `Accumulate` kernel: **3.39 ms** boost / **4.29 ms** sustained (**7.78 ms** total FSR3 sustained, **9.78 ms** with FrameGen).
- `Ultra Performance` also skips the `LumaInstability` dispatch and `SampleLumaInstability` reads.

### POCO F6 (Adreno 735) Preset, SPD Quads & `OpticalFlowSearch` Sweep (`1920×1080` display, `62f1ef2`+)

500 measured frames (200 warmup), 500 valid, 0 unavailable per run (`35.7°C–36.6°C`):

| Config | Render Res | Output | SPD Path | FSR3 Median (p95 / p99) ms | `Accumulate` ms | FrameGen Median ms (`OFP` / `OFS` / `FI`) |
|---|---|---|---|---:|---:|---:|
| `quality` | 1280×720 | RGBA16F | smem | 9.335 (9.483 / 10.852) | 4.690 | — |
| `balanced` | 1129×635 | RGBA16F | smem | 8.800 (8.968 / 10.592) | 4.283 | — |
| `balanced` + quads | 1129×635 | RGBA16F | subgroup quads | 8.714 (8.885 / 10.564) | 4.283 | — |
| `performance` | 960×540 | RGBA16F | smem | 7.676 (7.835 / 9.424) | 4.277 | — |
| `ultra`* | 640×360 | RGBA16F | smem | 7.788 (7.828 / 10.044) | 5.953* | — |
| `balanced` + FG (before)* | 1129×635 | RGBA16F | smem | 12.273* (12.449 / 14.504) | 6.040* | 5.231* (0.313 / **2.790** / 2.126) |
| `balanced` + FG (after R1)* | 1129×635 | RGBA16F | smem | 12.315* (12.455 / 14.549) | 6.047* | **4.324*** (0.313 / **1.879** / 2.129) |
| `balanced` + FG (after R1)* | 1129×635 | RGBA8 | smem | 12.288* (12.451 / 14.561) | 6.043* | **3.893*** (0.255 / **1.877** / 1.757) |
| `balanced` + FG (after R2, `311deb1`) | 1129×635 | RGBA16F | **quads (auto)** | **7.974** (8.586 / 9.498) | 4.465 | **2.343** (0.193 / **0.823** / 1.316) |
| `balanced` + FG (after R2, `311deb1`) | 1129×635 | **RGBA8** | **quads (auto)** | **7.965** (8.256 / 9.391) | 4.471 | **2.142** (0.151 / **0.825** / 1.166) |
| `balanced` + FG (after R2, `311deb1`, `spd_quads=0`) | 1129×635 | RGBA8 | smem | 10.068 (11.494 / 11.935) | 4.281 | 2.606 (0.182 / 1.039 / 1.385) |
| `balanced` + FG (Tier 1, `1506020`) | 1129×635 | RGBA16F | **quads (auto)** | **7.893** (8.433 / 9.534) | **3.624** | **2.372** (0.237 / **0.805** / 1.326) |
| `balanced` + FG (Tier 1, `1506020`)* | 1129×635 | **RGBA8** | **quads (auto)** | 11.070* (11.163 / 13.224) | 5.114* | 3.129* (0.270 / 1.178 / 1.680) |
| `balanced` + FG (Tier 2, `91daf33`)* | 1129×635 | RGBA16F | **quads (auto)** | 15.266* (norm **7.910**) | 7.068* (norm 3.662) | 4.662* (norm 2.416: 0.233 / 0.830 / 1.351) |
| `balanced` + FG (Tier 3 / `-O` Prep, HEAD)* | 1129×635 | RGBA16F | **quads (auto)** | **10.988*** (norm **7.769**) | **5.128*** (norm **3.626**) | 3.491* (norm 2.468: 0.240 / 0.810 / 1.426) |

*\*Lower Adreno 735 DVFS clock (`Accumulate` ~6.04 ms vs ~4.28–4.47 ms boost on R1/R2; `PrepareInputs` `2.606` vs `1.881 ms`, ~`1.385×` slower clock on Tier 1 `RGBA8` run; `1.93×` slower on Tier 2 steady-clock run at `39.3°C`; **`1.4143×`** slower on Tier 3 run at `42.2°C`, anchored across unchanged passes `LumaPyramid` `1.4142×`, `ShadingChangePyramid` `1.4119×`, `LumaInstability` `1.4142×`, `Accumulate` `1.4151×`, `ClearSpdMips` `1.4159×`). All R2, Tier 1, Tier 2, and Tier 3 runs executed at `500/500 valid, 0 unavailable`.*

- **Subgroup quads (`debug.fsr3.spd_quads=1`, now auto-enabled when supported):** `LumaPyramid` `0.288 → 0.251 ms` (−12.8% clock-matched), `ShadingChangePyramid` `0.550 → 0.495 ms` (−10.0% clock-matched).
- **`OpticalFlowSearch` tap hoisting (R1, `99e55d5`):** cut texture fetches 448 → 240/pixel (−46.4%, bit-identical SAD); clock-matched sustained `OFS` dropped **2.790 → 1.879 ms (−32.7%, 1.48× speedup)**.
- **`OpticalFlowSearch` diamond L3 + cached L0 SAD (R2, `311deb1`):** cut texture fetches 240 → 160–176/pixel (−60.7% to −64.3% vs original); normalized `OFS/OFP` ratio dropped **8.91× (orig) → 6.00× (R1) → 4.26× (R2)** (**−52% total vs original**), landing at **0.823–0.825 ms** (`FrameGen Total` **2.142 ms** with `RGBA8`, **10.11 ms combined FSR3 + FrameGen**).
- **Tier 1 compact history & FP16 EPZS-lite (`1506020`):** splitting `INTERNAL_UPSCALED_COLOR_1/2` into `B10G11R11_UFLOAT_PACK32` + `R8_UNORM` lock dropped **`Accumulate` `4.465 → 3.624 ms` (−18.8%, −0.84 ms)** — reducing `Accumulate` from 56.0% to **45.9%** of FSR3 time (`PrepareInputs` `1.881 ms` + `PrepareReactivity` `1.146 ms` = `3.027 ms`, now 38.4% of FSR3). `OFS` median reached **`0.805 ms`** (`min 0.624 ms` with static early-out). WSI probe confirmed `displayTiming=yes`, `swapchainMaint1=yes` (`presentId`/`presentWait`/`presentTiming=no` on Adreno driver `0.762.1`).
- **Tier 2 probe & push descriptors (Adreno 735, driver `0.762.1`):** confirmed **`pushDesc=yes`** (`VK_KHR_push_descriptor` enabled and active across compute dispatches), **`qcomImgProc=yes`** (`VK_QCOM_image_processing` v1), `qcomImgProc2=no`, `localRead=no`, `asyncComputeQ=no`. Peak boost-clock `min_ms` samples in the `500/500` run reached `Accumulate` **`2.870 ms`**, `FSR3 Total` **`6.343 ms`**, `OFP` **`0.151 ms`**, `OFS` **`0.545 ms`**, `FI` **`1.015 ms`**, `FrameGen Total` **`1.774 ms`** (`~8.11 ms` combined at peak boost).
- **PrepareInputs/PrepareReactivity + selective `glslc -O` (Tier 3):** clock-normalized (`1.4143×` anchor) **`PrepareReactivity` dropped `1.146 → 1.015 ms` (−11.4%, −0.131 ms vs Tier 1; −13.2% vs Tier 2 `2.260 → 1.962 ms`)**, pushing **`FSR3 Total` to a new record `7.769 ms` (−1.57% vs Tier 1, −1.64% vs Tier 2)**. `PrepareInputs` stayed flat (`1.881 → 1.887 ms`, +0.3%). `FI` (`1.326 → 1.426 ms` vs Tier 1; shader unchanged since Tier 2) reflects Tier 2's added `uiColor` / 2-scale inpainting / `mvConflict` features (`min_ms` `1.363 ms` norm) plus thermal run variance (`42.2°C`).
  - **Empirical `glslc -O` rule on Adreno 735:** enabling `-O` on `prepare_reactivity_pass` and `prepare_inputs_pass` eliminated a `-O0` register-spill regression (`PrepareReactivity` `5.98 → 1.015 ms` norm, `PrepareInputs` `2.29 → 1.887 ms` norm), whereas enabling `-O` on `accumulate_pass` **regressed `Accumulate` +19.0%** (`5.129 → 6.104 ms` at identical `1.000×` clock). `shader_manifest.json` now controls `"optimize"` per pass (`true` for `prepare_inputs`/`prepare_reactivity`, `false` for `accumulate_pass`).
  - **Rejected experiment:** `10×10` LDS shared-memory tiles with `barrier()` in `PrepareInputs`/`PrepareReactivity` gave zero speedup on Adreno 735 (`3.569 → 3.586 ms`, `2.260 → 2.262 ms`) and were removed in favor of barrier-free L1 loads.

---

## Profiling Methodology & Query Invariants

- **Hardware timestamps:** `vkCmdWriteTimestamp` at `VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT` and `VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT`.
- **64-bit wraparound:** [`include/host/ffxm_gpu_timestamps.h`](../include/host/ffxm_gpu_timestamps.h) masks deltas `(e - s) & mask` across the queue family's valid bits (48 bits on Adreno).
- **Non-blocking reads:** `VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` (no `WAIT_BIT`), avoiding artificial pipeline stalls.
- **No partial substitution:** In [`samples/common/gpu_profiler.h`](../samples/common/gpu_profiler.h), all 7 compute pass pairs, 4 clear pairs, and total start/end (24 queries in `PER_PASS` mode) must be available. If any single query is missing, the entire frame is discarded (`unavailableCount_++`) — `0.0 ms` is never substituted.
- **Warmup preservation:** Incomplete warmup frames do not decrement the warmup counter.
- **Unit-tested:** Test 35 in [`tests/test_milestone2.cpp`](../tests/test_milestone2.cpp) checks partial query rejection, 48-bit wraparound, and stats accounting.

---

## Observed Anomaly: POCO F6 ~5 Hz Spike Cadence

During controlled runs on the POCO F6 (Adreno 735), total GPU time periodically jumped by ~0.89 ms (from ~8.58 ms to ~9.48 ms).

Analysis across 1,500 frames ([`anomaly_analysis.json`](../artifacts/gpu-profiling/controlled-comparison/anomaly_analysis.json)):
- **Periodicity:** Spikes happen every **23–25 frames** (avg 24.1 frames × 8.58 ms ≈ **206 ms / ~5 Hz**).
- **Mutual exclusion:** Only **one pass** per spiking frame absorbs the ~0.9 ms hit (mostly `PrepareInputs` [71%] or `Accumulate` [15%]).
- **Mi 11X unaffected:** No periodic spikes on Adreno 650 (StdDev 0.13 ms vs. 0.19 ms).

**Working hypothesis:** Likely Android SurfaceFlinger / Display HWC GPU preemption on a 5 Hz cadence on Android 16. Needs a Perfetto / ftrace capture to confirm for sure.

---

## Running Profiling Runs via ADB

```bash
adb shell setprop debug.fsr3.profiling diagnostic
adb shell setprop debug.fsr3.run 1
adb shell setprop debug.fsr3.warmup 200
adb shell setprop debug.fsr3.frames 500
adb shell setprop debug.fsr3.prefix diagnostic
# Optional: native | quality | balanced | performance | ultra
adb shell setprop debug.fsr3.quality balanced

adb shell am force-stop com.arm.asr.sample
adb logcat -c
adb shell am start -n com.arm.asr.sample/android.app.NativeActivity

adb exec-out run-as com.arm.asr.sample cat files/diagnostic.json > run_diagnostic.json
adb exec-out run-as com.arm.asr.sample cat files/diagnostic.csv > run_diagnostic.csv
```
