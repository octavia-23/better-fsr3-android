// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

layout (set = 0, binding = 0) uniform texture2D r_optical_flow_pyramid;
layout (set = 0, binding = 1, rgba16f) uniform writeonly image2D rw_global_motion;
layout (set = 0, binding = 2, r32ui) uniform writeonly uimage2D rw_scene_change_detection;

layout (set = 0, binding = 3, std140) uniform cbOpticalFlow_t {
    ivec2 iResolution;
    vec2  fInvResolution;
    uint  uFrameIndex;
    float fSceneChangeThreshold;
    uint  uReset;
    uint  uPadding;
} cbOpticalFlow;

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

shared vec4  s_ReduceA[64];
shared vec4  s_ReduceB[64];
shared float s_CamCost[64];
shared ivec2 s_CamShift[64];

// Single-workgroup (1x1x1) global camera-shift (+-384 full-res px reach) +
// Pearson / lit-pixel scene-cut detector (matching ZeroFG df_cam + df_cut).
// Running once per frame avoids 2,040x duplicate work across Search workgroups!
void main()
{
    uint tid = gl_LocalInvocationIndex;

    if (cbOpticalFlow.uReset != 0u) {
        if (tid == 0u) {
            imageStore(rw_global_motion, ivec2(0, 0), vec4(0.0));
            imageStore(rw_scene_change_detection, ivec2(0, 0), uvec4(0u));
        }
        return;
    }

    ivec2 mip3Size = max(ivec2(1), cbOpticalFlow.iResolution >> 3);
    int camRx = min(12, max(0, mip3Size.x - 1));
    int camRy = min(12, max(0, mip3Size.y - 1));
    int totalM3 = mip3Size.x * mip3Size.y;
    int strideM3 = max(1, (totalM3 + 63) / 64);

    // 1. Frame-wide statistics & zero-shift Pearson / lit-pixel correlation on mip3
    vec4 statA = vec4(0.0); // a, b, a*a, b*b
    vec4 statB = vec4(0.0); // a*b, n, litCount, zeroDiff
    vec4 litA  = vec4(0.0); // la, lb, la*la, lb*lb
    vec2 litB  = vec2(0.0); // la*lb, 0
    for (int idx = int(tid) * strideM3; idx < totalM3; idx += 64 * strideM3) {
        int mx = idx % mip3Size.x;
        int my = idx / mip3Size.x;
        vec2 ab = texelFetch(r_optical_flow_pyramid, ivec2(mx, my), 3).rg;
        float a = ab.r;
        float b = ab.g;
        statA += vec4(a, b, a * a, b * b);
        statB += vec4(a * b, 1.0, (a > 0.16 && b > 0.16) ? 1.0 : 0.0, abs(a - b));
        if (a > 0.16 && b > 0.16) {
            litA += vec4(a, b, a * a, b * b);
            litB.x += a * b;
        }
    }
    s_ReduceA[tid] = statA;
    s_ReduceB[tid] = statB;
    barrier();
    for (uint s = 32u; s > 0u; s >>= 1u) {
        if (tid < s) {
            s_ReduceA[tid] += s_ReduceA[tid + s];
            s_ReduceB[tid] += s_ReduceB[tid + s];
        }
        barrier();
    }
    vec4 gStatA = s_ReduceA[0];
    vec4 gStatB = s_ReduceB[0];
    float gn = max(1.0, gStatB.y);
    float meanA = gStatA.x / gn;
    float meanB = gStatA.y / gn;
    float varA = max(0.0, gStatA.z / gn - meanA * meanA);
    float varB = max(0.0, gStatA.w / gn - meanB * meanB);
    float cov  = gStatB.x / gn - meanA * meanB;
    float corr = (varA * varB > 1e-6) ? (cov / sqrt(varA * varB)) : ((max(varA, varB) > 1e-3) ? 0.0 : 1.0);
    float zeroDiffAvg = gStatB.w / gn;

    barrier();
    s_ReduceA[tid] = litA;
    s_ReduceB[tid] = vec4(litB.x, 0.0, 0.0, 0.0);
    barrier();
    for (uint s = 32u; s > 0u; s >>= 1u) {
        if (tid < s) {
            s_ReduceA[tid] += s_ReduceA[tid + s];
            s_ReduceB[tid].x += s_ReduceB[tid + s].x;
        }
        barrier();
    }
    float litN = gStatB.z;
    float corrLit = 0.0;
    if (litN * 10.0 >= gn && litN >= 2.0) {
        vec4 gl = s_ReduceA[0];
        float la = gl.x / litN;
        float lb = gl.y / litN;
        float vla = max(0.0, gl.z / litN - la * la);
        float vlb = max(0.0, gl.w / litN - lb * lb);
        float cl = s_ReduceB[0].x / litN - la * lb;
        corrLit = (vla * vlb > 1e-6) ? (cl / sqrt(vla * vlb)) : 1.0;
    }

    // 2. Cooperative global camera-shift search (+-12 mip3 = +-384 full-res px)
    ivec2 bestShift = ivec2(0);
    float bestCamCorr = corr;
    bool needCamSearch = (zeroDiffAvg > 0.015) && (max(varA, varB) >= 1e-4) && (camRx > 0 || camRy > 0);
    bool exposureShift = abs(meanA - meanB) > 0.05;
    if (needCamSearch) {
        int gx3 = min(8, mip3Size.x);
        int gy3 = min(5, mip3Size.y);
        int pts3 = gx3 * gy3;
        int nxStep = (camRx * 2) / 2 + 1;
        int nyStep = (camRy * 2) / 2 + 1;
        int totalShifts = nxStep * nyStep;

        float myBest = 1e9;
        ivec2 myShift = ivec2(0);
        for (int si = int(tid); si < totalShifts; si += 64) {
            int dx = (si % nxStep) * 2 - camRx;
            int dy = (si / nxStep) * 2 - camRy;
            float sa = 0.0, sb = 0.0, saa = 0.0, sbb = 0.0, sab = 0.0, rawE = 0.0, cnt = 0.0;
            for (int py = 0; py < gy3; ++py) {
                int my = (gy3 == 1) ? (mip3Size.y / 2) : (py * (mip3Size.y - 1) / (gy3 - 1));
                int y2 = my + dy;
                if (y2 < 0 || y2 >= mip3Size.y) continue;
                for (int px = 0; px < gx3; ++px) {
                    int mx = (gx3 == 1) ? (mip3Size.x / 2) : (px * (mip3Size.x - 1) / (gx3 - 1));
                    int x2 = mx + dx;
                    if (x2 < 0 || x2 >= mip3Size.x) continue;
                    float a = texelFetch(r_optical_flow_pyramid, ivec2(mx, my), 3).r;
                    float b = texelFetch(r_optical_flow_pyramid, ivec2(x2, y2), 3).g;
                    sa += a; sb += b; saa += a * a; sbb += b * b; sab += a * b;
                    rawE += min(abs((a - meanA) - (b - meanB)), 0.25);
                    cnt += 1.0;
                }
            }
            if (cnt >= max(2.0, float(pts3) * 0.45)) {
                float ma = sa / cnt, mb = sb / cnt;
                float va = max(0.0, saa / cnt - ma * ma);
                float vb = max(0.0, sbb / cnt - mb * mb);
                float cv = sab / cnt - ma * mb;
                float r = (va * vb > 1e-6) ? (cv / sqrt(va * vb)) : 0.0;
                float c = exposureShift ? (1.0 - r) : (rawE / cnt);
                if (c < myBest) {
                    myBest = c;
                    myShift = ivec2(dx, dy);
                }
            }
        }
        s_CamCost[tid] = myBest;
        s_CamShift[tid] = myShift;
        barrier();
        // Keep 8 diverse group winners across the search space.
        for (uint s = 4u; s > 0u; s >>= 1u) {
            if ((tid & 7u) < s) {
                if (s_CamCost[tid + s] < s_CamCost[tid]) {
                    s_CamCost[tid] = s_CamCost[tid + s];
                    s_CamShift[tid] = s_CamShift[tid + s];
                }
            }
            barrier();
        }

        // Verify the 8 winners + (0,0) on full-frequency mip0 (9x6 lattice).
        ivec2 qSize = cbOpticalFlow.iResolution;
        int gx0 = min(9, qSize.x);
        int gy0 = min(6, qSize.y);
        int pts0 = gx0 * gy0;

        float myCandCost = 1e9;
        float myCandCorr = -1.0;
        ivec2 myCandMv0 = ivec2(0);
        if (tid < 36u) {
            uint seedIdx = tid >> 2u;
            uint subIdx  = tid & 3u;
            ivec2 baseMv0 = (seedIdx == 8u) ? ivec2(0) : (s_CamShift[seedIdx * 8u] * 8);
            ivec2 subOff = ivec2(0);
            if (subIdx == 1u) subOff = ivec2(2, 0);
            else if (subIdx == 2u) subOff = ivec2(-2, 0);
            else if (subIdx == 3u) subOff = ivec2(0, -2);
            ivec2 d0 = clamp(baseMv0 + subOff, ivec2(-96), ivec2(96));

            float sa = 0.0, sb = 0.0, saa = 0.0, sbb = 0.0, sab = 0.0, rawE = 0.0, cnt = 0.0;
            for (int py = 0; py < gy0; ++py) {
                int my = (gy0 == 1) ? (qSize.y / 2) : (4 + py * max(1, qSize.y - 8) / max(1, gy0 - 1));
                int y2 = my + d0.y;
                if (y2 < 0 || y2 >= qSize.y) continue;
                for (int px = 0; px < gx0; ++px) {
                    int mx = (gx0 == 1) ? (qSize.x / 2) : (4 + px * max(1, qSize.x - 8) / max(1, gx0 - 1));
                    int x2 = mx + d0.x;
                    if (x2 < 0 || x2 >= qSize.x) continue;
                    float a = texelFetch(r_optical_flow_pyramid, ivec2(mx, my), 0).r;
                    float b = texelFetch(r_optical_flow_pyramid, ivec2(x2, y2), 0).g;
                    sa += a; sb += b; saa += a * a; sbb += b * b; sab += a * b;
                    rawE += min(abs((a - meanA) - (b - meanB)), 0.25);
                    cnt += 1.0;
                }
            }
            if (cnt >= max(2.0, float(pts0) * 0.40)) {
                float ma = sa / cnt, mb = sb / cnt;
                float va = max(0.0, saa / cnt - ma * ma);
                float vb = max(0.0, sbb / cnt - mb * mb);
                float cv = sab / cnt - ma * mb;
                float r = (va * vb > 1e-6) ? (cv / sqrt(va * vb)) : 0.0;
                myCandCorr = r;
                myCandCost = (exposureShift ? (1.0 - r) : (rawE / cnt)) + 0.0004 * float(abs(d0.x) + abs(d0.y));
                myCandMv0 = d0;
            }
        }
        s_CamCost[tid] = myCandCost;
        s_CamShift[tid] = myCandMv0;
        s_ReduceA[tid] = vec4(myCandCorr, 0.0, 0.0, 0.0);
        barrier();
        for (uint s = 32u; s > 0u; s >>= 1u) {
            if (tid < s) {
                if (s_CamCost[tid + s] < s_CamCost[tid]) {
                    s_CamCost[tid] = s_CamCost[tid + s];
                    s_CamShift[tid] = s_CamShift[tid + s];
                    s_ReduceA[tid] = s_ReduceA[tid + s];
                }
            }
            barrier();
        }
        ivec2 coarseMv0 = s_CamShift[0];

        // Fine 7x7 step-2 mip0 refine (+-6 mip0 = +-24 px) for exact camera shift + un-aliased corr.
        float myFineCost = 1e9;
        float myFineCorr = -1.0;
        ivec2 myFineMv0 = coarseMv0;
        if (tid < 49u) {
            int ox = (int(tid % 7u) - 3) * 2;
            int oy = (int(tid / 7u) - 3) * 2;
            ivec2 d0 = clamp(coarseMv0 + ivec2(ox, oy), ivec2(-96), ivec2(96));
            float sa = 0.0, sb = 0.0, saa = 0.0, sbb = 0.0, sab = 0.0, rawE = 0.0, cnt = 0.0;
            for (int py = 0; py < gy0; ++py) {
                int my = (gy0 == 1) ? (qSize.y / 2) : (4 + py * max(1, qSize.y - 8) / max(1, gy0 - 1));
                int y2 = my + d0.y;
                if (y2 < 0 || y2 >= qSize.y) continue;
                for (int px = 0; px < gx0; ++px) {
                    int mx = (gx0 == 1) ? (qSize.x / 2) : (4 + px * max(1, qSize.x - 8) / max(1, gx0 - 1));
                    int x2 = mx + d0.x;
                    if (x2 < 0 || x2 >= qSize.x) continue;
                    float a = texelFetch(r_optical_flow_pyramid, ivec2(mx, my), 0).r;
                    float b = texelFetch(r_optical_flow_pyramid, ivec2(x2, y2), 0).g;
                    sa += a; sb += b; saa += a * a; sbb += b * b; sab += a * b;
                    rawE += min(abs((a - meanA) - (b - meanB)), 0.25);
                    cnt += 1.0;
                }
            }
            if (cnt >= max(2.0, float(pts0) * 0.40)) {
                float ma = sa / cnt, mb = sb / cnt;
                float va = max(0.0, saa / cnt - ma * ma);
                float vb = max(0.0, sbb / cnt - mb * mb);
                float cv = sab / cnt - ma * mb;
                float r = (va * vb > 1e-6) ? (cv / sqrt(va * vb)) : 0.0;
                myFineCorr = r;
                myFineCost = (exposureShift ? (1.0 - r) : (rawE / cnt)) + 0.00005 * float(abs(d0.x) + abs(d0.y));
                myFineMv0 = d0;
            }
        }
        s_CamCost[tid] = myFineCost;
        s_CamShift[tid] = myFineMv0;
        s_ReduceA[tid] = vec4(myFineCorr, 0.0, 0.0, 0.0);
        barrier();
        for (uint s = 32u; s > 0u; s >>= 1u) {
            if (tid < s) {
                if (s_CamCost[tid + s] < s_CamCost[tid]) {
                    s_CamCost[tid] = s_CamCost[tid + s];
                    s_CamShift[tid] = s_CamShift[tid + s];
                    s_ReduceA[tid] = s_ReduceA[tid + s];
                }
            }
            barrier();
        }
        bestShift = s_CamShift[0]; // exact mip0 units!
        bestCamCorr = s_ReduceA[0].x;
    }

    if (tid == 0u) {
        float camMag = length(vec2(bestShift)) * 0.125;
        imageStore(rw_global_motion, ivec2(0, 0),
                   vec4(float(bestShift.x), float(bestShift.y), camMag, exposureShift ? 1.0 : 0.0));

        uint totalTiles = uint(max(1, mip3Size.x * mip3Size.y));
        bool flatJump = (max(varA, varB) < 1e-3) && (abs(meanA - meanB) > cbOpticalFlow.fSceneChangeThreshold);
        bool texturedCut = false;
        if (!flatJump && max(varA, varB) >= 1e-3) {
            bool litCorrelated = (litN * 10.0 >= gn) && (corrLit >= 0.45);
            bool globalCorrelated = (corr >= 0.40);
            bool panMatched = needCamSearch && (bestCamCorr >= 0.45);
            texturedCut = !litCorrelated && !globalCorrelated && !panMatched;
        }
        imageStore(rw_scene_change_detection, ivec2(0, 0), uvec4((flatJump || texturedCut) ? totalTiles : 0u));
    }
}
