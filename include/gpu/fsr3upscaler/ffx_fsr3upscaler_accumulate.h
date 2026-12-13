// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

void Accumulate(const AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)
{
#if FFX_HALF
    // Avoid invalid values when accumulation and upsampled weight is 0
    data.fHistoryWeight *= FFX_MIN16_F(data.fHistoryWeight > FFX_MIN16_F(FSR3UPSCALER_FP16_MIN));
    data.fHistoryWeight = ffxMax(FFX_MIN16_F(FSR3UPSCALER_EPSILON), data.fHistoryWeight + data.fUpsampledWeight);

#if FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT
    //YCoCg -> RGB -> Tonemap -> YCoCg (Use RGB tonemapper to avoid color desaturation)
    data.fUpsampledColor    = RGBToYCoCg(Tonemap(YCoCgToRGB(data.fUpsampledColor)));
    data.fHistoryColor      = RGBToYCoCg(Tonemap(YCoCgToRGB(data.fHistoryColor)));
#endif

    const FFX_MIN16_F fAlpha16 = ffxSaturate(data.fUpsampledWeight / data.fHistoryWeight);
    data.fHistoryColor = YCoCgToRGB(ffxLerp(data.fHistoryColor, data.fUpsampledColor, fAlpha16));

#if FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT
    data.fHistoryColor = InverseTonemap(data.fHistoryColor);
#endif
#else
    // Avoid invalid values when accumulation and upsampled weight is 0
    data.fHistoryWeight *= FfxFloat32(data.fHistoryWeight > FSR3UPSCALER_FP16_MIN);
    data.fHistoryWeight = ffxMax(FSR3UPSCALER_EPSILON, data.fHistoryWeight + data.fUpsampledWeight);

#if FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT
    //YCoCg -> RGB -> Tonemap -> YCoCg (Use RGB tonemapper to avoid color desaturation)
    data.fUpsampledColor    = RGBToYCoCg(Tonemap(YCoCgToRGB(data.fUpsampledColor)));
    data.fHistoryColor      = RGBToYCoCg(Tonemap(YCoCgToRGB(data.fHistoryColor)));
#endif

    const FfxFloat32 fAlpha = ffxSaturate(data.fUpsampledWeight / data.fHistoryWeight);
    data.fHistoryColor      = ffxLerp(data.fHistoryColor, data.fUpsampledColor, fAlpha);
    data.fHistoryColor      = YCoCgToRGB(data.fHistoryColor);

#if FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT
    data.fHistoryColor      = InverseTonemap(data.fHistoryColor);
#endif
#endif
}

