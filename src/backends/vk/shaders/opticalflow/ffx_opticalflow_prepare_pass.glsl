// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

#if FFXM_OF_RG8_PYRAMID
#define OF_PYR_FMT rg8
#else
#define OF_PYR_FMT rg16f
#endif

layout (set = 0, binding = 0) uniform texture2D r_input_color;
layout (set = 0, binding = 1) uniform texture2D r_prev_optical_flow_pyramid;
layout (set = 0, binding = 2, OF_PYR_FMT) uniform writeonly image2D rw_optical_flow_pyramid_mip0;
layout (set = 0, binding = 3, OF_PYR_FMT) uniform writeonly image2D rw_optical_flow_pyramid_mip1;
layout (set = 0, binding = 4, OF_PYR_FMT) uniform writeonly image2D rw_optical_flow_pyramid_mip2;
layout (set = 0, binding = 5, OF_PYR_FMT) uniform writeonly image2D rw_optical_flow_pyramid_mip3;
layout (set = 0, binding = 6, r32ui) uniform uimage2D rw_scene_change_detection;

layout (set = 0, binding = 7, std140) uniform cbOpticalFlow_t {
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

// Keep each reduction's inputs immutable until every invocation has read them.
shared vec2 s_Luma[8][8];
shared vec2 s_Mip1[4][4];
shared vec2 s_Mip2[2][2];

float sampleBox4x4Luma(vec2 uv, vec2 quarterTexelOffset)
{
    // 4 hardware bilinear taps cover a 4x4 full-res block at quarter resolution
    vec3 c0 = textureLod(sampler2D(r_input_color, s_LinearClamp), uv + vec2(-quarterTexelOffset.x, -quarterTexelOffset.y), 0.0).rgb;
    vec3 c1 = textureLod(sampler2D(r_input_color, s_LinearClamp), uv + vec2( quarterTexelOffset.x, -quarterTexelOffset.y), 0.0).rgb;
    vec3 c2 = textureLod(sampler2D(r_input_color, s_LinearClamp), uv + vec2(-quarterTexelOffset.x,  quarterTexelOffset.y), 0.0).rgb;
    vec3 c3 = textureLod(sampler2D(r_input_color, s_LinearClamp), uv + vec2( quarterTexelOffset.x,  quarterTexelOffset.y), 0.0).rgb;
    vec3 avgRgb = 0.25 * (c0 + c1 + c2 + c3);
    float luma = dot(avgRgb, vec3(0.2126, 0.7152, 0.0722));
#if FFXM_OF_RG8_PYRAMID
#if FFXM_OF_HDR
    // Reinhard-like compression preserves highlight & shadow contrast inside UNORM8.
    return luma / (1.0 + max(luma, 0.0));
#else
    return clamp(luma, 0.0, 1.0);
#endif
#else
    return luma;
#endif
}

void main()
{
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    ivec2 lid = ivec2(gl_LocalInvocationID.xy);

    vec2 lumaPair = vec2(0.0);
    if (pos.x < cbOpticalFlow.iResolution.x && pos.y < cbOpticalFlow.iResolution.y) {
        vec2 uv = (vec2(pos) + 0.5) * cbOpticalFlow.fInvResolution;
        float currLuma = sampleBox4x4Luma(uv, 0.25 * cbOpticalFlow.fInvResolution);
        // Read previous luma via SRV ping-pong instead of read-write imageLoad on mip0.
        float prevLuma = (cbOpticalFlow.uReset != 0u) ? currLuma : texelFetch(r_prev_optical_flow_pyramid, pos, 0).r;
        lumaPair = vec2(currLuma, prevLuma);
        imageStore(rw_optical_flow_pyramid_mip0, pos, vec4(lumaPair, 0.0, 0.0));
    }

    s_Luma[lid.y][lid.x] = lumaPair;
    barrier();

    // Mip 1 (1/8 res)
    if ((lid.x & 1) == 0 && (lid.y & 1) == 0) {
        vec2 avg1 = 0.25 * (s_Luma[lid.y][lid.x] + s_Luma[lid.y][lid.x + 1] +
                            s_Luma[lid.y + 1][lid.x] + s_Luma[lid.y + 1][lid.x + 1]);
        s_Mip1[lid.y >> 1][lid.x >> 1] = avg1;
        ivec2 mip1Size = max(ivec2(1), cbOpticalFlow.iResolution >> 1);
        ivec2 mip1Pos = pos >> 1;
        if (mip1Pos.x < mip1Size.x && mip1Pos.y < mip1Size.y) {
            imageStore(rw_optical_flow_pyramid_mip1, mip1Pos, vec4(avg1, 0.0, 0.0));
        }
    }
    barrier();

    // Mip 2 (1/16 res)
    if (lid.x < 2 && lid.y < 2) {
        ivec2 sx = ivec2(lid.x * 2, lid.y * 2);
        vec2 avg2 = 0.25 * (s_Mip1[sx.y][sx.x] + s_Mip1[sx.y][sx.x + 1] +
                            s_Mip1[sx.y + 1][sx.x] + s_Mip1[sx.y + 1][sx.x + 1]);
        s_Mip2[lid.y][lid.x] = avg2;
        ivec2 mip2Size = max(ivec2(1), cbOpticalFlow.iResolution >> 2);
        ivec2 mip2Pos = (ivec2(gl_WorkGroupID.xy) * 2) + lid;
        if (mip2Pos.x < mip2Size.x && mip2Pos.y < mip2Size.y) {
            imageStore(rw_optical_flow_pyramid_mip2, mip2Pos, vec4(avg2, 0.0, 0.0));
        }
    }
    barrier();

    // Mip 3 (1/32 res). Flat-vs-flat luminance jump detection runs here; textured
    // global camera-compensated Pearson/lit-pixel scene-cut detection runs in Search
    // (where mip3 is complete and global shifts up to +-384 px are resolved).
    if (lid.x == 0 && lid.y == 0) {
        vec2 avg3 = 0.25 * (s_Mip2[0][0] + s_Mip2[0][1] + s_Mip2[1][0] + s_Mip2[1][1]);
        ivec2 mip3Size = max(ivec2(1), cbOpticalFlow.iResolution >> 3);
        ivec2 mip3Pos = ivec2(gl_WorkGroupID.xy);
        if (mip3Pos.x < mip3Size.x && mip3Pos.y < mip3Size.y) {
            imageStore(rw_optical_flow_pyramid_mip3, mip3Pos, vec4(avg3, 0.0, 0.0));
            if (cbOpticalFlow.uReset == 0u && abs(avg3.x - avg3.y) > cbOpticalFlow.fSceneChangeThreshold) {
                imageAtomicAdd(rw_scene_change_detection, ivec2(0, 0), 1u);
            }
        }
    }
}
