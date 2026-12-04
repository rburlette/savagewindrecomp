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

// The eye render size for an eye scale, in the OpenXR runtime's recommended view shape (view_width x view_height):
// the pixel count of Labo's 800x900 eye targets at that scale, each axis rounded to a multiple of 4 within 128..4096
// (EyeScale 3.0 on Link's 1824x1968: 2452x2644 for 2400x2700). The headset shows each eye image over its view's FOV,
// and the runtime recommends a size of that FOV's shape, so in this shape the pixels are square there (Labo's 8:9
// against the Quest 3's 0.927 left them 4% narrower than tall). False when the view size or the scale is unusable.
static inline bool pc_vr_eye_size_for_view(double scale, unsigned view_width, unsigned view_height,
                                           unsigned *width, unsigned *height) {
    *width = *height = 0;
    if (!(scale > 1.0 && scale <= 5.0) || !view_width || !view_height) return false;
    const double aspect = (double)view_width / (double)view_height;
    const double pixels = 800.0 * scale * 900.0 * scale;
    const double exact_height = sqrt(pixels / aspect), exact_width = exact_height * aspect;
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

