// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#pragma once

#include "ffxm_types.h"
#include "ffxm_error.h"
#include "ffxm_interface.h"

namespace arm {

#if !defined(FFXM_ALIGNAS)
#if defined(__cplusplus)
#define FFXM_ALIGNAS(x) alignas(x)
#elif defined(_MSC_VER)
#define FFXM_ALIGNAS(x) __declspec(align(x))
#elif defined(__GNUC__) || defined(__clang__)
#define FFXM_ALIGNAS(x) __attribute__((aligned(x)))
#else
#define FFXM_ALIGNAS(x)
#endif
#endif

#if defined(__cplusplus)
extern "C" {
#endif

#define FFXM_FRAMEINTERPOLATION_CONTEXT_SIZE 65536

typedef enum FfxmFrameInterpolationInitializationFlagBits {
    FFXM_FRAMEINTERPOLATION_ENABLE_HDR = (1 << 0),
    FFXM_FRAMEINTERPOLATION_ENABLE_HALF_PRECISION = (1 << 1),
    /// Current back buffer and its history use RGBA8 UNORM. Output defaults to RGBA16F.
    FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER = (1 << 2),
    /// Use an RGBA8 UNORM destination for SDR interpolation. Independent of back buffer storage.
    FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT = (1 << 3),
    /// Opt-in flag allowing callers to schedule Optical Flow / Frame Interpolation on a dedicated
    /// async compute queue when available (default off on mobile to avoid ALU contention).
    FFXM_FRAMEINTERPOLATION_ENABLE_ASYNC_COMPUTE = (1 << 4)
} FfxmFrameInterpolationInitializationFlagBits;

typedef enum FfxmFrameInterpolationPass {
    FFXM_FRAMEINTERPOLATION_PASS_INTERPOLATE = 0, ///< Bidirectional frame interpolation pass
    FFXM_FRAMEINTERPOLATION_PASS_COUNT       = 1
} FfxmFrameInterpolationPass;

typedef struct FfxmFrameInterpolationContextDescription {
    uint32_t         flags;
    FfxmDimensions2D maxDisplaySize;
    FfxmInterface    backendInterface;
} FfxmFrameInterpolationContextDescription;

typedef enum FfxmFrameInterpolationDepthFlagBits {
    /// Device depth is inverted [1..0] (reversed-Z).
    FFXM_FRAMEINTERPOLATION_DEPTH_INVERTED = (1 << 0),
    /// Device depth uses an infinite far plane.
    FFXM_FRAMEINTERPOLATION_DEPTH_INFINITE = (1 << 1)
} FfxmFrameInterpolationDepthFlagBits;

typedef struct FfxmFrameInterpolationDispatchDescription {
    FfxmCommandList  commandList;
    FfxmResource     currentBackBuffer;
    FfxmResource     currentInterpolatedOutput;
    FfxmResource     opticalFlowVector;
    FfxmResource     dilatedDepth;
    FfxmResource     dilatedMotionVectors;
    FfxmResource     reconstructedPrevNearestDepth;
    /// Optional HUD-less scene color (same size/format as currentBackBuffer). When supplied,
    /// UI only appears in interpolated frames once, from currentBackBuffer, without warping or ghosting.
    FfxmResource     hudLessColor;
    /// Optional 1x1 R32_UINT scene-change tile counter produced by optical flow.
    FfxmResource     sceneChangeDetection;
    float            interpolationTime; // [0.0, 1.0], typical 0.5
    bool             reset;
    /// Camera near/far planes for depth linearization. If cameraNear <= 0, normalized depth is assumed.
    float            cameraNear;
    float            cameraFar;
    uint32_t         depthFlags; // Combination of FfxmFrameInterpolationDepthFlagBits
    /// When true, interpolates using the current (prev, curr) history pair without overwriting
    /// historyColor or advancing historyIndex. Set true on intermediate frames of 3x/4x MFG
    /// (e.g. t=1/3 for 3x; t=0.25, 0.50 for 4x), and false on the final generated frame.
    bool             skipHistoryUpdate;
    /// Optional external previous-frame HUD-less color (same size/format as currentBackBuffer).
    /// When supplied, FrameInterpolation binds it directly as the previous frame and skips
    /// writing to its internal history buffer (zero-copy history ping-pong).
    FfxmResource     prevHudLessColor;
    /// Optional premultiplied RGBA UI/HUD overlay (same size as currentBackBuffer).
    /// When supplied, it is composited strictly over the interpolated scene (`scene * (1 - a) + rgb`),
    /// avoiding dark/translucent HUD ghosting from the fallback `max(currWithUi - currScene, 0)` delta.
    FfxmResource     uiColor;
} FfxmFrameInterpolationDispatchDescription;

typedef struct FFXM_ALIGNAS(8) FfxmFrameInterpolationContext {
    uint32_t data[FFXM_FRAMEINTERPOLATION_CONTEXT_SIZE];
} FfxmFrameInterpolationContext;

FFXM_API FfxmErrorCode ffxmFrameInterpolationContextCreate(
    FfxmFrameInterpolationContext* context,
    const FfxmFrameInterpolationContextDescription* contextDescription);

FFXM_API FfxmErrorCode ffxmFrameInterpolationContextDispatch(
    FfxmFrameInterpolationContext* context,
    const FfxmFrameInterpolationDispatchDescription* dispatchDescription);

FFXM_API FfxmErrorCode ffxmFrameInterpolationContextDestroy(
    FfxmFrameInterpolationContext* context);

#if defined(__cplusplus)
}
#endif

} // namespace arm