void RectifyHistory(
    const AccumulationPassCommonParams params,
    FFX_PARAMETER_INOUT AccumulationPassData data
)
{
#if FFX_HALF
    const FFX_MIN16_F f4kVelocityFactor    = ffxSaturate(params.f4KVelocity * FFX_MIN16_F(1.0f / 20.0f));
    const FFX_MIN16_F fDistanceFactor      = ffxSaturate(FFX_MIN16_F(0.75f) - params.fFarthestDepthInMeters * FFX_MIN16_F(1.0f / 20.0f));
    const FFX_MIN16_F fAccumulationFactor  = FFX_MIN16_F(1.0f) - params.fAccumulation;
    const FFX_MIN16_F fReactiveFactor      = sqrt(params.fReactiveMask);
    const FFX_MIN16_F fShadingChangeFactor = params.fShadingChange;
    const FFX_MIN16_F fBoxScaleT           = ffxMax(f4kVelocityFactor, ffxMax(fDistanceFactor, ffxMax(fAccumulationFactor, ffxMax(fReactiveFactor, fShadingChangeFactor))));

    const FFX_MIN16_F  fBoxScale     = ffxLerp(FFX_MIN16_F(3.0f), FFX_MIN16_F(1.0f), fBoxScaleT);
    const FFX_MIN16_F3 fScaledBoxVec = FFX_MIN16_F3(data.clippingBox.boxVec) * FFX_MIN16_F3(1.7f, 1.0f, 1.0f) * fBoxScale;
    const FFX_MIN16_F3 fBoxCenter16  = data.clippingBox.boxCenter;
    const FFX_MIN16_F3 fHistory16    = data.fHistoryColor;

    const FFX_MIN16_F3 fClampedScaledBoxVec     = ffxMax(fScaledBoxVec, FFX_MIN16_F3(1e-4f, 1e-4f, 1e-4f));
    const FFX_MIN16_F3 fTransformedHistoryColor = (fHistory16 - fBoxCenter16) / fClampedScaledBoxVec;

    const FFX_MIN16_F fTransformedLenSq = dot(fTransformedHistoryColor, fTransformedHistoryColor);
    if (fTransformedLenSq > FFX_MIN16_F(1.0f)) {
        const FFX_MIN16_F3 fClampedHistoryColor      = fTransformedHistoryColor * inversesqrt(fTransformedLenSq);
        const FFX_MIN16_F3 fFinalClampedHistoryColor = (fClampedHistoryColor * fScaledBoxVec) + fBoxCenter16;

        const FFX_MIN16_F fHistoryContribution = ffxMax(params.fLumaInstabilityFactor, data.fLockContributionThisFrame) * params.fAccumulation * (FFX_MIN16_F(1.0f) - params.fDisocclusion);
        data.fHistoryColor = ffxLerp(fFinalClampedHistoryColor, fHistory16, ffxSaturate(fHistoryContribution));
    }
#else
    const FfxFloat32 f4kVelocityFactor = ffxSaturate(params.f4KVelocity / 20.0f);
    const FfxFloat32 fDistanceFactor        = ffxSaturate(0.75f - params.fFarthestDepthInMeters / 20.0f);
    const FfxFloat32 fAccumulationFactor    = 1.0f - params.fAccumulation;
    const FfxFloat32 fReactiveFactor        = sqrt(params.fReactiveMask);
    const FfxFloat32 fShadingChangeFactor   = params.fShadingChange;
    const FfxFloat32 fBoxScaleT             = ffxMax(f4kVelocityFactor, ffxMax(fDistanceFactor, ffxMax(fAccumulationFactor, ffxMax(fReactiveFactor, fShadingChangeFactor))));
    
    const FfxFloat32   fBoxScale     = ffxLerp(3.0f, 1.0f, fBoxScaleT);
    const FfxFloat32x3 fScaledBoxVec = data.clippingBox.boxVec * FfxFloat32x3(1.7f, 1.0f, 1.0f) * fBoxScale;

    const FfxFloat32x3 fClampedScaledBoxVec     = ffxMax(fScaledBoxVec, FfxFloat32x3(1.193e-7f, 1.193e-7f, 1.193e-7f));
    const FfxFloat32x3 fTransformedHistoryColor = (data.fHistoryColor - data.clippingBox.boxCenter) / fClampedScaledBoxVec;

    const FfxFloat32 fTransformedLenSq = dot(fTransformedHistoryColor, fTransformedHistoryColor);
    if (fTransformedLenSq > 1.0f) {
        const FfxFloat32x3 fClampedHistoryColor = fTransformedHistoryColor * inversesqrt(fTransformedLenSq);
        const FfxFloat32x3 fFinalClampedHistoryColor = (fClampedHistoryColor * fScaledBoxVec) + data.clippingBox.boxCenter;

        // Scale history color using rectification info, also using accumulation mask to avoid potential invalid color protection
        const FfxFloat32 fHistoryContribution = ffxMax(params.fLumaInstabilityFactor, data.fLockContributionThisFrame) * params.fAccumulation * (1 - params.fDisocclusion);
        data.fHistoryColor = ffxLerp(fFinalClampedHistoryColor, data.fHistoryColor, ffxSaturate(fHistoryContribution));
    }
#endif
}

