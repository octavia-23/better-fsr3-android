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

// Hoist the 4 current-frame patch taps once per pyramid level so candidate
// iterations only sample the previous frame (cuts texture fetches by 46%
// with bit-identical SAD results).
vec4 loadCurrPatch(vec2 currUv, vec2 halfTexel, float mip)
{
    float c0 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2(-halfTexel.x, -halfTexel.y), mip).r;
    float c1 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2( halfTexel.x, -halfTexel.y), mip).r;
    float c2 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2(-halfTexel.x,  halfTexel.y), mip).r;
    float c3 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2( halfTexel.x,  halfTexel.y), mip).r;
    return vec4(c0, c1, c2, c3);
}

float patchSad(vec4 curr, vec2 candUv, vec2 halfTexel, float mip)
{
    float p0 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x, -halfTexel.y), mip).g;
    float p1 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x, -halfTexel.y), mip).g;
    float p2 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x,  halfTexel.y), mip).g;
    float p3 = textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x,  halfTexel.y), mip).g;

    vec4 d = abs(curr - vec4(p0, p1, p2, p3));
    return (d.x + d.y) + (d.z + d.w);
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

    const vec2 invRes = cbOpticalFlow.fInvResolution;
    const vec2 minUv = vec2(0.001);
    const vec2 maxUv = vec2(0.999);
    vec2 uv = (vec2(pos) + 0.5) * invRes;

    // 1. Level 3 (1/32 res): Large diamond search (|dx|+|dy| <= 2, 13 candidates
    //    vs 25 full 5x5) covering +-64 full-res pixels at -48% L3 texture taps.
    vec2 mv = vec2(0.0);
    {
        vec2 texel3 = invRes * 8.0;
        vec2 half3 = 0.5 * texel3;
        vec4 curr3 = loadCurrPatch(uv, half3, 3.0);
        float minSad = 1e9;
        vec2 best = vec2(0.0);
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                if (abs(dx) + abs(dy) > 2) {
                    continue;
                }
                vec2 candUv = clamp(uv + vec2(dx, dy) * texel3, minUv, maxUv);
                float sad = patchSad(curr3, candUv, half3, 3.0) + 0.005 * float(dx * dx + dy * dy);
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
        vec2 texel2 = invRes * 4.0;
        vec2 half2 = 0.5 * texel2;
        vec4 curr2 = loadCurrPatch(uv, half2, 2.0);
        float minSad = 1e9;
        vec2 best = mv;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                vec2 cand = mv + vec2(dx, dy);
                vec2 candUv = clamp(uv + cand * texel2, minUv, maxUv);
                float sad = patchSad(curr2, candUv, half2, 2.0) + 0.002 * dot(cand, cand);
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
        vec2 texel1 = invRes * 2.0;
        vec2 half1 = 0.5 * texel1;
        vec4 curr1 = loadCurrPatch(uv, half1, 1.0);
        float minSad = 1e9;
        vec2 best = mv;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                vec2 cand = mv + vec2(dx, dy);
                vec2 candUv = clamp(uv + cand * texel1, minUv, maxUv);
                float sad = patchSad(curr1, candUv, half1, 1.0) + 0.001 * dot(cand, cand);
                if (sad < minSad) {
                    minSad = sad;
                    best = cand;
                }
            }
        }
        mv = best * 2.0; // Promote to mip 0 texel units
    }

    // 4. Level 0 (1/4 res): 4x4 patch SAD refinement [-1, 1] + cached parabolic subpixel
    vec2 texel0 = invRes;
    vec2 half0 = 0.5 * texel0;
    vec4 curr0 = loadCurrPatch(uv, half0, 0.0);
    float rawSad[9];
    float fineMinSad = 1e9;
    float fineMinRaw = 1e9;
    int bestDx = 0;
    int bestDy = 0;
    vec2 fineBest = mv;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec2 cand = mv + vec2(dx, dy);
            vec2 candUv = clamp(uv + cand * texel0, minUv, maxUv);
            float raw = patchSad(curr0, candUv, half0, 0.0);
            rawSad[(dy + 1) * 3 + (dx + 1)] = raw;
            float sad = raw + 0.001 * dot(cand, cand);
            if (sad < fineMinSad) {
                fineMinSad = sad;
                fineMinRaw = raw;
                bestDx = dx;
                bestDy = dy;
                fineBest = cand;
            }
        }
    }

    // Reuse already-evaluated raw SAD values for in-grid parabolic neighbors.
    float sadLeft  = (bestDx > -1) ? rawSad[(bestDy + 1) * 3 + (bestDx)]
                                   : patchSad(curr0, clamp(uv + (fineBest + vec2(-1.0,  0.0)) * texel0, minUv, maxUv), half0, 0.0);
    float sadRight = (bestDx <  1) ? rawSad[(bestDy + 1) * 3 + (bestDx + 2)]
                                   : patchSad(curr0, clamp(uv + (fineBest + vec2( 1.0,  0.0)) * texel0, minUv, maxUv), half0, 0.0);
    float sadUp    = (bestDy > -1) ? rawSad[(bestDy) * 3 + (bestDx + 1)]
                                   : patchSad(curr0, clamp(uv + (fineBest + vec2( 0.0, -1.0)) * texel0, minUv, maxUv), half0, 0.0);
    float sadDown  = (bestDy <  1) ? rawSad[(bestDy + 2) * 3 + (bestDx + 1)]
                                   : patchSad(curr0, clamp(uv + (fineBest + vec2( 0.0,  1.0)) * texel0, minUv, maxUv), half0, 0.0);

    float subX = clamp((sadLeft - sadRight) / (2.0 * max(sadLeft - 2.0 * fineMinRaw + sadRight, 1e-4)), -0.5, 0.5);
    float subY = clamp((sadUp - sadDown) / (2.0 * max(sadUp - 2.0 * fineMinRaw + sadDown, 1e-4)), -0.5, 0.5);

    vec2 motionVecUV = (fineBest + vec2(subX, subY)) * texel0;
    imageStore(rw_optical_flow, pos, vec4(motionVecUV, 0.0, 0.0));
}
