// PC VR renderer: fixed foveated radial Variable Rate Shading (VK_KHR_fragment_shading_rate),
// runtime/nvn/vulkan/vr_vrs.c.
//
// Generates tiny per-eye R8_UINT shading-rate attachment images centred on each eye's asymmetric optical axis
// (matching vr_lens_mask.h / vr_math.h vr_eye_image_position: u = (tan_x - left) / (right - left),
// v = (up - tan_y) / (up - down), framebuffer pixel (0, 0) at top-left). Attached via
// VkRenderingFragmentShadingRateAttachmentInfoKHR only to full-res eye scene colour passes (G-buffer, deferred
// lighting, forward/transparencies); HUD, menu-panel, shadow maps, linearized depth, eye_final tonemap,
// mvec_fill_mask, grade_lut, and DLSS stay at 1x1.
//
// Pure tile-map math lives in this header so asset-free C fixtures (tools/test_vr_vrs.c) can test rate encoding,
// texel-size selection, optical-axis alignment, left/right mirror symmetry, and capability fallback without Vulkan.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "../../pc_vr_config.h"

#ifdef __cplusplus
extern "C" {
#endif

// VK_KHR_fragment_shading_rate R8_UINT attachment texel encoding (Vulkan specification, Rasterization):
//   size_w = 2^((texel >> 2) & 3),  size_h = 2^(texel & 3)
enum {
    VR_VRS_RATE_1X1 = 0x00u,
    VR_VRS_RATE_1X2 = 0x01u,
    VR_VRS_RATE_2X1 = 0x04u,
    VR_VRS_RATE_2X2 = 0x05u,
    VR_VRS_RATE_2X4 = 0x06u,
    VR_VRS_RATE_4X2 = 0x09u,
    VR_VRS_RATE_4X4 = 0x0Au,
};

static inline uint8_t vr_vrs_encode_rate(uint32_t width, uint32_t height) {
    uint32_t wl = 0, hl = 0;
    while ((1u << wl) < width && wl < 3u) ++wl;
    while ((1u << hl) < height && hl < 3u) ++hl;
    return (uint8_t)((wl << 2) | hl);
}

static inline uint32_t vr_vrs_rate_bit(uint8_t code) {
    return code < 16u ? (1u << code) : 0u;
}

// Selects the finest square power-of-two shading-rate attachment texel size supported by the device within
// [min_w..max_w] x [min_h..max_h] (e.g. 16x16 on NVIDIA Ampere/Ada, 8x8 on AMD RDNA2/3/4). Returns false if
// attachment VRS reports invalid limits.
static inline bool vr_vrs_choose_texel_size(uint32_t min_w, uint32_t min_h, uint32_t max_w, uint32_t max_h,
                                            uint32_t max_aspect, uint32_t *out_w, uint32_t *out_h) {
    if (!min_w || !min_h || !max_w || !max_h || min_w > max_w || min_h > max_h) return false;
    uint32_t w = min_w, h = min_h;
    if (w < h && h <= max_w) w = h;
    else if (h < w && w <= max_h) h = w;
    if (max_aspect) {
        if (w > h * max_aspect || h > w * max_aspect) return false;
    }
    *out_w = w;
    *out_h = h;
    return true;
}

typedef struct {
    uint32_t tiles_1x1;
    uint32_t tiles_2x1_1x2;
    uint32_t tiles_2x2;
    uint32_t tiles_coarse;  // 4x2 / 2x4 / 4x4
    uint32_t tiles_total;
} VrVrsStats;

// Angular radii (tangent of viewing angle from optical axis (0, 0)) for each vr_vrs preset.
// Perspective projection stretches outer angles as sec^2(theta), so a generous central 1x1 cone still cuts
// ~44-65% of visible fragment invocations while keeping the central gaze region untouched.
typedef struct {
    float tan_inner;  // <= tan_inner: 1x1
    float tan_mid;    // <= tan_mid:   2x1 (horizontal edges) or 1x2 (vertical edges)
    float tan_outer;  // <= tan_outer: 2x2; beyond tan_outer: 4x2/2x4 (high/ultra)
    float tan_4x4;    // > tan_4x4:    4x4 (ultra only, when device supports VR_VRS_RATE_4X4)
    bool allow_4x;
    bool allow_4x4;
} VrVrsRadii;

static inline VrVrsRadii vr_vrs_radii(PcVrVrs mode) {
    switch (mode) {
    case PC_VR_VRS_LOW:
        // ~34 deg inner 1x1 (~68 deg diameter), 34..45 deg anisotropic 2x1/1x2, >45 deg 2x2
        return (VrVrsRadii){0.6745085f, 1.0000000f, 1e9f, 1e9f, false, false};
    case PC_VR_VRS_MEDIUM:
        // ~26 deg inner 1x1 (~52 deg diameter), 26..38 deg anisotropic 2x1/1x2, >38 deg 2x2
        return (VrVrsRadii){0.4877326f, 0.7812856f, 1e9f, 1e9f, false, false};
    case PC_VR_VRS_HIGH:
        // ~20 deg inner 1x1 (~40 deg diameter), 20..32 deg anisotropic 2x1/1x2, 32..48 deg 2x2, >48 deg 4x2/2x4
        return (VrVrsRadii){0.3639702f, 0.6248694f, 1.1106125f, 1e9f, true, false};
    case PC_VR_VRS_ULTRA:
        // ~17 deg inner 1x1 (~34 deg diameter), 17..28 deg 2x1/1x2, 28..40 deg 2x2, 40..48 deg 4x2/2x4, >48 deg 4x4
        return (VrVrsRadii){0.3057307f, 0.5317094f, 0.8390996f, 1.1106125f, true, true};
    default:
        return (VrVrsRadii){1e9f, 1e9f, 1e9f, 1e9f, false, false};
    }
}

static inline uint8_t vr_vrs_pick_supported(uint8_t preferred, uint8_t fallback, uint32_t supported_mask) {
    if (supported_mask & vr_vrs_rate_bit(preferred)) return preferred;
    if (supported_mask & vr_vrs_rate_bit(fallback)) return fallback;
    return VR_VRS_RATE_1X1;
}

// Fills an R8_UINT shading-rate tile buffer (tiles_w * tiles_h bytes, row-major from top-left) for an eye render
// target of target_w x target_h pixels using texel_w x texel_h attachment tiles.
// fov_tangents = {tan_left, tan_right, tan_up, tan_down} (left and down negative).
// When fov_tangents is degenerate or mode == PC_VR_VRS_OFF, fills 1x1 everywhere.
static inline void vr_vrs_fill_map(uint8_t *out, uint32_t tiles_w, uint32_t tiles_h, uint32_t target_w,
                                   uint32_t target_h, uint32_t texel_w, uint32_t texel_h,
                                   const float fov_tangents[4], PcVrVrs mode, uint32_t supported_mask,
                                   VrVrsStats *stats_out) {
    VrVrsStats stats = {0};
    stats.tiles_total = tiles_w * tiles_h;
    const float span_x = fov_tangents ? fov_tangents[1] - fov_tangents[0] : 0.0f;
    const float span_y = fov_tangents ? fov_tangents[2] - fov_tangents[3] : 0.0f;
    const bool valid_fov = mode != PC_VR_VRS_OFF && target_w > 0 && target_h > 0 && texel_w > 0 && texel_h > 0 &&
                           isfinite(span_x) && isfinite(span_y) && span_x > 1e-4f && span_y > 1e-4f &&
                           isfinite(fov_tangents[0]) && isfinite(fov_tangents[2]);
    const VrVrsRadii radii = vr_vrs_radii(mode);
    const float r1_sq = radii.tan_inner * radii.tan_inner;
    const float r2_sq = radii.tan_mid * radii.tan_mid;
    const float r4_sq = radii.allow_4x ? radii.tan_outer * radii.tan_outer : 1e18f;
    const float r44_sq = radii.allow_4x4 ? radii.tan_4x4 * radii.tan_4x4 : 1e18f;

    for (uint32_t ty = 0; ty < tiles_h; ++ty) {
        const float py = fminf(((float)ty + 0.5f) * (float)texel_h, (float)target_h);
        const float v = valid_fov ? py / (float)target_h : 0.5f;
        const float tan_y = valid_fov ? fov_tangents[2] - v * span_y : 0.0f;
        const float abs_y = fabsf(tan_y);
        const float ty_sq = tan_y * tan_y;
        uint8_t *row = out + (size_t)ty * tiles_w;
        for (uint32_t tx = 0; tx < tiles_w; ++tx) {
            uint8_t rate = VR_VRS_RATE_1X1;
            if (valid_fov) {
                const float px = fminf(((float)tx + 0.5f) * (float)texel_w, (float)target_w);
                const float u = px / (float)target_w;
                const float tan_x = fov_tangents[0] + u * span_x;
                const float abs_x = fabsf(tan_x);
                const float r_sq = tan_x * tan_x + ty_sq;
                if (r_sq > r1_sq) {
                    const bool horiz = abs_x >= abs_y;
                    if (r_sq <= r2_sq) {
                        // Perspective stretches horizontal axes at left/right edges and vertical axes at top/bottom:
                        // coarsening along the stretched axis preserves angular sharpness.
                        rate = vr_vrs_pick_supported(horiz ? VR_VRS_RATE_2X1 : VR_VRS_RATE_1X2,
                                                     VR_VRS_RATE_1X1, supported_mask);
                    } else if (!radii.allow_4x || r_sq <= r4_sq) {
                        rate = vr_vrs_pick_supported(VR_VRS_RATE_2X2,
                                                     horiz ? VR_VRS_RATE_2X1 : VR_VRS_RATE_1X2, supported_mask);
                    } else if (radii.allow_4x4 && r_sq > r44_sq) {
                        const uint8_t rect4 = horiz ? VR_VRS_RATE_4X2 : VR_VRS_RATE_2X4;
                        rate = vr_vrs_pick_supported(VR_VRS_RATE_4X4,
                                                     vr_vrs_pick_supported(rect4, VR_VRS_RATE_2X2, supported_mask),
                                                     supported_mask);
                    } else {
                        rate = vr_vrs_pick_supported(horiz ? VR_VRS_RATE_4X2 : VR_VRS_RATE_2X4,
                                                     VR_VRS_RATE_2X2, supported_mask);
                    }
                }
            }
            row[tx] = rate;
            if (rate == VR_VRS_RATE_1X1) ++stats.tiles_1x1;
            else if (rate == VR_VRS_RATE_2X1 || rate == VR_VRS_RATE_1X2) ++stats.tiles_2x1_1x2;
            else if (rate == VR_VRS_RATE_2X2) ++stats.tiles_2x2;
            else ++stats.tiles_coarse;
        }
    }
    if (stats_out) *stats_out = stats;
}

#ifdef VK_VERSION_1_0
// Returns the cached per-eye R8_UINT shading-rate image view for a target of width x height pixels and the eye's
// FOV tangents, creating and uploading the texture on the upload command buffer if needed. Returns VK_NULL_HANDLE
// when VRS is disabled, unsupported, or allocation fails.
VkImageView vr_vrs_image_view(unsigned eye, uint32_t target_width, uint32_t target_height,
                              const float fov_tangents[4]);

// In-place game reboot reset (vr_exec_reset): clears diagnostic log counters while retaining valid GPU images.
void vr_vrs_reset(void);
#endif

#ifdef __cplusplus
}
#endif
