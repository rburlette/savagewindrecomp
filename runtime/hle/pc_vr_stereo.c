// PC VR stereo camera, projection, and render-scope coordination.
//
// Hooks five pinned 1.9.0 game functions (runtime/game_sites.h):
//   1. Look-at matrix builder (BUILDER) at EYE_CALLER: binds the game's third-person
//      DefaultCamera (via pc_vr_camera_update.c), latches one OpenXR pose snapshot at the
//      root eye call (holding the last valid pose in the same LOCAL definition per D101),
//      writes both native eye cameras, and records their 3x4 views.
//   2. Perspective logical & device projection builders (PROJ_BUILDER, PROJ_DEVICE):
//      idempotently writes each active eye's OpenXR FOV and optional DLAA/DLSS Halton jitter,
//      captures its device projection matrix, and publishes its VrEyeTag.
//   3. Render-layer begin & end (RENDER_BEGIN, RENDER_END): maintains a lock-free, self-healing
//      per-thread layer stack (zero guest reads for non-eye layers) so cmdbuf.c stamps VrEyeTag
//      onto eye-layer draws and rt_layer_draw_begin marks eye layers (including pre-binding
//      load frames via display_pair).
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../gamelib.h"
#include "../game_sites.h"
#include "../hle.h"
#include "../pc_vr.h"
#include "../pc_vr_pace.h"
#include "../xr/xr_runtime.h"
#include "labo_guest_memory.h"
#include "pc_vr_camera_update.h"
#include "pc_vr_cull_view.h"
#include "pc_vr_listener.h"
#include "pc_vr_sound_hrtf.h"
#include "pc_vr_stereo.h"
#include "pc_vr_stereo_math.h"

// Pinned 1.9.0 sites.
#define BUILDER             g_site.pcvr_matrix_builder
#define EYE_CALLER          g_site.pcvr_eye_caller
#define ACTOR_VTABLE        g_site.pcvr_actor_vtable
#define BASE_VTABLE         g_site.pcvr_base_vtable
#define EYE_VTABLE          g_site.pcvr_eye_vtable
#define PROJ_BUILDER        g_site.pcvr_proj_builder
#define PROJ_DEVICE         g_site.pcvr_proj_device
#define PROJ_BUILD_CALLER   g_site.pcvr_proj_build_caller
#define PROJ_DEVICE_CALLER  g_site.pcvr_proj_device_caller
#define PROJ_VTABLE         g_site.pcvr_proj_vtable
#define PROJ_ROOT_RETURN    g_site.pcvr_proj_root_return
#define PROJ_SIBLING_RETURN g_site.pcvr_proj_sibling_return
#define RENDER_BEGIN        g_site.pcvr_render_begin
#define RENDER_END          g_site.pcvr_render_end
#define RENDER_BEGIN_CALLER g_site.pcvr_render_begin_caller

// Pinned 1.9.0 guest struct offsets.
#define CAMERA_LOOK_AT        0x38    // PcVrCamera (position, target, up)
#define CAMERA_END            0x5c
#define CAMERA_FOVY           0x74    // float vertical FOV (radians) on DefaultCamera
#define DEFAULT_BASE_FOVY     0.87266463f  // 50 degrees: BOTW's default field camera vertical FOV
#define CONTROLLER_ACTOR_REF  0x28
#define ACTOR_REF_ACTOR       0x8
#define ACTOR_BASE_CAMERA     0x1088
#define LAYER_SOURCE_CAMERA   0x80
#define LAYER_SIDE_FLAGS      0x90    // uint16: bit 0x1000 distinguishes second eye side
#define LAYER_SIDE_SECOND_BIT 0x1000
#define LAYER_SIBLING         0x208
#define LAYER_CONFIG          0x210
#define LAYER_SELECTED_PROJ   0x220
#define LAYER_EYE_CAMERA      0x228
#define LAYER_EYE_LOOK_AT     (LAYER_EYE_CAMERA + CAMERA_LOOK_AT)  // 0x260
#define LAYER_PROJECTION      0x288
#define LAYER_FLAT_VIEW       0x400   // uint8: 1 when Labo switches layer 1 to flat 16:9 viewfinder (Camera Rune / Scope)
#define LAYER_END             0x448
#define RENDER_SCOPE_CAP      16u

typedef struct {
    uint64_t controller, weak, actor, base;
} CameraBinding;

typedef struct {
    uint64_t layer;
    uint64_t serial;
    unsigned eye_index;  // 0 = left, 1 = right
    float fov_params[7];
    bool view_written;
    bool view_built;
    bool fov_written;
} ActiveEye;

typedef struct {
    bool open;
    uint64_t serial;
    uint64_t root_layer, sibling, config, base, frame_pointer;
    unsigned root_side, root_eye_index;
    float base_fovy_rad;
    pthread_t thread;
    PcVrCamera eyes[2];
    float fov_params[2][7];
} ActiveFrame;

typedef struct {
    bool open;
    uint64_t root_layer, root_sibling, root_config, root_frame_pointer;
    unsigned root_side;
    pthread_t root_thread;
    uint64_t layers[2];
} DisplayPair;

typedef struct {
    uint64_t serial;
    float view[2][12];
    float midpoint[3];
    float base_fovy_rad;
    bool built[2];
} MidpointPair;

typedef struct {
    uint64_t layer;
    uint64_t command_buffer;
    int8_t side;       // 0 or 1 for a bound eye layer; -1 otherwise
    bool from_bound;
    bool valid_eye;
} RenderScope;

typedef struct {
    uint64_t epoch;
    unsigned depth;
    unsigned overflow;
    RenderScope scopes[RENDER_SCOPE_CAP];
} RenderScopes;

// Single lock guarding camera binding, stereo frame setup, and midpoint history.
// Draw recording, Vulkan execution, and non-eye render scopes take no lock.
static pthread_mutex_t vr_stereo_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool stereo_enabled;
static _Atomic uint64_t render_epoch;
static bool hooks_registered;

static GuestFn original_camera_builder;
static GuestFn original_proj_builder;
static GuestFn original_proj_device;
static GuestFn original_render_begin;
static GuestFn original_render_end;

