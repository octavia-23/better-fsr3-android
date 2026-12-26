// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#pragma once

#if defined(__ANDROID__)
#	define VK_USE_PLATFORM_ANDROID_KHR 1
#elif defined(_WIN32)
#	define VK_USE_PLATFORM_WIN32_KHR 1
#   ifndef NOMINMAX
#       define NOMINMAX
#   endif
#endif
#include <vulkan/vulkan.h>

#include "swapchain_sync.h"
#include "host/ffxm_types.h"
#include "host/ffxm_error.h"
#include "host/ffxm_fsr3upscaler.h"
#include "host/ffxm_opticalflow.h"
#include "host/ffxm_frameinterpolation.h"
#include "host/ffxm_frame_pacer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

namespace arm {

/// SwapchainFrameGenerator: Mobile Swapchain Proxy Presenter
/// Manages 2:1 presentation pacing (1 Real Frame : 1 Interpolated Frame).
/// Coordinates Optical Flow, Frame Interpolation, and Vulkan presentation cadence.
class SwapchainFrameGenerator {
public:
    struct Config {
        bool     enabled              = true;
        uint32_t targetDisplayFps     = 120;           // 120 Hz presentation (e.g. 60 FPS engine -> 120 FPS display)
        uint64_t targetFrameTimeNs    = 8333333ull;    // 1,000,000,000 / targetDisplayFps (~8.333 ms)
        bool     enableGpuPacingLock  = true;          // Prevent CPU from drifting > 1 VSYNC ahead
        float    interpolationTime    = 0.5f;          // Sub-frame interpolation ratio [0.0, 1.0] (used when multiplier == 2)
        uint32_t multiplier           = 2;             // Total frame multiplier: 2 (2x), 3 (3x), or 4 (4x)
        bool     useDecoupledPacer    = false;         // Use library FfxmFramePacer thread when true
        FfxmFramePacingMode pacingMode = FFXM_FRAME_PACING_MODE_DISPLAY_TIMING;
    };

    struct Stats {
        uint64_t totalSourceFrames          = 0;
        uint64_t totalRealPresents          = 0;
        uint64_t totalInterpolatedPresents  = 0;
        uint64_t totalPresents              = 0;
        double   meanPresentationIntervalMs = 0.0;
        double   presentationVarianceMs2    = 0.0;
        double   presentationStdDevMs       = 0.0;
        double   presentationP99JitterMs    = 0.0;
        double   presentationMaxJitterMs    = 0.0;
        double   maxComputeOverheadMs       = 0.0;
        double   meanComputeOverheadMs      = 0.0;
        uint64_t totalPacingSleepNs         = 0;
        uint32_t pacingSleepCount           = 0;
    };

    struct TimingHooks {
        uint64_t (*getMonotonicTimeNs)() = nullptr;
        void (*sleepNs)(uint64_t ns) = nullptr;
    };

    struct FrameInput {
        FfxmCommandList commandList                   = nullptr;
        FfxmResource    currentRealFrameColor         = {};
        FfxmResource    dilatedDepth                  = {};
        FfxmResource    dilatedMotionVectors          = {};
        FfxmResource    reconstructedPrevNearestDepth = {};
        FfxmResource    interpolatedOutput            = {};
        FfxmResource    opticalFlowOutput             = {};
        bool            reset                         = false;
        float           frameTimeDeltaMs              = 16.666f;
    };

    struct FrameResult {
        bool          realFramePresented         = false;
        bool          interpolatedFramePresented = false;
        double        frameGenComputeOverheadMs  = 0.0;
        FfxmErrorCode status                     = FFXM_OK;
    };

    SwapchainFrameGenerator() = default;
    ~SwapchainFrameGenerator() { shutdownPacer(); }

    void shutdownPacer()
    {
        if (pacer_) {
            ffxmFramePacerDestroy(pacer_);
            pacer_ = nullptr;
        }
    }

    void init(SwapchainSync* sync,
              FfxmOpticalflowContext* ofContext = nullptr,
              FfxmFrameInterpolationContext* fiContext = nullptr)
    {
        init(sync, ofContext, fiContext, Config{});
    }

