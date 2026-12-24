// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

layout (set = 0, binding = 0) uniform texture2D r_current_back_buffer;
layout (set = 0, binding = 1) uniform texture2D r_history_color;
layout (set = 0, binding = 2) uniform texture2D r_optical_flow;
layout (set = 0, binding = 3) uniform texture2D r_dilated_depth;
layout (set = 0, binding = 4) uniform texture2D r_dilated_motion_vectors;
layout (set = 0, binding = 5) uniform utexture2D r_reconstructed_prev_nearest_depth;

#if FFXM_FI_RGBA8_OUTPUT
layout (set = 0, binding = 6, rgba8) uniform image2D rw_interpolated_output;
#else
layout (set = 0, binding = 6, rgba16f) uniform image2D rw_interpolated_output;
#endif
layout (set = 0, binding = 7, rgba16f) uniform image2D rw_history_color;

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
} cbFrameInterpolation;

layout (set = 0, binding = 9) uniform texture2D r_hud_less_color;
layout (set = 0, binding = 10) uniform utexture2D r_scene_change_detection;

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
    vec4 currWithUi = texelFetch(r_current_back_buffer, pos, 0);
    vec4 currScene  = (cbFrameInterpolation.uHudLessValid != 0u)
        ? textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uv, 0.0)
        : currWithUi;

    // History ping-pong: write this frame's HUD-less color directly instead of a full-screen copy.
    // For multi-frame generation (3x/4x), intermediate sub-frames set uSkipHistoryUpdate = 1
    // so every generated frame reads the same (prev, curr) pair before the final sub-frame commits.
    if (cbFrameInterpolation.uSkipHistoryUpdate == 0u) {
        imageStore(rw_history_color, pos, currScene);
    }

    // Reset, camera jump, or widespread scene change: pass current frame through unchanged.
    bool sceneChange = (cbFrameInterpolation.uSceneChangeValid != 0u) &&
        (texelFetch(r_scene_change_detection, ivec2(0, 0), 0).r > cbFrameInterpolation.uSceneChangeThreshold);
    if (cbFrameInterpolation.uReset != 0u || sceneChange) {
        imageStore(rw_interpolated_output, pos, currWithUi);
        return;
    }

    // 1. Resolution-independent sampling: dilated MVs are at render res, optical flow at 1/4 display res
    vec2 gameMv = textureLod(sampler2D(r_dilated_motion_vectors, s_LinearClamp), uv, 0.0).rg;
    vec2 flowMv = textureLod(sampler2D(r_optical_flow, s_LinearClamp), uv, 0.0).rg;

    // 2. Consistency-checked motion vector fusion
    vec2 mv;
    if (dot(gameMv, gameMv) > 1e-7) {
        vec2 mvDiff = flowMv - gameMv;
        float flowTrust = (dot(mvDiff, mvDiff) < 0.0025) ? 0.2 : 0.0;
        mv = mix(gameMv, flowMv, flowTrust);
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
    vec4 colorCurr = isStatic
        ? currScene
        : textureLod(sampler2D(r_hud_less_color, s_LinearClamp), uvCurr, 0.0);
    vec4 colorPrev = textureLod(sampler2D(r_history_color, s_LinearClamp), uvPrev, 0.0);

    // 5. Depth-linear disocclusion testing + soft neighborhood inpainting.
    //    Linearizing device depth makes the threshold independent of near/far clip ratios,
    //    reversed-Z and infinite far planes.
    float currDepth = textureLod(sampler2D(r_dilated_depth, s_PointClamp), uv, 0.0).r;
    float prevDepth = uintBitsToFloat(textureLod(usampler2D(r_reconstructed_prev_nearest_depth, s_PointClamp), uvPrev, 0.0).r);
    float currZ = cbFrameInterpolation.fDepthLinearB / max(currDepth + cbFrameInterpolation.fDepthLinearA, 1e-5);
    float prevZ = cbFrameInterpolation.fDepthLinearB / max(prevDepth + cbFrameInterpolation.fDepthLinearA, 1e-5);
    float relDepthDelta = abs(currZ - prevZ) / max(min(currZ, prevZ), 1e-4);

    float disocc = smoothstep(cbFrameInterpolation.fDepthThreshold * 0.5,
                              cbFrameInterpolation.fDepthThreshold * 2.0,
                              relDepthDelta);

    if (disocc > 0.05) {
        // Neighborhood inpainting from current frame around uvCurr to avoid hard foreground halos
        vec2 off = cbFrameInterpolation.fInvDisplaySize * 2.0;
        vec4 n0 = textureLod(sampler2D(r_hud_less_color, s_LinearClamp), clamp(uvCurr + vec2(-off.x, 0.0), vec2(0.001), vec2(0.999)), 0.0);
        vec4 n1 = textureLod(sampler2D(r_hud_less_color, s_LinearClamp), clamp(uvCurr + vec2( off.x, 0.0), vec2(0.001), vec2(0.999)), 0.0);
        vec4 n2 = textureLod(sampler2D(r_hud_less_color, s_LinearClamp), clamp(uvCurr + vec2(0.0, -off.y), vec2(0.001), vec2(0.999)), 0.0);
        vec4 n3 = textureLod(sampler2D(r_hud_less_color, s_LinearClamp), clamp(uvCurr + vec2(0.0,  off.y), vec2(0.001), vec2(0.999)), 0.0);
        vec4 inpaintCurr = 0.2 * (colorCurr + n0 + n1 + n2 + n3);
        colorCurr = mix(colorCurr, inpaintCurr, disocc * 0.5);
    }

    float wPrev = (1.0 - disocc) * (1.0 - t);
    float wCurr = 1.0 - wPrev;

    vec4 interpolatedScene = wCurr * colorCurr + wPrev * colorPrev;
    // Composite HUD/UI from the current frame only - never warp it with motion vectors.
    vec4 uiDelta = (cbFrameInterpolation.uHudLessValid != 0u)
        ? max(currWithUi - currScene, vec4(0.0)) : vec4(0.0);
    imageStore(rw_interpolated_output, pos, interpolatedScene + uiDelta * (1.0 - disocc * 0.5));
}