// 64-slot stereo frame ring indexed by (serial & (VR_STEREO_RING - 1)).
static VrStereoFrame stereo_ring[VR_STEREO_RING];
static uint64_t stereo_serial;  // monotonic across reboots so queued tags never alias

// Camera binding and active-frame state under vr_stereo_lock.
static CameraBinding binding;
static bool binding_valid;
static XrPoseSnapshot held_pose;  // D101: survives camera rebinding and reboot within one LOCAL definition
static bool held_pose_valid;
static ActiveFrame active_frame;
static ActiveEye active_eyes[2];  // indexed by layer side bit (0 or 1)
static DisplayPair display_pair;
static MidpointPair midpoint_pairs[2];
static _Atomic uint64_t midpoint_revision;

// Lock-free published eye-layer state read by cmdbuf.c, RENDER_BEGIN, and rt_layer_draw_begin.
static _Atomic uint64_t published_eye_layers[2];
static _Atomic VrEyeTag published_eye_tags[2];
static _Atomic bool published_eye_bound[2];
static _Atomic uint64_t published_display_layers[2];
static _Atomic bool stereo_flat_view;  // true while layer 1 is in Labo flat 16:9 viewfinder mode (Camera Rune / Scope)

// World scale, camera focus distance (metres), and Halton jitter config (phases<<32 | width<<16 | height).
static double world_scale;
static _Atomic double camera_focus_m;
static _Atomic uint64_t jitter_setting;

// Bounded log counters.
static bool first_binding_logged, first_eye_logged;
static uint64_t display_pairs_logged, frames_logged, no_pose_logged;

// Per-thread render-layer scope stack and active layer-draw tag.
static _Thread_local RenderScopes thread_scopes;
static _Thread_local uint32_t thread_layer_draw;

static bool guest_read(uint64_t address, void *out, size_t size) {
    return labo_guest_copy(address, out, size, false);
}

static bool guest_read_u64(uint64_t address, uint64_t *out) {
    return guest_read(address, out, sizeof *out);
}

static bool valid_camera_address(uint64_t address) {
    return address >= GUEST_LO && address <= GUEST_HI - CAMERA_END && !(address & 7);
}

static bool valid_layer_address(uint64_t address) {
    return address >= GUEST_LO && address <= GUEST_HI - LAYER_END && !(address & 7);
}

static bool valid_config_address(uint64_t address) {
    return address >= GUEST_LO && address < GUEST_HI && !(address & 7);
}

static bool valid_frame_address(uint64_t address) {
    return address >= GUEST_LO && address <= GUEST_HI - 16 && !(address & 15);
}

static bool read_saved_frame(uint64_t frame_pointer, uint64_t saved[2]) {
    return valid_frame_address(frame_pointer) &&
           guest_read(frame_pointer, saved, 2 * sizeof saved[0]) &&
           valid_frame_address(saved[0]) && saved[0] > frame_pointer;
}

static bool read_camera(uint64_t address, PcVrCamera *out) {
    return valid_camera_address(address) && guest_read(address + CAMERA_LOOK_AT, out, sizeof *out);
}

static bool read_binding(uint64_t controller, CameraBinding *out) {
    uint64_t actor_vtable = 0, base_vtable = 0;
    CameraBinding candidate = {.controller = controller};
    if (!out || controller < GUEST_LO || controller > GUEST_HI - (CONTROLLER_ACTOR_REF + 8) || (controller & 7) ||
        !guest_read_u64(controller + CONTROLLER_ACTOR_REF, &candidate.weak) ||
        candidate.weak < GUEST_LO || candidate.weak > GUEST_HI - (ACTOR_REF_ACTOR + 8) || (candidate.weak & 7) ||
        !guest_read_u64(candidate.weak + ACTOR_REF_ACTOR, &candidate.actor) ||
        candidate.actor < GUEST_LO || candidate.actor > GUEST_HI - (ACTOR_BASE_CAMERA + 8) || (candidate.actor & 7) ||
        !guest_read_u64(candidate.actor, &actor_vtable) || actor_vtable != ACTOR_VTABLE ||
        !guest_read_u64(candidate.actor + ACTOR_BASE_CAMERA, &candidate.base) ||
        !valid_camera_address(candidate.base) ||
        !guest_read_u64(candidate.base, &base_vtable) || base_vtable != BASE_VTABLE)
        return false;
    *out = candidate;
    return true;
}

static bool same_binding(const CameraBinding *first, const CameraBinding *second) {
    return first->controller == second->controller && first->weak == second->weak &&
           first->actor == second->actor && first->base == second->base;
}

static bool eye_layer_objects_valid(uint64_t layer) {
    uint64_t proj_vtable = 0, selected_proj = 0, eye_vtable = 0;
    return valid_layer_address(layer) &&
           guest_read_u64(layer + LAYER_PROJECTION, &proj_vtable) && proj_vtable == PROJ_VTABLE &&
           guest_read_u64(layer + LAYER_SELECTED_PROJ, &selected_proj) && selected_proj == layer + LAYER_PROJECTION &&
           guest_read_u64(layer + LAYER_EYE_CAMERA, &eye_vtable) && eye_vtable == EYE_VTABLE;
}

static bool is_known_eye_layer(uint64_t layer) {
    return layer &&
           (atomic_load_explicit(&published_eye_layers[0], memory_order_acquire) == layer ||
            atomic_load_explicit(&published_eye_layers[1], memory_order_acquire) == layer);
}

static void publish_eye_slot_locked(unsigned side, VrEyeTag tag) {
    const ActiveEye *eye = &active_eyes[side];
    if (atomic_load_explicit(&published_eye_layers[side], memory_order_relaxed) != eye->layer) {
        atomic_store_explicit(&published_eye_tags[side], 0, memory_order_release);
        atomic_store_explicit(&published_eye_bound[side], false, memory_order_release);
        atomic_store_explicit(&published_eye_layers[side], eye->layer, memory_order_release);
    }
    atomic_store_explicit(&published_eye_bound[side], eye->view_built, memory_order_release);
    atomic_store_explicit(&published_eye_tags[side], tag, memory_order_release);
}

static ActiveEye *active_eye_of_projection_locked(uint64_t proj_object) {
    for (unsigned side = 0; side < 2; ++side) {
        if (active_eyes[side].layer && active_eyes[side].layer + LAYER_PROJECTION == proj_object)
            return &active_eyes[side];
    }
    return NULL;
}

