// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#if defined(FFX_HALF) && FFX_HALF
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#define FI_H   float16_t
#define FI_H3  f16vec3
#define FI_H4  f16vec4
#else
#define FI_H   float
#define FI_H3  vec3
#define FI_H4  vec4
#endif

layout (set = 0, binding = 0) uniform texture2D r_current_back_buffer;
layout (set = 0, binding = 1) uniform texture2D r_history_color;
layout (set = 0, binding = 2) uniform texture2D r_optical_flow;
layout (set = 0, binding = 3) uniform texture2D r_dilated_depth;
layout (set = 0, binding = 4) uniform texture2D r_dilated_motion_vectors;
layout (set = 0, binding = 5) uniform utexture2D r_reconstructed_prev_nearest_depth;

#if FFXM_FI_RGBA8_OUTPUT
layout (set = 0, binding = 6, rgba8) uniform writeonly image2D rw_interpolated_output;
#else
layout (set = 0, binding = 6, rgba16f) uniform writeonly image2D rw_interpolated_output;
#endif
#if FFXM_FI_HISTORY_RGBA8
layout (set = 0, binding = 7, rgba8) uniform writeonly image2D rw_history_color;
#elif FFXM_FI_HISTORY_R11G11B10F
layout (set = 0, binding = 7, r11f_g11f_b10f) uniform writeonly image2D rw_history_color;
#else
layout (set = 0, binding = 7, rgba16f) uniform writeonly image2D rw_history_color;
#endif

layout (set = 0, binding = 8, std140) uniform cbFrameInterpolation_t {
    ivec2 iDisplaySize;
    vec2  fInvDisplaySize;
    float fInterpolationTime;
    uint  uReset;
    float fDepthThreshold;
    float fMotionScale;
    float fDepthLinearA;
    float fDepthLinearB;
    uint  uHudLessValid;
    uint  uSceneChangeValid;
    uint  uSceneChangeThreshold;
    uint  uSkipHistoryUpdate;
    uint  uExternalPrevHistory;
    uint  uUiColorValid;
} cbFrameInterpolation;

layout (set = 0, binding = 9) uniform texture2D r_hud_less_color;
layout (set = 0, binding = 10) uniform utexture2D r_scene_change_detection;
layout (set = 0, binding = 11) uniform texture2D r_ui_color;

layout (set = 0, binding = 1000) uniform sampler s_LinearClamp;
layout (set = 0, binding = 1001) uniform sampler s_PointClamp;

#ifndef FFX_FRAMEINTERPOLATION_THREAD_GROUP_WIDTH
#define FFX_FRAMEINTERPOLATION_THREAD_GROUP_WIDTH 8
#endif
#ifndef FFX_FRAMEINTERPOLATION_THREAD_GROUP_HEIGHT
#define FFX_FRAMEINTERPOLATION_THREAD_GROUP_HEIGHT 8
#endif

layout (local_size_x = FFX_FRAMEINTERPOLATION_THREAD_GROUP_WIDTH,
        local_size_y = FFX_FRAMEINTERPOLATION_THREAD_GROUP_HEIGHT,
        local_size_z = 1) in;

