// Asset-free fixture for PC VR sun shadow cascades, stereo UBO redirect, and radial caster culling
// (runtime/hle/pc_vr_shadow_math.h, runtime/hle/pc_vr_shadow.c).
#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_pc_vr_rt_log.h"
#include "test_pc_vr_settings.h"
#include "../runtime/hle/pc_vr_shadow.c"

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    fprintf(stderr, "pc_vr_shadow check failed at line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

bool pc_vr_enabled(void) { return pc_vr_config()->enabled; }
void rt_fatal_trace(void) { abort(); }

static float mock_eye_view[12];
static float mock_midpoint[3];
static float mock_base_fovy = 0.87266463f;
static bool mock_stereo_ready;
static float mock_cull_view[12];
static float mock_cull_fovy = 1.9198622f;  // 110 deg
static float mock_cull_aspect = 1.0f;
static bool mock_cull_ready;

bool pc_vr_stereo_view_midpoint(const float view[12], float midpoint[3]) {
    if (!mock_stereo_ready || memcmp(view, mock_eye_view, sizeof mock_eye_view) != 0) return false;
    memcpy(midpoint, mock_midpoint, sizeof mock_midpoint);
    return true;
}

bool pc_vr_stereo_latest_midpoint(float midpoint[3], float *base_fovy_rad) {
    if (!mock_stereo_ready) return false;
    if (midpoint) memcpy(midpoint, mock_midpoint, sizeof mock_midpoint);
    if (base_fovy_rad) *base_fovy_rad = mock_base_fovy;
    return true;
}

bool pc_vr_cull_view_latest(float matrix_out[12], float *fovy_out, float *aspect_out) {
    if (!mock_cull_ready) return false;
    if (matrix_out) memcpy(matrix_out, mock_cull_view, sizeof mock_cull_view);
    if (fovy_out) *fovy_out = mock_cull_fovy;
    if (aspect_out) *aspect_out = mock_cull_aspect;
    return true;
}

static bool sphere_culled(const float planes[][4], unsigned count, const float center[3], float radius) {
    for (unsigned plane = 0; plane < count; ++plane) {
        const float signed_dist = planes[plane][0] * center[0] + planes[plane][1] * center[1] +
                                  planes[plane][2] * center[2] - planes[plane][3];
        if (signed_dist > radius) return true;
    }
    return false;
}

static void test_split_scaling(void) {
    float splits[4] = {0.85f, 8.50f, 25.80f, 120.0f};
    float last_written[2] = {0.0f, 0.0f};
    bool has_written = false;

    CHECK(pc_vr_shadow_scale_splits(splits, 3u, last_written, &has_written));
    CHECK(has_written);
    CHECK(fabsf(splits[0] - 0.85f) < 1e-5f);
    CHECK(fabsf(splits[1] - 8.50f * PC_VR_SHADOW_SPLIT0_SCALE) < 1e-4f);
    CHECK(fabsf(splits[2] - 25.80f * PC_VR_SHADOW_SPLIT1_SCALE) < 1e-4f);
    CHECK(fabsf(splits[3] - 120.0f) < 1e-5f);

    // Idempotent on subsequent frames when BOTW leaves splits unchanged.
    const float first_scaled = splits[1], second_scaled = splits[2];
    CHECK(!pc_vr_shadow_scale_splits(splits, 3u, last_written, &has_written));
    CHECK(splits[1] == first_scaled && splits[2] == second_scaled);

    // Re-scales when BOTW loads new area splits.
    splits[1] = 10.0f;
    splits[2] = 30.0f;
    CHECK(pc_vr_shadow_scale_splits(splits, 3u, last_written, &has_written));
    CHECK(fabsf(splits[1] - 10.0f * PC_VR_SHADOW_SPLIT0_SCALE) < 1e-4f);
    CHECK(fabsf(splits[2] - 30.0f * PC_VR_SHADOW_SPLIT1_SCALE) < 1e-4f);

    // Ignores non-3-cascade shadows.
    float two_splits[4] = {0.85f, 8.50f, 25.80f, 120.0f};
    CHECK(!pc_vr_shadow_scale_splits(two_splits, 2u, last_written, &has_written));
    CHECK(two_splits[1] == 8.50f);
}

static void test_sphere_planes_and_clip_aabb(void) {
    // Orthonormal light_view: +X = (1,0,0), +Y = (0,0,-1), +Z (toward sun) = (0,1,0).
    const float midpoint[3] = {-665.0f, 174.0f, 1582.0f};
    const float light_view[12] = {
        1.0f, 0.0f,  0.0f, -midpoint[0],
        0.0f, 0.0f, -1.0f,  midpoint[2],
        0.0f, 1.0f,  0.0f, -midpoint[1],
    };
    const float radius = 14.6f;
    float planes[5][4];
    CHECK(pc_vr_shadow_sphere_planes(light_view, midpoint, radius, planes));

    // Inside the sphere: kept.
    const float near_caster[3] = {-660.0f, 174.0f, 1585.0f};
    CHECK(!sphere_culled(planes, 5u, near_caster, 1.0f));
    // Tall sun-side caster 400 m above (+Z toward sun): NEVER culled.
    const float tall_tower[3] = {-665.0f, 574.0f, 1582.0f};
    CHECK(!sphere_culled(planes, 5u, tall_tower, 2.0f));
    // Far laterally outside radius: culled.
    const float far_side[3] = {-630.0f, 174.0f, 1582.0f};
    CHECK(sphere_culled(planes, 5u, far_side, 1.0f));
    // Far below (-Z away from sun): culled.
    const float deep_below[3] = {-665.0f, 120.0f, 1582.0f};
    CHECK(sphere_culled(planes, 5u, deep_below, 1.0f));

    // Identity affine light_proj: clip AABB centers on mid_view (0, 0, 0) with half-extent = radius.
    const float identity_proj[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    // Empty input clip AABB (min > max) is still replaced cleanly; caster Z extends toward sun (+200).
    float clip_aabb[6] = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};
    const float caster_view_aabb[6] = {-5.0f, -5.0f, -10.0f, 5.0f, 5.0f, 200.0f};
    float diameter = 0.0f;
    CHECK(pc_vr_shadow_sphere_clip_aabb(light_view, identity_proj, midpoint, radius,
                                        caster_view_aabb, clip_aabb, &diameter));
    CHECK(fabsf(clip_aabb[0] + radius) < 1e-4f && fabsf(clip_aabb[3] - radius) < 1e-4f);
    CHECK(fabsf(clip_aabb[1] + radius) < 1e-4f && fabsf(clip_aabb[4] - radius) < 1e-4f);
    CHECK(fabsf(clip_aabb[2] + radius) < 1e-4f && fabsf(clip_aabb[5] - 200.0f) < 1e-4f);
    CHECK(fabsf(diameter - 2.0f * radius) < 1e-4f);

    // Non-affine LiSPSM perspective light_proj (row 3 != [0,0,0,1]) must be rejected.
    float perspective_proj[16];
    memcpy(perspective_proj, identity_proj, sizeof perspective_proj);
    perspective_proj[13] = 1.0f;
    perspective_proj[15] = 10.0f;
    CHECK(!pc_vr_shadow_sphere_clip_aabb(light_view, perspective_proj, midpoint, radius,
                                         NULL, clip_aabb, &diameter));
}

static void test_sun_extruded_frustum_planes(void) {
    // Head at (100, 50, 200) looking along -Z (right=+X, up=+Y, back=+Z), 90 deg symmetric FOV (tan=1).
    const float midpoint[3] = {100.0f, 50.0f, 200.0f};
    const float head_view[12] = {
        1.0f, 0.0f, 0.0f, -100.0f,
        0.0f, 1.0f, 0.0f,  -50.0f,
        0.0f, 0.0f, 1.0f, -200.0f,
    };
    const float fovy = 1.5707963f;  // 90 deg -> tan_v = tan_h = 1.0
    const float aspect = 1.0f;
    const float radius = 80.0f;

    // Case 1: Sun directly in front (-Z -> light_view row2 = (0,0,-1)).
    // Near plane and all 4 side planes face away from the sun (dot <= 0): all 5 appended!
    const float lv_front[12] = {
        -1.0f, 0.0f,  0.0f,  100.0f,
         0.0f, 1.0f,  0.0f,  -50.0f,
         0.0f, 0.0f, -1.0f,  200.0f,
    };
    float planes[PC_VR_SHADOW_MAX_PLANES][4];
    CHECK(pc_vr_shadow_sphere_planes(lv_front, midpoint, radius, planes));
    unsigned count = pc_vr_shadow_append_frustum_planes(lv_front, head_view, fovy, aspect,
                                                        planes, 5u, PC_VR_SHADOW_MAX_PLANES);
    CHECK(count == 10u);
    const float in_front[3] = {100.0f, 50.0f, 170.0f};
    const float behind_head[3] = {100.0f, 50.0f, 215.0f};
    CHECK(!sphere_culled(planes, count, in_front, 1.0f));
    CHECK(sphere_culled(planes, count, behind_head, 1.0f));

    // Case 2: Sun directly behind (+Z -> light_view row2 = (0,0,+1)).
    // Near & diverging side planes all face toward the sun (dot > 0): 0 appended so behind-head
    // casters still cast shadows forward into view!
    const float lv_behind[12] = {
        1.0f, 0.0f, 0.0f, -100.0f,
        0.0f, 1.0f, 0.0f,  -50.0f,
        0.0f, 0.0f, 1.0f, -200.0f,
    };
    CHECK(pc_vr_shadow_sphere_planes(lv_behind, midpoint, radius, planes));
    count = pc_vr_shadow_append_frustum_planes(lv_behind, head_view, fovy, aspect,
                                               planes, 5u, PC_VR_SHADOW_MAX_PLANES);
    CHECK(count == 5u);
    CHECK(!sphere_culled(planes, count, behind_head, 1.0f));

    // Case 3: Sun directly overhead (+Y -> light_view row2 = (0,1,0)).
    // Near, left, right, bottom have dot <= 0 (4 kept); top has dot > 0 (omitted so overhead
    // trees/roofs still cast shadows straight down into view).
    const float lv_noon[12] = {
        1.0f, 0.0f,  0.0f, -100.0f,
        0.0f, 0.0f, -1.0f,  200.0f,
        0.0f, 1.0f,  0.0f,  -50.0f,
    };
    CHECK(pc_vr_shadow_sphere_planes(lv_noon, midpoint, radius, planes));
    count = pc_vr_shadow_append_frustum_planes(lv_noon, head_view, fovy, aspect,
                                               planes, 5u, PC_VR_SHADOW_MAX_PLANES);
    CHECK(count == 9u);
    CHECK(sphere_culled(planes, count, behind_head, 1.0f));
    const float overhead_roof[3] = {100.0f, 250.0f, 170.0f};
    CHECK(!sphere_culled(planes, count, overhead_roof, 2.0f));
    const float far_left[3] = {40.0f, 50.0f, 180.0f};
    CHECK(sphere_culled(planes, count, far_left, 1.0f));

    // Case 4: Sun to the right (+X -> light_view row2 = (1,0,0)).
    // Right plane faces the sun (omitted so tall right-side casters cast shadows leftward into view);
    // left plane faces away (kept so left-side off-screen casters are culled).
    const float lv_right[12] = {
        0.0f, 0.0f, -1.0f,  200.0f,
        0.0f, 1.0f,  0.0f,  -50.0f,
        1.0f, 0.0f,  0.0f, -100.0f,
    };
    CHECK(pc_vr_shadow_sphere_planes(lv_right, midpoint, radius, planes));
    count = pc_vr_shadow_append_frustum_planes(lv_right, head_view, fovy, aspect,
                                               planes, 5u, PC_VR_SHADOW_MAX_PLANES);
    CHECK(count == 9u);
    const float right_caster[3] = {160.0f, 50.0f, 180.0f};  // outside right frustum, casts shadow left
    CHECK(!sphere_culled(planes, count, right_caster, 1.0f));
    CHECK(sphere_culled(planes, count, far_left, 1.0f));
    CHECK(sphere_culled(planes, count, behind_head, 1.0f));

    // Degenerate FOV leaves base_count untouched.
    CHECK(pc_vr_shadow_append_frustum_planes(lv_noon, head_view, 0.0f, aspect,
                                             planes, 5u, PC_VR_SHADOW_MAX_PLANES) == 5u);
}

static void test_caster_screen_size(void) {
    const float midpoint[3] = {0.0f, 0.0f, 0.0f};
    const float sphere[4] = {0.0f, 0.0f, 50.0f, 0.5f};
    const float tv_fovy = 0.87266463f;  // 50 deg -> tan(25 deg) = 0.4663
    const float vr_native = 0.5f / (50.0f * 1.19175f);  // ~0.00839 < 0.01 threshold (culled in VR!)
    const float fixed = pc_vr_shadow_caster_size(sphere, midpoint, tv_fovy, vr_native);
    CHECK(fixed > 0.02f && fabsf(fixed - (0.5f / (50.0f * tanf(0.5f * tv_fovy)))) < 1e-5f);

    // Behind-camera FLT_MAX and forced-caster 1.0f sentinels stay untouched.
    CHECK(pc_vr_shadow_caster_size(sphere, midpoint, tv_fovy, 1.0f) == 1.0f);
    CHECK(pc_vr_shadow_caster_size(sphere, midpoint, tv_fovy, FLT_MAX) == FLT_MAX);
}

static void test_runtime_hooks(void) {
    test_pc_vr_configure((const char *const[]){"vr", "1", NULL});
    pc_vr_shadow_reset();

    static uint8_t depth_shadow[0x1300];
    static float splits[4];
    static uint8_t cascades[3 * CASCADE_STRIDE];
    static uint8_t shadow_mgr[0x900];
    memset(depth_shadow, 0, sizeof depth_shadow);
    memset(cascades, 0, sizeof cascades);
    memset(shadow_mgr, 0, sizeof shadow_mgr);

    splits[0] = 0.85f; splits[1] = 8.50f; splits[2] = 25.80f; splits[3] = 120.0f;
    const uint32_t cascade_count = 3u;
    const uint64_t splits_addr = (uint64_t)(uintptr_t)splits;
    const uint64_t cascades_addr = (uint64_t)(uintptr_t)cascades;
    memcpy(depth_shadow + DEPTH_SHADOW_CASCADE_COUNT, &cascade_count, 4);
    memcpy(depth_shadow + DEPTH_SHADOW_SPLITS_PTR, &splits_addr, 8);
    memcpy(depth_shadow + DEPTH_SHADOW_CASCADES_PTR, &cascades_addr, 8);
    depth_shadow[DEPTH_SHADOW_IS_SUN] = 1u;

    memset(mock_eye_view, 0, sizeof mock_eye_view);
    mock_eye_view[0] = 1.0f; mock_eye_view[5] = 1.0f; mock_eye_view[10] = 1.0f;
    mock_midpoint[0] = 10.0f; mock_midpoint[1] = 20.0f; mock_midpoint[2] = 30.0f;
    mock_stereo_ready = true;

    const uint64_t ds_addr = (uint64_t)(uintptr_t)depth_shadow;
    const uint64_t view_addr = (uint64_t)(uintptr_t)mock_eye_view;
    rt_pc_vr_shadow_prepare(ds_addr, view_addr);
    CHECK(fabsf(splits[1] - 8.50f * PC_VR_SHADOW_SPLIT0_SCALE) < 1e-4f);
    for (unsigned idx = 0; idx < 3u; ++idx) {
        uint32_t mode = 0;
        memcpy(&mode, cascades + idx * CASCADE_STRIDE + CASCADE_FIT_MODE, 4);
        CHECK(mode == 2u);
    }

    // Second prepare on same DepthShadow does not double-scale splits.
    const float expected_s1 = splits[1];
    rt_pc_vr_shadow_prepare(ds_addr, view_addr);
    CHECK(splits[1] == expected_s1);

    // Stereo UBO redirect: secondary layer 1 -> primary layer 0; unrelated layer 2 unchanged.
    shadow_mgr[SHADOW_MGR_STEREO_ENABLED] = 1u;
    shadow_mgr[SHADOW_MGR_PRIMARY_LAYER] = 0;
    shadow_mgr[SHADOW_MGR_SECONDARY_LAYER] = 1;
    const uint64_t mgr_addr = (uint64_t)(uintptr_t)shadow_mgr;
    CHECK(rt_pc_vr_shadow_ubo_layer(mgr_addr, 0u) == 0u);
    CHECK(rt_pc_vr_shadow_ubo_layer(mgr_addr, 1u) == 0u);
    CHECK(rt_pc_vr_shadow_ubo_layer(mgr_addr, 2u) == 2u);

    // Caster size hook applies only on stereo eye layers 0 and 1.
    const float sphere[4] = {10.0f, 20.0f, 80.0f, 0.5f};
    const uint64_t sphere_addr = (uint64_t)(uintptr_t)sphere;
    const float native_small = 0.008f;
    CHECK(rt_pc_vr_shadow_caster_size(mgr_addr, 0u, sphere_addr, native_small) > 0.02f);
    CHECK(rt_pc_vr_shadow_caster_size(mgr_addr, 1u, sphere_addr, native_small) > 0.02f);
    CHECK(rt_pc_vr_shadow_caster_size(mgr_addr, 2u, sphere_addr, native_small) == native_small);

    // Also verify stereo-primary path (+0x4b8 = 1) with a synthetic non-eye view matrix (shadow_mgr + 0x570).
    pc_vr_shadow_reset();
    splits[0] = 0.85f; splits[1] = 8.50f; splits[2] = 25.80f; splits[3] = 120.0f;
    memset(cascades, 0, sizeof cascades);
    depth_shadow[DEPTH_SHADOW_IS_STEREO_PRIMARY] = 1u;
    float synthetic_view[12] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f};
    rt_pc_vr_shadow_prepare(ds_addr, (uint64_t)(uintptr_t)synthetic_view);
    CHECK(fabsf(splits[1] - 8.50f * PC_VR_SHADOW_SPLIT0_SCALE) < 1e-4f);
    cascades[CASCADE_IS_SUN] = 1u;
    const float far_val = 14.0f;
    memcpy(cascades + CASCADE_FAR, &far_val, 4);
    const float identity_lv[12] = {1, 0, 0, -10, 0, 1, 0, -20, 0, 0, 1, -30};
    memcpy(cascades + CASCADE_LIGHT_VIEW, identity_lv, sizeof identity_lv);
    mock_cull_ready = false;
    rt_pc_vr_shadow_cascade_cull(cascades_addr);
    uint32_t plane_count = 0;
    memcpy(&plane_count, cascades + CASCADE_PLANE_COUNT, 4);
    CHECK(plane_count == 5u);

    // With head culling view published and sun overhead (+Y), 4 frustum planes append (total 9).
    const float noon_lv[12] = {1, 0, 0, -10, 0, 0, -1, 30, 0, 1, 0, -20};
    const float level_head[12] = {1, 0, 0, -10, 0, 1, 0, -20, 0, 0, 1, -30};
    memcpy(cascades + CASCADE_LIGHT_VIEW, noon_lv, sizeof noon_lv);
    memcpy(mock_cull_view, level_head, sizeof level_head);
    mock_cull_ready = true;
    rt_pc_vr_shadow_cascade_cull(cascades_addr);
    memcpy(&plane_count, cascades + CASCADE_PLANE_COUNT, 4);
    CHECK(plane_count == 9u);
    mock_cull_ready = false;

    pc_vr_shadow_reset();
}

int main(void) {
    test_split_scaling();
    test_sphere_planes_and_clip_aabb();
    test_sun_extruded_frustum_planes();
    test_caster_screen_size();
    test_runtime_hooks();
    printf("PC VR shadow fixture: %u checks passed (no game data)\n", checks);
    return 0;
}
