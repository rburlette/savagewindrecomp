// PC VR renderer: per-eye Snapdragon Game Super Resolution 2 (SGSR 2) 3-pass compute temporal upscaler.
// Design, coordinate conventions, and DRS output-history invariance: vr_sgsr2.h.
//
// Embedded compute shaders are adapted from Qualcomm's Snapdragon GSR 2 3-pass GLSL compute reference
// (github.com/SnapdragonStudios/snapdragon-gsr, commit d926f074bcb9) and Longshot's push-constant port:
//
//   Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
//   SPDX-License-Identifier: BSD-3-Clause
//
//   Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
//   following conditions are met:
//   1. Redistributions of source code must retain the above copyright notice, this list of conditions and the
//      following disclaimer.
//   2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the
//      following disclaimer in the documentation and/or other materials provided with the distribution.
//   3. Neither the name of the copyright holder nor the names of its contributors may be used to endorse or promote
//      products derived from this software without specific prior written permission.
//   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED
//   WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
//   PURPOSE ARE DISCLAIMED.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "record.h"
#include "vr_sgsr2.h"
#include "../../rt.h"

void gp_mark(VkCommandBuffer cb, const char *fmt, ...);  // (exec.c)

typedef struct {
    uint32_t render_size[2];
    uint32_t display_size[2];
    float render_size_rcp[2];
    float display_size_rcp[2];
    float jitter_offset[2];
    float mv_uv_scale[2];
    float pre_exposure;
    float camera_fov_angle_hor;
    uint32_t reset;
    uint32_t has_mask;
} VrSgsr2Params;

_Static_assert(sizeof(VrSgsr2Params) == 64, "VrSgsr2Params must match std430 GLSL push constants");

#define VR_SGSR2_PARAMS_GLSL \
    "layout(push_constant) uniform Params {\n" \
    "  uvec2 renderSize;\n" \
    "  uvec2 displaySize;\n" \
    "  vec2 renderSizeRcp;\n" \
    "  vec2 displaySizeRcp;\n" \
    "  vec2 jitterOffset;\n" \
    "  vec2 mvUvScale;\n" \
    "  float preExposure;\n" \
    "  float cameraFovAngleHor;\n" \
    "  uint reset;\n" \
    "  uint hasMask;\n" \
    "} params;\n"

