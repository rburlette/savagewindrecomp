// PC VR: midpoint-centered sphere-fitted sun shadow cascades, stereo UBO redirect, and radial
// shadow caster culling.
//
// In flat-TV BOTW, sun shadow cascades fit the single camera's narrow 50-degree frustum with
// LiSPSM perspective warping (fit_mode 0) or camera-aligned up axes (fit_mode 1), and the shadow
// shaders pick cascades by planar view Z (d * cos(theta)). In wide-FOV stereo VR:
//   - Planar view Z shifts cascade seams dramatically when turning the head and places the C0->C1
//     resolution drop closest right in the center of the view.
//   - Eye 1's UBO upload reads DepthShadow[1] instead of DepthShadow[0], letting the two eyes
//     sample the shared shadow map with mismatched (even ortho vs. LiSPSM) projection matrices.
//   - Shadow caster screen-size culling (f_70010350e0) uses VR's wide cot(fovy/2) and planar -z,
//     culling casters 2.5x-3.06x too close and closest at center FOV.
//
// Paired with vr_radial_depth_shader.h (radial distance in all shadow shaders), these hooks make
// every sun cascade a fixed-up, texel-snapped, eye-midpoint-centered sphere shared by both eyes.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../hle.h"
#include "../pc_vr.h"
#include "pc_vr_cull_view.h"
#include "pc_vr_shadow.h"
#include "pc_vr_shadow_math.h"
#include "pc_vr_stereo.h"

// Pinned 1.9.0 DepthShadow / Cascade / ShadowManager offsets.
#define DEPTH_SHADOW_CASCADE_COUNT     0x240u  // uint32_t
#define DEPTH_SHADOW_SPLITS_PTR        0x320u  // float[4] *
#define DEPTH_SHADOW_CASCADES_PTR      0x380u  // Cascade[] *
#define DEPTH_SHADOW_IS_STEREO_PRIMARY 0x4b8u  // uint8_t (1 on primary shared stereo DepthShadow[0])
#define DEPTH_SHADOW_IS_SUN            0x12a4u // 0x1234 + 0x70 (uint8_t)
#define CASCADE_STRIDE             0x5d8u
#define CASCADE_FIT_MODE           0x70u   // uint32_t (2 = fixed world up + texel-snapped ortho)
#define CASCADE_DIAMETER           0x12cu  // float
#define CASCADE_FAR                0x154u  // float
#define CASCADE_LIGHT_VIEW         0x158u  // float[12] (3x4 row-major)
#define CASCADE_EYE_VIEW           0x328u  // float[12] (3x4 row-major copy of camera view)
#define CASCADE_CASTER_VIEW_AABB   0x428u  // float[6] (min/max in light-view space)
#define CASCADE_PLANE_COUNT        0x440u  // uint32_t
#define CASCADE_PLANES             0x444u  // float[N][4]
#define CASCADE_IS_SUN             0x5c4u  // uint8_t
#define SHADOW_MGR_STEREO_ENABLED  0x83cu  // uint8_t (bit 0 = stereo shadow sharing active)
#define SHADOW_MGR_PRIMARY_LAYER   0x83du  // int8_t
#define SHADOW_MGR_SECONDARY_LAYER 0x83eu  // int8_t

#define SPLIT_TRACK_SLOTS 4u

typedef struct {
    uint64_t depth_shadow;
    float written[2];
    bool has_written;
} SplitTrackSlot;

static pthread_mutex_t shadow_lock = PTHREAD_MUTEX_INITIALIZER;
static SplitTrackSlot split_slots[SPLIT_TRACK_SLOTS];
static unsigned split_slot_next;
// Active stereo sun shadow's 3 cascade addresses and the eye midpoint latched during prepare.
// Needed because BOTW passes its synthetic stereo shadow view (shadow_mgr + 0x570) into the
// cascade builder when stereo shadow sharing is active rather than a raw eye view matrix.
static uint64_t active_sun_cascades[3];
static float active_sun_midpoint[3];
static bool active_sun_valid;
static bool shadow_activation_logged;

static SplitTrackSlot *find_split_slot_locked(uint64_t depth_shadow) {
    for (unsigned index = 0; index < SPLIT_TRACK_SLOTS; ++index) {
        if (split_slots[index].depth_shadow == depth_shadow) return &split_slots[index];
    }
    SplitTrackSlot *slot = &split_slots[split_slot_next];
    split_slot_next = (split_slot_next + 1u) % SPLIT_TRACK_SLOTS;
    *slot = (SplitTrackSlot){.depth_shadow = depth_shadow};
    return slot;
}