void UpdateLockStatus(AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)
{
#if FFX_HALF
    data.fLock *= FFX_MIN16_F(params.bIsNewSample == false);

    const FFX_MIN16_F fLifetimeDecreaseFactor = ffxMax(ffxSaturate(params.fShadingChange), ffxMax(params.fReactiveMask, params.fDisocclusion));
    data.fLock = ffxMax(FFX_MIN16_F(0.0f), data.fLock - fLifetimeDecreaseFactor * FFX_MIN16_F(fLockMax));

    // Compute this frame lock contribution
    data.fLockContributionThisFrame = ffxSaturate(ffxSaturate(data.fLock - FFX_MIN16_F(fLockThreshold)) * FFX_MIN16_F(fLockMax - fLockThreshold));

    const FFX_MIN16_F fRawNewLock = FFX_MIN16_F(LoadRwNewLocks(params.iPxHrPos));
    data.fRawNewLock = fRawNewLock;
    const FFX_MIN16_F fNewLockIntensity = fRawNewLock * (FFX_MIN16_F(1.0f) - params.fReactiveMask);
    data.fLock = ffxMax(FFX_MIN16_F(0.0f), ffxMin(data.fLock + fNewLockIntensity, FFX_MIN16_F(fLockMax)));

    // Preparing for next frame
    const FFX_MIN16_F fLifetimeDecrease = FFX_MIN16_F(0.1f / JitterSequenceLength()) * (FFX_MIN16_F(1.0f) - fLifetimeDecreaseFactor);
    data.fLock = ffxMax(FFX_MIN16_F(0.0f), data.fLock - fLifetimeDecrease);

    // we expect similar motion for next frame
    // kill lock if that location is outside screen, avoid locks to be clamped to screen borders
    const FfxFloat32x2 fEstimatedUvNextFrame = params.fHrUv - params.fMotionVector;
    data.fLock *= FFX_MIN16_F(IsUvInside(fEstimatedUvNextFrame) == true);
#else
    data.fLock *= FfxFloat32(params.bIsNewSample == false);

    const FfxFloat32 fLifetimeDecreaseFactor = ffxMax(ffxSaturate(params.fShadingChange), ffxMax(params.fReactiveMask, params.fDisocclusion));
    data.fLock = ffxMax(0.0f, data.fLock - fLifetimeDecreaseFactor * fLockMax);

    // Compute this frame lock contribution
    data.fLockContributionThisFrame = ffxSaturate(ffxSaturate(data.fLock - fLockThreshold) * (fLockMax - fLockThreshold));

    const FfxFloat32 fRawNewLock = LoadRwNewLocks(params.iPxHrPos);
    data.fRawNewLock = fRawNewLock;
    const FfxFloat32 fNewLockIntensity = fRawNewLock * (1.0f - ffxMax(params.fShadingChange * 0, params.fReactiveMask));
    data.fLock = ffxMax(0.0f, ffxMin(data.fLock + fNewLockIntensity, fLockMax));

    // Preparing for next frame
    const FfxFloat32 fLifetimeDecrease = (0.1f / JitterSequenceLength()) * (1.0f - fLifetimeDecreaseFactor);
    data.fLock = ffxMax(0.0f, data.fLock - fLifetimeDecrease);

    // we expect similar motion for next frame
    // kill lock if that location is outside screen, avoid locks to be clamped to screen borders
    const FfxFloat32x2 fEstimatedUvNextFrame = params.fHrUv - params.fMotionVector;
    data.fLock *= FfxFloat32(IsUvInside(fEstimatedUvNextFrame) == true);
#endif
}

void ComputeBaseAccumulationWeight(const AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)
{
#if FFX_HALF
    FFX_MIN16_F fBaseAccumulation = params.fAccumulation;

    fBaseAccumulation = ffxMin(fBaseAccumulation, ffxLerp(fBaseAccumulation, FFX_MIN16_F(0.15f), ffxSaturate(ffxMax(FFX_MIN16_F(0.0f), (params.f4KVelocity * FFX_MIN16_F(VelocityFactor())) * FFX_MIN16_F(2.0f)))));

    data.fHistoryWeight = fBaseAccumulation;
#else
    FfxFloat32 fBaseAccumulation = params.fAccumulation;

    fBaseAccumulation = ffxMin(fBaseAccumulation, ffxLerp(fBaseAccumulation, 0.15f, ffxSaturate(ffxMax(0.0f, (params.f4KVelocity * VelocityFactor()) / 0.5f))));

    data.fHistoryWeight = fBaseAccumulation;
#endif
}

