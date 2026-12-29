// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#pragma once

#include "host/ffxm_opticalflow.h"
#include <cstdint>

namespace arm {

struct OpticalflowConstants {
    int32_t  iResolution[2];
    float    fInvResolution[2];
    uint32_t uFrameIndex;
    float    fSceneChangeThreshold;
    uint32_t uReset;
    uint32_t padding;
};

enum FfxmOpticalflowPermutationBits : uint32_t {
    FFXM_OF_PERM_RG8_PYRAMID = (1u << 0),
    FFXM_OF_PERM_HDR         = (1u << 1),
};

struct FfxmOpticalflowContext_Private {
    FfxmInterface                      backendInterface;
    FfxmOpticalflowContextDescription  contextDescription;
    uint32_t                           effectContextId;
    uint32_t                           frameIndex;
    uint32_t                           quarterWidth;
    uint32_t                           quarterHeight;
    uint32_t                           historyIndex;
    bool                               useRg8Pyramid;
    bool                               firstExecution;
    // Ping-pong pyramids: [1 - historyIndex] receives this frame (writeonly), [historyIndex] supplies prev luma SRV.
    FfxmResourceInternal               opticalFlowPyramid[2];
    // Ping-pong 1/4-res optical flow vectors for EPZS-lite temporal predictor.
    FfxmResourceInternal               prevOpticalFlow[2];
    FfxmResourceInternal               sceneChangeHist;
    FfxmResourceInternal               globalMotion;
    FfxmPipelineState                  pipelinePrepare;
    FfxmPipelineState                  pipelineGlobal;
    FfxmPipelineState                  pipelineSearch;
    FfxmConstantBuffer                 constantBuffer;
};

static_assert(sizeof(FfxmOpticalflowContext_Private) <= sizeof(FfxmOpticalflowContext),
              "FfxmOpticalflowContext size is too small for private context");

} // namespace arm
