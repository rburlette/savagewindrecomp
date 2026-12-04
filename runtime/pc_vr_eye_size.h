// Bounded exact per-eye raster size, independent of poses/FOV and the desktop window.
#pragma once
#include <math.h>
#include <stdbool.h>

// Desktop ultrawide HUD layout. Native stereo uses nonuniform raster scales for eye pixels while its
// projection/HUD transforms own the placement; unequal scales there must not add desktop UI centering.
static inline bool output_ui_needs_centering(float scale_x, float scale_y, bool native_stereo) {
    return !native_stereo && fabsf(scale_x - scale_y) > 0.01f * scale_y;
}

// Round a pixel axis to the nearest multiple of 4 within [128, 4096].
// BOTW's Labo VR render-target chain (RS_EYE) allocates 800x900 full-res, 400x450 half-res (depth downsample, sun
// shadow mask, deferred lighting, clouds, distance blur) and 200x225 quarter-res targets via lroundf(guest * scale).
// Rounding each axis to a multiple of 4 keeps full = 2 * half = 4 * quarter exactly, preventing the half-texel phase
// drift that produces dark staircase beads along distant hill silhouettes in the half-res sun shadow mask upsample.
static inline unsigned pc_vr_eye_round_multiple_of_4(double value) {
    const double aligned = floor(value / 4.0 + 0.5) * 4.0;
    return aligned < 128.0 ? 128u : aligned > 4096.0 ? 4096u : (unsigned)aligned;
}

// The eye output size for a resolution scale multiplier on the OpenXR runtime's recommended view size
// (view_width x view_height), proportionally capped at 4096 and rounded per axis to multiples of 4 within [128, 4096]
// so BOTW's full/half/quarter RS_EYE targets keep exact 2x ratios. At scale = 1.0 (default), submits 1:1 with the
// runtime's recommended view size (e.g. 2112x2304 on VD Medium, 2496x2592 on VD High, 1648x1824 on Link default).
static inline bool pc_vr_eye_size_for_view(double scale, unsigned view_width, unsigned view_height,
                                           unsigned *width, unsigned *height) {
    *width = *height = 0;
    if (!(scale >= 0.5 && scale <= 2.0) || !view_width || !view_height) return false;
    double exact_width = (double)view_width * scale;
    double exact_height = (double)view_height * scale;
    const double max_axis = fmax(exact_width, exact_height);
    if (max_axis > 4096.0) {
        const double cap = 4096.0 / max_axis;
        exact_width *= cap;
        exact_height *= cap;
    }
    *width = pc_vr_eye_round_multiple_of_4(exact_width);
    *height = pc_vr_eye_round_multiple_of_4(exact_height);
    return true;
}

// Internal per-eye raster size for an eye output size and upscaler render ratio (1.0 for DLAA/off, >1.0 for DLSS):
// rounded to multiples of 4 within [128, output] so every full/half/quarter RS_EYE target keeps an exact 2x ratio.
static inline bool pc_vr_eye_render_size(unsigned eye_width, unsigned eye_height, double ratio,
                                         unsigned *render_width, unsigned *render_height) {
    *render_width = *render_height = 0;
    if (!eye_width || !eye_height || !(ratio > 0.0)) return false;
    if (ratio <= 1.0) {
        *render_width = eye_width;
        *render_height = eye_height;
        return true;
    }
    unsigned width = pc_vr_eye_round_multiple_of_4((double)eye_width / ratio);
    unsigned height = pc_vr_eye_round_multiple_of_4((double)eye_height / ratio);
    if (width > eye_width) width = eye_width & ~3u;
    if (height > eye_height) height = eye_height & ~3u;
    *render_width = width < 128u ? 128u : width;
    *render_height = height < 128u ? 128u : height;
    return true;
}

