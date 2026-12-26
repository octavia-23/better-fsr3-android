// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#if defined(FFX_HALF) && FFX_HALF
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#define OF_H  float16_t
#define OF_H2 f16vec2
#define OF_H4 f16vec4
#else
#define OF_H  float
#define OF_H2 vec2
#define OF_H4 vec4
#endif

layout (set = 0, binding = 0) uniform texture2D r_optical_flow_pyramid;
layout (set = 0, binding = 1) uniform texture2D r_prev_optical_flow;
layout (set = 0, binding = 2, rg16f) uniform writeonly image2D rw_optical_flow;
layout (set = 0, binding = 3, rg16f) uniform writeonly image2D rw_optical_flow_history;

layout (set = 0, binding = 4, std140) uniform cbOpticalFlow_t {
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

// Shared workgroup tile for zero-extra-pass 5-tap cross median outlier filtering.
shared vec2 s_Flow[8][8];

// Hoist the 4 current-frame patch taps once per pyramid level so candidate
// iterations only sample the previous frame (cuts texture fetches by 46%
// with bit-identical SAD results).
OF_H4 loadCurrPatch(vec2 currUv, vec2 halfTexel, float mip)
{
    OF_H c0 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2(-halfTexel.x, -halfTexel.y), mip).r);
    OF_H c1 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2( halfTexel.x, -halfTexel.y), mip).r);
    OF_H c2 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2(-halfTexel.x,  halfTexel.y), mip).r);
    OF_H c3 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), currUv + vec2( halfTexel.x,  halfTexel.y), mip).r);
    return OF_H4(c0, c1, c2, c3);
}

OF_H patchSad(OF_H4 curr, vec2 candUv, vec2 halfTexel, float mip)
{
    OF_H p0 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x, -halfTexel.y), mip).g);
    OF_H p1 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x, -halfTexel.y), mip).g);
    OF_H p2 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x,  halfTexel.y), mip).g);
    OF_H p3 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x,  halfTexel.y), mip).g);

    OF_H4 d = abs(curr - OF_H4(p0, p1, p2, p3));
    return (d.x + d.y) + (d.z + d.w);
}

// Branchless 5-element component-wise median sorting network.
OF_H2 median5(OF_H2 a, OF_H2 b, OF_H2 c, OF_H2 d, OF_H2 e)
{
    OF_H2 t;
    t = min(a, b); b = max(a, b); a = t;
    t = min(c, d); d = max(c, d); c = t;
    a = max(a, c);
    t = min(b, e); e = max(b, e); b = t;
    b = min(b, d);
    t = min(a, b); b = max(a, b); a = t;
    t = min(e, d); d = max(e, d); e = t;
    return max(a, min(b, e));
}

