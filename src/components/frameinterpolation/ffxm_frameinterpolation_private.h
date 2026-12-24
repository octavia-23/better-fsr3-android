// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#pragma once

#include "host/ffxm_frameinterpolation.h"
#include <cstdint>

namespace arm {

struct FrameInterpolationConstants {
    int32_t  iDisplaySize[2];
    float    fInvDisplaySize[2];
    float    fInterpolationTime;
    uint32_t uReset;
    float    fDepthThreshold;
    float    fMotionScale;
    float    fDepthLinearA;
    float    fDepthLinearB;
    uint32_t uHudLessValid;
    uint32_t uSceneChangeValid;
    uint32_t uSceneChangeThreshold;
    uint32_t uSkipHistoryUpdate;
};

struct FfxmFrameInterpolationContext_Private {
    FfxmInterface                                backendInterface;
    FfxmFrameInterpolationContextDescription     contextDescription;
    uint32_t                                     effectContextId;
    uint32_t                                     frameIndex;
    bool                                         firstExecution;
    uint32_t                                     historyIndex;
    // Ping-pong history: [historyIndex] is previous frame, [1 - historyIndex] receives this frame.
    FfxmResourceInternal                         historyColor[2];
    FfxmPipelineState                            pipelineInterpolate;
    FfxmConstantBuffer                           constantBuffer;
};

static_assert(sizeof(FfxmFrameInterpolationContext_Private) <= sizeof(FfxmFrameInterpolationContext),
              "FfxmFrameInterpolationContext size is too small for private context");

} // namespace arm
