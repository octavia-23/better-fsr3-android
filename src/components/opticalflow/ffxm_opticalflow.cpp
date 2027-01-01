// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#include "ffxm_opticalflow_private.h"
#include "host/ffxm_assert.h"
#include "host/ffxm_util.h"
#include <cstring>
#include <cwchar>

namespace arm {

FfxmErrorCode ffxmOpticalflowContextCreate(
    FfxmOpticalflowContext* context,
    const FfxmOpticalflowContextDescription* contextDescription)
{
    FFXM_RETURN_ON_ERROR(context, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(contextDescription, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(contextDescription->backendInterface.fpGetDeviceCapabilities, FFXM_ERROR_INCOMPLETE_INTERFACE);
    FFXM_RETURN_ON_ERROR(contextDescription->backendInterface.fpCreateBackendContext, FFXM_ERROR_INCOMPLETE_INTERFACE);
    FFXM_RETURN_ON_ERROR(contextDescription->backendInterface.fpDestroyBackendContext, FFXM_ERROR_INCOMPLETE_INTERFACE);

    if (contextDescription->resolution.width == 0 || contextDescription->resolution.height == 0) {
        return FFXM_ERROR_INVALID_ARGUMENT;
    }

    std::memset(context, 0, sizeof(FfxmOpticalflowContext));
    auto* priv = reinterpret_cast<FfxmOpticalflowContext_Private*>(context);
    priv->backendInterface = contextDescription->backendInterface;
    priv->contextDescription = *contextDescription;
    priv->effectContextId = 0;
    priv->frameIndex = 0;
    priv->quarterWidth = (contextDescription->resolution.width + 3u) / 4u;
    priv->quarterHeight = (contextDescription->resolution.height + 3u) / 4u;
    priv->historyIndex = 0;
    priv->useRg8Pyramid = false;
    priv->firstExecution = true;
    priv->opticalFlowPyramid[0].internalIndex = -1;
    priv->opticalFlowPyramid[1].internalIndex = -1;
    priv->prevOpticalFlow[0].internalIndex = -1;
    priv->prevOpticalFlow[1].internalIndex = -1;
    priv->sceneChangeHist.internalIndex = -1;
    priv->globalMotion.internalIndex = -1;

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

    priv->useRg8Pyramid = caps.rg8UnormStorageSupported;
    const FfxmSurfaceFormat pyramidFormat = priv->useRg8Pyramid
        ? FFXM_SURFACE_FORMAT_R8G8_UNORM
        : FFXM_SURFACE_FORMAT_R16G16_FLOAT;
    uint32_t ofPermFlags = priv->useRg8Pyramid ? FFXM_OF_PERM_RG8_PYRAMID : 0u;
    if (contextDescription->flags & FFXM_OPTICALFLOW_ENABLE_HDR) {
        ofPermFlags |= FFXM_OF_PERM_HDR;
    }

    // 3. Allocate internal ping-pong resources with transactional rollback.
    //    Ping-ponging avoids read-write imageLoad on mip0 and enables writeonly stores + SRV caching.
    if (priv->backendInterface.fpCreateResource) {
        FfxmCreateResourceDescription resDesc = {};
        resDesc.heapType = FFXM_HEAP_TYPE_DEFAULT;
        resDesc.resourceDescription.type = FFXM_RESOURCE_TYPE_TEXTURE2D;
        resDesc.resourceDescription.format = pyramidFormat;
        resDesc.resourceDescription.width = priv->quarterWidth;
        resDesc.resourceDescription.height = priv->quarterHeight;
        resDesc.resourceDescription.depth = 1;
        resDesc.resourceDescription.mipCount = 4;
        // Persistent cross-frame luminance history must not alias.
        resDesc.resourceDescription.flags = FFXM_RESOURCE_FLAGS_NONE;
        resDesc.resourceDescription.usage = FFXM_RESOURCE_USAGE_UAV;

        for (uint32_t i = 0; i < 2; ++i) {
            resDesc.name = (i == 0) ? L"OpticalFlow_Pyramid0" : L"OpticalFlow_Pyramid1";
            err = priv->backendInterface.fpCreateResource(&priv->backendInterface, &resDesc, priv->effectContextId, &priv->opticalFlowPyramid[i]);
            if (err != FFXM_OK) {
                ffxmOpticalflowContextDestroy(context);
                return err;
            }
        }

        // Allocate ping-pong 1/4-res optical flow vectors for EPZS-lite temporal predictor.
        resDesc.resourceDescription.format = FFXM_SURFACE_FORMAT_R16G16_FLOAT;
        resDesc.resourceDescription.mipCount = 1;
        for (uint32_t i = 0; i < 2; ++i) {
            resDesc.name = (i == 0) ? L"OpticalFlow_PrevVector0" : L"OpticalFlow_PrevVector1";
            err = priv->backendInterface.fpCreateResource(&priv->backendInterface, &resDesc, priv->effectContextId, &priv->prevOpticalFlow[i]);
            if (err != FFXM_OK) {
                ffxmOpticalflowContextDestroy(context);
                return err;
            }
        }

        // Allocate scene change history (R32U)
        resDesc.resourceDescription.format = FFXM_SURFACE_FORMAT_R32_UINT;
        resDesc.resourceDescription.width = 1;
        resDesc.resourceDescription.height = 1;
        resDesc.resourceDescription.mipCount = 1;
        resDesc.name = L"OpticalFlow_SceneChangeHist";
        err = priv->backendInterface.fpCreateResource(&priv->backendInterface, &resDesc, priv->effectContextId, &priv->sceneChangeHist);
        if (err != FFXM_OK) {
            ffxmOpticalflowContextDestroy(context);
            return err;
        }

        // Allocate 1x1 RGBA16F global camera motion vector (xy=mip0 shift, z=mag, w=exposureShift)
        resDesc.resourceDescription.format = FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        resDesc.name = L"OpticalFlow_GlobalMotion";
        err = priv->backendInterface.fpCreateResource(&priv->backendInterface, &resDesc, priv->effectContextId, &priv->globalMotion);
        if (err != FFXM_OK) {
            ffxmOpticalflowContextDestroy(context);
            return err;
        }
    }

    // 4. Create compute pipelines for Prepare and Search passes
    if (priv->backendInterface.fpCreateComputePipeline) {
        FfxmPipelineDescription pipelineDescription = {};
        pipelineDescription.contextFlags = contextDescription->flags;
        pipelineDescription.stage = FFXM_BIND_COMPUTE_SHADER_STAGE;
        pipelineDescription.samplerCount = 1;
        FfxmSamplerDescription samplerDescs[1] = {
            { 0, FFXM_FILTER_TYPE_MINMAGMIP_LINEAR, FFXM_ADDRESS_MODE_CLAMP, FFXM_ADDRESS_MODE_CLAMP, FFXM_ADDRESS_MODE_CLAMP, FFXM_BIND_COMPUTE_SHADER_STAGE }
        };
        pipelineDescription.samplers = samplerDescs;

        pipelineDescription.rootConstantBufferCount = 1;
        FfxmRootConstantDescription rootConstantDescs[1] = {
            { sizeof(OpticalflowConstants) / sizeof(uint32_t), FFXM_BIND_COMPUTE_SHADER_STAGE }
        };
        pipelineDescription.rootConstants = rootConstantDescs;

        std::wcscpy(pipelineDescription.name, L"OPTICALFLOW-PREPARE");
        err = priv->backendInterface.fpCreateComputePipeline(
            &priv->backendInterface,
            FFXM_EFFECT_OPTICALFLOW,
            FFXM_OPTICALFLOW_PASS_PREPARE,
            0,
            ofPermFlags,
            &pipelineDescription,
            priv->effectContextId,
            &priv->pipelinePrepare);
        if (err != FFXM_OK) {
            ffxmOpticalflowContextDestroy(context);
            return err;
        }

        std::wcscpy(pipelineDescription.name, L"OPTICALFLOW-GLOBAL");
        err = priv->backendInterface.fpCreateComputePipeline(
            &priv->backendInterface,
            FFXM_EFFECT_OPTICALFLOW,
            FFXM_OPTICALFLOW_PASS_GLOBAL,
            0,
            0,
            &pipelineDescription,
            priv->effectContextId,
            &priv->pipelineGlobal);
        if (err != FFXM_OK) {
            ffxmOpticalflowContextDestroy(context);
            return err;
        }

        std::wcscpy(pipelineDescription.name, L"OPTICALFLOW-SEARCH");
        err = priv->backendInterface.fpCreateComputePipeline(
            &priv->backendInterface,
            FFXM_EFFECT_OPTICALFLOW,
            FFXM_OPTICALFLOW_PASS_SEARCH,
            0,
            0,
            &pipelineDescription,
            priv->effectContextId,
            &priv->pipelineSearch);
        if (err != FFXM_OK) {
            ffxmOpticalflowContextDestroy(context);
            return err;
        }
    }

    return FFXM_OK;
}

FfxmErrorCode ffxmOpticalflowContextDispatch(
    FfxmOpticalflowContext* context,
    const FfxmOpticalflowDispatchDescription* dispatchDescription)
{
    FFXM_RETURN_ON_ERROR(context, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(dispatchDescription, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(dispatchDescription->commandList, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->color.resource, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(dispatchDescription->opticalFlowVector.resource, FFXM_ERROR_INVALID_ARGUMENT);

    auto* priv = reinterpret_cast<FfxmOpticalflowContext_Private*>(context);
    const auto& colorDesc = dispatchDescription->color.description;
    if (colorDesc.width != 0 || colorDesc.height != 0) {
        FFXM_RETURN_ON_ERROR(colorDesc.width == priv->contextDescription.resolution.width &&
                             colorDesc.height == priv->contextDescription.resolution.height,
                             FFXM_ERROR_INVALID_ARGUMENT);
    }
    const auto& flowDesc = dispatchDescription->opticalFlowVector.description;
    FFXM_RETURN_ON_ERROR(flowDesc.format == FFXM_SURFACE_FORMAT_UNKNOWN ||
                         flowDesc.format == FFXM_SURFACE_FORMAT_R16G16_FLOAT,
                         FFXM_ERROR_INVALID_ARGUMENT);
    if (flowDesc.width != 0 || flowDesc.height != 0) {
        FFXM_RETURN_ON_ERROR(flowDesc.width == priv->quarterWidth &&
                             flowDesc.height == priv->quarterHeight,
                             FFXM_ERROR_INVALID_ARGUMENT);
    }
    if (dispatchDescription->opticalFlowSCD.resource) {
        const auto& scdDesc = dispatchDescription->opticalFlowSCD.description;
        FFXM_RETURN_ON_ERROR(scdDesc.format == FFXM_SURFACE_FORMAT_UNKNOWN ||
                             scdDesc.format == FFXM_SURFACE_FORMAT_R32_UINT,
                             FFXM_ERROR_INVALID_ARGUMENT);
        if (scdDesc.width != 0 || scdDesc.height != 0) {
            FFXM_RETURN_ON_ERROR(scdDesc.width == 1 && scdDesc.height == 1,
                                 FFXM_ERROR_INVALID_ARGUMENT);
        }
        // FFXM_RESOURCE_USAGE_READ_ONLY is 0; SCD is written atomically and always requires UAV.
        FFXM_RETURN_ON_ERROR((scdDesc.usage & FFXM_RESOURCE_USAGE_UAV) != 0,
                             FFXM_ERROR_INVALID_ARGUMENT);
    }
    const bool isReset = (dispatchDescription->reset || priv->firstExecution);

    // Stage constant buffer (quarter-resolution 4-level pyramid)
    OpticalflowConstants constants = {};
    constants.iResolution[0] = static_cast<int32_t>(priv->quarterWidth);
    constants.iResolution[1] = static_cast<int32_t>(priv->quarterHeight);
    constants.fInvResolution[0] = 1.0f / static_cast<float>(priv->quarterWidth);
    constants.fInvResolution[1] = 1.0f / static_cast<float>(priv->quarterHeight);
    constants.uFrameIndex = priv->frameIndex;
    constants.fSceneChangeThreshold = 0.25f;
    constants.uReset = isReset ? 1u : 0u;

    priv->constantBuffer.num32BitEntries = static_cast<uint32_t>(sizeof(OpticalflowConstants) / sizeof(uint32_t));
    std::memcpy(priv->constantBuffer.data, &constants, sizeof(OpticalflowConstants));

    // Register dynamic resources with backend if available
    FfxmResourceInternal regColor = {};
    FfxmResourceInternal regFlowVector = {};
    FfxmResourceInternal regFlowScd = {};
    FfxmErrorCode result = FFXM_OK;
    const auto unregisterAll = [&]() {
        if (priv->backendInterface.fpUnregisterResources) {
            FfxmErrorCode unreg = priv->backendInterface.fpUnregisterResources(
                &priv->backendInterface, dispatchDescription->commandList, priv->effectContextId);
            if (result == FFXM_OK) result = unreg;
        }
    };

    if (priv->backendInterface.fpRegisterResource) {
        result = priv->backendInterface.fpRegisterResource(&priv->backendInterface, &dispatchDescription->color, priv->effectContextId, &regColor);
        if (result == FFXM_OK) {
            result = priv->backendInterface.fpRegisterResource(&priv->backendInterface, &dispatchDescription->opticalFlowVector, priv->effectContextId, &regFlowVector);
        }
        if (result == FFXM_OK && dispatchDescription->opticalFlowSCD.resource) {
            result = priv->backendInterface.fpRegisterResource(&priv->backendInterface, &dispatchDescription->opticalFlowSCD, priv->effectContextId, &regFlowScd);
        }
        if (result != FFXM_OK) {
            unregisterAll();
            return result;
        }
    }

    const uint32_t dispatchX = (priv->quarterWidth + 7) / 8;
    const uint32_t dispatchY = (priv->quarterHeight + 7) / 8;
    const FfxmResourceInternal prevPyramid = priv->opticalFlowPyramid[priv->historyIndex];
    const FfxmResourceInternal currPyramid = priv->opticalFlowPyramid[1 - priv->historyIndex];
    const FfxmResourceInternal prevFlow    = priv->prevOpticalFlow[priv->historyIndex];
    const FfxmResourceInternal currFlow    = priv->prevOpticalFlow[1 - priv->historyIndex];

    // Schedule optical flow prepare, global, and search GPU jobs
    if (result == FFXM_OK && priv->backendInterface.fpScheduleGpuJob) {
        // global_pass unconditionally overwrites sceneChange with imageStore, so no pre-clear or atomic add is needed.
        const auto sceneChange = dispatchDescription->opticalFlowSCD.resource ? regFlowScd : priv->sceneChangeHist;

        // 1. Prepare job (4-level quarter-res luminance pyramid, ping-ponged writeonly)
        FfxmGpuJobDescription jobPrepare = {};
        jobPrepare.jobType = FFXM_GPU_JOB_COMPUTE;
        jobPrepare.computeJobDescriptor.pipeline = priv->pipelinePrepare;
        jobPrepare.computeJobDescriptor.dimensions[0] = dispatchX;
        jobPrepare.computeJobDescriptor.dimensions[1] = dispatchY;
        jobPrepare.computeJobDescriptor.dimensions[2] = 1;

        jobPrepare.computeJobDescriptor.srvTextures[0] = regColor;
        std::wcscpy(jobPrepare.computeJobDescriptor.srvTextureNames[0], L"r_input_color");

        jobPrepare.computeJobDescriptor.srvTextures[1] = prevPyramid;
        std::wcscpy(jobPrepare.computeJobDescriptor.srvTextureNames[1], L"r_prev_optical_flow_pyramid");

        jobPrepare.computeJobDescriptor.uavTextures[0] = currPyramid;
        jobPrepare.computeJobDescriptor.uavTextureMips[0] = 0;
        std::wcscpy(jobPrepare.computeJobDescriptor.uavTextureNames[0], L"rw_optical_flow_pyramid_mip0");

        jobPrepare.computeJobDescriptor.uavTextures[1] = currPyramid;
        jobPrepare.computeJobDescriptor.uavTextureMips[1] = 1;
        std::wcscpy(jobPrepare.computeJobDescriptor.uavTextureNames[1], L"rw_optical_flow_pyramid_mip1");

        jobPrepare.computeJobDescriptor.uavTextures[2] = currPyramid;
        jobPrepare.computeJobDescriptor.uavTextureMips[2] = 2;
        std::wcscpy(jobPrepare.computeJobDescriptor.uavTextureNames[2], L"rw_optical_flow_pyramid_mip2");

        jobPrepare.computeJobDescriptor.uavTextures[3] = currPyramid;
        jobPrepare.computeJobDescriptor.uavTextureMips[3] = 3;
        std::wcscpy(jobPrepare.computeJobDescriptor.uavTextureNames[3], L"rw_optical_flow_pyramid_mip3");

        jobPrepare.computeJobDescriptor.cbs[0] = priv->constantBuffer;
        std::wcscpy(jobPrepare.computeJobDescriptor.cbNames[0], L"cbOpticalFlow");

        FfxmErrorCode err = priv->backendInterface.fpScheduleGpuJob(&priv->backendInterface, &jobPrepare);
        if (err != FFXM_OK) {
            result = err;
            unregisterAll();
            return result;
        }

        // 2. Global camera-shift + Pearson/lit-pixel scene-cut job (single 1x1x1 workgroup!)
        FfxmGpuJobDescription jobGlobal = {};
        jobGlobal.jobType = FFXM_GPU_JOB_COMPUTE;
        jobGlobal.computeJobDescriptor.pipeline = priv->pipelineGlobal;
        jobGlobal.computeJobDescriptor.dimensions[0] = 1;
        jobGlobal.computeJobDescriptor.dimensions[1] = 1;
        jobGlobal.computeJobDescriptor.dimensions[2] = 1;

        jobGlobal.computeJobDescriptor.srvTextures[0] = currPyramid;
        std::wcscpy(jobGlobal.computeJobDescriptor.srvTextureNames[0], L"r_optical_flow_pyramid");

        jobGlobal.computeJobDescriptor.uavTextures[0] = priv->globalMotion;
        jobGlobal.computeJobDescriptor.uavTextureMips[0] = 0;
        std::wcscpy(jobGlobal.computeJobDescriptor.uavTextureNames[0], L"rw_global_motion");

        jobGlobal.computeJobDescriptor.uavTextures[1] = sceneChange;
        jobGlobal.computeJobDescriptor.uavTextureMips[1] = 0;
        std::wcscpy(jobGlobal.computeJobDescriptor.uavTextureNames[1], L"rw_scene_change_detection");

        jobGlobal.computeJobDescriptor.cbs[0] = priv->constantBuffer;
        std::wcscpy(jobGlobal.computeJobDescriptor.cbNames[0], L"cbOpticalFlow");

        err = priv->backendInterface.fpScheduleGpuJob(&priv->backendInterface, &jobGlobal);
        if (err != FFXM_OK) {
            result = err;
            unregisterAll();
            return result;
        }

        // 3. Search job (hierarchical EPZS-lite optical flow vectors + temporal predictor + median filter)
        FfxmGpuJobDescription jobSearch = {};
        jobSearch.jobType = FFXM_GPU_JOB_COMPUTE;
        jobSearch.computeJobDescriptor.pipeline = priv->pipelineSearch;
        jobSearch.computeJobDescriptor.dimensions[0] = dispatchX;
        jobSearch.computeJobDescriptor.dimensions[1] = dispatchY;
        jobSearch.computeJobDescriptor.dimensions[2] = 1;

        jobSearch.computeJobDescriptor.srvTextures[0] = currPyramid;
        std::wcscpy(jobSearch.computeJobDescriptor.srvTextureNames[0], L"r_optical_flow_pyramid");

        jobSearch.computeJobDescriptor.srvTextures[1] = prevFlow;
        std::wcscpy(jobSearch.computeJobDescriptor.srvTextureNames[1], L"r_prev_optical_flow");

        jobSearch.computeJobDescriptor.srvTextures[2] = priv->globalMotion;
        std::wcscpy(jobSearch.computeJobDescriptor.srvTextureNames[2], L"r_global_motion");

        jobSearch.computeJobDescriptor.uavTextures[0] = regFlowVector;
        jobSearch.computeJobDescriptor.uavTextureMips[0] = 0;
        std::wcscpy(jobSearch.computeJobDescriptor.uavTextureNames[0], L"rw_optical_flow");

        jobSearch.computeJobDescriptor.uavTextures[1] = currFlow;
        jobSearch.computeJobDescriptor.uavTextureMips[1] = 0;
        std::wcscpy(jobSearch.computeJobDescriptor.uavTextureNames[1], L"rw_optical_flow_history");

        jobSearch.computeJobDescriptor.cbs[0] = priv->constantBuffer;
        std::wcscpy(jobSearch.computeJobDescriptor.cbNames[0], L"cbOpticalFlow");

        err = priv->backendInterface.fpScheduleGpuJob(&priv->backendInterface, &jobSearch);
        if (err != FFXM_OK) {
            result = err;
            unregisterAll();
            return result;
        }
    }

    // Execute jobs
    if (result == FFXM_OK && priv->backendInterface.fpExecuteGpuJobs) {
        result = priv->backendInterface.fpExecuteGpuJobs(&priv->backendInterface, dispatchDescription->commandList);
    }

    // Unregister dynamic resources
    unregisterAll();
    if (result != FFXM_OK) return result;

    // Commit frame progression only after the dispatch completes cleanly.
    priv->historyIndex = 1 - priv->historyIndex;
    priv->frameIndex++;
    priv->firstExecution = false;
    return FFXM_OK;
}

FfxmErrorCode ffxmOpticalflowContextDestroy(FfxmOpticalflowContext* context)
{
    FFXM_RETURN_ON_ERROR(context, FFXM_ERROR_INVALID_POINTER);
    auto* priv = reinterpret_cast<FfxmOpticalflowContext_Private*>(context);

    // Destroy compute pipelines
    if (priv->backendInterface.fpDestroyPipeline) {
        if (priv->pipelinePrepare.pipeline) {
            priv->backendInterface.fpDestroyPipeline(&priv->backendInterface, &priv->pipelinePrepare, priv->effectContextId);
            priv->pipelinePrepare.pipeline = nullptr;
        }
        if (priv->pipelineGlobal.pipeline) {
            priv->backendInterface.fpDestroyPipeline(&priv->backendInterface, &priv->pipelineGlobal, priv->effectContextId);
            priv->pipelineGlobal.pipeline = nullptr;
        }
        if (priv->pipelineSearch.pipeline) {
            priv->backendInterface.fpDestroyPipeline(&priv->backendInterface, &priv->pipelineSearch, priv->effectContextId);
            priv->pipelineSearch.pipeline = nullptr;
        }
    }

    if (priv->backendInterface.fpDestroyResource) {
        for (uint32_t i = 0; i < 2; ++i) {
            if (priv->opticalFlowPyramid[i].internalIndex != -1) {
                priv->backendInterface.fpDestroyResource(&priv->backendInterface, priv->opticalFlowPyramid[i]);
                priv->opticalFlowPyramid[i].internalIndex = -1;
            }
            if (priv->prevOpticalFlow[i].internalIndex != -1) {
                priv->backendInterface.fpDestroyResource(&priv->backendInterface, priv->prevOpticalFlow[i]);
                priv->prevOpticalFlow[i].internalIndex = -1;
            }
        }
        if (priv->sceneChangeHist.internalIndex != -1) {
            priv->backendInterface.fpDestroyResource(&priv->backendInterface, priv->sceneChangeHist);
            priv->sceneChangeHist.internalIndex = -1;
        }
        if (priv->globalMotion.internalIndex != -1) {
            priv->backendInterface.fpDestroyResource(&priv->backendInterface, priv->globalMotion);
            priv->globalMotion.internalIndex = -1;
        }
    }

    if (priv->backendInterface.fpDestroyBackendContext) {
        priv->backendInterface.fpDestroyBackendContext(&priv->backendInterface, priv->effectContextId);
    }

    std::memset(context, 0, sizeof(FfxmOpticalflowContext));
    return FFXM_OK;
}

} // namespace arm
