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
layout (set = 0, binding = 5) uniform texture2D r_global_motion;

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

// Shared workgroup tile for zero-extra-pass 5-tap cross median outlier filtering + HUD-lock flags.
shared vec2 s_Flow[8][8];
shared uint s_HudLock[8][8];

// Hoist the 4 current-frame patch taps once per pyramid level so candidate
// iterations only sample the previous frame (cuts texture fetches by 46%).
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

// Mean-normalized (zero-mean) patch SAD: invariant to exposure swings / muzzle flashes
// while keeping identical texture fetch count as patchSad.
OF_H patchZnSad(OF_H4 curr, OF_H currMean, vec2 candUv, vec2 halfTexel, float mip)
{
    OF_H p0 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x, -halfTexel.y), mip).g);
    OF_H p1 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x, -halfTexel.y), mip).g);
    OF_H p2 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2(-halfTexel.x,  halfTexel.y), mip).g);
    OF_H p3 = OF_H(textureLod(sampler2D(r_optical_flow_pyramid, s_LinearClamp), candUv + vec2( halfTexel.x,  halfTexel.y), mip).g);

    OF_H4 pv = OF_H4(p0, p1, p2, p3);
    OF_H pMean = OF_H(0.25) * ((p0 + p1) + (p2 + p3));
    OF_H4 d = abs((curr - OF_H4(currMean)) - (pv - OF_H4(pMean)));
    return (d.x + d.y) + (d.z + d.w);
}

OF_H patchMean(OF_H4 p)
{
    return OF_H(0.25) * ((p.x + p.y) + (p.z + p.w));
}

