// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

layout (set = 0, binding = 0) uniform texture2D r_optical_flow_pyramid;
layout (set = 0, binding = 1, rg16f) uniform image2D rw_optical_flow;

layout (set = 0, binding = 2, std140) uniform cbOpticalFlow_t {
    ivec2 iResolution;
    vec2  fInvResolution;
    uint  uFrameIndex;
    float fSceneChangeThreshold;
    uint  uReset;
    uint  uPadding;
} cbOpticalFlow;

layout (set = 0, binding = 1000) uniform sampler s_LinearClamp;

#ifndef FFX_OPTICALFLOW_THREAD_GROUP_WIDTH
#define FFX_OPTICALFLOW_THREAD_GROUP_WIDTH 8
#endif
#ifndef FFX_OPTICALFLOW_THREAD_GROUP_HEIGHT
#define FFX_OPTICALFLOW_THREAD_GROUP_HEIGHT 8
#endif

layout (local_size_x = FFX_OPTICALFLOW_THREAD_GROUP_WIDTH,
        local_size_y = FFX_OPTICALFLOW_THREAD_GROUP_HEIGHT,
        local_size_z = 1) in;

float patchSadMip0(vec2 currUv, vec2 candUv, vec2 halfTexel)
{
    // 4 bilinearly-filtered taps cover a 4x4 patch at quarter-res for robust block matching
    float c0 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2(-halfTexel.x, -halfTexel.y), 0.0).r;
    float c1 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2( halfTexel.x, -halfTexel.y), 0.0).r;
    float c2 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2(-halfTexel.x,  halfTexel.y), 0.0).r;
    float c3 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2( halfTexel.x,  halfTexel.y), 0.0).r;

    float p0 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x, -halfTexel.y), 0.0).g;
    float p1 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x, -halfTexel.y), 0.0).g;
    float p2 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x,  halfTexel.y), 0.0).g;
    float p3 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x,  halfTexel.y), 0.0).g;

    return abs(c0 - p0) + abs(c1 - p1) + abs(c2 - p2) + abs(c3 - p3);
}

void main()
{
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    if (pos.x >= cbOpticalFlow.iResolution.x || pos.y >= cbOpticalFlow.iResolution.y) {
        return;
    }

    if (cbOpticalFlow.uReset != 0u) {
        imageStore(rw_optical_flow, pos, vec4(0.0, 0.0, 0.0, 0.0));
        return;
    }

    vec2 uv = (vec2(pos) + 0.5) * cbOpticalFlow.fInvResolution;

    // 1. Level 3 (1/32 res): Coarse search [-2, 2] covering +-64 full-res pixels
    vec2 mv = vec2(0.0);
    {
        vec2 texel3 = cbOpticalFlow.fInvResolution * 8.0;
        float curr3 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), uv, 3.0).r;
        float minSad = 1e9;
        vec2 best = vec2(0.0);
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                vec2 candUv = clamp(uv + vec2(dx, dy) * texel3, vec2(0.001), vec2(0.999));
                float prev3 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv, 3.0).g;
                float sad = abs(curr3 - prev3) + 0.005 * float(dx * dx + dy * dy);
                if (sad < minSad) {
                    minSad = sad;
                    best = vec2(dx, dy);
                }
            }
        }
        mv = best * 2.0; // Promote to mip 2 texel units
    }

    // 2. Level 2 (1/16 res): Refine [-1, 1]
    {
        vec2 texel2 = cbOpticalFlow.fInvResolution * 4.0;
        float curr2 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), uv, 2.0).r;
        float minSad = 1e9;
        vec2 best = mv;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                vec2 cand = mv + vec2(dx, dy);
                vec2 candUv = clamp(uv + cand * texel2, vec2(0.001), vec2(0.999));
                float prev2 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv, 2.0).g;
                float sad = abs(curr2 - prev2) + 0.002 * dot(cand, cand);
                if (sad < minSad) {
                    minSad = sad;
                    best = cand;
                }
            }
        }
        mv = best * 2.0; // Promote to mip 1 texel units
    }

    // 3. Level 1 (1/8 res): Refine [-1, 1]
    {
        vec2 texel1 = cbOpticalFlow.fInvResolution * 2.0;
        float curr1 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), uv, 1.0).r;
        float minSad = 1e9;
        vec2 best = mv;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                vec2 cand = mv + vec2(dx, dy);
                vec2 candUv = clamp(uv + cand * texel1, vec2(0.001), vec2(0.999));
                float prev1 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv, 1.0).g;
                float sad = abs(curr1 - prev1) + 0.001 * dot(cand, cand);
                if (sad < minSad) {
                    minSad = sad;
                    best = cand;
                }
            }
        }
        mv = best * 2.0; // Promote to mip 0 texel units
    }

    // 4. Level 0 (1/4 res): 4x4 patch SAD refinement [-1, 1] + parabolic subpixel
    vec2 texel0 = cbOpticalFlow.fInvResolution;
    float fineMinSad = 1e9;
    vec2 fineBest = mv;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec2 cand = mv + vec2(dx, dy);
            vec2 candUv = clamp(uv + cand * texel0, vec2(0.001), vec2(0.999));
            float sad = patchSadMip0(uv, candUv, 0.5 * texel0) + 0.001 * dot(cand, cand);
            if (sad < fineMinSad) {
                fineMinSad = sad;
                fineBest = cand;
            }
        }
    }

    float sadLeft  = patchSadMip0(uv, clamp(uv + (fineBest + vec2(-1.0,  0.0)) * texel0, vec2(0.001), vec2(0.999)), 0.5 * texel0);
    float sadRight = patchSadMip0(uv, clamp(uv + (fineBest + vec2( 1.0,  0.0)) * texel0, vec2(0.001), vec2(0.999)), 0.5 * texel0);
    float sadUp    = patchSadMip0(uv, clamp(uv + (fineBest + vec2( 0.0, -1.0)) * texel0, vec2(0.001), vec2(0.999)), 0.5 * texel0);
    float sadDown  = patchSadMip0(uv, clamp(uv + (fineBest + vec2( 0.0,  1.0)) * texel0, vec2(0.001), vec2(0.999)), 0.5 * texel0);

    float subX = clamp((sadLeft - sadRight) / (2.0 * max(sadLeft - 2.0 * fineMinSad + sadRight, 1e-4)), -0.5, 0.5);
    float subY = clamp((sadUp - sadDown) / (2.0 * max(sadUp - 2.0 * fineMinSad + sadDown, 1e-4)), -0.5, 0.5);

    vec2 motionVecUV = (fineBest + vec2(subX, subY)) * texel0;
    imageStore(rw_optical_flow, pos, vec4(motionVecUV, 0.0, 0.0));
}
