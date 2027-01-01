// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#pragma once

#include "ffxm_types.h"
#include "ffxm_error.h"

#include <stdint.h>

namespace arm
{

#if defined(__cplusplus)
extern "C" {
#endif

/// Presentation timing backend selection for decoupled Frame Generation pacing.
typedef enum FfxmFramePacingMode {
    /// Portable monotonic clock fallback (sleep until desired present slot).
    FFXM_FRAME_PACING_MODE_MONOTONIC = 0,
    /// Uses VK_GOOGLE_display_timing actual present feedback to lock desiredPresentTimeNs
    /// to integer display refresh slots without CPU drift.
    FFXM_FRAME_PACING_MODE_DISPLAY_TIMING = 1,
    /// Callback-driven VSYNC pacing (Android AChoreographer or Swappy tick callback).
    FFXM_FRAME_PACING_MODE_CHOREOGRAPHER = 2,
} FfxmFramePacingMode;

/// One present slot pushed onto the decoupled presentation queue.
typedef struct FfxmFramePacerItem {
    uint64_t frameId;               ///< Caller-assigned monotonic source frame ID.
    bool     isInterpolated;        ///< True for interpolated slot, false for real frame slot.
    void*    userData;              ///< Opaque caller handle (e.g. swapchain image / fence bundle).
} FfxmFramePacerItem;

/// Pluggable display-timing and presentation callbacks.
/// Any timing callback left NULL falls back cleanly to std::chrono::steady_clock.
typedef struct FfxmFramePacerCallbacks {
    /// Optional monotonic clock source in nanoseconds.
    uint64_t (*getMonotonicTimeNs)(void* callbackUserData);
    /// Optional dynamic display refresh period query in nanoseconds (e.g. 8,333,333 for 120 Hz).
    uint64_t (*getRefreshPeriodNs)(void* callbackUserData);
    /// Optional VK_GOOGLE_display_timing feedback: actual present timestamp of the most
    /// recently completed frame (return 0 if no new timing sample is available).
    uint64_t (*getLastPresentTimestampNs)(void* callbackUserData);
    /// Optional VSYNC wait callback (AChoreographer / Swappy). Receives target present timestamp.
    void (*waitForVsync)(uint64_t targetPresentTimeNs, void* callbackUserData);
    /// Required present callback invoked on the decoupled present thread (or caller thread
    /// when decoupledThread == false). Receives the computed desiredPresentTimeNs.
    FfxmErrorCode (*presentFrame)(
        const FfxmFramePacerItem* item,
        uint64_t desiredPresentTimeNs,
        void* callbackUserData);
    /// Opaque context pointer forwarded to all callbacks.
    void* callbackUserData;
} FfxmFramePacerCallbacks;

/// Configuration for FfxmFramePacer.
typedef struct FfxmFramePacerDescription {
    FfxmFramePacingMode     mode;
    uint32_t                targetDisplayFps;   ///< Fallback refresh rate when getRefreshPeriodNs is NULL/0.
    uint32_t                maxQueueDepth;      ///< Bounded queue capacity (1..8; default 2 if 0).
    bool                    decoupledThread;    ///< Spawn a dedicated present thread when true.
    bool                    dropWhenFull;       ///< If true, drop interpolated items first; if the queue holds only real frames, drops the incoming real frame instead of blocking.
    FfxmFramePacerCallbacks callbacks;
} FfxmFramePacerDescription;

/// Live telemetry snapshot from FfxmFramePacer.
typedef struct FfxmFramePacerStats {
    uint64_t submittedReal;
    uint64_t submittedInterpolated;
    uint64_t presentedReal;
    uint64_t presentedInterpolated;
    uint64_t droppedFrames;
    uint64_t lastDesiredPresentTimeNs;
    double   meanPresentIntervalMs;
    double   maxJitterMs;
    uint32_t pendingQueueDepth;
} FfxmFramePacerStats;

/// Opaque handle to a frame pacer instance.
typedef struct FfxmFramePacer FfxmFramePacer;

/// Create and initialize a frame pacer instance.
FFXM_API FfxmErrorCode ffxmFramePacerCreate(
    const FfxmFramePacerDescription* desc,
    FfxmFramePacer** outPacer);

/// Destroy a frame pacer instance, flushing/joining any decoupled present thread cleanly.
FFXM_API FfxmErrorCode ffxmFramePacerDestroy(FfxmFramePacer* pacer);

/// Submit a real or interpolated frame slot for paced presentation.
/// When decoupledThread is true, returns immediately unless the bounded queue is full
/// and dropWhenFull is false.
FFXM_API FfxmErrorCode ffxmFramePacerSubmit(
    FfxmFramePacer* pacer,
    const FfxmFramePacerItem* item);

/// Block until all currently queued items have been presented.
FFXM_API FfxmErrorCode ffxmFramePacerFlush(FfxmFramePacer* pacer);

/// Read a thread-safe snapshot of current pacing statistics.
FFXM_API FfxmErrorCode ffxmFramePacerGetStats(
    const FfxmFramePacer* pacer,
    FfxmFramePacerStats* outStats);

#if defined(__cplusplus)
}
#endif

} // namespace arm