// Pass 1 (render resolution): 3x3 nearest-depth dilation (BOTW non-reversed depth: smaller d is nearer; stored
// reversed 1.0 - d in MotionDepthAlphaBuffer.z for FP16 near-plane precision), SGSR2 motion conversion, Reinhard
// compression + YCoCg 11-11-10 packing into R32_UINT, and reactive mask scaling.
static const char vr_sgsr2_convert_src[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D InputColor;\n"
    "layout(set = 0, binding = 1) uniform sampler2D InputDepth;\n"
    "layout(set = 0, binding = 2) uniform sampler2D InputVelocity;\n"
    "layout(set = 0, binding = 3) uniform sampler2D InputReactive;\n"
    "layout(set = 0, binding = 4, r32ui) uniform writeonly uimage2D YCoCgColor;\n"
    "layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D MotionDepthAlphaBuffer;\n"
    VR_SGSR2_PARAMS_GLSL
    "void main() {\n"
    "  ivec2 pos = ivec2(gl_GlobalInvocationID.xy);\n"
    "  ivec2 size = ivec2(params.renderSize);\n"
    "  if (any(greaterThanEqual(pos, size))) return;\n"
    "  float nearest = 1.0;\n"
    "  ivec2 nearestPos = pos;\n"
    "  for (int y = -1; y <= 1; y++) {\n"
    "    for (int x = -1; x <= 1; x++) {\n"
    "      ivec2 p = clamp(pos + ivec2(x, y), ivec2(0), size - 1);\n"
    "      float d = texelFetch(InputDepth, p, 0).x;\n"
    "      if (d < nearest) { nearest = d; nearestPos = p; }\n"
    "    }\n"
    "  }\n"
    "  vec2 mvUv = texelFetch(InputVelocity, nearestPos, 0).xy * params.mvUvScale;\n"
    "  if (any(isnan(mvUv)) || any(isinf(mvUv))) mvUv = vec2(0.0);\n"
    "  vec2 motion = -2.0 * mvUv;\n"
    "  vec3 rgb = max(texelFetch(InputColor, pos, 0).xyz, vec3(0.0));\n"
    "  rgb /= vec3(max(max(rgb.x, rgb.y), rgb.z) + params.preExposure);\n"
    "  vec3 ycocg;\n"
    "  ycocg.x = 0.25 * (rgb.x + 2.0 * rgb.y + rgb.z);\n"
    "  ycocg.y = clamp(0.5 * rgb.x + 0.5 - 0.5 * rgb.z, 0.0, 1.0);\n"
    "  ycocg.z = clamp(ycocg.x + ycocg.y - rgb.x, 0.0, 1.0);\n"
    "  uint x11 = uint(ycocg.x * 2047.5);\n"
    "  uint y11 = uint(ycocg.y * 2047.5);\n"
    "  uint z10 = uint(ycocg.z * 1023.5);\n"
    "  float react = params.hasMask != 0u ? clamp(texelFetch(InputReactive, pos, 0).x, 0.0, 1.0) : 0.0;\n"
    "  float alphaMask = (0.35 * 1000.0) * react;\n"
    "  imageStore(YCoCgColor, pos, uvec4(((x11 << 21u) | (y11 << 10u)) | z10));\n"
    "  imageStore(MotionDepthAlphaBuffer, pos, vec4(motion, 1.0 - nearest, alphaMask));\n"
    "}\n";

// Pass 2 (render resolution): Qualcomm SGSR 2 depth-separation disocclusion + FP16 luma-history oscillation lock.
static const char vr_sgsr2_activate_src[] =
    "#version 450\n"
    "#define EPSILON 1.19e-07\n"
    "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
    "layout(set = 0, binding = 0) uniform usampler2D PrevLumaHistory;\n"
    "layout(set = 0, binding = 1) uniform sampler2D MotionDepthAlphaBuffer;\n"
    "layout(set = 0, binding = 2) uniform usampler2D YCoCgColor;\n"
    "layout(set = 0, binding = 3, rgba16f) uniform writeonly image2D MotionDepthClipAlphaBuffer;\n"
    "layout(set = 0, binding = 4, r32ui) uniform writeonly uimage2D LumaHistory;\n"
    VR_SGSR2_PARAMS_GLSL
    "float DecodeColorY(uint sample32) {\n"
    "  return float(sample32 >> 21u) * (1.0 / 2047.5);\n"
    "}\n"
    "void main() {\n"
    "  if (any(greaterThanEqual(gl_GlobalInvocationID.xy, params.renderSize))) return;\n"
    "  ivec2 ipos = ivec2(gl_GlobalInvocationID.xy);\n"
    "  vec2 ViewportUV = (vec2(gl_GlobalInvocationID.xy) + vec2(0.5)) * params.renderSizeRcp;\n"
    "  float luma_reference = DecodeColorY(texelFetch(YCoCgColor, ipos, 0).x);\n"
    "  vec4 mda = texelFetch(MotionDepthAlphaBuffer, ipos, 0);\n"
    "  float depth = 1.0 - mda.z;\n"
    "  float alphamask = mda.w;\n"
    "  vec2 motion = mda.xy;\n"
    "  vec2 PrevUV = vec2(-0.5 * motion.x + ViewportUV.x, -0.5 * motion.y + ViewportUV.y);\n"
    "  float depthclip = 0.0;\n"
    "  if (depth < 1.0 - 1.0e-05) {\n"
    "    vec2 Prevf_sample = PrevUV * vec2(params.renderSize) - 0.5;\n"
    "    vec2 Prevfrac = Prevf_sample - floor(Prevf_sample);\n"
    "    float OneMinusPrevfacx = 1.0 - Prevfrac.x;\n"
    "    float Bilinweights[4] = float[4](\n"
    "      OneMinusPrevfacx - OneMinusPrevfacx * Prevfrac.y,\n"
    "      Prevfrac.x - Prevfrac.x * Prevfrac.y,\n"
    "      OneMinusPrevfacx * Prevfrac.y,\n"
    "      Prevfrac.x * Prevfrac.y\n"
    "    );\n"
    "    float diagonal_length = length(vec2(params.renderSize));\n"
    "    float Wdepth = 0.0;\n"
    "    float Ksep_Kfov_diagonal = 1.37e-05 * params.cameraFovAngleHor * diagonal_length;\n"
    "    {\n"
    "      vec4 gPrevdepth = vec4(1.0) - textureGatherOffset(MotionDepthAlphaBuffer, PrevUV, ivec2(-1, -1), 2);\n"
    "      float tdepth1 = min(gPrevdepth.x, gPrevdepth.y);\n"
    "      float tdepth2 = min(gPrevdepth.z, gPrevdepth.w);\n"
    "      float fPrevdepth = min(tdepth1, tdepth2);\n"
    "      float Depthsep = Ksep_Kfov_diagonal * (1.0 - min(fPrevdepth, depth));\n"
    "      Wdepth += clamp(Depthsep / (abs(fPrevdepth - depth) + EPSILON), 0.0, 1.0) * Bilinweights[0];\n"
    "      vec2 gPrevdepth2 = vec2(1.0) - textureGatherOffset(MotionDepthAlphaBuffer, PrevUV, ivec2(-1, 0), 2).zw;\n"
    "      fPrevdepth = min(min(gPrevdepth2.x, gPrevdepth2.y), tdepth2);\n"
    "      Depthsep = Ksep_Kfov_diagonal * (1.0 - min(fPrevdepth, depth));\n"
    "      Wdepth += clamp(Depthsep / (abs(fPrevdepth - depth) + EPSILON), 0.0, 1.0) * Bilinweights[1];\n"
    "    }\n"
    "    {\n"
    "      vec4 gPrevdepth = vec4(1.0) - textureGatherOffset(MotionDepthAlphaBuffer, PrevUV, ivec2(0, -1), 2);\n"
    "      float tdepth1 = min(gPrevdepth.x, gPrevdepth.y);\n"
    "      float tdepth2 = min(gPrevdepth.z, gPrevdepth.w);\n"
    "      float fPrevdepth = min(tdepth1, tdepth2);\n"
    "      float Depthsep = Ksep_Kfov_diagonal * (1.0 - min(fPrevdepth, depth));\n"
    "      Wdepth += clamp(Depthsep / (abs(fPrevdepth - depth) + EPSILON), 0.0, 1.0) * Bilinweights[2];\n"
    "      vec2 gPrevdepth2 = vec2(1.0) - textureGatherOffset(MotionDepthAlphaBuffer, PrevUV, ivec2(0, 0), 2).zw;\n"
    "      fPrevdepth = min(min(gPrevdepth2.x, gPrevdepth2.y), tdepth2);\n"
    "      Depthsep = Ksep_Kfov_diagonal * (1.0 - min(fPrevdepth, depth));\n"
    "      Wdepth += clamp(Depthsep / (abs(fPrevdepth - depth) + EPSILON), 0.0, 1.0) * Bilinweights[3];\n"
    "    }\n"
    "    depthclip = clamp(1.0 - Wdepth, 0.0, 1.0);\n"
    "  }\n"
    "  uint prev_luma_diff_pack = textureGather(PrevLumaHistory, PrevUV, 0).w;\n"
    "  vec2 prev_luma_diff;\n"
    "  prev_luma_diff.x = unpackHalf2x16(prev_luma_diff_pack >> 16u).x;\n"
    "  prev_luma_diff.y = unpackHalf2x16(prev_luma_diff_pack & 0xFFFFu).x;\n"
    "  bool enable = false;\n"
    "  if (depthclip + float(params.reset) < 0.1) {\n"
    "    enable = (all(greaterThanEqual(PrevUV, vec2(0.0))) && all(lessThanEqual(PrevUV, vec2(1.0))));\n"
    "  }\n"
    "  float luma_diff = luma_reference - prev_luma_diff.x;\n"
    "  vec2 current_luma_diff;\n"
    "  if (!enable) {\n"
    "    current_luma_diff = vec2(0.0);\n"
    "  } else {\n"
    "    current_luma_diff.x = luma_reference;\n"
    "    current_luma_diff.y = (prev_luma_diff.y != 0.0)\n"
    "      ? ((sign(luma_diff) == sign(prev_luma_diff.y))\n"
    "         ? (sign(luma_diff) * min(abs(prev_luma_diff.y), abs(luma_diff)))\n"
    "         : prev_luma_diff.y)\n"
    "      : luma_diff;\n"
    "  }\n"
    "  alphamask = floor(alphamask) + 0.5 * float((current_luma_diff.x != 0.0) && (abs(current_luma_diff.y) != abs(luma_diff)));\n"
    "  uint pack = (packHalf2x16(vec2(current_luma_diff.x, 0.0)) << 16u) | packHalf2x16(vec2(current_luma_diff.y, 0.0));\n"
    "  imageStore(LumaHistory, ipos, uvec4(pack));\n"
    "  imageStore(MotionDepthClipAlphaBuffer, ipos, vec4(motion, depthclip, alphamask));\n"
    "}\n";

// Pass 3 (output resolution): Qualcomm SGSR 2 3x textureGather + 1x texelFetch FastLanczos upscale, adaptive
// YCoCg variance-box clipping, and Reinhard decompression to opaque linear RGB output.
#define VR_SGSR2_UPSCALE_BODY \
    VR_SGSR2_PARAMS_GLSL \
    "float FastLanczos(float base) {\n" \
    "  float y = base - 1.0;\n" \
    "  float y2 = y * y;\n" \
    "  return (0.75 * y + y2) * y2;\n" \
    "}\n" \
    "vec3 DecodeColor(uint sample32) {\n" \
    "  uint x11 = sample32 >> 21u;\n" \
    "  uint y11 = sample32 & (2047u << 10u);\n" \
    "  uint z10 = sample32 & 1023u;\n" \
    "  return vec3(float(x11) * (1.0 / 2047.5), float(y11) * (4.76953602e-7) - 0.5, float(z10) * (1.0 / 1023.5) - 0.5);\n" \
    "}\n" \
    "vec4 SampleHistoryCatmullRom(sampler2D tex, vec2 uv, vec2 texSize, vec2 rcpSize) {\n" \
    "  vec2 samplePos = uv * texSize;\n" \
    "  vec2 texPos1 = floor(samplePos - 0.5) + 0.5;\n" \
    "  vec2 f = samplePos - texPos1;\n" \
    "  vec2 f2 = f * f;\n" \
    "  vec2 f3 = f2 * f;\n" \
    "  vec2 w0 = f2 - 0.5 * (f3 + f);\n" \
    "  vec2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;\n" \
    "  vec2 w3 = 0.5 * (f3 - f2);\n" \
    "  vec2 w2 = 1.0 - w0 - w1 - w3;\n" \
    "  vec2 w12 = w1 + w2;\n" \
    "  vec2 offset12 = w2 / max(w12, vec2(1e-5));\n" \
    "  vec2 tc0 = clamp((texPos1 - 1.0) * rcpSize, vec2(0.0), vec2(1.0));\n" \
    "  vec2 tc12 = clamp((texPos1 + offset12) * rcpSize, vec2(0.0), vec2(1.0));\n" \
    "  vec2 tc3 = clamp((texPos1 + 2.0) * rcpSize, vec2(0.0), vec2(1.0));\n" \
    "  vec4 c0 = textureLod(tex, vec2(tc12.x, tc0.y), 0.0);\n" \
    "  vec4 c1 = textureLod(tex, vec2(tc0.x, tc12.y), 0.0);\n" \
    "  vec4 c2 = textureLod(tex, vec2(tc12.x, tc12.y), 0.0);\n" \
    "  vec4 c3 = textureLod(tex, vec2(tc3.x, tc12.y), 0.0);\n" \
    "  vec4 c4 = textureLod(tex, vec2(tc12.x, tc3.y), 0.0);\n" \
    "  float wt0 = w12.x * w0.y;\n" \
    "  float wt1 = w0.x * w12.y;\n" \
    "  float wt2 = w12.x * w12.y;\n" \
    "  float wt3 = w3.x * w12.y;\n" \
    "  float wt4 = w12.x * w3.y;\n" \
    "  float wsum = wt0 + wt1 + wt2 + wt3 + wt4;\n" \
    "  vec3 ycocg = (c0.xyz * wt0 + c1.xyz * wt1 + c2.xyz * wt2 + c3.xyz * wt3 + c4.xyz * wt4) / wsum;\n" \
    "  return vec4(clamp(ycocg.x, 0.0, 1.0), clamp(ycocg.yz, vec2(-0.5), vec2(0.5)), c2.w);\n" \
    "}\n" \
    "void main() {\n" \
    "  if (any(greaterThanEqual(gl_GlobalInvocationID.xy, params.displaySize))) return;\n" \
    "  float rx = float(params.displaySize.x) / float(params.renderSize.x);\n" \
    "  float ry = float(params.displaySize.y) / float(params.renderSize.y);\n" \
    "  float Biasmax_viewportXScale = min(rx, 1.99);\n" \
    "  float scalefactor = min(20.0, pow(rx * ry, 3.0));\n" \
    "  vec2 HistoryInfoViewportSize = vec2(params.displaySize);\n" \
    "  vec2 InputJitter = params.jitterOffset;\n" \
    "  vec2 InputInfoViewportSize = vec2(params.renderSize);\n" \
    "  vec2 Hruv = (vec2(gl_GlobalInvocationID.xy) + vec2(0.5)) * params.displaySizeRcp;\n" \
    "  vec2 Jitteruv = clamp(Hruv + InputJitter * params.renderSizeRcp, vec2(0.0), vec2(1.0));\n" \
    "  ivec2 InputPos = min(ivec2(Jitteruv * InputInfoViewportSize), ivec2(params.renderSize) - ivec2(1));\n" \
    "  float alphab = texelFetch(MotionDepthClipAlphaBuffer, InputPos, 0).w;\n" \
    "  vec3 mda = textureLod(MotionDepthClipAlphaBuffer, Jitteruv, 0.0).xyz;\n" \
    "  vec2 Motion = mda.xy;\n" \
    "  vec2 PrevUV = clamp(-0.5 * Motion + Hruv, vec2(0.0), vec2(1.0));\n" \
    "  float depthfactor = mda.z;\n" \
    "  float history_value = fract(alphab);\n" \
    "  float alphamask = (alphab - history_value) * 0.001;\n" \
    "  history_value *= 2.0;\n" \
    "  vec4 History = SampleHistoryCatmullRom(PrevHistoryOutput, PrevUV, HistoryInfoViewportSize, params.displaySizeRcp);\n" \
    "  vec3 HistoryColor = History.xyz;\n" \
    "  float Wfactor = max(clamp(abs(History.w), 0.0, 1.0), alphamask);\n" \
    "  vec4 Upsampledcw = vec4(0.0);\n" \
    "  float kernelfactor = clamp(Wfactor + float(params.reset), 0.0, 1.0);\n" \
    "  float biasmax = Biasmax_viewportXScale - Biasmax_viewportXScale * kernelfactor;\n" \
    "  float biasmin = max(1.0, 0.3 + 0.3 * biasmax);\n" \
    "  float biasfactor = max(0.25 * depthfactor, kernelfactor);\n" \
    "  float kernelbias = mix(biasmax, biasmin, biasfactor) * 0.5;\n" \
    "  float kernelbias2 = kernelbias * kernelbias;\n" \
    "  float motion_viewport_len = length(Motion * HistoryInfoViewportSize);\n" \
    "  float curvebias = mix(-2.0, -3.0, clamp(motion_viewport_len * 0.02, 0.0, 1.0));\n" \
    "  vec2 srcpos_srcOutputPos = (vec2(InputPos) + vec2(0.5) - InputJitter) - (Hruv * InputInfoViewportSize);\n" \
    "  ivec2 InputPosBtmRight = min(ivec2(1) + InputPos, ivec2(params.renderSize) - ivec2(1));\n" \
    "  vec2 gatherCoord = vec2(InputPos) * params.renderSizeRcp;\n" \
    "  uint btmRight = texelFetch(YCoCgColor, InputPosBtmRight, 0).x;\n" \
    "  uvec4 topleft = textureGather(YCoCgColor, gatherCoord);\n" \
    "  uvec2 topRight = textureGather(YCoCgColor, gatherCoord + vec2(params.renderSizeRcp.x, 0.0)).yz;\n" \
    "  uvec2 bottomLeft = textureGather(YCoCgColor, gatherCoord + vec2(0.0, params.renderSizeRcp.y)).xy;\n" \
    "  uint taps[9] = uint[9](btmRight, bottomLeft.x, bottomLeft.y, topRight.x, topRight.y,\n" \
    "                         topleft.x, topleft.y, topleft.z, topleft.w);\n" \
    "  vec2 offs[9] = vec2[9](vec2(1.0, 1.0), vec2(-1.0, 1.0), vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, -1.0),\n" \
    "                         vec2(-1.0, 0.0), vec2(0.0, 0.0), vec2(0.0, -1.0), vec2(-1.0, -1.0));\n" \
    "  vec3 rectboxmin = vec3(65504.0), rectboxmax = vec3(-65504.0);\n" \
    "  vec3 rectboxcenter = vec3(0.0), rectboxvar = vec3(0.0);\n" \
    "  float rectboxweight = 0.0;\n" \
    "  for (int i = 0; i < 9; ++i) {\n" \
    "    vec3 samplecolor = DecodeColor(taps[i]);\n" \
    "    vec2 baseoffset = srcpos_srcOutputPos + offs[i];\n" \
    "    float baseoffset_dot = dot(baseoffset, baseoffset);\n" \
    "    float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));\n" \
    "    Upsampledcw += vec4(samplecolor * weight, weight);\n" \
    "    float boxweight = exp(baseoffset_dot * curvebias);\n" \
    "    rectboxmin = min(rectboxmin, samplecolor);\n" \
    "    rectboxmax = max(rectboxmax, samplecolor);\n" \
    "    vec3 wsample = samplecolor * boxweight;\n" \
    "    rectboxcenter += wsample;\n" \
    "    rectboxvar += samplecolor * wsample;\n" \
    "    rectboxweight += boxweight;\n" \
    "  }\n" \
    "  rectboxweight = 1.0 / rectboxweight;\n" \
    "  rectboxcenter *= rectboxweight;\n" \
    "  rectboxvar = sqrt(abs(rectboxvar * rectboxweight - rectboxcenter * rectboxcenter));\n" \
    "  Upsampledcw.xyz = clamp(Upsampledcw.xyz / Upsampledcw.w, rectboxmin - vec3(0.05), rectboxmax + vec3(0.05));\n" \
    "  Upsampledcw.w *= (1.0 / 3.0);\n" \
    "  float OneMinusWfactor = 1.0 - Wfactor;\n" \
    "  float tcontribute = history_value * clamp(rectboxvar.x * 10.0, 0.0, 1.0) * OneMinusWfactor;\n" \
    "  float baseupdate = OneMinusWfactor - OneMinusWfactor * depthfactor;\n" \
    "  baseupdate = min(baseupdate, mix(baseupdate, Upsampledcw.w * 10.0, clamp(10.0 * motion_viewport_len, 0.0, 1.0)));\n" \
    "  baseupdate = min(baseupdate, mix(baseupdate, Upsampledcw.w, clamp(motion_viewport_len * 0.05, 0.0, 1.0)));\n" \
    "  float basealpha = baseupdate;\n" \
    "  const float EPSILON = 1.192e-07;\n" \
    "  float boxscale = max(depthfactor, clamp(motion_viewport_len * 0.05, 0.0, 1.0));\n" \
    "  vec3 sboxvar = rectboxvar * mix(scalefactor, 1.0, boxscale);\n" \
    "  rectboxmax = min(rectboxmax, rectboxcenter + sboxvar);\n" \
    "  rectboxmin = max(rectboxmin, rectboxcenter - sboxvar);\n" \
    "  vec3 clampedcolor = clamp(HistoryColor, rectboxmin, rectboxmax);\n" \
    "  float lerpcontribution = (any(greaterThan(rectboxmin, HistoryColor)) || any(greaterThan(HistoryColor, rectboxmax))) ? tcontribute : 1.0;\n" \
    "  lerpcontribution -= lerpcontribution * sqrt(alphamask);\n" \
    "  HistoryColor = mix(clampedcolor, HistoryColor, clamp(lerpcontribution, 0.0, 1.0));\n" \
    "  basealpha = mix(min(basealpha, 0.1), basealpha, clamp(lerpcontribution, 0.0, 1.0));\n" \
    "  float alpha = clamp(Upsampledcw.w / max(EPSILON, basealpha + Upsampledcw.w) + float(params.reset), 0.0, 1.0);\n" \
    "  Upsampledcw.xyz = mix(HistoryColor, Upsampledcw.xyz, alpha);\n" \
    "  if (any(isnan(Upsampledcw.xyz))) Upsampledcw.xyz = DecodeColor(topleft.y);\n" \
    "  imageStore(HistoryOutput, ivec2(gl_GlobalInvocationID.xy), vec4(Upsampledcw.xyz, alphamask));\n" \
    "  float x_z = Upsampledcw.x - Upsampledcw.z;\n" \
    "  vec3 out_rgb = vec3(x_z + Upsampledcw.y, Upsampledcw.x + Upsampledcw.z, x_z - Upsampledcw.y);\n" \
    "  float compMax = max(out_rgb.x, max(out_rgb.y, out_rgb.z));\n" \
    "  float scale = params.preExposure / ((1.0 + 1.0 / 65504.0) - compMax);\n" \
    "  out_rgb = max(out_rgb * scale, vec3(0.0));\n" \
    "  imageStore(SceneColorOutput, ivec2(gl_GlobalInvocationID.xy), vec4(out_rgb, 1.0));\n" \
    "}\n"

static const char vr_sgsr2_upscale_rgb10a2_src[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D PrevHistoryOutput;\n"
    "layout(set = 0, binding = 1) uniform sampler2D MotionDepthClipAlphaBuffer;\n"
    "layout(set = 0, binding = 2) uniform usampler2D YCoCgColor;\n"
    "layout(set = 0, binding = 3, rgba16f) uniform writeonly image2D HistoryOutput;\n"
    "layout(set = 0, binding = 4, rgb10_a2) uniform writeonly image2D SceneColorOutput;\n"
    VR_SGSR2_UPSCALE_BODY;

static const char vr_sgsr2_upscale_rgba16f_src[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D PrevHistoryOutput;\n"
    "layout(set = 0, binding = 1) uniform sampler2D MotionDepthClipAlphaBuffer;\n"
    "layout(set = 0, binding = 2) uniform usampler2D YCoCgColor;\n"
    "layout(set = 0, binding = 3, rgba16f) uniform writeonly image2D HistoryOutput;\n"
    "layout(set = 0, binding = 4, rgba16f) uniform writeonly image2D SceneColorOutput;\n"
    VR_SGSR2_UPSCALE_BODY;

typedef struct {
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipeline;
} VrSgsr2Pass;

typedef struct {
    TexBackend luma[2];     // render-res R32_UINT ping-pong
    TexBackend history[2];  // output-res RGBA16F ping-pong (invariant across DRS render-res changes)
    unsigned luma_idx;
    unsigned hist_idx;
    bool history_valid;
    bool luma_valid;
} VrSgsr2Eye;

static struct {
    bool initialized;
    bool failed;
    bool rgb10a2_ok;
    VrSgsr2Pass convert;
    VrSgsr2Pass activate;
    VrSgsr2Pass upscale_rgb10a2;
    VrSgsr2Pass upscale_rgba16f;
    // Shared intermediates (each eye finishes upscale before the other eye runs convert).
    TexBackend ycocg;         // render-res R32_UINT
    TexBackend motion_depth;  // render-res RGBA16F
    TexBackend motion_clip;   // render-res RGBA16F
    TexBackend output;        // output-res A2B10G10R10_UNORM or RGBA16F
    VrSgsr2Eye eyes[2];
} vr_sgsr2;

static bool vr_sgsr2_format_storage_linear_ok(VkFormat fmt) {
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmt, &props);
    const VkFormatFeatureFlags need =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (props.optimalTilingFeatures & need) == need;
}

static bool vr_sgsr2_make_pass(VrSgsr2Pass *pass, uint32_t n_sampled, uint32_t n_storage,
                               const char *src, const char *name) {
    const uint32_t total = n_sampled + n_storage;
    VkDescriptorSetLayoutBinding bindings[8];
    for (uint32_t i = 0; i < total; ++i) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = i < n_sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                            : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo dl = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = total,
        .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(g_vk.dev, &dl, NULL, &pass->set_layout) != VK_SUCCESS) return false;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VrSgsr2Params)};
    VkPipelineLayoutCreateInfo pl = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &pass->set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(g_vk.dev, &pl, NULL, &pass->layout) != VK_SUCCESS) return false;
    VkShaderModule mod = vk_compile_glsl(src, STAGE_COMPUTE, name);
    if (!mod) return false;
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main"},
        .layout = pass->layout,
    };
    const VkResult res = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &pass->pipeline);
    vkDestroyShaderModule(g_vk.dev, mod, NULL);
    if (res != VK_SUCCESS) {
        LOG("[pc-vr-sgsr2] compute pipeline %s creation failed (%d)\n", name, (int)res);
        return false;
    }
    return true;
}