// Under vr_stereo_lock: returns the current usable OpenXR pose or holds the last usable one
// within the same LOCAL definition (D101). Returns NULL if no pose is available yet.
static const XrPoseSnapshot *latch_frame_pose_locked(XrPoseSnapshot *published) {
    const bool usable = xr_runtime_get_pose(published) == XR_POSE_VALID && published->active &&
                        published->orientation_valid && published->orientation_tracked &&
                        published->views_valid && published->native_views_valid &&
                        published->generation && published->frame_id && published->calibration.epoch;
    if (usable) {
        held_pose = *published;
        held_pose_valid = true;
        return published;
    }
    if (held_pose_valid && published->local_definition != held_pose.local_definition)
        held_pose_valid = false;
    return held_pose_valid ? &held_pose : NULL;
}

static void record_midpoint_locked(uint64_t serial, unsigned eye_index,
                                   const float view[12], const float midpoint[3], float base_fovy_rad) {
    MidpointPair *pair = &midpoint_pairs[0];
    if (serial > pair->serial) {
        midpoint_pairs[1] = *pair;
    } else if (serial < pair->serial) {
        pair = &midpoint_pairs[1];
        if (serial < pair->serial) return;
    }
    if (pair->serial != serial) {
        *pair = (MidpointPair){.serial = serial, .base_fovy_rad = base_fovy_rad};
        memcpy(pair->midpoint, midpoint, sizeof pair->midpoint);
    }
    memcpy(pair->view[eye_index], view, sizeof pair->view[0]);
    pair->built[eye_index] = true;
    atomic_fetch_add_explicit(&midpoint_revision, 1, memory_order_release);
}

// ----------------------------------------------------------------------------- Camera & Eye Setup

bool pc_vr_stereo_enabled(void) {
    return atomic_load_explicit(&stereo_enabled, memory_order_acquire);
}

void pc_vr_stereo_observe_controller(uint64_t controller) {
    if (!pc_vr_stereo_enabled()) return;
    CameraBinding observed;
    if (!read_binding(controller, &observed)) return;
    pthread_mutex_lock(&vr_stereo_lock);
    if (!binding_valid || !same_binding(&binding, &observed)) {
        binding = observed;
        binding_valid = true;
        if (!first_binding_logged) {
            LOG("[pc-vr-stereo] first verified controller/actor/DefaultCamera binding\n");
            first_binding_logged = true;
        }
    }
    pthread_mutex_unlock(&vr_stereo_lock);
}

static void invalidate_eye_camera(uint64_t camera_object) {
    if (!atomic_load_explicit(&stereo_enabled, memory_order_relaxed)) return;
    const uint64_t layer = camera_object - LAYER_EYE_CAMERA;
    if (!is_known_eye_layer(layer)) return;
    pthread_mutex_lock(&vr_stereo_lock);
    for (unsigned side = 0; side < 2; ++side) {
        if (active_eyes[side].layer == layer) {
            active_eyes[side].view_written = false;
            active_eyes[side].view_built = false;
            active_eyes[side].fov_written = false;
            publish_eye_slot_locked(side, 0);
        }
    }
    pthread_mutex_unlock(&vr_stereo_lock);
}

