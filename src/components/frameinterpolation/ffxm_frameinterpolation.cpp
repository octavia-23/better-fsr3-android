// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#include "ffxm_frameinterpolation_private.h"
#include "host/ffxm_assert.h"
#include "host/ffxm_util.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <cwchar>

namespace arm {

FfxmErrorCode ffxmFrameInterpolationContextCreate(
    FfxmFrameInterpolationContext* context,
    const FfxmFrameInterpolationContextDescription* contextDescription)
{
    FFXM_RETURN_ON_ERROR(context, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(contextDescription, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(contextDescription->backendInterface.fpGetDeviceCapabilities, FFXM_ERROR_INCOMPLETE_INTERFACE);
    FFXM_RETURN_ON_ERROR(contextDescription->backendInterface.fpCreateBackendContext, FFXM_ERROR_INCOMPLETE_INTERFACE);
    FFXM_RETURN_ON_ERROR(contextDescription->backendInterface.fpDestroyBackendContext, FFXM_ERROR_INCOMPLETE_INTERFACE);

    if ((contextDescription->flags & FFXM_FRAMEINTERPOLATION_ENABLE_HDR) &&
        (contextDescription->flags & FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT))
        return FFXM_ERROR_INVALID_ARGUMENT;

    if (contextDescription->maxDisplaySize.width == 0 || contextDescription->maxDisplaySize.height == 0) {
        return FFXM_ERROR_INVALID_ARGUMENT;
    }

    std::memset(context, 0, sizeof(FfxmFrameInterpolationContext));
    auto* priv = reinterpret_cast<FfxmFrameInterpolationContext_Private*>(context);
    priv->backendInterface = contextDescription->backendInterface;
    priv->contextDescription = *contextDescription;
    priv->effectContextId = 0;
    priv->frameIndex = 0;
    priv->firstExecution = true;
    priv->historyColor[0].internalIndex = -1;
    priv->historyColor[1].internalIndex = -1;
    priv->historyIndex = 0;

    // 1. Create backend context FIRST so backend state is initialized
    FfxmErrorCode err = priv->backendInterface.fpCreateBackendContext(&priv->backendInterface, &priv->effectContextId);
    if (err != FFXM_OK) {
        return err;
    }

    // 2. Query device capabilities from initialized backend context
    FfxmDeviceCapabilities caps = {};
    err = priv->backendInterface.fpGetDeviceCapabilities(&priv->backendInterface, &caps);
    if (err != FFXM_OK) {
        priv->backendInterface.fpDestroyBackendContext(&priv->backendInterface, priv->effectContextId);
        return err;
    }

    if (!caps.fp16Supported) {
        priv->backendInterface.fpDestroyBackendContext(&priv->backendInterface, priv->effectContextId);
        return FFXM_ERROR_UNSUPPORTED_DEVICE;
    }

    // 3. Allocate compact ping-pong history resources with transactional rollback.
    //    History holds HUD-less scene color (alpha channel is never read), so SDR paths
    //    use RGBA8_UNORM and HDR paths use B10G11R11_UFLOAT_PACK32 when storage-supported
    //    (50% bandwidth savings vs RGBA16F), falling back to RGBA16F otherwise.
    FfxmSurfaceFormat historySurfaceFormat = FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    uint32_t fiPermFlags = (contextDescription->flags & FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT)
        ? FFXM_FI_PERM_RGBA8_OUTPUT : 0u;
    if (contextDescription->flags & (FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT | FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER)) {
        historySurfaceFormat = FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM;
        priv->historyFormat = FFXM_FI_HISTORY_FORMAT_RGBA8;
        fiPermFlags |= FFXM_FI_PERM_HISTORY_RGBA8;
    } else if (caps.r11g11b10StorageSupported) {
        historySurfaceFormat = FFXM_SURFACE_FORMAT_R11G11B10_FLOAT;
        priv->historyFormat = FFXM_FI_HISTORY_FORMAT_R11G11B10F;
        fiPermFlags |= FFXM_FI_PERM_HISTORY_R11G11B10F;
    } else {
        priv->historyFormat = FFXM_FI_HISTORY_FORMAT_RGBA16F;
    }

    if (priv->backendInterface.fpCreateResource) {
        FfxmCreateResourceDescription resDesc = {};
        resDesc.heapType = FFXM_HEAP_TYPE_DEFAULT;
        resDesc.resourceDescription.type = FFXM_RESOURCE_TYPE_TEXTURE2D;
        resDesc.resourceDescription.format = historySurfaceFormat;
        resDesc.resourceDescription.width = contextDescription->maxDisplaySize.width;
        resDesc.resourceDescription.height = contextDescription->maxDisplaySize.height;
        resDesc.resourceDescription.depth = 1;
        resDesc.resourceDescription.mipCount = 1;
        resDesc.resourceDescription.flags = FFXM_RESOURCE_FLAGS_NONE;
        resDesc.resourceDescription.usage = FFXM_RESOURCE_USAGE_UAV;

        for (uint32_t i = 0; i < 2; ++i) {
            resDesc.name = i == 0 ? L"FrameInterpolation_HistoryColor0" : L"FrameInterpolation_HistoryColor1";
            err = priv->backendInterface.fpCreateResource(&priv->backendInterface, &resDesc, priv->effectContextId, &priv->historyColor[i]);
            if (err != FFXM_OK) {
                ffxmFrameInterpolationContextDestroy(context);
                return err;
            }
        }
    }

    // 4. Create compute pipeline for Frame Interpolation
    if (priv->backendInterface.fpCreateComputePipeline) {
        FfxmPipelineDescription pipelineDescription = {};
        pipelineDescription.contextFlags = contextDescription->flags;
        pipelineDescription.stage = FFXM_BIND_COMPUTE_SHADER_STAGE;

        pipelineDescription.samplerCount = 2;
        FfxmSamplerDescription samplerDescs[2] = {
            { 0, FFXM_FILTER_TYPE_MINMAGMIP_LINEAR, FFXM_ADDRESS_MODE_CLAMP, FFXM_ADDRESS_MODE_CLAMP, FFXM_ADDRESS_MODE_CLAMP, FFXM_BIND_COMPUTE_SHADER_STAGE },
            { 1, FFXM_FILTER_TYPE_MINMAGMIP_POINT,  FFXM_ADDRESS_MODE_CLAMP, FFXM_ADDRESS_MODE_CLAMP, FFXM_ADDRESS_MODE_CLAMP, FFXM_BIND_COMPUTE_SHADER_STAGE }
        };
        pipelineDescription.samplers = samplerDescs;

        pipelineDescription.rootConstantBufferCount = 1;
        FfxmRootConstantDescription rootConstantDescs[1] = {
            { sizeof(FrameInterpolationConstants) / sizeof(uint32_t), FFXM_BIND_COMPUTE_SHADER_STAGE }
        };
        pipelineDescription.rootConstants = rootConstantDescs;

        std::wcscpy(pipelineDescription.name, L"FRAMEINTERPOLATION-INTERPOLATE");
        err = priv->backendInterface.fpCreateComputePipeline(
            &priv->backendInterface,
            FFXM_EFFECT_FRAMEINTERPOLATION,
            FFXM_FRAMEINTERPOLATION_PASS_INTERPOLATE,
            0,
            fiPermFlags,
            &pipelineDescription,
            priv->effectContextId,
            &priv->pipelineInterpolate);
        if (err != FFXM_OK) {
            ffxmFrameInterpolationContextDestroy(context);
            return err;
        }
    }

    return FFXM_OK;
}

FfxmErrorCode ffxmFrameInterpolationContextDispatch(
    FfxmFrameInterpolationContext* context,
    const FfxmFrameInterpolationDispatchDescription* dispatchDescription)
{
    FFXM_RETURN_ON_ERROR(context, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(dispatchDescription, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(dispatchDescription->commandList, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->currentBackBuffer.resource, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->currentInterpolatedOutput.resource, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->opticalFlowVector.resource, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->dilatedDepth.resource, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->dilatedMotionVectors.resource, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->reconstructedPrevNearestDepth.resource, FFXM_ERROR_INVALID_ARGUMENT);

    auto* priv = reinterpret_cast<FfxmFrameInterpolationContext_Private*>(context);
    // vkCmdCopyImage requires compatible source and history texel sizes and dimensions.
    const auto& backBufferDesc = dispatchDescription->currentBackBuffer.description;
    const auto format = backBufferDesc.format;
    const bool rgba8 = (priv->contextDescription.flags & FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER) != 0;
    FFXM_RETURN_ON_ERROR(format == (rgba8 ? FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM : FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT)
                         || (!rgba8 && format == FFXM_SURFACE_FORMAT_UNKNOWN), FFXM_ERROR_INVALID_ARGUMENT);
    if (backBufferDesc.width != 0 || backBufferDesc.height != 0) {
        FFXM_RETURN_ON_ERROR(backBufferDesc.width == priv->contextDescription.maxDisplaySize.width &&
                             backBufferDesc.height == priv->contextDescription.maxDisplaySize.height,
                             FFXM_ERROR_INVALID_ARGUMENT);
    }
    const auto& output = dispatchDescription->currentInterpolatedOutput.description;
    const bool compactOutput = (priv->contextDescription.flags & FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT) != 0;
    const auto requiredFormat = compactOutput ? FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM : FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    FFXM_RETURN_ON_ERROR(output.format == requiredFormat || (!compactOutput && output.format == FFXM_SURFACE_FORMAT_UNKNOWN),
                         FFXM_ERROR_INVALID_ARGUMENT);
    if (output.width || output.height) {
        FFXM_RETURN_ON_ERROR(output.width == priv->contextDescription.maxDisplaySize.width &&
                             output.height == priv->contextDescription.maxDisplaySize.height,
                             FFXM_ERROR_INVALID_ARGUMENT);
    }
    const auto prevDepthFormat = dispatchDescription->reconstructedPrevNearestDepth.description.format;
    FFXM_RETURN_ON_ERROR(prevDepthFormat == FFXM_SURFACE_FORMAT_UNKNOWN ||
                         prevDepthFormat == FFXM_SURFACE_FORMAT_R32_UINT,
                         FFXM_ERROR_INVALID_ARGUMENT);
    const bool isReset = (dispatchDescription->reset || priv->firstExecution);

    // Stage constant buffer with depth linearization and HUD/SCD configuration
    FrameInterpolationConstants constants = {};
    constants.iDisplaySize[0] = static_cast<int32_t>(priv->contextDescription.maxDisplaySize.width);
    constants.iDisplaySize[1] = static_cast<int32_t>(priv->contextDescription.maxDisplaySize.height);
    constants.fInvDisplaySize[0] = 1.0f / static_cast<float>(priv->contextDescription.maxDisplaySize.width);
    constants.fInvDisplaySize[1] = 1.0f / static_cast<float>(priv->contextDescription.maxDisplaySize.height);
    constants.fInterpolationTime = dispatchDescription->interpolationTime > 0.0f ? dispatchDescription->interpolationTime : 0.5f;
    constants.uReset = isReset ? 1u : 0u;
    constants.fMotionScale = 1.0f;

    if (dispatchDescription->cameraNear > 0.0f && dispatchDescription->cameraFar > dispatchDescription->cameraNear) {
        // linearZ = fDepthLinearB / abs(deviceDepth + fDepthLinearA), exact for all 4
        // Vulkan [0, 1] depth projections:
        //   Standard finite:   d = f/(f-n)*(1 - n/z) => A = -f/(f-n), B = n*f/(f-n)
        //   Standard infinite: d = 1 - n/z           => A = -1,       B = n
        //   Reversed finite:   d = n/(f-n)*(f/z - 1) => A =  n/(f-n), B = n*f/(f-n)
        //   Reversed infinite: d = n/z               => A =  0,       B = n
        const bool inverted = (dispatchDescription->depthFlags & FFXM_FRAMEINTERPOLATION_DEPTH_INVERTED) != 0;
        const bool infinite = (dispatchDescription->depthFlags & FFXM_FRAMEINTERPOLATION_DEPTH_INFINITE) != 0;
        const float n = dispatchDescription->cameraNear;
        const float f = dispatchDescription->cameraFar;
        if (inverted) {
            constants.fDepthLinearA = infinite ? 0.0f : (n / (f - n));
            constants.fDepthLinearB = infinite ? n    : ((n * f) / (f - n));
        } else {
            constants.fDepthLinearA = infinite ? -1.0f : (-f / (f - n));
            constants.fDepthLinearB = infinite ?  n    : ((n * f) / (f - n));
        }
        constants.fDepthThreshold = 0.15f; // relative view-space depth change
    } else {
        // Legacy normalized depth [0..1] fallback for callers without camera planes.
        constants.fDepthLinearA = 0.0f;
        constants.fDepthLinearB = 1.0f;
        constants.fDepthThreshold = 0.05f;
    }

    const bool useExternalPrevHistory = dispatchDescription->prevHudLessColor.resource != nullptr;
    if (useExternalPrevHistory) {
        const auto& prevDesc = dispatchDescription->prevHudLessColor.description;
        FFXM_RETURN_ON_ERROR(prevDesc.format == (rgba8 ? FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM : FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT)
                             || (!rgba8 && prevDesc.format == FFXM_SURFACE_FORMAT_UNKNOWN), FFXM_ERROR_INVALID_ARGUMENT);
        if (prevDesc.width != 0 || prevDesc.height != 0) {
            FFXM_RETURN_ON_ERROR(prevDesc.width == priv->contextDescription.maxDisplaySize.width &&
                                 prevDesc.height == priv->contextDescription.maxDisplaySize.height,
                                 FFXM_ERROR_INVALID_ARGUMENT);
        }
    }
    const bool skipInternalHistoryWrite = dispatchDescription->skipHistoryUpdate || useExternalPrevHistory;

    const bool useUiColor = dispatchDescription->uiColor.resource != nullptr;
    if (useUiColor) {
        const auto& uiDesc = dispatchDescription->uiColor.description;
        if (uiDesc.width != 0 || uiDesc.height != 0) {
            FFXM_RETURN_ON_ERROR(uiDesc.width == priv->contextDescription.maxDisplaySize.width &&
                                 uiDesc.height == priv->contextDescription.maxDisplaySize.height,
                                 FFXM_ERROR_INVALID_ARGUMENT);
        }
    }

    constants.uHudLessValid = dispatchDescription->hudLessColor.resource ? 1u : 0u;
    constants.uSceneChangeValid = dispatchDescription->sceneChangeDetection.resource ? 1u : 0u;
    // Optical flow prepare counts changed tiles over a (displayW/32)x(displayH/32) grid.
    const uint32_t scdTiles = std::max(1u,
        ((priv->contextDescription.maxDisplaySize.width + 31) / 32) *
        ((priv->contextDescription.maxDisplaySize.height + 31) / 32));
    constants.uSceneChangeThreshold = std::max(4u, scdTiles * 3u / 100u);
    constants.uSkipHistoryUpdate = dispatchDescription->skipHistoryUpdate ? 1u : 0u;
    constants.uExternalPrevHistory = useExternalPrevHistory ? 1u : 0u;
    constants.uUiColorValid = useUiColor ? 1u : 0u;

    priv->constantBuffer.num32BitEntries = static_cast<uint32_t>(sizeof(FrameInterpolationConstants) / sizeof(uint32_t));
    std::memcpy(priv->constantBuffer.data, &constants, sizeof(FrameInterpolationConstants));

    // Register dynamic resources; every early return unregisters before leaving.
    FfxmResourceInternal regCurrentBackBuffer = {};
    FfxmResourceInternal regInterpolatedOutput = {};
    FfxmResourceInternal regOpticalFlow = {};
    FfxmResourceInternal regDilatedDepth = {};
    FfxmResourceInternal regDilatedMotionVectors = {};
    FfxmResourceInternal regPrevDepth = {};
    FfxmResourceInternal regHudLess = {};
    FfxmResourceInternal regSceneChange = {};
    FfxmResourceInternal regExternalPrev = {};
    FfxmResourceInternal regUiColor = {};

    FfxmErrorCode result = FFXM_OK;
    const auto unregisterAll = [&]() {
        if (priv->backendInterface.fpUnregisterResources) {
            FfxmErrorCode unreg = priv->backendInterface.fpUnregisterResources(
                &priv->backendInterface, dispatchDescription->commandList, priv->effectContextId);
            if (result == FFXM_OK) result = unreg;
        }
    };

    if (priv->backendInterface.fpRegisterResource) {
        auto reg = [&](const FfxmResource* res, FfxmResourceInternal* out) -> FfxmErrorCode {
            return priv->backendInterface.fpRegisterResource(&priv->backendInterface, res, priv->effectContextId, out);
        };
        result = reg(&dispatchDescription->currentBackBuffer, &regCurrentBackBuffer);
        if (result == FFXM_OK) result = reg(&dispatchDescription->currentInterpolatedOutput, &regInterpolatedOutput);
        if (result == FFXM_OK) result = reg(&dispatchDescription->opticalFlowVector, &regOpticalFlow);
        if (result == FFXM_OK) result = reg(&dispatchDescription->dilatedDepth, &regDilatedDepth);
        if (result == FFXM_OK) result = reg(&dispatchDescription->dilatedMotionVectors, &regDilatedMotionVectors);
        if (result == FFXM_OK) result = reg(&dispatchDescription->reconstructedPrevNearestDepth, &regPrevDepth);
        if (result == FFXM_OK && dispatchDescription->hudLessColor.resource) {
            result = reg(&dispatchDescription->hudLessColor, &regHudLess);
        } else {
            regHudLess = regCurrentBackBuffer;
        }
        if (result == FFXM_OK && dispatchDescription->sceneChangeDetection.resource) {
            result = reg(&dispatchDescription->sceneChangeDetection, &regSceneChange);
        } else {
            // Fall back to the validated R32_UINT depth resource so utexture2D binding
            // never aliases static resource slot 0 (historyColor[0]).
            regSceneChange = regPrevDepth;
        }
        if (result == FFXM_OK && useExternalPrevHistory) {
            result = reg(&dispatchDescription->prevHudLessColor, &regExternalPrev);
        }
        if (result == FFXM_OK && useUiColor) {
            result = reg(&dispatchDescription->uiColor, &regUiColor);
        } else {
            regUiColor = regCurrentBackBuffer;
        }
        if (result != FFXM_OK) {
            unregisterAll();
            return result;
        }
    }

    const uint32_t dispatchX = (priv->contextDescription.maxDisplaySize.width + 7) / 8;
    const uint32_t dispatchY = (priv->contextDescription.maxDisplaySize.height + 7) / 8;
    const FfxmResourceInternal prevHistory = useExternalPrevHistory ? regExternalPrev : priv->historyColor[priv->historyIndex];
    const FfxmResourceInternal currHistory = priv->historyColor[1 - priv->historyIndex];

    if (result == FFXM_OK && priv->backendInterface.fpScheduleGpuJob) {
        FfxmGpuJobDescription jobInterp = {};
        jobInterp.jobType = FFXM_GPU_JOB_COMPUTE;
        jobInterp.computeJobDescriptor.pipeline = priv->pipelineInterpolate;
        jobInterp.computeJobDescriptor.dimensions[0] = dispatchX;
        jobInterp.computeJobDescriptor.dimensions[1] = dispatchY;
        jobInterp.computeJobDescriptor.dimensions[2] = 1;

        jobInterp.computeJobDescriptor.srvTextures[0] = regCurrentBackBuffer;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[0], L"r_current_back_buffer");
        jobInterp.computeJobDescriptor.srvTextures[1] = prevHistory;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[1], L"r_history_color");
        jobInterp.computeJobDescriptor.srvTextures[2] = regOpticalFlow;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[2], L"r_optical_flow");
        jobInterp.computeJobDescriptor.srvTextures[3] = regDilatedDepth;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[3], L"r_dilated_depth");
        jobInterp.computeJobDescriptor.srvTextures[4] = regDilatedMotionVectors;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[4], L"r_dilated_motion_vectors");
        jobInterp.computeJobDescriptor.srvTextures[5] = regPrevDepth;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[5], L"r_reconstructed_prev_nearest_depth");
        jobInterp.computeJobDescriptor.srvTextures[6] = regHudLess;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[6], L"r_hud_less_color");
        jobInterp.computeJobDescriptor.srvTextures[7] = regSceneChange;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[7], L"r_scene_change_detection");
        jobInterp.computeJobDescriptor.srvTextures[8] = regUiColor;
        std::wcscpy(jobInterp.computeJobDescriptor.srvTextureNames[8], L"r_ui_color");

        jobInterp.computeJobDescriptor.uavTextures[0] = regInterpolatedOutput;
        jobInterp.computeJobDescriptor.uavTextureMips[0] = 0;
        std::wcscpy(jobInterp.computeJobDescriptor.uavTextureNames[0], L"rw_interpolated_output");
        jobInterp.computeJobDescriptor.uavTextures[1] = currHistory;
        jobInterp.computeJobDescriptor.uavTextureMips[1] = 0;
        std::wcscpy(jobInterp.computeJobDescriptor.uavTextureNames[1], L"rw_history_color");

        jobInterp.computeJobDescriptor.cbs[0] = priv->constantBuffer;
        std::wcscpy(jobInterp.computeJobDescriptor.cbNames[0], L"cbFrameInterpolation");

        result = priv->backendInterface.fpScheduleGpuJob(&priv->backendInterface, &jobInterp);
    }

    if (result == FFXM_OK && priv->backendInterface.fpExecuteGpuJobs) {
        result = priv->backendInterface.fpExecuteGpuJobs(&priv->backendInterface, dispatchDescription->commandList);
    }

    unregisterAll();
    if (result != FFXM_OK) return result;

    // Commit frame progression only after the dispatch completes cleanly and history was updated.
    if (!skipInternalHistoryWrite) {
        priv->historyIndex = 1 - priv->historyIndex;
    }
    if (!dispatchDescription->skipHistoryUpdate) {
        priv->frameIndex++;
        priv->firstExecution = false;
    }
    return FFXM_OK;
}

