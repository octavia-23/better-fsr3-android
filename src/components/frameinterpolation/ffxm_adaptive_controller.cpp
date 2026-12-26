// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#include "host/ffxm_adaptive_controller.h"

#include <algorithm>
#include <cmath>
#include <new>

namespace arm {

namespace {

// Quality enum ordering: NATIVEAA (0) > QUALITY (1) > BALANCED (2) > PERFORMANCE (3) > ULTRA_PERFORMANCE (4).
// Higher numeric value = lower internal resolution / cheaper GPU cost.
bool isValidQualityMode(FfxmFsr3UpscalerQualityMode mode)
{
    return mode >= FFXM_FSR3UPSCALER_QUALITY_MODE_NATIVEAA &&
           mode <= FFXM_FSR3UPSCALER_QUALITY_MODE_ULTRA_PERFORMANCE;
}

FfxmAdaptiveControllerConfig sanitizeConfig(const FfxmAdaptiveControllerConfig& in)
{
    FfxmAdaptiveControllerConfig cfg = in;
    if (!std::isfinite(cfg.targetFrameTimeMs) || cfg.targetFrameTimeMs <= 0.0f) {
        cfg.targetFrameTimeMs = 8.333333f;
    }
    if (!std::isfinite(cfg.downgradeThresholdRatio) || cfg.downgradeThresholdRatio <= 0.5f) {
        cfg.downgradeThresholdRatio = 1.08f;
    }
    if (!std::isfinite(cfg.upgradeThresholdRatio) || cfg.upgradeThresholdRatio <= 0.1f) {
        cfg.upgradeThresholdRatio = 0.78f;
    }
    // Enforce hysteresis deadband so upgrade threshold stays strictly below downgrade threshold.
    if (cfg.upgradeThresholdRatio >= cfg.downgradeThresholdRatio - 0.05f) {
        cfg.upgradeThresholdRatio = std::max(0.1f, cfg.downgradeThresholdRatio - 0.10f);
    }
    if (!std::isfinite(cfg.emaAlpha) || cfg.emaAlpha <= 0.0f || cfg.emaAlpha > 1.0f) {
        cfg.emaAlpha = 0.15f;
    }
    cfg.minMultiplier = std::clamp(cfg.minMultiplier, 1u, 4u);
    cfg.maxMultiplier = std::clamp(cfg.maxMultiplier, cfg.minMultiplier, 4u);
    cfg.thermalModerateCapMultiplier = std::clamp(cfg.thermalModerateCapMultiplier, cfg.minMultiplier, cfg.maxMultiplier);
    if (!isValidQualityMode(cfg.minQualityMode)) {
        cfg.minQualityMode = FFXM_FSR3UPSCALER_QUALITY_MODE_ULTRA_PERFORMANCE;
    }
    if (!isValidQualityMode(cfg.maxQualityMode)) {
        cfg.maxQualityMode = FFXM_FSR3UPSCALER_QUALITY_MODE_QUALITY;
    }
    // Note: maxQualityMode (higher fidelity) has a SMALLER enum value than minQualityMode.
    if (cfg.maxQualityMode > cfg.minQualityMode) {
        std::swap(cfg.maxQualityMode, cfg.minQualityMode);
    }
    if (cfg.downgradeHysteresisFrames == 0u) cfg.downgradeHysteresisFrames = 10u;
    if (cfg.upgradeHysteresisFrames == 0u)   cfg.upgradeHysteresisFrames = 60u;
    return cfg;
}

} // namespace

struct FfxmAdaptiveController {
    FfxmAdaptiveControllerConfig config = {};
    uint32_t                     currentMultiplier = 2u;
    FfxmFsr3UpscalerQualityMode  currentQuality = FFXM_FSR3UPSCALER_QUALITY_MODE_BALANCED;
    float                        emaMs = 0.0f;
    bool                         hasSample = false;
    uint32_t                     overBudgetCount = 0u;
    uint32_t                     headroomCount = 0u;
    uint32_t                     cooldownRemaining = 0u;
};

static void resetState(FfxmAdaptiveController* c)
{
    c->currentMultiplier = c->config.maxMultiplier;
    c->currentQuality    = c->config.maxQualityMode;
    c->emaMs             = 0.0f;
    c->hasSample         = false;
    c->overBudgetCount   = 0u;
    c->headroomCount     = 0u;
    c->cooldownRemaining = 0u;
}

FfxmErrorCode ffxmAdaptiveControllerCreate(
    const FfxmAdaptiveControllerConfig* config,
    FfxmAdaptiveController** outController)
{
    FFXM_RETURN_ON_ERROR(config != nullptr, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(outController != nullptr, FFXM_ERROR_INVALID_POINTER);

    auto* ctrl = new (std::nothrow) FfxmAdaptiveController();
    if (!ctrl) {
        return FFXM_ERROR_OUT_OF_MEMORY;
    }
    ctrl->config = sanitizeConfig(*config);
    resetState(ctrl);
    *outController = ctrl;
    return FFXM_OK;
}

FfxmErrorCode ffxmAdaptiveControllerUpdate(
    FfxmAdaptiveController* c,
    float measuredFrameTimeMs,
    FfxmAdaptiveThermalStatus thermalStatus,
    FfxmAdaptiveDecision* outDecision)
{
    FFXM_RETURN_ON_ERROR(c != nullptr, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(outDecision != nullptr, FFXM_ERROR_INVALID_POINTER);

    const uint32_t prevMult = c->currentMultiplier;
    const FfxmFsr3UpscalerQualityMode prevQuality = c->currentQuality;

    if (std::isfinite(measuredFrameTimeMs) && measuredFrameTimeMs >= 0.0f) {
        if (!c->hasSample) {
            c->emaMs = measuredFrameTimeMs;
            c->hasSample = true;
        } else {
            c->emaMs = c->config.emaAlpha * measuredFrameTimeMs + (1.0f - c->config.emaAlpha) * c->emaMs;
        }
    }

    // 1. Thermal envelope override (immediate cap on downgrade, never lifts during cooldown).
    uint32_t thermalCapMult = c->config.maxMultiplier;
    bool thermalLimited = false;
    if (thermalStatus >= FFXM_ADAPTIVE_THERMAL_SEVERE && c->config.thermalSevereBypassFg) {
        thermalCapMult = c->config.minMultiplier;
        thermalLimited = true;
    } else if (thermalStatus >= FFXM_ADAPTIVE_THERMAL_MODERATE) {
        thermalCapMult = std::min(thermalCapMult, c->config.thermalModerateCapMultiplier);
        thermalLimited = true;
    }

    if (c->currentMultiplier > thermalCapMult) {
        c->currentMultiplier = thermalCapMult;
        c->overBudgetCount = 0u;
        c->headroomCount = 0u;
        c->cooldownRemaining = c->config.cooldownFrames;
    } else if (c->cooldownRemaining > 0u) {
        c->cooldownRemaining--;
    } else if (c->hasSample) {
        const float downLimit = c->config.targetFrameTimeMs * c->config.downgradeThresholdRatio;
        const float upLimit   = c->config.targetFrameTimeMs * c->config.upgradeThresholdRatio;

        if (c->emaMs > downLimit) {
            c->overBudgetCount++;
            c->headroomCount = 0u;
            if (c->overBudgetCount >= c->config.downgradeHysteresisFrames) {
                bool stepped = false;
                auto stepDownMult = [&]() {
                    if (c->currentMultiplier > c->config.minMultiplier) {
                        c->currentMultiplier--;
                        stepped = true;
                    }
                };
                auto stepDownQuality = [&]() {
                    if (c->currentQuality < c->config.minQualityMode) {
                        c->currentQuality = static_cast<FfxmFsr3UpscalerQualityMode>(static_cast<int>(c->currentQuality) + 1);
                        stepped = true;
                    }
                };
                if (c->config.shedMultiplierFirst) {
                    stepDownMult();
                    if (!stepped) stepDownQuality();
                } else {
                    stepDownQuality();
                    if (!stepped) stepDownMult();
                }
                c->overBudgetCount = 0u;
                if (stepped) c->cooldownRemaining = c->config.cooldownFrames;
            }
        } else if (c->emaMs < upLimit) {
            c->headroomCount++;
            c->overBudgetCount = 0u;
            if (c->headroomCount >= c->config.upgradeHysteresisFrames) {
                bool stepped = false;
                auto stepUpQuality = [&]() {
                    if (c->currentQuality > c->config.maxQualityMode) {
                        c->currentQuality = static_cast<FfxmFsr3UpscalerQualityMode>(static_cast<int>(c->currentQuality) - 1);
                        stepped = true;
                    }
                };
                auto stepUpMult = [&]() {
                    if (c->currentMultiplier < thermalCapMult) {
                        c->currentMultiplier++;
                        stepped = true;
                    }
                };
                // Recover in reverse order of shedding.
                if (c->config.shedMultiplierFirst) {
                    stepUpQuality();
                    if (!stepped) stepUpMult();
                } else {
                    stepUpMult();
                    if (!stepped) stepUpQuality();
                }
                c->headroomCount = 0u;
                if (stepped) c->cooldownRemaining = c->config.cooldownFrames;
            }
        } else {
            // Inside deadband: gently decay counters without oscillating.
            if (c->overBudgetCount > 0u) c->overBudgetCount--;
            if (c->headroomCount > 0u) c->headroomCount--;
        }
    }

    outDecision->fgMultiplier   = c->currentMultiplier;
    outDecision->qualityMode    = c->currentQuality;
    outDecision->changed        = (c->currentMultiplier != prevMult) || (c->currentQuality != prevQuality);
    outDecision->thermalLimited = thermalLimited;
    outDecision->emaFrameTimeMs = c->emaMs;
    return FFXM_OK;
}

FfxmErrorCode ffxmAdaptiveControllerReset(FfxmAdaptiveController* controller)
{
    FFXM_RETURN_ON_ERROR(controller != nullptr, FFXM_ERROR_INVALID_POINTER);
    resetState(controller);
    return FFXM_OK;
}

FfxmErrorCode ffxmAdaptiveControllerDestroy(FfxmAdaptiveController* controller)
{
    if (!controller) {
        return FFXM_OK;
    }
    delete controller;
    return FFXM_OK;
}

} // namespace arm
