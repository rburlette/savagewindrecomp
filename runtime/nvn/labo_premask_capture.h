// Pure HDR/depth visualization helpers for diagnostic PNG eye shots (runtime/nvn/vulkan/vr_shots.c).
#ifndef LABO_PREMASK_CAPTURE_H
#define LABO_PREMASK_CAPTURE_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Raw device depth visualization, not linearized scene distance. Preserve
// exact endpoints; invalid/out-of-range depth is explicitly magenta.
static inline void labo_mask_depth_rgb8(float depth, uint8_t out[4]) {
    if (!isfinite(depth) || depth < 0 || depth > 1) {
        out[0] = 255; out[1] = 0; out[2] = 255; out[3] = 255;
        return;
    }
    out[0] = out[1] = out[2] = (uint8_t)(depth * 255.0f + 0.5f);
    out[3] = 255;
}

// VK_FORMAT_B10G11R11_UFLOAT_PACK32: unsigned 5-bit exponent (bias 15),
// six fraction bits for R/G and five for B. Inf/NaN remain nonfinite.
static inline float labo_premask_ufloat(uint32_t bits, unsigned fraction_bits) {
    const unsigned fraction_mask = (1u << fraction_bits) - 1u;
    const unsigned fraction = bits & fraction_mask;
    const unsigned exponent = bits >> fraction_bits;
    if (exponent == 31) return fraction ? NAN : INFINITY;
    if (!exponent) return ldexpf((float)fraction, -14 - (int)fraction_bits);
    return ldexpf((float)((1u << fraction_bits) | fraction), (int)exponent - 15 - (int)fraction_bits);
}

// Diagnostic display transform, not an inverse game transfer function:
// finite HDR x maps monotonically to x/(1+x), with exact zero still black.
// Any nonfinite channel marks the whole pixel magenta, never black.
static inline void labo_premask_rgb8(uint32_t packed, uint8_t out[4]) {
    float rgb[3] = {
        labo_premask_ufloat(packed & 0x7ffu, 6),
        labo_premask_ufloat((packed >> 11) & 0x7ffu, 6),
        labo_premask_ufloat((packed >> 22) & 0x3ffu, 5),
    };
    if (!isfinite(rgb[0]) || !isfinite(rgb[1]) || !isfinite(rgb[2])) {
        out[0] = 255; out[1] = 0; out[2] = 255; out[3] = 255;
        return;
    }
    for (int i = 0; i < 3; ++i) {
        uint8_t shown = (uint8_t)(rgb[i] / (1.0f + rgb[i]) * 255.0f + 0.5f);
        out[i] = rgb[i] > 0.0f && !shown ? 1 : shown;
    }
    out[3] = 255;
}
#endif