OF_H patchRange(OF_H4 p)
{
    OF_H lo = min(min(p.x, p.y), min(p.z, p.w));
    OF_H hi = max(max(p.x, p.y), max(p.z, p.w));
    return hi - lo;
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
    const vec2 invRes = cbOpticalFlow.fInvResolution;
    const vec2 minUv = vec2(0.001);
    const vec2 maxUv = vec2(0.999);

    // Read precomputed single-workgroup global camera motion (+-384 full-res px reach):
    // xy = global shift in mip0 texels, z = magnitude in mip3 texels, w = exposureShift flag.
    vec4 gm = (cbOpticalFlow.uReset == 0u)
        ? texelFetch(r_global_motion, ivec2(0, 0), 0)
        : vec4(0.0);
    vec2  camMv0 = gm.xy;
    vec2  camMv2 = camMv0 * 0.25;
    vec2  camMv3 = camMv0 * 0.125;
    float globalCamMag = gm.z;
    bool  useZnSad = (cbOpticalFlow.uReset == 0u) && (gm.w > 0.5);

    vec2 motionVecUV = vec2(0.0);
    uint isHudLocked = 0u;

#define EVAL_SAD(currP, currM, cUv, hTex, mipL) \
    (useZnSad ? patchZnSad((currP), (currM), (cUv), (hTex), (mipL)) : patchSad((currP), (cUv), (hTex), (mipL)))

    if (inBounds && cbOpticalFlow.uReset == 0u) {
        vec2 uv = (vec2(pos) + 0.5) * invRes;
        const vec2 texel0 = invRes;
        const vec2 half0  = 0.5 * texel0;
        const OF_H4 curr0 = loadCurrPatch(uv, half0, 0.0);
        const OF_H  currMean0 = patchMean(curr0);
        const OF_H  currRange0 = patchRange(curr0);

        const OF_H zeroSad0 = patchSad(curr0, uv, half0, 0.0);
        const OF_H staticThresh = OF_H(0.002);

        // Baked-HUD hold: textured patch that stays nearly identical in place while
        // the global camera is actively panning is a screen-space HUD element.
        if (globalCamMag >= 0.75 && zeroSad0 < OF_H(0.020) && currRange0 > OF_H(0.030)) {
            vec2 camUv = clamp(uv + camMv0 * texel0, minUv, maxUv);
            OF_H camSad0 = EVAL_SAD(curr0, currMean0, camUv, half0, 0.0);
            if (zeroSad0 + OF_H(0.025) < camSad0) {
                isHudLocked = 1u;
                motionVecUV = vec2(0.0);
            }
        }

        if (isHudLocked == 0u && zeroSad0 > staticThresh) {
            // Unclamp temporal predictor to +-96 mip0 texels (+-384 full-res px) to match camera reach
            vec2 prevFlowUv = texelFetch(r_prev_optical_flow, pos, 0).rg;
            vec2 prevMv0 = clamp(prevFlowUv * vec2(cbOpticalFlow.iResolution), vec2(-96.0), vec2(96.0));
            vec2 prevMv3 = round(prevMv0 * 0.125);

            // 1. Level 3 (1/32 res): Evaluate competing seeds (0, global camera, prev temporal)
            //    then run a local diamond refinement around the winner.
            vec2 mv = vec2(0.0);
            {
                vec2 texel3 = invRes * 8.0;
                vec2 half3 = 0.5 * texel3;
                OF_H4 curr3 = loadCurrPatch(uv, half3, 3.0);
                OF_H  currMean3 = patchMean(curr3);
                OF_H minSad = OF_H(1000.0);
                vec2 best = vec2(0.0);

                // Local diamond centered at (0, 0)
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        if (abs(dx) + abs(dy) > 2) continue;
                        vec2 cand = vec2(dx, dy);
                        vec2 candUv = clamp(uv + cand * texel3, minUv, maxUv);
                        OF_H sad = EVAL_SAD(curr3, currMean3, candUv, half3, 3.0) + OF_H(0.002 * float(dx * dx + dy * dy));
                        if (sad < minSad) {
                            minSad = sad;
                            best = cand;
                        }
                    }
                }
                // Competing seed: global camera shift (+-12 mip3 texels = +-384 full-res px!)
                if (globalCamMag >= 0.5) {
                    vec2 camUv = clamp(uv + camMv3 * texel3, minUv, maxUv);
                    OF_H camSad = EVAL_SAD(curr3, currMean3, camUv, half3, 3.0) + OF_H(0.0005 * dot(camMv3, camMv3));
                    if (camSad < minSad) {
                        minSad = camSad;
                        best = camMv3;
                    }
                    const ivec2 offs[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
                    for (int i = 0; i < 4; ++i) {
                        vec2 c = camMv3 + vec2(offs[i]);
                        vec2 cUv = clamp(uv + c * texel3, minUv, maxUv);
                        OF_H s = EVAL_SAD(curr3, currMean3, cUv, half3, 3.0) + OF_H(0.0005 * dot(c, c));
                        if (s < minSad) {
                            minSad = s;
                            best = c;
                        }
                    }
                }
                // Competing seed: temporal predictor
                if (abs(prevMv3.x) + abs(prevMv3.y) > 2.0) {
                    vec2 predUv = clamp(uv + prevMv3 * texel3, minUv, maxUv);
                    OF_H predSad = EVAL_SAD(curr3, currMean3, predUv, half3, 3.0) + OF_H(0.0008 * dot(prevMv3, prevMv3));
                    if (predSad < minSad) {
                        best = prevMv3;
                    }
                }
                mv = best * 2.0; // Promote to mip 2 texel units
            }

            // 2. Level 2 (1/16 res): Cross-diamond refinement
            {
                vec2 texel2 = invRes * 4.0;
                vec2 half2 = 0.5 * texel2;
                OF_H4 curr2 = loadCurrPatch(uv, half2, 2.0);
                OF_H  currMean2 = patchMean(curr2);
                vec2 best = mv;
                OF_H minSad = EVAL_SAD(curr2, currMean2, clamp(uv + mv * texel2, minUv, maxUv), half2, 2.0) + OF_H(0.001 * dot(mv, mv));
                bool centerBest = true;

                if (globalCamMag >= 0.5) {
                    vec2 cam2 = camMv2;
                    OF_H camSad2 = EVAL_SAD(curr2, currMean2, clamp(uv + cam2 * texel2, minUv, maxUv), half2, 2.0) + OF_H(0.0004 * dot(cam2, cam2));
                    if (camSad2 < minSad) {
                        minSad = camSad2;
                        best = cam2;
                        centerBest = false;
                    }
                }

                const ivec2 crossOffsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
                for (int i = 0; i < 4; ++i) {
                    vec2 cand = mv + vec2(crossOffsets[i]);
                    vec2 candUv = clamp(uv + cand * texel2, minUv, maxUv);
                    OF_H sad = EVAL_SAD(curr2, currMean2, candUv, half2, 2.0) + OF_H(0.001 * dot(cand, cand));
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
                        OF_H sad = EVAL_SAD(curr2, currMean2, candUv, half2, 2.0) + OF_H(0.001 * dot(cand, cand));
                        if (sad < minSad) {
                            minSad = sad;
                            best = cand;
                        }
                    }
                }
                mv = best * 2.0; // Promote to mip 1 texel units
            }

            // 3. Level 1 (1/8 res): Cross-diamond refinement
            {
                vec2 texel1 = invRes * 2.0;
                vec2 half1 = 0.5 * texel1;
                OF_H4 curr1 = loadCurrPatch(uv, half1, 1.0);
                OF_H  currMean1 = patchMean(curr1);
                vec2 best = mv;
                OF_H minSad = EVAL_SAD(curr1, currMean1, clamp(uv + mv * texel1, minUv, maxUv), half1, 1.0) + OF_H(0.0005 * dot(mv, mv));
                bool centerBest = true;

                const ivec2 crossOffsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
                for (int i = 0; i < 4; ++i) {
                    vec2 cand = mv + vec2(crossOffsets[i]);
                    vec2 candUv = clamp(uv + cand * texel1, minUv, maxUv);
                    OF_H sad = EVAL_SAD(curr1, currMean1, candUv, half1, 1.0) + OF_H(0.0005 * dot(cand, cand));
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
                        OF_H sad = EVAL_SAD(curr1, currMean1, candUv, half1, 1.0) + OF_H(0.0005 * dot(cand, cand));
                        if (sad < minSad) {
                            minSad = sad;
                            best = cand;
                        }
                    }
                }
                mv = best * 2.0; // Promote to mip 0 texel units
            }

            // 4. Level 0 (1/4 res): Motion R.A.N.G.E. neighbor candidate check
            {
                vec2 rangeBest = mv;
                OF_H rangeMin = EVAL_SAD(curr0, currMean0, clamp(uv + mv * texel0, minUv, maxUv), half0, 0.0);
                OF_H zeroE = EVAL_SAD(curr0, currMean0, uv, half0, 0.0);
                if (zeroE + OF_H(0.002) < rangeMin) {
                    rangeMin = zeroE;
                    rangeBest = vec2(0.0);
                }
                if (globalCamMag >= 0.5) {
                    OF_H camE = EVAL_SAD(curr0, currMean0, clamp(uv + camMv0 * texel0, minUv, maxUv), half0, 0.0);
                    if (camE + OF_H(0.001) < rangeMin) {
                        rangeMin = camE;
                        rangeBest = camMv0;
                    }
                }
                const ivec2 nOff[4] = ivec2[4](ivec2(-6, 0), ivec2(6, 0), ivec2(0, -6), ivec2(0, 6));
                ivec2 maxP = cbOpticalFlow.iResolution - ivec2(1);
                for (int i = 0; i < 4; ++i) {
                    ivec2 np = clamp(pos + nOff[i], ivec2(0), maxP);
                    vec2 nmv = clamp(texelFetch(r_prev_optical_flow, np, 0).rg * vec2(cbOpticalFlow.iResolution), vec2(-96.0), vec2(96.0));
                    if (dot(nmv - rangeBest, nmv - rangeBest) > 1.0) {
                        OF_H ns = EVAL_SAD(curr0, currMean0, clamp(uv + nmv * texel0, minUv, maxUv), half0, 0.0);
                        if (ns + OF_H(0.002) < rangeMin) {
                            rangeMin = ns;
                            rangeBest = nmv;
                        }
                    }
                }
                mv = rangeBest;
            }

            // 5. Level 0 fine 3x3 refinement + cached parabolic subpixel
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
                    OF_H raw = EVAL_SAD(curr0, currMean0, candUv, half0, 0.0);
                    rawSad[(dy + 1) * 3 + (dx + 1)] = raw;
                    OF_H sad = raw + OF_H(0.0004 * dot(cand, cand));
                    if (sad < fineMinSad) {
                        fineMinSad = sad;
                        fineMinRaw = raw;
                        bestDx = dx;
                        bestDy = dy;
                        fineBest = cand;
                    }
                }
            }

            OF_H sadLeft  = (bestDx > -1) ? rawSad[(bestDy + 1) * 3 + (bestDx)]
                                          : EVAL_SAD(curr0, currMean0, clamp(uv + (fineBest + vec2(-1.0,  0.0)) * texel0, minUv, maxUv), half0, 0.0);
            OF_H sadRight = (bestDx <  1) ? rawSad[(bestDy + 1) * 3 + (bestDx + 2)]
                                          : EVAL_SAD(curr0, currMean0, clamp(uv + (fineBest + vec2( 1.0,  0.0)) * texel0, minUv, maxUv), half0, 0.0);
            OF_H sadUp    = (bestDy > -1) ? rawSad[(bestDy) * 3 + (bestDx + 1)]
                                          : EVAL_SAD(curr0, currMean0, clamp(uv + (fineBest + vec2( 0.0, -1.0)) * texel0, minUv, maxUv), half0, 0.0);
            OF_H sadDown  = (bestDy <  1) ? rawSad[(bestDy + 2) * 3 + (bestDx + 1)]
                                          : EVAL_SAD(curr0, currMean0, clamp(uv + (fineBest + vec2( 0.0,  1.0)) * texel0, minUv, maxUv), half0, 0.0);

            float subX = clamp(float(sadLeft - sadRight) / (2.0 * max(float(sadLeft) - 2.0 * float(fineMinRaw) + float(sadRight), 1e-4)), -0.5, 0.5);
            float subY = clamp(float(sadUp - sadDown) / (2.0 * max(float(sadUp) - 2.0 * float(fineMinRaw) + float(sadDown), 1e-4)), -0.5, 0.5);

            motionVecUV = (fineBest + vec2(subX, subY)) * texel0;
        }
    }