// Handles an EYE_CALLER invocation of the look-at builder before original_camera_builder runs.
// Returns true iff this eye camera received a native VR view (so eye_after_original should run).
static bool eye_before_original(uint64_t eye_camera, uint64_t output, uint64_t frame_pointer) {
    if (output != eye_camera + 8 || !valid_camera_address(eye_camera) ||
        eye_camera < GUEST_LO + LAYER_EYE_CAMERA)
        return false;
    const uint64_t layer = eye_camera - LAYER_EYE_CAMERA;

    uint64_t saved[2] = {0};
    if (!read_saved_frame(frame_pointer, saved) ||
        (saved[1] != PROJ_ROOT_RETURN && saved[1] != PROJ_SIBLING_RETURN))
        return false;
    const bool is_root = (saved[1] == PROJ_ROOT_RETURN);

    uint64_t config = 0, sibling = 0, source_camera = 0;
    uint16_t flags = 0;
    uint8_t flat_view = 0;
    const bool layer_readable = eye_layer_objects_valid(layer) &&
                                guest_read(layer + LAYER_SIDE_FLAGS, &flags, sizeof flags) &&
                                guest_read_u64(layer + LAYER_CONFIG, &config) &&
                                guest_read_u64(layer + LAYER_SIBLING, &sibling) &&
                                guest_read_u64(layer + LAYER_SOURCE_CAMERA, &source_camera) &&
                                guest_read(layer + LAYER_FLAT_VIEW, &flat_view, sizeof flat_view);
    const unsigned side = !!(flags & LAYER_SIDE_SECOND_BIT);

    // Check outside the lock if previously recorded eye layers were destroyed/reallocated without
    // a reboot (during pause menus the world's eye layers remain live and keep rejecting menu layers).
    uint64_t recorded_layers[2];
    bool recorded_stale[2] = {false, false};
    for (unsigned eye_side = 0; eye_side < 2; ++eye_side) {
        recorded_layers[eye_side] = atomic_load_explicit(&published_eye_layers[eye_side], memory_order_acquire);
        if (recorded_layers[eye_side] && !eye_layer_objects_valid(recorded_layers[eye_side]))
            recorded_stale[eye_side] = true;
    }

    // Check current binding outside the lock so pose wait and guest reads never hold vr_stereo_lock.
    uint64_t bound_controller = 0, bound_base = 0;
    bool has_binding = false;
    pthread_mutex_lock(&vr_stereo_lock);
    bool cleared_stale = false;
    for (unsigned eye_side = 0; eye_side < 2; ++eye_side) {
        if (recorded_stale[eye_side] && active_eyes[eye_side].layer == recorded_layers[eye_side]) {
            active_eyes[eye_side] = (ActiveEye){0};
            publish_eye_slot_locked(eye_side, 0);
            cleared_stale = true;
        }
    }
    if (cleared_stale) {
        display_pair = (DisplayPair){0};
        atomic_store_explicit(&published_display_layers[0], 0, memory_order_release);
        atomic_store_explicit(&published_display_layers[1], 0, memory_order_release);
    }
    // Pre-binding display_pair tracking (suppressed once bound eye layers are known so pause menus
    // cannot overwrite the world's eye layers).
    const bool bound_eyes_known = active_eyes[0].layer != 0 || active_eyes[1].layer != 0;
    if (!bound_eyes_known) {
        if (is_root) {
            display_pair.open = layer_readable && valid_config_address(config) &&
                                valid_layer_address(sibling) && sibling != layer;
            display_pair.root_layer = layer;
            display_pair.root_sibling = sibling;
            display_pair.root_config = config;
            display_pair.root_side = side;
            display_pair.root_frame_pointer = frame_pointer;
            display_pair.root_thread = pthread_self();
        } else {
            const bool linked = display_pair.open && layer_readable &&
                                layer == display_pair.root_sibling &&
                                saved[0] == display_pair.root_frame_pointer &&
                                pthread_equal(display_pair.root_thread, pthread_self()) &&
                                side != display_pair.root_side && config == display_pair.root_config;
            display_pair.open = false;
            if (linked) {
                uint64_t pair_layers[2] = {0, 0};
                pair_layers[display_pair.root_side] = display_pair.root_layer;
                pair_layers[side] = layer;
                if (pair_layers[0] != display_pair.layers[0] || pair_layers[1] != display_pair.layers[1]) {
                    display_pair.layers[0] = pair_layers[0];
                    display_pair.layers[1] = pair_layers[1];
                    atomic_store_explicit(&published_display_layers[0], pair_layers[0], memory_order_release);
                    atomic_store_explicit(&published_display_layers[1], pair_layers[1], memory_order_release);
                    if (++display_pairs_logged <= 8)
                        LOG("[pc-vr-stereo] eye layers known from the display's pair (pair %llu of at most 8 logged)\n",
                            (unsigned long long)display_pairs_logged);
                }
            }
        }
    } else {
        display_pair.open = false;
    }
    if (binding_valid) {
        has_binding = true;
        bound_controller = binding.controller;
        bound_base = binding.base;
    }
    pthread_mutex_unlock(&vr_stereo_lock);

    if (!layer_readable || !has_binding || source_camera != bound_base || eye_camera == bound_base)
        return false;

    // Labo switches layer 1 to flat 16:9 viewfinder mode (layer + 0x400 != 0) for Camera Rune and Scope/Binoculars.
    // Leave BOTW's native zoomed DefaultCamera view/FOV untouched so the viewfinder + HUD render on menu-panel.
    if (flat_view != 0) {
        pthread_mutex_lock(&vr_stereo_lock);
        active_frame.open = false;
        active_eyes[side].view_written = false;
        active_eyes[side].view_built = false;
        active_eyes[side].fov_written = false;
        publish_eye_slot_locked(side, 0);
        atomic_store_explicit(&stereo_flat_view, true, memory_order_release);
        pthread_mutex_unlock(&vr_stereo_lock);
        pc_vr_cull_view_clear();
        pc_vr_listener_clear();
        return false;
    }

    // Wait for display-frame pose pacing outside the lock on the bound root eye call.
    if (is_root && pc_vr_pace_pose_wait_on()) pc_vr_pace_pose_wait();

    // Verify controller chain still points to bound_base and read cameras + Link position outside lock.
    CameraBinding verified_binding;
    PcVrCamera base_camera;
    const bool binding_live = read_binding(bound_controller, &verified_binding) &&
                              verified_binding.base == bound_base &&
                              read_camera(bound_base, &base_camera);
    if (!binding_live) return false;

    uint64_t player_ptr = 0;
    float link_position[3] = {0, 0, 0};
    const bool has_link = is_root && g_site.player_info &&
                          guest_read_u64(g_site.player_info, &player_ptr) && player_ptr &&
                          guest_read(player_ptr + 0x88, link_position, sizeof link_position);
    float base_fovy_rad = DEFAULT_BASE_FOVY;
    if (is_root && bound_base <= GUEST_HI - (CAMERA_FOVY + sizeof base_fovy_rad)) {
        float read_fovy = 0.0f;
        if (guest_read(bound_base + CAMERA_FOVY, &read_fovy, sizeof read_fovy) &&
            isfinite(read_fovy) && read_fovy >= 0.1f && read_fovy <= 2.5f)
            base_fovy_rad = read_fovy;
    }

    // Publish cull view and sound listener after releasing vr_stereo_lock to avoid nested locks.
    bool publish_consumers = false;
    PcVrCamera publish_eyes[2];
    float publish_fov[2][4];
    bool given = false;

    pthread_mutex_lock(&vr_stereo_lock);
    if (!atomic_load_explicit(&stereo_enabled, memory_order_relaxed) ||
        !binding_valid || !same_binding(&binding, &verified_binding)) {
        pthread_mutex_unlock(&vr_stereo_lock);
        return false;
    }

    if (is_root) {
        atomic_store_explicit(&stereo_flat_view, false, memory_order_release);
        active_frame.open = false;
        XrPoseSnapshot published = {0};
        const XrPoseSnapshot *pose = latch_frame_pose_locked(&published);
        PcVrCamera built_eyes[2];
        float midpoint[3] = {0, 0, 0};
        float fov_params[2][7];
        float fov_tangents[2][4];
        const bool valid_root = valid_config_address(config) && valid_layer_address(sibling) && sibling != layer &&
                                pose != NULL &&
                                pc_vr_stereo_build_views(&base_camera, pose, world_scale, built_eyes, midpoint);
        const uint64_t next_serial = stereo_serial + 1u;
        float jitter_ndc[2] = {0.0f, 0.0f};
        if (valid_root) {
            const uint64_t packed_jitter = atomic_load_explicit(&jitter_setting, memory_order_relaxed);
            pc_vr_stereo_jitter(next_serial, (unsigned)((packed_jitter >> 32) & 0xffffu),
                                (unsigned)((packed_jitter >> 16) & 0xffffu),
                                (unsigned)(packed_jitter & 0xffffu), jitter_ndc);
        }
        bool tangents_ok = valid_root;
        for (unsigned eye = 0; eye < 2 && tangents_ok; ++eye) {
            tangents_ok = pc_vr_stereo_fov_params(pose->eyes[eye].fov_left_right_up_down, jitter_ndc,
                                                  fov_params[eye], fov_tangents[eye]);
        }

        if (tangents_ok) {
            // Authoritative eye side from BOTW's layer + 0x90 bit 0x1000 (1.9.0 0x7000eeee70).
            const unsigned root_eye_index = side;
            const uint64_t serial = stereo_serial = next_serial;
            VrStereoFrame *slot = &stereo_ring[serial & (VR_STEREO_RING - 1u)];
            atomic_store_explicit(&slot->serial, 0, memory_order_release);
            atomic_store_explicit(&slot->ready_eyes, 0, memory_order_release);

            slot->units_per_meter = world_scale;
            slot->jitter_ndc[0] = jitter_ndc[0];
            slot->jitter_ndc[1] = jitter_ndc[1];
            memcpy(slot->midpoint, midpoint, sizeof midpoint);
            memcpy(slot->link_position, link_position, sizeof link_position);
            slot->has_link = has_link;
            slot->pose = *pose;
            memcpy(slot->eyes[0].fov_tangents, fov_tangents[0], sizeof fov_tangents[0]);
            memcpy(slot->eyes[1].fov_tangents, fov_tangents[1], sizeof fov_tangents[1]);

            if (labo_guest_copy(layer + LAYER_EYE_LOOK_AT, &built_eyes[root_eye_index], sizeof(PcVrCamera), true)) {
                active_frame = (ActiveFrame){
                    .open = true,
                    .serial = serial,
                    .root_layer = layer,
                    .sibling = sibling,
                    .config = config,
                    .base = bound_base,
                    .frame_pointer = frame_pointer,
                    .root_side = side,
                    .root_eye_index = root_eye_index,
                    .base_fovy_rad = base_fovy_rad,
                    .thread = pthread_self(),
                };
                memcpy(active_frame.eyes, built_eyes, sizeof built_eyes);
                memcpy(active_frame.fov_params, fov_params, sizeof fov_params);

                active_eyes[side] = (ActiveEye){
                    .layer = layer,
                    .serial = serial,
                    .eye_index = root_eye_index,
                    .view_written = true,
                };
                memcpy(active_eyes[side].fov_params, fov_params[root_eye_index], sizeof active_eyes[side].fov_params);
                publish_eye_slot_locked(side, 0);

                double focus_sq = 0.0;
                for (unsigned i = 0; i < 3; ++i) {
                    const double delta = (double)base_camera.target[i] - base_camera.position[i];
                    focus_sq += delta * delta;
                }
                const double focus_m = sqrt(focus_sq) / world_scale;
                if (isfinite(focus_m)) atomic_store_explicit(&camera_focus_m, focus_m, memory_order_relaxed);

                memcpy(publish_eyes, built_eyes, sizeof publish_eyes);
                memcpy(publish_fov[0], pose->eyes[0].fov_left_right_up_down, sizeof publish_fov[0]);
                memcpy(publish_fov[1], pose->eyes[1].fov_left_right_up_down, sizeof publish_fov[1]);
                publish_consumers = true;
                given = true;

                if (!first_eye_logged) {
                    LOG("[pc-vr-stereo] first eye given its native view (side_bit=%u eye=%u)\n",
                        side, root_eye_index);
                    first_eye_logged = true;
                }
                if (++frames_logged <= 4)
                    LOG("[pc-vr-stereo] frame=%llu serial=%llu\n",
                        (unsigned long long)frames_logged, (unsigned long long)serial);
            } else {
                active_eyes[side] = (ActiveEye){.layer = layer};
                publish_eye_slot_locked(side, 0);
            }
        } else {
            if (!pose && ++no_pose_logged <= 4)
                LOG("[pc-vr-stereo] waiting for valid OpenXR pose (%llu)\n",
                    (unsigned long long)no_pose_logged);
            active_eyes[side] = (ActiveEye){.layer = layer};
            publish_eye_slot_locked(side, 0);
        }
    } else {
        // Sibling eye call: must pair directly with the currently open root call.
        const bool paired = active_frame.open && layer == active_frame.sibling &&
                            side != active_frame.root_side && config == active_frame.config &&
                            bound_base == active_frame.base && saved[0] == active_frame.frame_pointer &&
                            pthread_equal(active_frame.thread, pthread_self());
        active_frame.open = false;
        const unsigned sibling_eye_index = 1u - active_frame.root_eye_index;
        if (paired &&
            labo_guest_copy(layer + LAYER_EYE_LOOK_AT, &active_frame.eyes[sibling_eye_index],
                            sizeof(PcVrCamera), true)) {
            active_eyes[side] = (ActiveEye){
                .layer = layer,
                .serial = active_frame.serial,
                .eye_index = sibling_eye_index,
                .view_written = true,
            };
            memcpy(active_eyes[side].fov_params, active_frame.fov_params[sibling_eye_index],
                   sizeof active_eyes[side].fov_params);
            publish_eye_slot_locked(side, 0);
            given = true;
        } else {
            active_eyes[side] = (ActiveEye){.layer = layer};
            publish_eye_slot_locked(side, 0);
        }
    }
    pthread_mutex_unlock(&vr_stereo_lock);

    if (publish_consumers) {
        pc_vr_cull_view_publish(bound_base, publish_eyes, publish_fov);
        pc_vr_listener_publish(bound_base, &base_camera, publish_eyes);
    }
    return given;
}