static bool vr_sgsr2_init(void) {
    if (vr_sgsr2.initialized) return !vr_sgsr2.failed;
    vr_sgsr2.initialized = true;
    vr_sgsr2.rgb10a2_ok = g_vk.storage_ext && vr_sgsr2_format_storage_linear_ok(VK_FORMAT_A2B10G10R10_UNORM_PACK32);

    const bool ok_conv = vr_sgsr2_make_pass(&vr_sgsr2.convert, 4, 2, vr_sgsr2_convert_src, "vr_sgsr2_convert.comp");
    const bool ok_act = vr_sgsr2_make_pass(&vr_sgsr2.activate, 3, 2, vr_sgsr2_activate_src, "vr_sgsr2_activate.comp");
    if (vr_sgsr2.rgb10a2_ok) {
        if (!vr_sgsr2_make_pass(&vr_sgsr2.upscale_rgb10a2, 3, 2, vr_sgsr2_upscale_rgb10a2_src,
                                "vr_sgsr2_upscale_rgb10a2.comp"))
            vr_sgsr2.rgb10a2_ok = false;
    }
    const bool ok_up16 = vr_sgsr2_make_pass(&vr_sgsr2.upscale_rgba16f, 3, 2, vr_sgsr2_upscale_rgba16f_src,
                                            "vr_sgsr2_upscale_rgba16f.comp");
    if (!ok_conv || !ok_act || (!vr_sgsr2.rgb10a2_ok && !ok_up16)) {
        vr_sgsr2.failed = true;
        return false;
    }
    LOG("[pc-vr-sgsr2] initialized Qualcomm SGSR 2 3-pass compute upscaler (rgb10_a2_out=%d)\n",
        vr_sgsr2.rgb10a2_ok ? 1 : 0);
    return true;
}