#undef EVAL_SAD

    // 6. Workgroup 5-tap cross median filter (skips HUD-locked pixels so they stay zero
    //    AND never pull neighboring world vectors toward zero).
    s_Flow[lid.y][lid.x] = motionVecUV;
    s_HudLock[lid.y][lid.x] = isHudLocked;
    barrier();

    if (inBounds) {
        if (cbOpticalFlow.uReset != 0u) {
            imageStore(rw_optical_flow, pos, vec4(0.0));
            imageStore(rw_optical_flow_history, pos, vec4(0.0));
        } else if (isHudLocked != 0u) {
            imageStore(rw_optical_flow, pos, vec4(0.0));
            imageStore(rw_optical_flow_history, pos, vec4(0.0));
        } else {
            ivec2 lN = ivec2(lid.x, max(lid.y - 1, 0));
            ivec2 lS = ivec2(lid.x, min(lid.y + 1, 7));
            ivec2 lW = ivec2(max(lid.x - 1, 0), lid.y);
            ivec2 lE = ivec2(min(lid.x + 1, 7), lid.y);
            vec2 c = s_Flow[lid.y][lid.x];
            vec2 fN = (s_HudLock[lN.y][lN.x] != 0u) ? c : s_Flow[lN.y][lN.x];
            vec2 fS = (s_HudLock[lS.y][lS.x] != 0u) ? c : s_Flow[lS.y][lS.x];
            vec2 fW = (s_HudLock[lW.y][lW.x] != 0u) ? c : s_Flow[lW.y][lW.x];
            vec2 fE = (s_HudLock[lE.y][lE.x] != 0u) ? c : s_Flow[lE.y][lE.x];
            vec2 filtered = vec2(median5(OF_H2(c), OF_H2(fN), OF_H2(fS), OF_H2(fW), OF_H2(fE)));
            imageStore(rw_optical_flow, pos, vec4(filtered, 0.0, 0.0));
            imageStore(rw_optical_flow_history, pos, vec4(filtered, 0.0, 0.0));
        }
    }
}