static void eye_after_original(uint64_t layer) {
    float view[12];
    const bool view_read = guest_read(layer + LAYER_EYE_CAMERA + 8, view, sizeof view);
    pthread_mutex_lock(&vr_stereo_lock);
    for (unsigned side = 0; side < 2; ++side) {
        ActiveEye *eye = &active_eyes[side];
        if (eye->layer == layer && eye->view_written && eye->serial) {
            VrStereoFrame *slot = &stereo_ring[eye->serial & (VR_STEREO_RING - 1u)];
            if (view_read) {
                const float fovy = active_frame.base_fovy_rad > 0.0f ? active_frame.base_fovy_rad : DEFAULT_BASE_FOVY;
                memcpy(slot->eyes[eye->eye_index].view, view, sizeof view);
                record_midpoint_locked(eye->serial, eye->eye_index, view, slot->midpoint, fovy);
                eye->view_built = true;
                publish_eye_slot_locked(side, 0);
            }
            break;
        }
    }
    pthread_mutex_unlock(&vr_stereo_lock);
}

static void stereo_camera_builder(Cpu *cpu) {
    const uint64_t caller = cpu->x[30], object = cpu->x[0], output = cpu->x[1];
    invalidate_eye_camera(object);
    const bool given = pc_vr_stereo_enabled() && caller == EYE_CALLER &&
                       eye_before_original(object, output, cpu->x[29]);
    original_camera_builder(cpu);
    if (given) eye_after_original(object - LAYER_EYE_CAMERA);
}