// Ensures image exists at width x height and format, clearing newly allocated images to zero so first-frame history
// reads never encounter NaNs. Returns true if newly allocated.
static bool vr_sgsr2_ensure_image(VkCommandBuffer cb, TexBackend *img, uint32_t width, uint32_t height,
                                  VkFormat format, VkImageUsageFlags extra, bool clear_zero) {
    if (img->image && vr_sgsr2_history_needs_alloc(img->width, img->height, (uint32_t)img->format,
                                                   width, height, (uint32_t)format)) {
        vk_views_forget(img);
        vk_defer_image(img->image, img->mem);
        img->image = VK_NULL_HANDLE;
        img->mem = VK_NULL_HANDLE;
    }
    if (img->image) return false;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                 (clear_zero ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0u) | extra,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (g_vk.memory_priority) ai.priority = 1.0f;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img->image, &img->mem, NULL) != VK_SUCCESS) {
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img->image, &img->mem, NULL));
    }
    img->format = format;
    img->width = width;
    img->height = height;
    img->depth = 1;
    img->layers = 1;
    img->levels = 1;
    img->samples = 1;
    img->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    img->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, img->image, img->aspect);
    if (clear_zero) {
        VkClearColorValue zero = {{0}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rec_CmdClearColorImage(cb, img->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    }
    return true;
}

static VkImageView vr_sgsr2_view(TexBackend *b, VkImageAspectFlags aspect) {
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, aspect);
}