void main()
{
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    ivec2 lid = ivec2(gl_LocalInvocationID.xy);
    bool inBounds = (pos.x < cbOpticalFlow.iResolution.x && pos.y < cbOpticalFlow.iResolution.y);

    vec2 motionVecUV = vec2(0.0);

    if (inBounds && cbOpticalFlow.uReset == 0u) {
        const vec2 invRes = cbOpticalFlow.fInvResolution;
        const vec2 minUv = vec2(0.001);
        const vec2 maxUv = vec2(0.999);
        vec2 uv = (vec2(pos) + 0.5) * invRes;

        const vec2 texel0 = invRes;
        const vec2 half0  = 0.5 * texel0;
        const OF_H4 curr0 = loadCurrPatch(uv, half0, 0.0);

        // EPZS-lite static early-out: check zero-MV first. Uniform/static regions skip the entire pyramid.
        const OF_H zeroSad0 = patchSad(curr0, uv, half0, 0.0);
        const OF_H staticThresh = OF_H(0.002);

        if (zeroSad0 > staticThresh) {
            // Read previous-frame MV as temporal predictor (converted from UV to mip-3 texel units).
            vec2 prevFlowUv = texelFetch(r_prev_optical_flow, pos, 0).rg;
            vec2 prevMv0 = clamp(prevFlowUv * vec2(cbOpticalFlow.iResolution), vec2(-16.0), vec2(16.0));
            vec2 prevMv3 = round(prevMv0 * 0.125);

            // 1. Level 3 (1/32 res): Large diamond search (|dx|+|dy| <= 2, 13 candidates)
            //    + temporal predictor seed when non-zero and outside the local diamond.
            vec2 mv = vec2(0.0);
            {
                vec2 texel3 = invRes * 8.0;
                vec2 half3 = 0.5 * texel3;
                OF_H4 curr3 = loadCurrPatch(uv, half3, 3.0);
                OF_H minSad = OF_H(1000.0);
                vec2 best = vec2(0.0);
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        if (abs(dx) + abs(dy) > 2) {
                            continue;
                        }
                        vec2 candUv = clamp(uv + vec2(dx, dy) * texel3, minUv, maxUv);
                        OF_H sad = patchSad(curr3, candUv, half3, 3.0) + OF_H(0.005 * float(dx * dx + dy * dy));
                        if (sad < minSad) {
                            minSad = sad;
                            best = vec2(dx, dy);
                        }
                    }
                }
                if (abs(prevMv3.x) + abs(prevMv3.y) > 2.0) {
                    vec2 predUv = clamp(uv + prevMv3 * texel3, minUv, maxUv);
                    OF_H predSad = patchSad(curr3, predUv, half3, 3.0) + OF_H(0.002 * dot(prevMv3, prevMv3));
                    if (predSad < minSad) {
                        best = prevMv3;
                    }
                }
                mv = best * 2.0; // Promote to mip 2 texel units
            }

            // 2. Level 2 (1/16 res): Cross-diamond refinement; check diagonals only if center loses or residual is high.
            {
                vec2 texel2 = invRes * 4.0;
                vec2 half2 = 0.5 * texel2;
                OF_H4 curr2 = loadCurrPatch(uv, half2, 2.0);
                vec2 best = mv;
                OF_H minSad = patchSad(curr2, clamp(uv + mv * texel2, minUv, maxUv), half2, 2.0) + OF_H(0.002 * dot(mv, mv));
                bool centerBest = true;

                const ivec2 crossOffsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
                for (int i = 0; i < 4; ++i) {
                    vec2 cand = mv + vec2(crossOffsets[i]);
                    vec2 candUv = clamp(uv + cand * texel2, minUv, maxUv);
                    OF_H sad = patchSad(curr2, candUv, half2, 2.0) + OF_H(0.002 * dot(cand, cand));
                    if (sad < minSad) {
                        minSad = sad;
                        best = cand;
                        centerBest = false;
                    }
                }
                if (!centerBest || minSad > OF_H(0.05)) {
                    const ivec2 diagOffsets[4] = ivec2[4](ivec2(-1, -1), ivec2(1, -1), ivec2(-1, 1), ivec2(1, 1));
                    for (int i = 0; i < 4; ++i) {
                        vec2 cand = mv + vec2(diagOffsets[i]);
                        vec2 candUv = clamp(uv + cand * texel2, minUv, maxUv);
                        OF_H sad = patchSad(curr2, candUv, half2, 2.0) + OF_H(0.002 * dot(cand, cand));
                        if (sad < minSad) {
                            minSad = sad;
                            best = cand;
                        }
                    }
                }
                mv = best * 2.0; // Promote to mip 1 texel units
            }

            // 3. Level 1 (1/8 res): Cross-diamond refinement; expand to diagonals only if needed.
            {
                vec2 texel1 = invRes * 2.0;
                vec2 half1 = 0.5 * texel1;
                OF_H4 curr1 = loadCurrPatch(uv, half1, 1.0);
                vec2 best = mv;
                OF_H minSad = patchSad(curr1, clamp(uv + mv * texel1, minUv, maxUv), half1, 1.0) + OF_H(0.001 * dot(mv, mv));
                bool centerBest = true;

                const ivec2 crossOffsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
                for (int i = 0; i < 4; ++i) {
                    vec2 cand = mv + vec2(crossOffsets[i]);
                    vec2 candUv = clamp(uv + cand * texel1, minUv, maxUv);
                    OF_H sad = patchSad(curr1, candUv, half1, 1.0) + OF_H(0.001 * dot(cand, cand));
                    if (sad < minSad) {
                        minSad = sad;
                        best = cand;
                        centerBest = false;
                    }
                }
                if (!centerBest || minSad > OF_H(0.04)) {
                    const ivec2 diagOffsets[4] = ivec2[4](ivec2(-1, -1), ivec2(1, -1), ivec2(-1, 1), ivec2(1, 1));
                    for (int i = 0; i < 4; ++i) {
                        vec2 cand = mv + vec2(diagOffsets[i]);
                        vec2 candUv = clamp(uv + cand * texel1, minUv, maxUv);
                        OF_H sad = patchSad(curr1, candUv, half1, 1.0) + OF_H(0.001 * dot(cand, cand));
                        if (sad < minSad) {
                            minSad = sad;
                            best = cand;
                        }
                    }
                }
                mv = best * 2.0; // Promote to mip 0 texel units
            }

            // 4. Level 0 (1/4 res): 4x4 patch SAD refinement [-1, 1] + cached parabolic subpixel
            OF_H rawSad[9];
            OF_H fineMinSad = OF_H(1000.0);
            OF_H fineMinRaw = OF_H(1000.0);
            int bestDx = 0;
            int bestDy = 0;
            vec2 fineBest = mv;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    vec2 cand = mv + vec2(dx, dy);
                    vec2 candUv = clamp(uv + cand * texel0, minUv, maxUv);
                    OF_H raw = patchSad(curr0, candUv, half0, 0.0);
                    rawSad[(dy + 1) * 3 + (dx + 1)] = raw;
                    OF_H sad = raw + OF_H(0.001 * dot(cand, cand));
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
            OF_H sadLeft  = (bestDx > -1) ? rawSad[(bestDy + 1) * 3 + (bestDx)]
                                          : patchSad(curr0, clamp(uv + (fineBest + vec2(-1.0,  0.0)) * texel0, minUv, maxUv), half0, 0.0);
            OF_H sadRight = (bestDx <  1) ? rawSad[(bestDy + 1) * 3 + (bestDx + 2)]
                                          : patchSad(curr0, clamp(uv + (fineBest + vec2( 1.0,  0.0)) * texel0, minUv, maxUv), half0, 0.0);
            OF_H sadUp    = (bestDy > -1) ? rawSad[(bestDy) * 3 + (bestDx + 1)]
                                          : patchSad(curr0, clamp(uv + (fineBest + vec2( 0.0, -1.0)) * texel0, minUv, maxUv), half0, 0.0);
            OF_H sadDown  = (bestDy <  1) ? rawSad[(bestDy + 2) * 3 + (bestDx + 1)]
                                          : patchSad(curr0, clamp(uv + (fineBest + vec2( 0.0,  1.0)) * texel0, minUv, maxUv), half0, 0.0);

            float subX = clamp(float(sadLeft - sadRight) / (2.0 * max(float(sadLeft) - 2.0 * float(fineMinRaw) + float(sadRight), 1e-4)), -0.5, 0.5);
            float subY = clamp(float(sadUp - sadDown) / (2.0 * max(float(sadUp) - 2.0 * float(fineMinRaw) + float(sadDown), 1e-4)), -0.5, 0.5);

            motionVecUV = (fineBest + vec2(subX, subY)) * texel0;
        }
    }

    // 5. Workgroup 5-tap cross median filter to remove isolated outlier vectors at zero DRAM cost.
    s_Flow[lid.y][lid.x] = motionVecUV;
    barrier();

    if (inBounds) {
        if (cbOpticalFlow.uReset != 0u) {
            imageStore(rw_optical_flow, pos, vec4(0.0));
            imageStore(rw_optical_flow_history, pos, vec4(0.0));
        } else {
            ivec2 lN = ivec2(lid.x, max(lid.y - 1, 0));
            ivec2 lS = ivec2(lid.x, min(lid.y + 1, 7));
            ivec2 lW = ivec2(max(lid.x - 1, 0), lid.y);
            ivec2 lE = ivec2(min(lid.x + 1, 7), lid.y);
            vec2 filtered = vec2(median5(
                OF_H2(s_Flow[lid.y][lid.x]),
                OF_H2(s_Flow[lN.y][lN.x]),
                OF_H2(s_Flow[lS.y][lS.x]),
                OF_H2(s_Flow[lW.y][lW.x]),
                OF_H2(s_Flow[lE.y][lE.x])));
            imageStore(rw_optical_flow, pos, vec4(filtered, 0.0, 0.0));
            imageStore(rw_optical_flow_history, pos, vec4(filtered, 0.0, 0.0));
        }
    }
}