void InitPassData(FfxInt32x2 iPxHrPos, FFX_PARAMETER_INOUT AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)
{
    // Init constant params
    params.iPxHrPos                     = iPxHrPos;
    const FfxFloat32x2 fHrUv            = (iPxHrPos + 0.5f) / UpscaleSize();
    params.fHrUv                        = fHrUv;
    params.fLrUvJittered                = fHrUv + Jitter() / RenderSize();
    params.fLrUv_HwSampler              = ClampUv(params.fLrUvJittered, RenderSize(), MaxRenderSize());

    params.fMotionVector                = GetMotionVector(iPxHrPos, fHrUv);

    ComputeReprojectedUVs(params);

    params.bIsNewSample                 = (params.bIsExistingSample == false || 0 == FrameIndex());

#if FFX_HALF
    params.f4KVelocity                  = FFX_MIN16_F(Get4KVelocity(params.fMotionVector));
    params.fLumaInstabilityFactor       = FFX_MIN16_F(0.0f);
    params.fFarthestDepthInMeters       = FFX_MIN16_F(0.0f);
    const FfxFloat32 fExposure32        = Exposure();
    params.fExposure                    = FFX_MIN16_F(fExposure32);
    params.fInvExposure                 = 1.0f / fExposure32;

    const FFX_MIN16_F4 fDilatedReactiveMasks = FFX_MIN16_F4(SampleDilatedReactiveMasks(params.fLrUv_HwSampler));
    params.fReactiveMask                = ffxSaturate(fDilatedReactiveMasks[REACTIVE]);
    params.fDisocclusion                = ffxSaturate(fDilatedReactiveMasks[DISOCCLUSION]);
    params.fShadingChange               = ffxSaturate(fDilatedReactiveMasks[SHADING_CHANGE]);
    params.fAccumulation                = ffxSaturate(fDilatedReactiveMasks[ACCUMULAION]);
    params.fAccumulation *= FFX_MIN16_F(round(params.fAccumulation * FFX_MIN16_F(100.0f)) > FFX_MIN16_F(1.0f));

    // Init variable data
    data.fUpsampledColor                = FFX_MIN16_F3(0.0f, 0.0f, 0.0f);
    data.fHistoryColor                  = FFX_MIN16_F3(0.0f, 0.0f, 0.0f);
    data.fHistoryWeight                 = FFX_MIN16_F(1.0f);
    data.fUpsampledWeight               = FFX_MIN16_F(0.0f);
    data.fLock                          = FFX_MIN16_F(0.0f);
    data.fLockContributionThisFrame     = FFX_MIN16_F(0.0f);
    data.fRawNewLock                    = FFX_MIN16_F(0.0f);
#else
    const FfxFloat32x2 fLumaInstabilityUv_HW  = ClampUv(fHrUv, RenderSize(), MaxRenderSize());
    const FfxFloat32x2 fFarthestDepthUv = ClampUv(params.fLrUvJittered, RenderSize() / 2, GetFarthestDepthMip1ResourceDimensions());
    params.f4KVelocity                  = Get4KVelocity(params.fMotionVector);
#if defined(FFX_FSR3UPSCALER_OPTION_SHADER_OPT_ULTRA_PERFORMANCE) && (FFX_FSR3UPSCALER_OPTION_SHADER_OPT_ULTRA_PERFORMANCE == 1)
    params.fLumaInstabilityFactor       = 0.0f;
#else
    params.fLumaInstabilityFactor       = SampleLumaInstability(fLumaInstabilityUv_HW);
#endif
    params.fFarthestDepthInMeters       = SampleFarthestDepthMip1(fFarthestDepthUv);
    params.fExposure                    = Exposure();

    const FfxFloat32x4 fDilatedReactiveMasks = SampleDilatedReactiveMasks(params.fLrUv_HwSampler);
    params.fReactiveMask                = ffxSaturate(fDilatedReactiveMasks[REACTIVE]);
    params.fDisocclusion                = ffxSaturate(fDilatedReactiveMasks[DISOCCLUSION]);
    params.fShadingChange               = ffxSaturate(fDilatedReactiveMasks[SHADING_CHANGE]);
    params.fAccumulation                = ffxSaturate(fDilatedReactiveMasks[ACCUMULAION]);
    params.fAccumulation *= FfxFloat32(round(params.fAccumulation * 100.0f) > 1.0f);

    // Init variable data
    data.fUpsampledColor                = FfxFloat32x3(0.0f, 0.0f, 0.0f);
    data.fHistoryColor                  = FfxFloat32x3(0.0f, 0.0f, 0.0f);
    data.fHistoryWeight                 = 1.0f;
    data.fUpsampledWeight               = 0.0f;
    data.fLock                          = 0.0f;
    data.fLockContributionThisFrame     = 0.0f;
    data.fRawNewLock                    = 0.0f;
#endif
}