static void vr_sgsr2_compute_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                     VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &mb,
    };
    rec_CmdPipelineBarrier2(cb, &dep);
}

static void vr_sgsr2_dispatch_pass(VkCommandBuffer cb, const VrSgsr2Pass *pass, uint32_t n_sampled,
                                   uint32_t n_storage, const VkDescriptorImageInfo *infos,
                                   const VrSgsr2Params *params, uint32_t w, uint32_t h) {
    const uint32_t total = n_sampled + n_storage;
    VkDescriptorSet ds = vk_alloc_set(pass->set_layout);
    VkWriteDescriptorSet writes[8];
    for (uint32_t i = 0; i < total; ++i) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = i < n_sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                            : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &infos[i],
        };
    }
    rec_UpdateDescriptorSets(total, writes);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pass->pipeline);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pass->layout, 0, 1, &ds, 0, NULL);
    rec_CmdPushConstants(cb, pass->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *params, params);
    rec_CmdDispatch(cb, vr_sgsr2_dispatch_groups(w, VR_SGSR2_LOCAL_SIZE),
                    vr_sgsr2_dispatch_groups(h, VR_SGSR2_LOCAL_SIZE), 1);
}

void vr_sgsr2_reset(void) {
    for (unsigned e = 0; e < 2; ++e) {
        vr_sgsr2.eyes[e].history_valid = false;
        vr_sgsr2.eyes[e].luma_valid = false;
    }
}