    void init(SwapchainSync* sync,
              FfxmOpticalflowContext* ofContext,
              FfxmFrameInterpolationContext* fiContext,
              const Config& config)
    {
        // Stop any active pacer thread BEFORE resetting state to prevent stats_/state races.
        shutdownPacer();
        sync_ = sync;
        ofContext_ = ofContext;
        fiContext_ = fiContext;
        setConfig(config);
        resetState();
        if (config_.useDecoupledPacer && sync_) {
            FfxmFramePacerDescription pd = {};
            pd.mode = config_.pacingMode;
            pd.targetDisplayFps = config_.targetDisplayFps;
            // Size queue to fit full MFG burst (e.g. 3x -> 3 items, 4x -> 4 items) without dropping.
            const uint32_t clampedMult = (config_.multiplier < 2u) ? 2u : (config_.multiplier > 4u ? 4u : config_.multiplier);
            pd.maxQueueDepth = clampedMult;
            pd.decoupledThread = true;
            pd.dropWhenFull = true;
            pd.callbacks.callbackUserData = this;
            pd.callbacks.presentFrame = [](const FfxmFramePacerItem* item, uint64_t, void* ud) -> FfxmErrorCode {
                auto* self = static_cast<SwapchainFrameGenerator*>(ud);
                uint32_t img = 0;
                if (!self->sync_ || !self->sync_->beginFrame(&img) || !self->sync_->endFrame(img)) {
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
                self->recordPresentationInterval();
                if (item->isInterpolated) {
                    self->stats_.totalInterpolatedPresents++;
                } else {
                    self->stats_.totalRealPresents++;
                }
                self->stats_.totalPresents++;
                return FFXM_OK;
            };
            ffxmFramePacerCreate(&pd, &pacer_);
        }
    }

    void setConfig(const Config& config)
    {
        config_ = config;
        if (config_.targetDisplayFps > 0) {
            config_.targetFrameTimeNs = 1000000000ull / config_.targetDisplayFps;
        } else {
            config_.targetFrameTimeNs = 8333333ull;
        }
    }

    const Config& config() const { return config_; }
    const Stats& stats() const { return stats_; }

    void setTimingHooks(const TimingHooks& hooks)
    {
        timingHooks_ = hooks;
    }

    void resetState()
    {
        stats_ = Stats();
        recentIntervalsNs_.clear();
        hasPreviousFrame_ = false;
        lastPresentTimeNs_ = 0;
        totalComputeOverheadMs_ = 0.0;
        computeSamples_ = 0;
    }

    /// Call on Android APP_CMD_PAUSE / lost swapchain so resume does not interpolate
    /// across stale history or inject a multi-second fake interval into jitter metrics.
    void onPause()
    {
        hasPreviousFrame_ = false;
        lastPresentTimeNs_ = 0;
        recentIntervalsNs_.clear();
    }

    FrameResult processFrame(const FrameInput& input)
    {
        FrameResult result{};
        stats_.totalSourceFrames++;

        if (!sync_) {
            result.status = FFXM_ERROR_INVALID_POINTER;
            return result;
        }

        // Disabled mode: simple 1:1 real frame presentation
        if (!config_.enabled) {
            uint32_t imgIndex = 0;
            if (!sync_->beginFrame(&imgIndex)) {
                result.status = FFXM_ERROR_BACKEND_API_ERROR;
                return result;
            }
            if (!sync_->endFrame(imgIndex)) {
                result.status = FFXM_ERROR_BACKEND_API_ERROR;
                return result;
            }
            stats_.totalRealPresents++;
            stats_.totalPresents++;
            result.realFramePresented = true;
            result.status = FFXM_OK;
            return result;
        }

        // Camera cut / reset frame or first frame: cannot interpolate without prior frame
        if (input.reset || !hasPreviousFrame_) {
            uint32_t imgIndex = 0;
            if (!sync_->beginFrame(&imgIndex)) {
                result.status = FFXM_ERROR_BACKEND_API_ERROR;
                return result;
            }
            if (!sync_->endFrame(imgIndex)) {
                result.status = FFXM_ERROR_BACKEND_API_ERROR;
                return result;
            }
            stats_.totalRealPresents++;
            stats_.totalPresents++;
            hasPreviousFrame_ = true;
            lastPresentTimeNs_ = nowNs();
            result.realFramePresented = true;
            result.status = FFXM_OK;
            return result;
        }

        // -------------------------------------------------------------
        // Clean 2:1 Presentation Sequence (1 Real : 1 Interpolated)
        // -------------------------------------------------------------

        // 1. Generate Interpolated Frame
        uint64_t tStartCompute = nowNs();

        // Dispatch Optical Flow if context provided
        if (ofContext_ && input.commandList && input.currentRealFrameColor.resource && input.opticalFlowOutput.resource) {
            FfxmOpticalflowDispatchDescription ofDesc = {};
            ofDesc.commandList = input.commandList;
            ofDesc.color = input.currentRealFrameColor;
            ofDesc.opticalFlowVector = input.opticalFlowOutput;
            ofDesc.reset = false;
            FfxmErrorCode err = ffxmOpticalflowContextDispatch(ofContext_, &ofDesc);
            if (err != FFXM_OK) {
                result.status = err;
                // Fall back gracefully to real-only presentation
                presentRealOnly(result);
                return result;
            }
        }

        const uint32_t mult = (config_.multiplier < 2u) ? 2u : (config_.multiplier > 4u ? 4u : config_.multiplier);
        const uint32_t interpCount = mult - 1u;

        // Dispatch Frame Interpolation (1x for 2x FG, 2x for 3x MFG, 3x for 4x MFG)
        if (fiContext_ && input.commandList &&
            input.currentRealFrameColor.resource &&
            input.interpolatedOutput.resource &&
            input.dilatedDepth.resource &&
            input.dilatedMotionVectors.resource &&
            input.reconstructedPrevNearestDepth.resource)
        {
            for (uint32_t k = 1u; k <= interpCount; ++k) {
                FfxmFrameInterpolationDispatchDescription fiDesc = {};
                fiDesc.commandList = input.commandList;
                fiDesc.currentBackBuffer = input.currentRealFrameColor;
                fiDesc.currentInterpolatedOutput = input.interpolatedOutput;
                fiDesc.opticalFlowVector = input.opticalFlowOutput;
                fiDesc.dilatedDepth = input.dilatedDepth;
                fiDesc.dilatedMotionVectors = input.dilatedMotionVectors;
                fiDesc.reconstructedPrevNearestDepth = input.reconstructedPrevNearestDepth;
                fiDesc.interpolationTime = (mult == 2u) ? config_.interpolationTime
                                                        : (static_cast<float>(k) / static_cast<float>(mult));
                fiDesc.reset = false;
                fiDesc.skipHistoryUpdate = (k < interpCount);
                FfxmErrorCode err = ffxmFrameInterpolationContextDispatch(fiContext_, &fiDesc);
                if (err != FFXM_OK) {
                    result.status = err;
                    // Reset history tracking so the next frame does not blend against a half-committed MFG pair.
                    hasPreviousFrame_ = false;
                    lastPresentTimeNs_ = 0;
                    presentRealOnly(result);
                    return result;
                }
            }
        }

        uint64_t tEndCompute = nowNs();
        double overheadMs = (tEndCompute >= tStartCompute) ? (double)(tEndCompute - tStartCompute) * 1e-6 : 0.0;
        result.frameGenComputeOverheadMs = overheadMs;
        totalComputeOverheadMs_ += overheadMs;
        computeSamples_++;
        stats_.meanComputeOverheadMs = totalComputeOverheadMs_ / (double)computeSamples_;
        if (overheadMs > stats_.maxComputeOverheadMs) {
            stats_.maxComputeOverheadMs = overheadMs;
        }

        // 2 & 3. Present Interpolated + Real frames (decoupled pacer thread or synchronous fallback)
        if (pacer_) {
            FfxmErrorCode lastErr = FFXM_OK;
            bool anyInterp = false;
            for (uint32_t k = 0u; k < interpCount; ++k) {
                FfxmFramePacerItem interpItem = { stats_.totalSourceFrames, true, nullptr };
                FfxmErrorCode errI = ffxmFramePacerSubmit(pacer_, &interpItem);
                if (errI == FFXM_OK) anyInterp = true;
                else if (lastErr == FFXM_OK) lastErr = errI;
            }
            FfxmFramePacerItem realItem = { stats_.totalSourceFrames, false, nullptr };
            FfxmErrorCode errR = ffxmFramePacerSubmit(pacer_, &realItem);
            if (errR != FFXM_OK && lastErr == FFXM_OK) lastErr = errR;
            result.interpolatedFramePresented = anyInterp;
            result.realFramePresented = (errR == FFXM_OK);
            result.status = lastErr;
            return result;
        }

        // 2. Pace & Present Interpolated Frames
        for (uint32_t k = 0u; k < interpCount; ++k) {
            paceToNextCadenceTick();
            uint32_t interpImageIndex = 0;
            if (!sync_->beginFrame(&interpImageIndex) || !sync_->endFrame(interpImageIndex)) {
                lastPresentTimeNs_ = 0;
                result.status = FFXM_ERROR_BACKEND_API_ERROR;
                return result;
            }
            recordPresentationInterval();
            stats_.totalInterpolatedPresents++;
            stats_.totalPresents++;
            result.interpolatedFramePresented = true;
        }

        // 3. Pace & Present Real Frame (Slot 2 of 2:1 sequence)
        paceToNextCadenceTick();

        uint32_t realImageIndex = 0;
        if (!sync_->beginFrame(&realImageIndex)) {
            lastPresentTimeNs_ = 0;
            result.status = FFXM_ERROR_BACKEND_API_ERROR;
            return result;
        }
        if (!sync_->endFrame(realImageIndex)) {
            lastPresentTimeNs_ = 0;
            result.status = FFXM_ERROR_BACKEND_API_ERROR;
            return result;
        }
        recordPresentationInterval();
        stats_.totalRealPresents++;
        stats_.totalPresents++;
        result.realFramePresented = true;

        result.status = FFXM_OK;
        return result;
    }

private:
    void presentRealOnly(FrameResult& result)
    {
        uint32_t img = 0;
        if (sync_->beginFrame(&img) && sync_->endFrame(img)) {
            stats_.totalRealPresents++;
            stats_.totalPresents++;
            recordPresentationInterval();
            result.realFramePresented = true;
        }
    }

    uint64_t nowNs() const
    {
        if (timingHooks_.getMonotonicTimeNs) {
            return timingHooks_.getMonotonicTimeNs();
        }
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void doSleepNs(uint64_t ns)
    {
        if (ns == 0) return;
        stats_.totalPacingSleepNs += ns;
        stats_.pacingSleepCount++;
        if (timingHooks_.sleepNs) {
            timingHooks_.sleepNs(ns);
        } else {
            std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
        }
    }

    void paceToNextCadenceTick()
    {
        if (!config_.enableGpuPacingLock || config_.targetFrameTimeNs == 0 || lastPresentTimeNs_ == 0) {
            return;
        }
        uint64_t currentTimeNs = nowNs();
        uint64_t elapsedNs = (currentTimeNs > lastPresentTimeNs_) ? (currentTimeNs - lastPresentTimeNs_) : 0;
        if (elapsedNs < config_.targetFrameTimeNs) {
            uint64_t sleepNs = config_.targetFrameTimeNs - elapsedNs;
            doSleepNs(sleepNs);
        }
    }

    void recordPresentationInterval()
    {
        uint64_t currentTimeNs = nowNs();
        if (lastPresentTimeNs_ > 0) {
            uint64_t deltaNs = (currentTimeNs >= lastPresentTimeNs_) ? (currentTimeNs - lastPresentTimeNs_) : 0;
            double deltaMs = (double)deltaNs * 1e-6;

            recentIntervalsNs_.push_back(deltaNs);
            if (recentIntervalsNs_.size() > 240) {
                recentIntervalsNs_.erase(recentIntervalsNs_.begin());
            }

            size_t n = recentIntervalsNs_.size();
            double sumMs = 0.0;
            std::vector<double> jittersMs;
            jittersMs.reserve(n);
            double targetMs = (double)config_.targetFrameTimeNs * 1e-6;

            for (uint64_t intNs : recentIntervalsNs_) {
                double intMs = (double)intNs * 1e-6;
                sumMs += intMs;
                double jitter = std::fabs(intMs - targetMs);
                jittersMs.push_back(jitter);
            }

            stats_.meanPresentationIntervalMs = sumMs / (double)n;

            double sumSqDiff = 0.0;
            for (uint64_t intNs : recentIntervalsNs_) {
                double intMs = (double)intNs * 1e-6;
                double diff = intMs - stats_.meanPresentationIntervalMs;
                sumSqDiff += diff * diff;
            }
            stats_.presentationVarianceMs2 = sumSqDiff / (double)n;
            stats_.presentationStdDevMs = std::sqrt(stats_.presentationVarianceMs2);

            std::sort(jittersMs.begin(), jittersMs.end());
            if (!jittersMs.empty()) {
                size_t idx99 = (size_t)std::ceil(0.99 * n) - 1;
                stats_.presentationP99JitterMs = jittersMs[(std::min)(idx99, n - 1)];
                stats_.presentationMaxJitterMs = jittersMs.back();
            }
        }
        lastPresentTimeNs_ = nowNs();
    }

    SwapchainSync*                 sync_                  = nullptr;
    FfxmOpticalflowContext*        ofContext_             = nullptr;
    FfxmFrameInterpolationContext* fiContext_             = nullptr;
    FfxmFramePacer*                pacer_                 = nullptr;
    Config                         config_;
    Stats                          stats_;
    TimingHooks                    timingHooks_;
    bool                           hasPreviousFrame_      = false;
    uint64_t                       lastPresentTimeNs_     = 0;
    double                         totalComputeOverheadMs_= 0.0;
    uint64_t                       computeSamples_        = 0;
    std::vector<uint64_t>          recentIntervalsNs_;
};

} // namespace arm