// ----------------------------------------------------------------------------- Idempotent Projection Hooks

static void stereo_proj_builder(Cpu *cpu) {
    const uint64_t object = cpu->x[0];
    if (cpu->x[30] == PROJ_BUILD_CALLER && cpu->x[1] == object + 0xc &&
        atomic_load_explicit(&stereo_enabled, memory_order_relaxed) &&
        is_known_eye_layer(object - LAYER_PROJECTION)) {
        pthread_mutex_lock(&vr_stereo_lock);
        ActiveEye *eye = active_eye_of_projection_locked(object);
        if (eye && eye->view_built && eye->serial) {
            if (labo_guest_copy(object + 0xa0, eye->fov_params, sizeof eye->fov_params, true))
                eye->fov_written = true;
        }
        pthread_mutex_unlock(&vr_stereo_lock);
    }
    original_proj_builder(cpu);
}

static void stereo_proj_device(Cpu *cpu) {
    const uint64_t object = cpu->x[0];
    const bool exact = cpu->x[30] == PROJ_DEVICE_CALLER &&
                       cpu->x[1] == object + 0x4c && cpu->x[2] == object + 0xc;
    original_proj_device(cpu);
    if (!exact || !atomic_load_explicit(&stereo_enabled, memory_order_relaxed) ||
        !is_known_eye_layer(object - LAYER_PROJECTION))
        return;

    float device[16];
    if (!guest_read(object + 0x4c, device, sizeof device)) return;

    pthread_mutex_lock(&vr_stereo_lock);
    for (unsigned side = 0; side < 2; ++side) {
        ActiveEye *eye = &active_eyes[side];
        if (!eye->layer || eye->layer + LAYER_PROJECTION != object) continue;
        if (!eye->view_built || !eye->fov_written || !eye->serial) break;
        VrStereoFrame *slot = &stereo_ring[eye->serial & (VR_STEREO_RING - 1u)];
        const unsigned bit = 1u << eye->eye_index;
        const unsigned ready = atomic_load_explicit(&slot->ready_eyes, memory_order_relaxed);
        float current[16];
        if (!(ready & bit) ||
            (vr_eye_view_load_projection(&slot->eyes[eye->eye_index], current),
             memcmp(current, device, sizeof device) != 0))
            vr_eye_view_store_projection(&slot->eyes[eye->eye_index], device);
        atomic_store_explicit(&slot->ready_eyes, ready | bit, memory_order_release);
        atomic_store_explicit(&slot->serial, eye->serial, memory_order_release);
        publish_eye_slot_locked(side, vr_eye_tag_make(eye->serial, eye->eye_index));
        break;
    }
    pthread_mutex_unlock(&vr_stereo_lock);
}

// ----------------------------------------------------------------------------- Self-Healing TLS Render Scopes

static RenderScopes *current_scopes(void) {
    const uint64_t epoch = atomic_load_explicit(&render_epoch, memory_order_acquire);
    if (thread_scopes.epoch != epoch) {
        memset(&thread_scopes, 0, sizeof thread_scopes);
        thread_scopes.epoch = epoch;
    }
    return &thread_scopes;
}

static void stereo_render_begin(Cpu *cpu) {
    if (!atomic_load_explicit(&stereo_enabled, memory_order_relaxed)) {
        original_render_begin(cpu);
        return;
    }
    RenderScopes *tls = current_scopes();
    if (tls->depth == RENDER_SCOPE_CAP) {
        ++tls->overflow;
        original_render_begin(cpu);
        return;
    }

    const uint64_t layer = cpu->x[0];
    RenderScope scope = {.layer = layer, .side = -1};
    // Fast path: check atomic eye-layer pointers before touching guest memory.
    int matched_side = -1;
    bool from_bound = false;
    const uint64_t bound0 = atomic_load_explicit(&published_eye_layers[0], memory_order_acquire);
    const uint64_t bound1 = atomic_load_explicit(&published_eye_layers[1], memory_order_acquire);
    if (layer && layer == bound0) {
        matched_side = 0;
        from_bound = true;
    } else if (layer && layer == bound1) {
        matched_side = 1;
        from_bound = true;
    } else if (layer && !bound0 && !bound1) {
        const uint64_t disp0 = atomic_load_explicit(&published_display_layers[0], memory_order_acquire);
        const uint64_t disp1 = atomic_load_explicit(&published_display_layers[1], memory_order_acquire);
        if (layer == disp0) matched_side = 0;
        else if (layer == disp1) matched_side = 1;
    }

    if (matched_side >= 0 && cpu->x[30] == RENDER_BEGIN_CALLER) {
        uint64_t words[10] = {0};
        uint64_t command_buffer = 0;
        uint8_t flat_view = 0;
        if (guest_read(layer + LAYER_FLAT_VIEW, &flat_view, sizeof flat_view) && flat_view == 0 &&
            guest_read(cpu->x[1], words, sizeof words) &&
            words[3] == layer &&
            words[5] == layer + LAYER_EYE_CAMERA &&
            words[6] == layer + LAYER_PROJECTION &&
            guest_read_u64(words[9] + 0xb8, &command_buffer) &&
            command_buffer != 0) {
            scope.command_buffer = command_buffer;
            scope.side = (int8_t)matched_side;
            scope.from_bound = from_bound;
            scope.valid_eye = true;
        }
    }
    tls->scopes[tls->depth++] = scope;
    original_render_begin(cpu);
}

