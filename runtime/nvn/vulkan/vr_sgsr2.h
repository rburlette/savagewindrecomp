// PC VR renderer: per-eye Snapdragon Game Super Resolution 2 (SGSR 2) 3-pass compute temporal upscaler.
//
// Zero-dependency portable Vulkan compute temporal upscaler (Qualcomm BSD-3-Clause 3-pass CS: convert -> activate ->
// upscale) running purely through the command recorder (rec_CmdBindPipeline / rec_CmdDispatch — zero synchronous
// rec_custom stalls on vk-record).
//   1. convert (render resolution): 3x3 nearest-depth foreground dilation (BOTW non-reversed depth: smaller d is
//      nearer, stored reversed 1-d for FP16 precision), motion-vector conversion, Reinhard + YCoCg 11-11-10 packing
//      into R32_UINT, and reactive mask scaling.
//   2. activate (render resolution): sub-pixel depth-separation disocclusion + FP16 luma-history oscillation lock.
//   3. upscale (output resolution): 3x textureGather + 1x texelFetch 3x3 FastLanczos reconstruction, dynamic YCoCg
//      variance-box history clamping, single-tap history sampling, and Reinhard decompression to linear RGB output
//      (A2B10G10R10_UNORM when storage-capable and color is 10-bit, else RGBA16F; opaque alpha = 1.0).
//
// Per-eye output history is sized strictly to output_width x output_height so future dynamic resolution scaling (DRS)
// can vary render_width x render_height freely without reallocating output history or calling vkDeviceWaitIdle.
//
// Pure math helpers live in this header so asset-free C fixtures (tools/test_vr_sgsr2.c) can verify dispatch sizing,
// motion-vector UV scaling, tan_half_fov extraction, and DRS output-history stability without Vulkan.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { VR_SGSR2_LOCAL_SIZE = 8u };

// Number of compute workgroups covering dim pixels at local_size threads/group.
static inline uint32_t vr_sgsr2_dispatch_groups(uint32_t dim, uint32_t local_size) {
    if (!dim || !local_size) return 0u;
    return (dim + local_size - 1u) / local_size;
}

// Converts vr_dlaa.c's DLSS pixel-space motion vector scale (mv_scale_x, mv_scale_y) into UV-space multipliers
// so that prev_uv = curr_uv + raw_vec.xy * out_uv_scale:
//   object vectors (curr_ndc - prev_ndc): mv_scale = (-0.5*w, +0.5*h) -> (-0.5, +0.5)
//   camera vectors (prev_uv  - curr_uv):  mv_scale = (w, h)           -> (+1.0, +1.0)
static inline bool vr_sgsr2_mv_uv_scale(float mv_scale_x, float mv_scale_y, uint32_t in_w, uint32_t in_h,
                                        float out_uv_scale[2]) {
    if (!in_w || !in_h || !out_uv_scale || !isfinite(mv_scale_x) || !isfinite(mv_scale_y)) return false;
    out_uv_scale[0] = mv_scale_x / (float)in_w;
    out_uv_scale[1] = mv_scale_y / (float)in_h;
    return isfinite(out_uv_scale[0]) && isfinite(out_uv_scale[1]);
}

// Extracts average horizontal half-FOV tangent (1 / |P[0][0]|) from a projection matrix, clamped for depth separation.
static inline float vr_sgsr2_tan_half_fov_x(float proj_m00) {
    if (!isfinite(proj_m00) || fabsf(proj_m00) < 1e-4f) return 1.0f;
    const float t = 1.0f / fabsf(proj_m00);
    return t < 0.25f ? 0.25f : t > 4.0f ? 4.0f : t;
}

// Output history only reallocates when output dimensions or format change; render-resolution (DRS) changes keep
// accumulated output history intact.
static inline bool vr_sgsr2_history_needs_alloc(uint32_t cur_w, uint32_t cur_h, uint32_t cur_fmt,
                                                uint32_t out_w, uint32_t out_h, uint32_t want_fmt) {
    return cur_w != out_w || cur_h != out_h || cur_fmt != want_fmt;
}

// Analytical temporal upscaler texture LOD bias (log2(render / output) - 1.0, matching upstream FSR 3 / TAA guidance
// in exec.c so textures stay crisp without neural synthesis; clamped to [-2.0, -1.0]).
static inline float vr_sgsr2_mip_bias(double ratio) {
    if (!isfinite(ratio) || ratio <= 0.0) return 0.0f;
    const double r = ratio < 1.0 ? 1.0 : ratio;
    const float bias = (float)(log2(1.0 / r) - 1.0);
    return bias < -2.0f ? -2.0f : bias > -1.0f ? -1.0f : bias;
}

#ifdef VK_VERSION_1_0
// Runs per-eye Qualcomm SGSR 2 3-pass temporal upscaling from color/depth/motion (+ optional R8 effects_mask) to
// output_width x output_height, returning the output TexBackend (valid until the next eye's call; opaque alpha = 1.0)
// or NULL on initialization/resource failure.
TexBackend *vr_sgsr2_eye_apply(VkCommandBuffer cb, unsigned eye, TexBackend *color, TexBackend *depth,
                               TexBackend *motion, TexBackend *effects_mask, uint32_t output_width,
                               uint32_t output_height, float jitter_x, float jitter_y, float mv_scale_x,
                               float mv_scale_y, float tan_half_fov_x, bool reset);

// In-place game reboot / mode reset: invalidates per-eye temporal history without blocking the GPU.
void vr_sgsr2_reset(void);
#endif

#ifdef __cplusplus
}
#endif
