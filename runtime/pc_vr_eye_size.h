// Bounded exact per-eye raster size, independent of poses/FOV and the desktop window.
#pragma once
#include <math.h>
#include <stdbool.h>

// Desktop ultrawide HUD layout. Native stereo uses nonuniform raster scales for eye pixels while its
// projection/HUD transforms own the placement; unequal scales there must not add desktop UI centering.
static inline bool output_ui_needs_centering(float scale_x, float scale_y, bool native_stereo) {
    return !native_stereo && fabsf(scale_x - scale_y) > 0.01f * scale_y;
}

// Fixed-size 16:9 captures sampling RS_OUT (exec.c): desktop crops reshaped ultrawide/taller views back to 16:9,
// and PC VR stereo scene frames (stereo_placed) do the same for OpenXR eye views; PC VR flat-16:9 frames
// (!stereo_placed: Camera Rune / Scope viewfinder and 2D menu-panel) are already rendered at exact 16:9 inside
// RS_OUT's eye-sized backing image and must not be cropped again.
static inline bool output_capture_needs_aspect_crop(bool native_stereo, bool stereo_placed) {
    return !native_stereo || stereo_placed;
}

// Round a pixel axis to a multiple of 4 within [min(128, floor_limit), floor_limit].
// BOTW's Labo VR render-target chain (RS_EYE) allocates 800x900 full-res, 400x450 half-res (depth downsample, sun
// shadow mask, deferred lighting, clouds, distance blur) and 200x225 quarter-res targets via lroundf(guest * scale).
// Rounding each axis to a multiple of 4 keeps full = 2 * half = 4 * quarter exactly, preventing the half-texel phase
// drift that produces dark staircase beads along distant hill silhouettes in the half-res sun shadow mask upsample.
// When round_down is true (or nearest-4 would exceed limit), rounds down so the result never exceeds the runtime's
// maxImageRectWidth/Height.
static inline unsigned pc_vr_eye_round_multiple_of_4_capped(double value, unsigned limit, bool round_down) {
    const unsigned floor_limit = limit & ~3u;
    const unsigned min_axis = floor_limit < 128u ? floor_limit : 128u;
    double aligned = round_down ? floor(value / 4.0) * 4.0 : floor(value / 4.0 + 0.5) * 4.0;
    if (aligned > (double)floor_limit) aligned = (double)floor_limit;
    if (aligned < (double)min_axis) aligned = (double)min_axis;
    return (unsigned)aligned;
}

// Round a pixel axis up to a multiple of 4 within [min(128, floor_limit), floor_limit], with a tiny epsilon so exact
// floating-point divisions (e.g. 1344 / 1.4 = 960.0) do not jump up by 4 from binary double representation noise.
static inline unsigned pc_vr_eye_ceil_multiple_of_4_capped(double value, unsigned limit) {
    const unsigned floor_limit = limit & ~3u;
    const unsigned min_axis = floor_limit < 128u ? floor_limit : 128u;
    double aligned = ceil(value / 4.0 - 1e-9) * 4.0;
    if (aligned > (double)floor_limit) aligned = (double)floor_limit;
    if (aligned < (double)min_axis) aligned = (double)min_axis;
    return (unsigned)aligned;
}

// The eye output size for a resolution scale multiplier on the OpenXR runtime's recommended view size
// (view_width x view_height), proportionally capped at min(4096, max_width) x min(4096, max_height) (0: uncapped
// above 4096) and rounded per axis to multiples of 4 so BOTW's full/half/quarter RS_EYE targets keep exact 2x ratios.
// When capped or when nearest-4 would overshoot max_width/max_height, rounds down so the output never exceeds the
// runtime's OpenXR maxImageRectWidth/Height (D116).
static inline bool pc_vr_eye_size_for_view(double scale, unsigned view_width, unsigned view_height,
                                           unsigned max_width, unsigned max_height,
                                           unsigned *width, unsigned *height) {
    *width = *height = 0;
    if (!(scale >= 0.5 && scale <= 2.0) || !view_width || !view_height) return false;
    const unsigned cap_w = (max_width && max_width < 4096u) ? max_width : 4096u;
    const unsigned cap_h = (max_height && max_height < 4096u) ? max_height : 4096u;
    if (cap_w < 4u || cap_h < 4u) return false;
    double exact_width = (double)view_width * scale;
    double exact_height = (double)view_height * scale;
    const double cap = fmin(1.0, fmin((double)cap_w / exact_width, (double)cap_h / exact_height));
    const bool capped = cap < 1.0;
    if (capped) {
        exact_width *= cap;
        exact_height *= cap;
    }
    *width = pc_vr_eye_round_multiple_of_4_capped(exact_width, cap_w, capped);
    *height = pc_vr_eye_round_multiple_of_4_capped(exact_height, cap_h, capped);
    return true;
}

// Internal per-eye raster size for an eye output size and upscaler render ratio (1.0 for DLAA/off, >1.0 for DLSS):
// rounded UP to multiples of 4 within [min(128, output), output] so every full/half/quarter RS_EYE target keeps an
// exact 2x ratio and the effective upscale ratio output / render never exceeds the configured vr_dlss_ratio.
static inline bool pc_vr_eye_render_size(unsigned eye_width, unsigned eye_height, double ratio,
                                         unsigned *render_width, unsigned *render_height) {
    *render_width = *render_height = 0;
    if (!eye_width || !eye_height || !(ratio > 0.0)) return false;
    if (ratio <= 1.0) {
        *render_width = eye_width;
        *render_height = eye_height;
        return true;
    }
    if ((eye_width & ~3u) < 4u || (eye_height & ~3u) < 4u) return false;
    *render_width = pc_vr_eye_ceil_multiple_of_4_capped((double)eye_width / ratio, eye_width);
    *render_height = pc_vr_eye_ceil_multiple_of_4_capped((double)eye_height / ratio, eye_height);
    return true;
}