static void stereo_render_end(Cpu *cpu) {
    if (!atomic_load_explicit(&stereo_enabled, memory_order_relaxed)) {
        original_render_end(cpu);
        return;
    }
    RenderScopes *tls = current_scopes();
    const uint64_t epoch = tls->epoch;
    const uint64_t layer = cpu->x[0];
    original_render_end(cpu);
    if (tls->epoch != epoch) return;
    if (tls->overflow) {
        --tls->overflow;
        return;
    }
    // Self-healing pop: normal LIFO match first, otherwise unwind to the matching layer.
    for (unsigned index = tls->depth; index > 0; --index) {
        if (tls->scopes[index - 1].layer == layer) {
            tls->depth = index - 1;
            return;
        }
    }
}

// ----------------------------------------------------------------------------- Lock-Free Recording & Lookup API

VrEyeTag pc_vr_stereo_record_tag(uint64_t guest_command_buffer) {
    if (!guest_command_buffer || !atomic_load_explicit(&stereo_enabled, memory_order_relaxed))
        return 0;
    RenderScopes *tls = current_scopes();
    if (tls->overflow || !tls->depth) return 0;
    const RenderScope *scope = &tls->scopes[tls->depth - 1];
    if (!scope->valid_eye || !scope->from_bound || scope->command_buffer != guest_command_buffer)
        return 0;
    const unsigned side = (unsigned)scope->side;
    if (atomic_load_explicit(&published_eye_layers[side], memory_order_acquire) != scope->layer)
        return 0;
    const VrEyeTag tag = atomic_load_explicit(&published_eye_tags[side], memory_order_acquire);
    return atomic_load_explicit(&published_eye_layers[side], memory_order_acquire) == scope->layer ? tag : 0;
}

const VrStereoFrame *pc_vr_stereo_frame(uint64_t serial, unsigned eye) {
    if (!serial || eye >= 2u) return NULL;
    const VrStereoFrame *slot = &stereo_ring[serial & (VR_STEREO_RING - 1u)];
    if (atomic_load_explicit(&slot->serial, memory_order_acquire) != serial) return NULL;
    if (!(atomic_load_explicit(&slot->ready_eyes, memory_order_acquire) & (1u << eye))) return NULL;
    return slot;
}

static uint32_t current_scope_eye_flags(void) {
    if (!atomic_load_explicit(&stereo_enabled, memory_order_relaxed)) return 0;
    RenderScopes *tls = current_scopes();
    if (tls->overflow || !tls->depth) return 0;
    const RenderScope *scope = &tls->scopes[tls->depth - 1];
    if (!scope->valid_eye) return 0;
    if (scope->from_bound) {
        const unsigned side = (unsigned)scope->side;
        if (atomic_load_explicit(&published_eye_layers[side], memory_order_acquire) != scope->layer)
            return 0;
        const bool bound = atomic_load_explicit(&published_eye_bound[side], memory_order_acquire);
        return PC_VR_LAYER_DRAW_EYE | (bound ? 0u : PC_VR_LAYER_DRAW_UNBOUND);
    }
    if (atomic_load_explicit(&published_eye_layers[0], memory_order_acquire) ||
        atomic_load_explicit(&published_eye_layers[1], memory_order_acquire))
        return 0;
    const uint64_t disp0 = atomic_load_explicit(&published_display_layers[0], memory_order_acquire);
    const uint64_t disp1 = atomic_load_explicit(&published_display_layers[1], memory_order_acquire);
    if (scope->layer == disp0 || scope->layer == disp1)
        return PC_VR_LAYER_DRAW_EYE | PC_VR_LAYER_DRAW_UNBOUND;
    return 0;
}

uint32_t rt_layer_draw_begin(uint32_t kind) {
    const uint32_t previous = thread_layer_draw;
    if (pc_vr_enabled())
        thread_layer_draw = (kind & PC_VR_LAYER_DRAW_KIND) | current_scope_eye_flags();
    return previous;
}

uint32_t rt_lens_draw_begin(uint32_t hidden) {
    const uint32_t previous = thread_layer_draw;
    if (pc_vr_enabled())
        thread_layer_draw = previous | (hidden ? PC_VR_LAYER_DRAW_LENS_HIDDEN : PC_VR_LAYER_DRAW_LENS) |
                            current_scope_eye_flags();
    return previous;
}

uint32_t rt_rune_test_draw_begin(void) {
    const uint32_t previous = thread_layer_draw;
    if (pc_vr_enabled()) thread_layer_draw = previous | PC_VR_LAYER_DRAW_RUNE_TEST;
    return previous;
}

void rt_layer_draw_end(uint32_t previous) {
    thread_layer_draw = previous;
}

uint32_t pc_vr_layer_draw_recording(void) {
    return thread_layer_draw;
}

void pc_vr_stereo_set_jitter(uint32_t width, uint32_t height, uint32_t phases) {
    const bool usable = width && height && phases && width <= 0xffffu && height <= 0xffffu && phases <= 0xffffu;
    atomic_store_explicit(&jitter_setting,
                          usable ? ((uint64_t)phases << 32) | ((uint64_t)width << 16) | height : 0,
                          memory_order_relaxed);
}

static const MidpointPair *cached_midpoint_pairs(void) {
    static _Thread_local MidpointPair cached_pairs[2];
    static _Thread_local uint64_t cached_revision;
    const uint64_t latest = atomic_load_explicit(&midpoint_revision, memory_order_acquire);
    if (cached_revision != latest) {
        pthread_mutex_lock(&vr_stereo_lock);
        memcpy(cached_pairs, midpoint_pairs, sizeof cached_pairs);
        cached_revision = atomic_load_explicit(&midpoint_revision, memory_order_relaxed);
        pthread_mutex_unlock(&vr_stereo_lock);
    }
    return cached_pairs;
}

bool pc_vr_stereo_view_midpoint(const float view[12], float midpoint[3]) {
    if (!view || !midpoint || atomic_load_explicit(&stereo_flat_view, memory_order_acquire)) return false;
    const MidpointPair *cached_pairs = cached_midpoint_pairs();
    const MidpointPair *match = NULL;
    for (unsigned pair_index = 0; pair_index < 2; ++pair_index) {
        for (unsigned eye = 0; eye < 2; ++eye) {
            if (!cached_pairs[pair_index].built[eye] ||
                memcmp(view, cached_pairs[pair_index].view[eye], sizeof cached_pairs[pair_index].view[eye]) != 0)
                continue;
            if (match && memcmp(match->midpoint, cached_pairs[pair_index].midpoint, sizeof match->midpoint) != 0)
                return false;
            match = &cached_pairs[pair_index];
            break;
        }
    }
    if (match) memcpy(midpoint, match->midpoint, sizeof match->midpoint);
    return match != NULL;
}

