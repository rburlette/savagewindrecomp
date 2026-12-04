// PC VR stereo camera, projection, and per-frame eye-view ring (pc_vr_stereo.c).
//
// Each stereo game frame writes one VrStereoFrame slot into a fixed 64-slot ring buffer
// indexed by (serial & (VR_STEREO_RING - 1)). Recorded draws carry a packed 64-bit VrEyeTag
// ((serial << 1) | eye) from a lock-free thread-local render scope, letting the Vulkan
// executor read each eye's exact render pose, matrices, and precomputed FOV tangents with
// zero mutex locks and zero struct copies.
#ifndef SAVAGEWIND_PC_VR_STEREO_H
#define SAVAGEWIND_PC_VR_STEREO_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../xr/xr_runtime.h"

// Packed 64-bit tag stored on recorded NVN direct draws (CmdRec f[2..3]; 0 = not an eye draw).
// Bit 0: eye index (0 = left, 1 = right). Bits 1..63: monotonic 1-based VrStereoFrame serial.
typedef uint64_t VrEyeTag;

static inline VrEyeTag vr_eye_tag_make(uint64_t serial, unsigned eye) {
    return (serial << 1) | (eye & 1u);
}

static inline unsigned vr_eye_tag_eye(VrEyeTag tag) {
    return (unsigned)(tag & 1u);
}

static inline uint64_t vr_eye_tag_serial(VrEyeTag tag) {
    return tag >> 1;
}

typedef struct {
    float view[12];                                // row-major 3x4 world-to-view matrix (eye camera + 0x8)
    _Atomic uint32_t device_projection_seq;        // seqlock: even = stable, odd = updating device_projection_bits
    _Atomic uint32_t device_projection_bits[16];   // row-major 4x4 device projection (projection + 0x4c; depth [10,11,14,15])
    float fov_tangents[4];                         // tan(left, right, up, down), precomputed once when the frame opens
} VrEyeView;