TexBackend *vr_sgsr2_eye_apply(VkCommandBuffer cb, unsigned eye, TexBackend *color, TexBackend *depth,
                               TexBackend *motion, TexBackend *effects_mask, uint32_t output_width,
                               uint32_t output_height, float jitter_x, float jitter_y, float mv_scale_x,
                               float mv_scale_y, float tan_half_fov_x, bool reset) {
    if (eye >= 2u || !cb || !color || !depth || !motion || !color->image || !depth->image || !motion->image ||
        !color->width || !color->height || !output_width || !output_height)
        return NULL;
    if (!vr_sgsr2_init()) return NULL;

    float mv_uv_scale[2];
    if (!vr_sgsr2_mv_uv_scale(mv_scale_x, mv_scale_y, color->width, color->height, mv_uv_scale)) return NULL;

    const uint32_t in_w = color->width, in_h = color->height;
    const bool use_rgb10a2 = vr_sgsr2.rgb10a2_ok && color->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    const VkFormat out_fmt = use_rgb10a2 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;
    const VrSgsr2Pass *upscale_pass = use_rgb10a2 ? &vr_sgsr2.upscale_rgb10a2 : &vr_sgsr2.upscale_rgba16f;
    if (!upscale_pass->pipeline) return NULL;

    VrSgsr2Eye *st = &vr_sgsr2.eyes[eye];
    const unsigned cur_l = st->luma_idx;
    const unsigned prev_l = cur_l ^ 1u;
    const unsigned cur_h = st->hist_idx;
    const unsigned prev_h = cur_h ^ 1u;

    // Shared render-res intermediates + output target, and per-eye luma (render-res) + history (output-res).
    // History images only reallocate on output-size changes, keeping temporal detail across DRS steps.
    bool cleared = false;
    vr_sgsr2_ensure_image(cb, &vr_sgsr2.ycocg, in_w, in_h, VK_FORMAT_R32_UINT, 0, false);
    vr_sgsr2_ensure_image(cb, &vr_sgsr2.motion_depth, in_w, in_h, VK_FORMAT_R16G16B16A16_SFLOAT, 0, false);
    vr_sgsr2_ensure_image(cb, &vr_sgsr2.motion_clip, in_w, in_h, VK_FORMAT_R16G16B16A16_SFLOAT, 0, false);
    vr_sgsr2_ensure_image(cb, &vr_sgsr2.output, output_width, output_height, out_fmt,
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT, false);

    const bool l0_new = vr_sgsr2_ensure_image(cb, &st->luma[cur_l], in_w, in_h, VK_FORMAT_R32_UINT, 0, true);
    const bool l1_new = vr_sgsr2_ensure_image(cb, &st->luma[prev_l], in_w, in_h, VK_FORMAT_R32_UINT, 0, true);
    const bool h0_new = vr_sgsr2_ensure_image(cb, &st->history[cur_h], output_width, output_height,
                                              VK_FORMAT_R16G16B16A16_SFLOAT, 0, true);
    const bool h1_new = vr_sgsr2_ensure_image(cb, &st->history[prev_h], output_width, output_height,
                                              VK_FORMAT_R16G16B16A16_SFLOAT, 0, true);
    cleared = l0_new || l1_new || h0_new || h1_new;
    if (cleared) {
        vr_sgsr2_compute_barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    }

    const bool hist_reset = reset || !st->history_valid || h0_new || h1_new;
    const bool luma_reset = hist_reset || !st->luma_valid || l0_new || l1_new;
    const bool has_mask = effects_mask && effects_mask->image && effects_mask->width == in_w &&
                          effects_mask->height == in_h;

    const VrSgsr2Params params = {
        .render_size = {in_w, in_h},
        .display_size = {output_width, output_height},
        .render_size_rcp = {1.0f / (float)in_w, 1.0f / (float)in_h},
        .display_size_rcp = {1.0f / (float)output_width, 1.0f / (float)output_height},
        .jitter_offset = {jitter_x, jitter_y},
        .mv_uv_scale = {mv_uv_scale[0], mv_uv_scale[1]},
        .pre_exposure = 1.0f,
        .camera_fov_angle_hor = tan_half_fov_x,
        .reset = luma_reset ? 1u : 0u,
        .has_mask = has_mask ? 1u : 0u,
    };

    const VkSampler samp_point = vk_default_sampler(false);
    const VkSampler samp_linear = vk_default_sampler(true);
    const VkImageView ycocg_v = vr_sgsr2_view(&vr_sgsr2.ycocg, VK_IMAGE_ASPECT_COLOR_BIT);
    const VkImageView mda_v = vr_sgsr2_view(&vr_sgsr2.motion_depth, VK_IMAGE_ASPECT_COLOR_BIT);
    const VkImageView mdca_v = vr_sgsr2_view(&vr_sgsr2.motion_clip, VK_IMAGE_ASPECT_COLOR_BIT);

    // ---- Pass 1: convert (render resolution) ----
    gp_mark(cb, "PC VR: eye %u SGSR2 convert", eye);
    VkDescriptorImageInfo conv_ii[6] = {
        {samp_point, vr_sgsr2_view(color, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
        {samp_point, vr_sgsr2_view(depth, VK_IMAGE_ASPECT_DEPTH_BIT), VK_IMAGE_LAYOUT_GENERAL},
        {samp_point, vr_sgsr2_view(motion, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
        {samp_point, has_mask ? vr_sgsr2_view(effects_mask, VK_IMAGE_ASPECT_COLOR_BIT) : vk_dummy_view(1),
         VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, ycocg_v, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, mda_v, VK_IMAGE_LAYOUT_GENERAL},
    };
    vr_sgsr2_dispatch_pass(cb, &vr_sgsr2.convert, 4, 2, conv_ii, &params, in_w, in_h);
    vr_sgsr2_compute_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    // ---- Pass 2: activate (render resolution) ----
    gp_mark(cb, "PC VR: eye %u SGSR2 activate", eye);
    VkDescriptorImageInfo act_ii[5] = {
        {samp_point, vr_sgsr2_view(&st->luma[prev_l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
        {samp_point, mda_v, VK_IMAGE_LAYOUT_GENERAL},
        {samp_point, ycocg_v, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, mdca_v, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, vr_sgsr2_view(&st->luma[cur_l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
    };
    vr_sgsr2_dispatch_pass(cb, &vr_sgsr2.activate, 3, 2, act_ii, &params, in_w, in_h);
    vr_sgsr2_compute_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    // ---- Pass 3: upscale (output resolution) ----
    gp_mark(cb, "PC VR: eye %u SGSR2 upscale", eye);
    VrSgsr2Params up_params = params;
    up_params.reset = hist_reset ? 1u : 0u;
    VkDescriptorImageInfo up_ii[5] = {
        {samp_linear, vr_sgsr2_view(&st->history[prev_h], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
        {samp_linear, mdca_v, VK_IMAGE_LAYOUT_GENERAL},
        {samp_point, ycocg_v, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, vr_sgsr2_view(&st->history[cur_h], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, vr_sgsr2_view(&vr_sgsr2.output, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL},
    };
    vr_sgsr2_dispatch_pass(cb, upscale_pass, 3, 2, up_ii, &up_params, output_width, output_height);
    vr_sgsr2_compute_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);

    st->luma_idx ^= 1u;
    st->hist_idx ^= 1u;
    st->luma_valid = true;
    st->history_valid = true;
    return &vr_sgsr2.output;
}