bool pc_vr_stereo_latest_midpoint(float midpoint[3], float *base_fovy_rad) {
    if (atomic_load_explicit(&stereo_flat_view, memory_order_acquire)) return false;
    const MidpointPair *latest_pair = &cached_midpoint_pairs()[0];
    if (!latest_pair->serial) return false;
    if (midpoint) memcpy(midpoint, latest_pair->midpoint, sizeof latest_pair->midpoint);
    if (base_fovy_rad)
        *base_fovy_rad = latest_pair->base_fovy_rad > 0.0f ? latest_pair->base_fovy_rad : DEFAULT_BASE_FOVY;
    return true;
}

bool pc_vr_stereo_eye_projection_scale(uint64_t projection, float *fovy_scale_out) {
    if (!fovy_scale_out || !projection || projection < GUEST_LO + LAYER_PROJECTION ||
        projection > GUEST_HI - 0xa4 || !atomic_load_explicit(&stereo_enabled, memory_order_acquire) ||
        atomic_load_explicit(&stereo_flat_view, memory_order_acquire))
        return false;
    const uint64_t layer = projection - LAYER_PROJECTION;
    if (!is_known_eye_layer(layer)) return false;
    float base_fovy = DEFAULT_BASE_FOVY;
    if (!pc_vr_stereo_latest_midpoint(NULL, &base_fovy)) return false;
    float eye_fovy = 0.0f;
    if (!guest_read(projection + 0xa0, &eye_fovy, sizeof eye_fovy) || !isfinite(eye_fovy) || eye_fovy <= base_fovy)
        return false;
    const float scale = base_fovy / eye_fovy;
    if (!isfinite(scale) || scale <= 0.0f || scale >= 1.0f) return false;
    *fovy_scale_out = scale;
    return true;
}

// ----------------------------------------------------------------------------- Scale, Focus, Init & Reset

double pc_vr_camera_focus_distance(void) {
    return atomic_load_explicit(&camera_focus_m, memory_order_relaxed);
}

static void clear_boot_state_locked(void) {
    memset(&binding, 0, sizeof binding);
    binding_valid = false;
    memset(&active_frame, 0, sizeof active_frame);
    memset(active_eyes, 0, sizeof active_eyes);
    memset(&display_pair, 0, sizeof display_pair);
    memset(midpoint_pairs, 0, sizeof midpoint_pairs);
    for (unsigned side = 0; side < 2; ++side) {
        publish_eye_slot_locked(side, 0);
        atomic_store_explicit(&published_display_layers[side], 0, memory_order_release);
    }
    atomic_store_explicit(&stereo_flat_view, false, memory_order_release);
    atomic_fetch_add_explicit(&midpoint_revision, 1, memory_order_release);
    atomic_fetch_add_explicit(&render_epoch, 1, memory_order_release);
    first_binding_logged = false;
    first_eye_logged = false;
    display_pairs_logged = frames_logged = no_pose_logged = 0;
}

void pc_vr_stereo_init(void) {
    atomic_store_explicit(&stereo_enabled, false, memory_order_release);
    if (!pc_vr_enabled()) return;
    if (!pc_vr_main_compatible()) {
        LOG("[pc-vr-stereo] disabled: no PC VR sites for this game version\n");
        return;
    }
    const double units_per_meter = pc_vr_config()->settings.native_view_units_per_meter;
    pthread_mutex_lock(&vr_stereo_lock);
    if (!hooks_registered) {
        const GuestFn camera_fn = dispatch_lookup(BUILDER);
        const GuestFn proj_fn = dispatch_lookup(PROJ_BUILDER);
        const GuestFn device_fn = dispatch_lookup(PROJ_DEVICE);
        const GuestFn begin_fn = dispatch_lookup(RENDER_BEGIN);
        const GuestFn end_fn = dispatch_lookup(RENDER_END);
        if (!camera_fn || !proj_fn || !device_fn || !begin_fn || !end_fn) {
            LOG("[pc-vr-stereo] disabled: missing generated camera, projection, or render callbacks\n");
            pthread_mutex_unlock(&vr_stereo_lock);
            return;
        }
        original_camera_builder = camera_fn;
        original_proj_builder = proj_fn;
        original_proj_device = device_fn;
        original_render_begin = begin_fn;
        original_render_end = end_fn;
        hle_override(BUILDER, stereo_camera_builder, "PcVrStereoCameraBuilder");
        hle_override(PROJ_BUILDER, stereo_proj_builder, "PcVrStereoProjBuilder");
        hle_override(PROJ_DEVICE, stereo_proj_device, "PcVrStereoProjDevice");
        hle_override(RENDER_BEGIN, stereo_render_begin, "PcVrStereoRenderBegin");
        hle_override(RENDER_END, stereo_render_end, "PcVrStereoRenderEnd");
        hooks_registered = true;
    }
    clear_boot_state_locked();
    world_scale = units_per_meter;
    atomic_store_explicit(&stereo_enabled, true, memory_order_release);
    pthread_mutex_unlock(&vr_stereo_lock);

    LOG("[pc-vr-eyes] armed continuous stereo views/FOV game_units_per_meter=%.9g stereo_slots=%u scope_cap=%u\n",
        units_per_meter, VR_STEREO_RING, RENDER_SCOPE_CAP);
    pc_vr_camera_update_init();
    pc_vr_listener_init();
    pc_vr_sound_hrtf_init();
}

RT_ON_RESET(pc_vr_stereo_reset) {
    atomic_store_explicit(&stereo_enabled, false, memory_order_release);
    atomic_store_explicit(&camera_focus_m, 0.0, memory_order_relaxed);
    atomic_store_explicit(&jitter_setting, 0, memory_order_relaxed);
    pthread_mutex_lock(&vr_stereo_lock);
    clear_boot_state_locked();
    pthread_mutex_unlock(&vr_stereo_lock);
}