static inline void vr_eye_view_store_projection(VrEyeView *eye_view, const float projection[16]) {
    const uint32_t seq = atomic_load_explicit(&eye_view->device_projection_seq, memory_order_relaxed);
    atomic_store_explicit(&eye_view->device_projection_seq, seq + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (unsigned i = 0; i < 16u; ++i) {
        uint32_t bits;
        memcpy(&bits, &projection[i], sizeof bits);
        atomic_store_explicit(&eye_view->device_projection_bits[i], bits, memory_order_relaxed);
    }
    atomic_store_explicit(&eye_view->device_projection_seq, seq + 2u, memory_order_release);
}

static inline void vr_eye_view_load_projection(const VrEyeView *eye_view, float out[16]) {
    for (;;) {
        const uint32_t seq0 = atomic_load_explicit(&eye_view->device_projection_seq, memory_order_acquire);
        if (seq0 & 1u) continue;
        for (unsigned i = 0; i < 16u; ++i) {
            const uint32_t bits = atomic_load_explicit(&eye_view->device_projection_bits[i], memory_order_relaxed);
            memcpy(&out[i], &bits, sizeof bits);
        }
        atomic_thread_fence(memory_order_acquire);
        const uint32_t seq1 = atomic_load_explicit(&eye_view->device_projection_seq, memory_order_relaxed);
        if (seq0 == seq1) return;
    }
}

#define VR_STEREO_RING 64u

typedef struct {
    _Atomic uint64_t serial;      // monotonic 1-based stereo frame serial (0 = slot being written / unused)
    _Atomic unsigned ready_eyes;  // bit 0 = left ready, bit 1 = right ready (3 = complete stereo pair)
    double units_per_meter;       // game-space world scale active when this stereo pair was built
    float jitter_ndc[2];          // Halton (2, 3) sub-pixel offset applied to both eye projections (0, 0 = none)
    float midpoint[3];            // game-space midpoint of the two eyes (for model LOD and field haze)
    float link_position[3];       // Link's world position at frame open (for DLAA camera motion vectors)
    bool has_link;
    XrPoseSnapshot pose;          // single latched OpenXR pose snapshot submitted with the rendered pixels
    VrEyeView eyes[2];            // 0 = left eye, 1 = right eye
} VrStereoFrame;

// Arm stereo camera, projection, and render-scope overrides before guest threads start.
void pc_vr_stereo_init(void);

// Lock-free: true while stereo head look and eye tagging are armed for the current boot.
bool pc_vr_stereo_enabled(void);

// Called from camera-controller update hooks with controller x0 to bind the active DefaultCamera.
void pc_vr_stereo_observe_controller(uint64_t controller);

// Lock-free: returns the active VrEyeTag for a draw being recorded into `guest_command_buffer`,
// or 0 outside a bound eye layer's command buffer.
VrEyeTag pc_vr_stereo_record_tag(uint64_t guest_command_buffer);

// Lock-free lookup of a published stereo frame slot when `eye` (0 or 1) is ready in `serial`.
// Returns NULL if `serial` is 0, expired, or `eye` was not published for that frame.
const VrStereoFrame *pc_vr_stereo_frame(uint64_t serial, unsigned eye);

static inline const VrStereoFrame *pc_vr_stereo_frame_of(VrEyeTag tag) {
    return tag ? pc_vr_stereo_frame(vr_eye_tag_serial(tag), vr_eye_tag_eye(tag)) : NULL;
}

// Configure per-eye temporal anti-aliasing Halton (2, 3) jitter (0 in any field disables jitter).
void pc_vr_stereo_set_jitter(uint32_t width, uint32_t height, uint32_t phases);

// Resolves a row-major 3x4 view matrix copied from either eye's camera to the game-space midpoint
// of its stereo pair (checking the current and previous built pairs). False leaves `midpoint` untouched.
bool pc_vr_stereo_view_midpoint(const float view[12], float midpoint[3]);

// Returns the latest published eye midpoint and base camera vertical FOV (radians) without taking a lock
// on the hot path. Returns false before a stereo pair has been built.
bool pc_vr_stereo_latest_midpoint(float midpoint[3], float *base_fovy_rad);

// If `projection` is one of the published VR eye layers' PerspectiveProjection objects, computes
// `base_fovy / eye_fovy` (clamped to (0, 1]) so FOV-relative screen-size thresholds match flat-TV distance.
bool pc_vr_stereo_eye_projection_scale(uint64_t projection, float *fovy_scale_out);

// Draw classification tags set by patched game calls on the recording thread (stored in CmdRec f[0] bits 20..31).
typedef enum {
    PC_VR_LAYER_DRAW_NONE,
    PC_VR_LAYER_DRAW_FINAL,      // eye layer's HDR scene tonemapped into its finished image
    PC_VR_LAYER_DRAW_PLACEMENT,  // eye layer's finished image placed into its half of the final image
    PC_VR_LAYER_DRAW_DISPLAY,    // final image drawn to the display (Labo lens pass or plain copy)
} PcVrLayerDraw;

#define PC_VR_LAYER_DRAW_KIND        3u
#define PC_VR_LAYER_DRAW_EYE         4u   // draw belongs to one of the two 3D world eye layers
#define PC_VR_LAYER_DRAW_LENS        8u   // Labo screen-quad lens polygon draw (replaced by headset visible mask)
#define PC_VR_LAYER_DRAW_LENS_HIDDEN 16u  // Labo depth-mask draw (replaced by headset hidden mask)
#define PC_VR_LAYER_DRAW_UNBOUND     32u  // eye layer drawn with the game's camera (pre-binding load or no pose)
#define PC_VR_LAYER_DRAW_RUNE_TEST   64u  // rune target test draw (moved onto the aim ray)
#define PC_VR_LAYER_DRAW_BITS        0x7fu

uint32_t rt_layer_draw_begin(uint32_t kind);
uint32_t rt_lens_draw_begin(uint32_t hidden);
uint32_t rt_rune_test_draw_begin(void);
void rt_layer_draw_end(uint32_t previous);
uint32_t pc_vr_layer_draw_recording(void);

#endif