FfxmErrorCode ffxmFrameInterpolationContextDestroy(FfxmFrameInterpolationContext* context)
{
    FFXM_RETURN_ON_ERROR(context, FFXM_ERROR_INVALID_POINTER);
    auto* priv = reinterpret_cast<FfxmFrameInterpolationContext_Private*>(context);

    // Destroy compute pipeline
    if (priv->backendInterface.fpDestroyPipeline) {
        if (priv->pipelineInterpolate.pipeline) {
            priv->backendInterface.fpDestroyPipeline(&priv->backendInterface, &priv->pipelineInterpolate, priv->effectContextId);
            priv->pipelineInterpolate.pipeline = nullptr;
        }
    }

    if (priv->backendInterface.fpDestroyResource) {
        for (uint32_t i = 0; i < 2; ++i) {
            if (priv->historyColor[i].internalIndex != -1) {
                priv->backendInterface.fpDestroyResource(&priv->backendInterface, priv->historyColor[i]);
                priv->historyColor[i].internalIndex = -1;
            }
        }
    }

    if (priv->backendInterface.fpDestroyBackendContext) {
        priv->backendInterface.fpDestroyBackendContext(&priv->backendInterface, priv->effectContextId);
    }

    std::memset(context, 0, sizeof(FfxmFrameInterpolationContext));
    return FFXM_OK;
}

} // namespace arm
