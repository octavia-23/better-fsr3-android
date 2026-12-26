// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#pragma once

#include "ffxm_types.h"
#include "ffxm_error.h"
#include "ffxm_fsr3upscaler.h"

namespace arm {

#if defined(__cplusplus)
extern "C" {
#endif

/// Mirrors Android AThermalStatus values so callers can pass thermal telemetry directly.
typedef enum FfxmAdaptiveThermalStatus {
    FFXM_ADAPTIVE_THERMAL_NONE      = 0,
    FFXM_ADAPTIVE_THERMAL_LIGHT     = 1,
    FFXM_ADAPTIVE_THERMAL_MODERATE  = 2,
    FFXM_ADAPTIVE_THERMAL_SEVERE    = 3,
    FFXM_ADAPTIVE_THERMAL_CRITICAL  = 4,
    FFXM_ADAPTIVE_THERMAL_EMERGENCY = 5,
    FFXM_ADAPTIVE_THERMAL_SHUTDOWN  = 6
} FfxmAdaptiveThermalStatus;

typedef struct FfxmAdaptiveControllerConfig {
    float                       targetFrameTimeMs;            ///< Budget per frame (e.g. 8.333 for 120 Hz, 16.666 for 60 Hz).
    float                       downgradeThresholdRatio;      ///< EMA / target ratio triggering downgrade (default 1.08).
    float                       upgradeThresholdRatio;        ///< EMA / target ratio triggering upgrade (default 0.78).
    float                       emaAlpha;                     ///< Smoothing factor in (0, 1] (default 0.15).
    uint32_t                    downgradeHysteresisFrames;    ///< Consecutive over-budget frames before downgrade (default 10).
    uint32_t                    upgradeHysteresisFrames;      ///< Consecutive headroom frames before upgrade (default 60).
    uint32_t                    cooldownFrames;               ///< Minimum frames between consecutive transitions (default 30).
    uint32_t                    minMultiplier;                ///< Lowest FG multiplier allowed (1 = FG bypassed).
    uint32_t                    maxMultiplier;                ///< Highest FG multiplier allowed (1..4).
    FfxmFsr3UpscalerQualityMode minQualityMode;               ///< Lowest quality preset allowed (e.g. ULTRA_PERFORMANCE).
    FfxmFsr3UpscalerQualityMode maxQualityMode;               ///< Highest quality preset allowed (e.g. QUALITY).
    uint32_t                    thermalModerateCapMultiplier; ///< Cap multiplier when thermal == MODERATE (default 2).
    bool                        thermalSevereBypassFg;        ///< Drop multiplier to 1x immediately when thermal >= SEVERE.
    bool                        shedMultiplierFirst;          ///< True: step down FG before quality; false: quality first.
} FfxmAdaptiveControllerConfig;

typedef struct FfxmAdaptiveDecision {
    uint32_t                    fgMultiplier;
    FfxmFsr3UpscalerQualityMode qualityMode;
    bool                        changed;
    bool                        thermalLimited;
    float                       emaFrameTimeMs;
} FfxmAdaptiveDecision;

typedef struct FfxmAdaptiveController FfxmAdaptiveController;

FFXM_API FfxmErrorCode ffxmAdaptiveControllerCreate(
    const FfxmAdaptiveControllerConfig* config,
    FfxmAdaptiveController** outController);

FFXM_API FfxmErrorCode ffxmAdaptiveControllerUpdate(
    FfxmAdaptiveController* controller,
    float measuredFrameTimeMs,
    FfxmAdaptiveThermalStatus thermalStatus,
    FfxmAdaptiveDecision* outDecision);

FFXM_API FfxmErrorCode ffxmAdaptiveControllerReset(
    FfxmAdaptiveController* controller);

FFXM_API FfxmErrorCode ffxmAdaptiveControllerDestroy(
    FfxmAdaptiveController* controller);

#if defined(__cplusplus)
}
#endif

} // namespace arm