static bool resolve_cascade_midpoint(uint64_t cascade, float midpoint_out[3]) {
    if (!pc_vr_stereo_latest_midpoint(NULL, NULL)) return false;
    pthread_mutex_lock(&shadow_lock);
    bool matched = false;
    if (active_sun_valid) {
        for (unsigned index = 0; index < 3u; ++index) {
            if (active_sun_cascades[index] == cascade) {
                memcpy(midpoint_out, active_sun_midpoint, sizeof active_sun_midpoint);
                matched = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&shadow_lock);
    if (matched) return true;
    return pc_vr_stereo_view_midpoint((const float *)(uintptr_t)(cascade + CASCADE_EYE_VIEW), midpoint_out);
}

void rt_pc_vr_shadow_prepare(uint64_t depth_shadow, uint64_t view_matrix) {
    if (!pc_vr_enabled() || !depth_shadow || !view_matrix) return;
    if (!LD8(depth_shadow + DEPTH_SHADOW_IS_SUN)) return;
    const uint32_t cascade_count = LD32(depth_shadow + DEPTH_SHADOW_CASCADE_COUNT);
    if (cascade_count != 3u) return;

    float midpoint[3];
    const bool stereo_primary = LD8(depth_shadow + DEPTH_SHADOW_IS_STEREO_PRIMARY) != 0u;
    const bool has_midpoint = stereo_primary
                                  ? pc_vr_stereo_latest_midpoint(midpoint, NULL)
                                  : pc_vr_stereo_view_midpoint((const float *)(uintptr_t)view_matrix, midpoint);
    if (!has_midpoint) {
        pthread_mutex_lock(&shadow_lock);
        active_sun_valid = false;
        pthread_mutex_unlock(&shadow_lock);
        return;
    }

    const uint64_t splits_address = LD64(depth_shadow + DEPTH_SHADOW_SPLITS_PTR);
    const uint64_t cascades_address = LD64(depth_shadow + DEPTH_SHADOW_CASCADES_PTR);
    if (!splits_address || !cascades_address) return;

    float splits[4];
    memcpy(splits, (const void *)(uintptr_t)splits_address, sizeof splits);
    bool splits_updated = false;
    bool log_now = false;
    pthread_mutex_lock(&shadow_lock);
    SplitTrackSlot *slot = find_split_slot_locked(depth_shadow);
    splits_updated = pc_vr_shadow_scale_splits(splits, cascade_count, slot->written, &slot->has_written);
    for (uint32_t cascade_index = 0; cascade_index < 3u; ++cascade_index)
        active_sun_cascades[cascade_index] = cascades_address + (uint64_t)cascade_index * CASCADE_STRIDE;
    memcpy(active_sun_midpoint, midpoint, sizeof active_sun_midpoint);
    active_sun_valid = true;
    if (!shadow_activation_logged) {
        shadow_activation_logged = true;
        log_now = true;
    }
    pthread_mutex_unlock(&shadow_lock);

    if (splits_updated) memcpy((void *)(uintptr_t)splits_address, splits, sizeof splits);

    for (uint32_t cascade_index = 0; cascade_index < cascade_count; ++cascade_index) {
        const uint64_t cascade = cascades_address + (uint64_t)cascade_index * CASCADE_STRIDE;
        ST32(cascade + CASCADE_FIT_MODE, 2u);
    }

    if (log_now) {
        LOG("[pc-vr-shadow] sphere-fitted sun cascades active (stereo_primary=%u fit_mode=2 splits=%.2f/%.2f/%.2f/%.2f m)\n",
            (unsigned)stereo_primary, splits[0], splits[1], splits[2], splits[3]);
    }
}

void rt_pc_vr_shadow_cascade_cull(uint64_t cascade) {
    if (!pc_vr_enabled() || !cascade || !LD8(cascade + CASCADE_IS_SUN)) return;
    float midpoint[3];
    if (!resolve_cascade_midpoint(cascade, midpoint)) return;

    float cascade_far = 0.0f;
    memcpy(&cascade_far, (const void *)(uintptr_t)(cascade + CASCADE_FAR), sizeof cascade_far);
    const float radius = cascade_far + PC_VR_SHADOW_SPHERE_PAD;

    float light_view[12];
    memcpy(light_view, (const void *)(uintptr_t)(cascade + CASCADE_LIGHT_VIEW), sizeof light_view);

    float planes[PC_VR_SHADOW_MAX_PLANES][4];
    if (!pc_vr_shadow_sphere_planes(light_view, midpoint, radius, planes)) return;

    unsigned plane_count = 5u;
    float head_view[12], head_fovy = 0.0f, head_aspect = 0.0f;
    if (pc_vr_cull_view_latest(head_view, &head_fovy, &head_aspect)) {
        plane_count = pc_vr_shadow_append_frustum_planes(
            light_view, head_view, head_fovy, head_aspect, planes, plane_count, PC_VR_SHADOW_MAX_PLANES);
    }

    const float diameter = 2.0f * radius;
    memcpy((void *)(uintptr_t)(cascade + CASCADE_DIAMETER), &diameter, sizeof diameter);
    ST32(cascade + CASCADE_PLANE_COUNT, plane_count);
    memcpy((void *)(uintptr_t)(cascade + CASCADE_PLANES), planes, plane_count * sizeof planes[0]);
}

void rt_pc_vr_shadow_cascade_aabb(uint64_t cascade, uint64_t aabb_address,
                                  uint64_t light_proj_address, uint32_t fit_mode) {
    if (!pc_vr_enabled() || !cascade || !aabb_address || !light_proj_address) return;
    if (!LD8(cascade + CASCADE_IS_SUN)) return;
    float midpoint[3];
    if (!resolve_cascade_midpoint(cascade, midpoint)) return;

    float cascade_far = 0.0f;
    memcpy(&cascade_far, (const void *)(uintptr_t)(cascade + CASCADE_FAR), sizeof cascade_far);
    const float radius = cascade_far + PC_VR_SHADOW_SPHERE_PAD;

    float light_view[12], light_proj[16], clip_aabb[6];
    memcpy(light_view, (const void *)(uintptr_t)(cascade + CASCADE_LIGHT_VIEW), sizeof light_view);
    memcpy(light_proj, (const void *)(uintptr_t)light_proj_address, sizeof light_proj);
    memcpy(clip_aabb, (const void *)(uintptr_t)aabb_address, sizeof clip_aabb);

    float caster_view_aabb[6];
    const float *caster_aabb_ptr = NULL;
    if (fit_mode == 2u) {
        memcpy(caster_view_aabb, (const void *)(uintptr_t)(cascade + CASCADE_CASTER_VIEW_AABB),
               sizeof caster_view_aabb);
        caster_aabb_ptr = caster_view_aabb;
    }

    float diameter = 0.0f;
    if (!pc_vr_shadow_sphere_clip_aabb(light_view, light_proj, midpoint, radius,
                                       caster_aabb_ptr, clip_aabb, &diameter))
        return;

    memcpy((void *)(uintptr_t)aabb_address, clip_aabb, sizeof clip_aabb);
    memcpy((void *)(uintptr_t)(cascade + CASCADE_DIAMETER), &diameter, sizeof diameter);
}

uint32_t rt_pc_vr_shadow_ubo_layer(uint64_t shadow_manager, uint32_t layer_index) {
    if (!pc_vr_enabled() || !shadow_manager) return layer_index;
    if (!(LD8(shadow_manager + SHADOW_MGR_STEREO_ENABLED) & 1u)) return layer_index;
    const int32_t secondary = (int8_t)LD8(shadow_manager + SHADOW_MGR_SECONDARY_LAYER);
    const int32_t primary = (int8_t)LD8(shadow_manager + SHADOW_MGR_PRIMARY_LAYER);
    if ((int32_t)layer_index == secondary && primary >= 0) return (uint32_t)primary;
    return layer_index;
}

float rt_pc_vr_shadow_caster_size(uint64_t shadow_manager, uint32_t layer_index,
                                  uint64_t sphere_address, float native_size) {
    if (!pc_vr_enabled() || !shadow_manager || !sphere_address || native_size >= 1.0f) return native_size;
    if (!(LD8(shadow_manager + SHADOW_MGR_STEREO_ENABLED) & 1u)) return native_size;
    const int32_t primary = (int8_t)LD8(shadow_manager + SHADOW_MGR_PRIMARY_LAYER);
    const int32_t secondary = (int8_t)LD8(shadow_manager + SHADOW_MGR_SECONDARY_LAYER);
    if ((int32_t)layer_index != primary && (int32_t)layer_index != secondary) return native_size;

    float midpoint[3], base_fovy_rad = 0.0f;
    if (!pc_vr_stereo_latest_midpoint(midpoint, &base_fovy_rad)) return native_size;

    float sphere[4];
    memcpy(sphere, (const void *)(uintptr_t)sphere_address, sizeof sphere);
    return pc_vr_shadow_caster_size(sphere, midpoint, base_fovy_rad, native_size);
}

RT_ON_RESET(pc_vr_shadow_reset) {
    pthread_mutex_lock(&shadow_lock);
    memset(split_slots, 0, sizeof split_slots);
    split_slot_next = 0;
    memset(active_sun_cascades, 0, sizeof active_sun_cascades);
    memset(active_sun_midpoint, 0, sizeof active_sun_midpoint);
    active_sun_valid = false;
    shadow_activation_logged = false;
    pthread_mutex_unlock(&shadow_lock);
}
