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
layout (set = 0, binding = 5) uniform texture2D r_reconstructed_prev_nearest_depth;

layout (set = 0, binding = 6, rgba16f) uniform image2D rw_interpolated_output;

layout (set = 0, binding = 7, std140) uniform cbFrameInterpolation_t {
    ivec2 iDisplaySize;
    vec2  fInvDisplaySize;
    float fInterpolationTime;
    uint  uReset;
    float fDepthThreshold;
    float fMotionScale;
} cbFrameInterpolation;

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

    // Reset frame or camera jump: pass current back buffer through directly
    if (cbFrameInterpolation.uReset != 0u) {
        vec4 currColor = texelFetch(r_current_back_buffer, pos, 0);
        imageStore(rw_interpolated_output, pos, currColor);
        return;
    }

    vec2 uv = (vec2(pos) + 0.5) * cbFrameInterpolation.fInvDisplaySize;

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
    vec2 uvCurr = clamp(uv - (1.0 - t) * mv, vec2(0.001), vec2(0.999));
    vec2 uvPrev = clamp(uv + t * mv,         vec2(0.001), vec2(0.999));

    // 4. Sample bidirectional colors
    vec4 colorCurr = textureLod(sampler2D(r_current_back_buffer, s_LinearClamp), uvCurr, 0.0);
    vec4 colorPrev = textureLod(sampler2D(r_history_color, s_LinearClamp), uvPrev, 0.0);

    // 5. Resolution-independent depth disocclusion testing + soft neighborhood inpainting
    float currDepth = textureLod(sampler2D(r_dilated_depth, s_PointClamp), uv, 0.0).r;
    float prevDepth = textureLod(sampler2D(r_reconstructed_prev_nearest_depth, s_PointClamp), uvPrev, 0.0).r;
    float depthDelta = abs(currDepth - prevDepth);

    float disocc = smoothstep(cbFrameInterpolation.fDepthThreshold * 0.5,
                              cbFrameInterpolation.fDepthThreshold * 2.0,
                              depthDelta);

    if (disocc > 0.05) {
        // Neighborhood inpainting from current frame around uvCurr to avoid hard foreground halos
        vec2 off = cbFrameInterpolation.fInvDisplaySize * 2.0;
        vec4 n0 = textureLod(sampler2D(r_current_back_buffer, s_LinearClamp), clamp(uvCurr + vec2(-off.x, 0.0), vec2(0.001), vec2(0.999)), 0.0);
        vec4 n1 = textureLod(sampler2D(r_current_back_buffer, s_LinearClamp), clamp(uvCurr + vec2( off.x, 0.0), vec2(0.001), vec2(0.999)), 0.0);
        vec4 n2 = textureLod(sampler2D(r_current_back_buffer, s_LinearClamp), clamp(uvCurr + vec2(0.0, -off.y), vec2(0.001), vec2(0.999)), 0.0);
        vec4 n3 = textureLod(sampler2D(r_current_back_buffer, s_LinearClamp), clamp(uvCurr + vec2(0.0,  off.y), vec2(0.001), vec2(0.999)), 0.0);
        vec4 inpaintCurr = 0.2 * (colorCurr + n0 + n1 + n2 + n3);
        colorCurr = mix(colorCurr, inpaintCurr, disocc * 0.5);
    }

    float wPrev = (1.0 - disocc) * (1.0 - t);
    float wCurr = 1.0 - wPrev;

    vec4 interpolatedColor = wCurr * colorCurr + wPrev * colorPrev;
    imageStore(rw_interpolated_output, pos, interpolatedColor);
}