void Accumulate(FfxInt32x2 iPxHrPos)
{
    AccumulationPassCommonParams params;
    AccumulationPassData data;
    InitPassData(iPxHrPos, params, data);

#if FFX_HALF
    // Compute upsample + rectification box FIRST before loading history/locks/depth/instability
    // so live register footprint stays low across the 9-tap phase.
    ComputeBaseAccumulationWeight(params, data);

    ComputeUpsampledColorAndWeight(params, data);

    const FfxFloat32x2 fLumaInstabilityUv_HW = ClampUv(params.fHrUv, RenderSize(), MaxRenderSize());
    const FfxFloat32x2 fFarthestDepthUv     = ClampUv(params.fLrUvJittered, RenderSize() / 2, GetFarthestDepthMip1ResourceDimensions());
#if defined(FFX_FSR3UPSCALER_OPTION_SHADER_OPT_ULTRA_PERFORMANCE) && (FFX_FSR3UPSCALER_OPTION_SHADER_OPT_ULTRA_PERFORMANCE == 1)
    params.fLumaInstabilityFactor           = FFX_MIN16_F(0.0f);
#else
    params.fLumaInstabilityFactor           = FFX_MIN16_F(SampleLumaInstability(fLumaInstabilityUv_HW));
#endif
    params.fFarthestDepthInMeters           = FFX_MIN16_F(SampleFarthestDepthMip1(fFarthestDepthUv));

    if (params.bIsExistingSample && !params.bIsNewSample) {
        ReprojectHistoryColor(params, data);
    }

    UpdateLockStatus(params, data);

    RectifyHistory(params, data);

    Accumulate(params, data);

    const FfxFloat32x3 fOutColor32 = ffxMax(FfxFloat32x3(data.fHistoryColor) * params.fInvExposure, FfxFloat32x3(0.0f, 0.0f, 0.0f));
    StoreInternalColorAndWeight(iPxHrPos, FfxFloat32x4(fOutColor32, FfxFloat32(data.fLock)));

#if FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING == 0
    StoreUpscaledOutput(iPxHrPos, fOutColor32);
#endif
    if (data.fRawNewLock > FFX_MIN16_F(0.0f)) {
        StoreNewLocks(iPxHrPos, 0.0f);
    }
#else
    if (params.bIsExistingSample && !params.bIsNewSample) {
        ReprojectHistoryColor(params, data);
    }
    
    UpdateLockStatus(params, data);

    ComputeBaseAccumulationWeight(params, data);

    ComputeUpsampledColorAndWeight(params, data);

    RectifyHistory(params, data);

    Accumulate(params, data);

    data.fHistoryColor /= params.fExposure;

    data.fHistoryColor = ffxMax(data.fHistoryColor, FfxFloat32x3(0.0f, 0.0f, 0.0f));

    StoreInternalColorAndWeight(iPxHrPos, FfxFloat32x4(data.fHistoryColor, data.fLock));

    // Output final color when RCAS is disabled
#if FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING == 0
    StoreUpscaledOutput(iPxHrPos, data.fHistoryColor);
#endif
    if (data.fRawNewLock > 0.0f) {
        StoreNewLocks(iPxHrPos, 0.0f);
    }
#endif
}