void main()
{
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    if (pos.x >= cbFrameInterpolation.iDisplaySize.x || pos.y >= cbFrameInterpolation.iDisplaySize.y) {
        return;
    }

    vec2 uv = (vec2(pos) + 0.5) * cbFrameInterpolation.fInvDisplaySize;
    FI_H4 currWithUi = FI_H4(texelFetch(r_current_back_buffer, pos, 0));
    FI_H4 currScene  = (cbFrameInterpolation.uHudLessValid != 0u)
        ? FI_H4(texelFetch(r_hud_less_color, pos, 0))
        : currWithUi;

    // History ping-pong: write this frame's HUD-less color directly instead of a full-screen copy.
    // For multi-frame generation (3x/4x), intermediate sub-frames set uSkipHistoryUpdate = 1.
    // When callers supply prevHudLessColor directly, uExternalPrevHistory = 1 skips the write entirely.
    if (cbFrameInterpolation.uSkipHistoryUpdate == 0u && cbFrameInterpolation.uExternalPrevHistory == 0u) {
        imageStore(rw_history_color, pos, vec4(currScene));
    }

    // Reset, camera jump, or widespread scene change: pass current frame through unchanged.
    bool sceneChange = (cbFrameInterpolation.uSceneChangeValid != 0u) &&
        (texelFetch(r_scene_change_detection, ivec2(0, 0), 0).r > cbFrameInterpolation.uSceneChangeThreshold);
    if (cbFrameInterpolation.uReset != 0u || sceneChange) {
        imageStore(rw_interpolated_output, pos, vec4(currWithUi));
        return;
    }

    // 1. Resolution-independent sampling: dilated MVs are at render res, optical flow at 1/4 display res
    vec2 gameMv = textureLod(sampler2D(r_dilated_motion_vectors, s_LinearClamp), uv, 0.0).rg;
    vec2 flowMv = textureLod(sampler2D(r_optical_flow, s_LinearClamp), uv, 0.0).rg;

    // 2. Resolution-normalized motion vector fusion
    vec2 mv;
    float mvConflict = 0.0;
    if (dot(gameMv, gameMv) > 1e-7) {
        // Normalize disagreement to display-resolution pixels instead of fixed UV^2.
        vec2 mvDiffPx = (flowMv - gameMv) * vec2(cbFrameInterpolation.iDisplaySize);
        float mvDiffPxSq = dot(mvDiffPx, mvDiffPx);
        float flowTrust = (mvDiffPxSq < 16.0) ? 0.2 : 0.0;
        mv = mix(gameMv, flowMv, flowTrust);
        mvConflict = smoothstep(16.0, 144.0, mvDiffPxSq);
    } else {
        mv = flowMv;
    }
    mv *= cbFrameInterpolation.fMotionScale;

    // 3. Bidirectional temporal coordinates at interpolationTime (typically 0.5)
    float t = clamp(cbFrameInterpolation.fInterpolationTime, 0.0, 1.0);
    const vec2 minUv = vec2(0.001);
    const vec2 maxUv = vec2(0.999);
    const bool isStatic = dot(mv, mv) < 1e-10;
    vec2 uvCurr = isStatic ? uv : clamp(uv - (1.0 - t) * mv, minUv, maxUv);
    vec2 uvPrev = isStatic ? uv : clamp(uv + t * mv,         minUv, maxUv);

    // 4. Sample bidirectional colors (history always holds HUD-less scene color).
    //    Skip the redundant current-frame texture fetch on static pixels where uvCurr == uv.
    FI_H4 colorCurr = isStatic
        ? currScene
        : FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr, 0.0));
    FI_H4 colorPrev = FI_H4(textureLod(sampler2D(r_history_color, s_LinearClamp), uvPrev, 0.0));

    // 5. Depth-linear + photometric + bidirectional flow-consistency disocclusion testing.
    //    Algebraically eliminate fDepthLinearB from |B/dc - B/dp| / min(B/dc, B/dp)
    //    -> |dp - dc| / min(dc, dp), cutting 3 FP32 divisions to 1 per pixel.
    const bool hasGameMv = dot(gameMv, gameMv) > 1e-7;
    float currDepth = textureLod(sampler2D(r_dilated_depth, s_PointClamp), uv, 0.0).r;
    float prevDepth = uintBitsToFloat(textureLod(usampler2D(r_reconstructed_prev_nearest_depth, s_PointClamp), uvPrev, 0.0).r);
    float dc = max(abs(currDepth + cbFrameInterpolation.fDepthLinearA), 1e-5);
    float dp = max(abs(prevDepth + cbFrameInterpolation.fDepthLinearA), 1e-5);
    float relDepthDelta = abs(dp - dc) / max(min(dc, dp), 1e-5);

    FI_H depthDisocc = FI_H(smoothstep(cbFrameInterpolation.fDepthThreshold * 0.5,
                                       cbFrameInterpolation.fDepthThreshold * 2.0,
                                       relDepthDelta));
    // Zero-extra-fetch photometric consistency catches non-geometry motion (particles/alpha/foliage)
    // ONLY where game MVs and optical flow actually disagree, so valid linear transitions stay exact.
    FI_H photoErr = (isStatic || mvConflict <= 0.0)
        ? FI_H(0.0)
        : dot(abs(colorCurr.rgb - colorPrev.rgb), FI_H3(0.299, 0.587, 0.114));
    FI_H photoDisocc = FI_H(smoothstep(0.30, 0.75, float(photoErr)) * mvConflict);
    FI_H disocc = max(depthDisocc, photoDisocc * FI_H(0.15));

    // Color-only flow-consistency disocclusion (when no depth delta and no game MVs):
    // check warpErr FIRST (zero extra fetches) and only sample revMv on mismatched edge pixels!
    bool colorOnlyMode = (cbFrameInterpolation.uHudLessValid == 0u) && (cbFrameInterpolation.uUiColorValid == 0u) && !hasGameMv;
    FI_H flowDisocc = FI_H(0.0);
    if (colorOnlyMode && !isStatic && depthDisocc < FI_H(0.05)) {
        FI_H warpErr = dot(abs(colorCurr.rgb - colorPrev.rgb), FI_H3(0.299, 0.587, 0.114));
        if (warpErr > FI_H(0.06)) {
            vec2 revMv = textureLod(sampler2D(r_optical_flow, s_LinearClamp), uvPrev, 0.0).rg;
            float mvDisagreePx = length((flowMv - revMv) * vec2(cbFrameInterpolation.iDisplaySize));
            if (mvDisagreePx > 4.0) {
                flowDisocc = FI_H(smoothstep(4.0, 18.0, mvDisagreePx) * smoothstep(0.06, 0.25, float(warpErr)));
                disocc = max(disocc, flowDisocc);
            }
        }
    }

    if (disocc > FI_H(0.05) && flowDisocc < FI_H(0.25)) {
        // 2-scale neighborhood inpainting from current frame around uvCurr (s_LinearClamp handles edges).
        vec2 off1 = cbFrameInterpolation.fInvDisplaySize * 2.0;
        FI_H4 n0 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2(-off1.x, 0.0), 0.0));
        FI_H4 n1 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2( off1.x, 0.0), 0.0));
        FI_H4 n2 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2(0.0, -off1.y), 0.0));
        FI_H4 n3 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2(0.0,  off1.y), 0.0));
        FI_H4 inpaintCurr = FI_H(0.2) * (colorCurr + n0 + n1 + n2 + n3);
        if (disocc > FI_H(0.5)) {
            vec2 off2 = cbFrameInterpolation.fInvDisplaySize * 6.0;
            FI_H4 w0 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2(-off2.x, 0.0), 0.0));
            FI_H4 w1 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2( off2.x, 0.0), 0.0));
            FI_H4 w2 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2(0.0, -off2.y), 0.0));
            FI_H4 w3 = FI_H4(textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr + vec2(0.0,  off2.y), 0.0));
            FI_H4 wideCurr = FI_H(0.25) * (w0 + w1 + w2 + w3);
            inpaintCurr = mix(inpaintCurr, wideCurr, (disocc - FI_H(0.5)) * FI_H(0.7));
        }
        colorCurr = mix(colorCurr, inpaintCurr, disocc * FI_H(0.5));
    }

    FI_H wPrev = (FI_H(1.0) - disocc) * FI_H(1.0 - t);
    FI_H wCurr = FI_H(1.0) - wPrev;

    FI_H4 interpolatedScene = wCurr * colorCurr + wPrev * colorPrev;

    // Color-only baked-HUD static edge guard: exact texelFetch (faster than bilinear) only
    // when warped colors actually disagree enough for a static HUD edge to have been smeared.
    if (colorOnlyMode && !isStatic) {
        FI_H3 dWarp = abs(colorCurr.rgb - colorPrev.rgb);
        FI_H warpedErr = max(dWarp.r, max(dWarp.g, dWarp.b));
        if (warpedErr > FI_H(0.025)) {
            FI_H4 prevAtPos = FI_H4(texelFetch(r_history_color, pos, 0));
            FI_H3 dPlace = abs(currScene.rgb - prevAtPos.rgb);
            FI_H inPlaceErr = max(dPlace.r, max(dPlace.g, dPlace.b));
            if (inPlaceErr < FI_H(0.035) && inPlaceErr + FI_H(0.025) < warpedErr) {
                FI_H hudHold = FI_H(clamp((float(warpedErr - inPlaceErr) - 0.025) / 0.08, 0.0, 1.0));
                FI_H4 stillAvg = FI_H(0.5) * (currScene + prevAtPos);
                interpolatedScene = mix(interpolatedScene, stillAvg, hudHold);
            }
        }
    }

    // Composite HUD/UI from the current frame only - never warp it with motion vectors.
    if (cbFrameInterpolation.uUiColorValid != 0u) {
        // Proper premultiplied-alpha UI overlay fixes dark/translucent HUDs & drop shadows.
        FI_H4 ui = FI_H4(texelFetch(r_ui_color, pos, 0));
        FI_H invAlpha = FI_H(1.0) - clamp(ui.a, FI_H(0.0), FI_H(1.0));
        imageStore(rw_interpolated_output, pos, vec4(interpolatedScene.rgb * invAlpha + ui.rgb, 1.0));
    } else {
        FI_H4 uiDelta = (cbFrameInterpolation.uHudLessValid != 0u)
            ? max(currWithUi - currScene, FI_H4(0.0)) : FI_H4(0.0);
        imageStore(rw_interpolated_output, pos, vec4(interpolatedScene + uiDelta * (FI_H(1.0) - disocc * FI_H(0.5))));
    }
}
