// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#include "ffxm_frameinterpolation_shaderblobs.h"
#include "frameinterpolation/ffxm_frameinterpolation_private.h"
#include "host/ffxm_util.h"
#include <ffxm_frameinterpolation_pass_permutations.h>
#include <string.h>

namespace arm
{

static FfxmShaderBlob frameinterpolationGetInterpolatePassPermutationBlobByIndex(uint32_t permutationOptions)
{
    ffxm_frameinterpolation_pass_PermutationKey key = {};
    key.FFXM_FI_RGBA8_OUTPUT = (permutationOptions & FFXM_FI_PERM_RGBA8_OUTPUT) != 0;
    key.FFXM_FI_HISTORY_RGBA8 = (permutationOptions & FFXM_FI_PERM_HISTORY_RGBA8) != 0;
    key.FFXM_FI_HISTORY_R11G11B10F = (permutationOptions & FFXM_FI_PERM_HISTORY_R11G11B10F) != 0;
    const int32_t tableIndex = g_ffxm_frameinterpolation_pass_IndirectionTable[key.index];
    return POPULATE_SHADER_BLOB_FFX(g_ffxm_frameinterpolation_pass_PermutationInfo, tableIndex);
}

FfxmErrorCode frameinterpolationGetPermutationBlobByIndex(
    FfxmFrameInterpolationPass passId,
    uint32_t permutationOptions,
    FfxmShaderBlob* outBlob)
{
    if (!outBlob) {
        return FFXM_ERROR_INVALID_POINTER;
    }

    switch (passId) {
    case FFXM_FRAMEINTERPOLATION_PASS_INTERPOLATE:
    {
        FfxmShaderBlob blob = frameinterpolationGetInterpolatePassPermutationBlobByIndex(permutationOptions);
        memcpy(outBlob, &blob, sizeof(FfxmShaderBlob));
        return FFXM_OK;
    }
    default:
        FFXM_ASSERT_MESSAGE(false, "Unknown frame interpolation pass id");
        memset(outBlob, 0, sizeof(FfxmShaderBlob));
        return FFXM_ERROR_INVALID_ARGUMENT;
    }
}

FfxmErrorCode frameinterpolationIsWave64(uint32_t permutationOptions, bool& isWave64)
{
    (void)permutationOptions;
    isWave64 = false;
    return FFXM_OK;
}

} // namespace arm
