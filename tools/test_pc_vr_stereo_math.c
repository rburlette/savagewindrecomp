// Self-contained, asset-free checks for PC VR stereo camera, FOV, and Halton jitter math
// (runtime/hle/pc_vr_stereo_math.h). No out-of-tree SDK headers, runtime, or game data required.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle/pc_vr_stereo_math.h"

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    fprintf(stderr, "stereo math check failed at line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

static bool near_value(double actual, double expected, double tolerance) {
    return isfinite(actual) && isfinite(expected) && fabs(actual - expected) <= tolerance;
}

static void quat_axis_angle(double axis_x, double axis_y, double axis_z, double radians, float out[4]) {
    const double half = 0.5 * radians;
    const double sine = sin(half);
    out[0] = (float)(axis_x * sine);
    out[1] = (float)(axis_y * sine);
    out[2] = (float)(axis_z * sine);
    out[3] = (float)cos(half);
}

// Inline reference logical perspective projection (RH -Z forward, +Y up, [-1, 1] depth) from
// sead::PerspectiveProjection's 7 cached floats at +0xa0 plus near/far.
static void reference_logical_projection(float near_plane, float far_plane, const float params[7], float out[16]) {
    const double tan_half = params[3];
    const double aspect = params[4];
    const double center_x = params[5];
    const double center_y = params[6];
    const double values[16] = {
        1.0 / (tan_half * aspect), 0.0, 2.0 * center_x, 0.0,
        0.0, 1.0 / tan_half, 2.0 * center_y, 0.0,
        0.0, 0.0, -(far_plane + near_plane) / (far_plane - near_plane),
        -2.0 * far_plane * near_plane / (far_plane - near_plane),
        0.0, 0.0, -1.0, 0.0,
    };
    for (unsigned i = 0; i < 16; ++i) out[i] = (float)values[i];
}

// Verifies that all four OpenXR frustum boundary rays project to the [-1, 1]^2 corners shifted by jitter_ndc.
static void check_frustum_corners(const float fov[4], const float jitter_ndc[2], const float params[7]) {
    float matrix[16];
    reference_logical_projection(0.1f, 5000.0f, params, matrix);
    const double tangents[4] = {tan(fov[0]), tan(fov[1]), tan(fov[2]), tan(fov[3])};
    const double offset_x = jitter_ndc ? jitter_ndc[0] : 0.0;
    const double offset_y = jitter_ndc ? jitter_ndc[1] : 0.0;
    for (unsigned distance = 1; distance <= 2; ++distance) {
        for (unsigned corner_x = 0; corner_x < 2; ++corner_x) {
            for (unsigned corner_y = 0; corner_y < 2; ++corner_y) {
                const double ray[4] = {
                    distance * tangents[corner_x],
                    distance * tangents[corner_y ? 2 : 3],
                    -(double)distance,
                    1.0,
                };
                double clip[4] = {0, 0, 0, 0};
                for (unsigned row = 0; row < 4; ++row)
                    for (unsigned col = 0; col < 4; ++col)
                        clip[row] += matrix[row * 4 + col] * ray[col];
                CHECK(clip[3] > 0.0);
                CHECK(near_value(clip[0] / clip[3], (corner_x ? 1.0 : -1.0) + offset_x, 2e-5));
                CHECK(near_value(clip[1] / clip[3], (corner_y ? 1.0 : -1.0) + offset_y, 2e-5));
            }
        }
    }
}

static void test_basis_and_quat(void) {
    const PcVrCamera camera = {.position = {10.0f, 5.0f, 20.0f}, .target = {10.0f, 5.0f, 14.0f}, .up = {0.0f, 2.0f, 0.0f}};
    double right[3], up[3], back[3];
    CHECK(pc_vr_camera_basis(&camera, right, up, back));
    CHECK(near_value(right[0], 1.0, 1e-9) && near_value(right[1], 0.0, 1e-9) && near_value(right[2], 0.0, 1e-9));
    CHECK(near_value(up[0], 0.0, 1e-9) && near_value(up[1], 1.0, 1e-9) && near_value(up[2], 0.0, 1e-9));
    CHECK(near_value(back[0], 0.0, 1e-9) && near_value(back[1], 0.0, 1e-9) && near_value(back[2], 1.0, 1e-9));

    // Degenerate camera (target == position or parallel up) must fail cleanly.
    const PcVrCamera zero_forward = {.position = {1, 2, 3}, .target = {1, 2, 3}, .up = {0, 1, 0}};
    const PcVrCamera parallel_up = {.position = {0, 0, 0}, .target = {0, 1, 0}, .up = {0, 1, 0}};
    CHECK(!pc_vr_camera_basis(&zero_forward, right, up, back));
    CHECK(!pc_vr_camera_basis(&parallel_up, right, up, back));

    // +90 deg yaw about +Y rotates -Z forward to -X.
    float yaw90_f[4];
    quat_axis_angle(0.0, 1.0, 0.0, 1.5707963267948966, yaw90_f);
    const double yaw90[4] = {yaw90_f[0], yaw90_f[1], yaw90_f[2], yaw90_f[3]};
    const double forward[3] = {0.0, 0.0, -1.0};
    double rotated[3];
    pc_vr_quat_rotate(yaw90, forward, rotated);
    CHECK(near_value(rotated[0], -1.0, 1e-6) && near_value(rotated[1], 0.0, 1e-6) && near_value(rotated[2], 0.0, 1e-6));
}

static void test_stereo_views(void) {
    // Base camera in Hyrule-scale coordinates looking toward +X, with look radius 6 and up length 2.
    const PcVrCamera center = {
        .position = {-665.0f, 174.0f, 1582.0f},
        .target = {-659.0f, 174.0f, 1582.0f},
        .up = {0.0f, 2.0f, 0.0f},
    };
    const double scale = 10.0;  // 10 game units per meter

    // Calibrated heading at +90 deg yaw, origin at (0, 1.6, 0). Head at calibrated origin facing
    // calibrated heading: eyes should straddle center.position along base right (+Z) by +/-0.32 units.
    XrPoseSnapshot snapshot = {.generation = 1, .frame_id = 1, .active = true,
                               .orientation_valid = true, .orientation_tracked = true,
                               .views_valid = true, .native_views_valid = true};
    snapshot.calibration.epoch = 1;
    quat_axis_angle(0.0, 1.0, 0.0, 1.5707963267948966, snapshot.calibration.heading_xyzw);
    snapshot.calibration.origin_xyz[0] = 0.0f;
    snapshot.calibration.origin_xyz[1] = 1.6f;
    snapshot.calibration.origin_xyz[2] = 0.0f;
    // In LOCAL with heading +90 deg yaw: forward is -X, right is -Z, so left eye is at +Z (+0.032 m), right at -Z (-0.032 m).
    snapshot.eyes[0].position_xyz[0] = 0.0f;
    snapshot.eyes[0].position_xyz[1] = 1.6f;
    snapshot.eyes[0].position_xyz[2] = 0.032f;
    snapshot.eyes[1].position_xyz[0] = 0.0f;
    snapshot.eyes[1].position_xyz[1] = 1.6f;
    snapshot.eyes[1].position_xyz[2] = -0.032f;
    // Give slight outward cant (+/-5 deg) so per-eye cant preservation is also verified.
    quat_axis_angle(0.0, 1.0, 0.0, 1.5707963267948966 + 0.08726646, snapshot.eyes[0].orientation_xyzw);
    quat_axis_angle(0.0, 1.0, 0.0, 1.5707963267948966 - 0.08726646, snapshot.eyes[1].orientation_xyzw);

    PcVrCamera eyes[2];
    float midpoint[3];
    CHECK(pc_vr_stereo_build_views(&center, &snapshot, scale, eyes, midpoint));
    // Base camera faces +X, so base right is +Z: left eye at -0.32 along +Z, right eye at +0.32 along +Z.
    CHECK(near_value(eyes[0].position[0], center.position[0], 1e-4));
    CHECK(near_value(eyes[0].position[1], center.position[1], 1e-4));
    CHECK(near_value(eyes[0].position[2], center.position[2] - 0.32, 1e-4));
    CHECK(near_value(eyes[1].position[2], center.position[2] + 0.32, 1e-4));
    CHECK(near_value(midpoint[0], center.position[0], 1e-4));
    CHECK(near_value(midpoint[1], center.position[1], 1e-4));
    CHECK(near_value(midpoint[2], center.position[2], 1e-4));
    // Check look radius (6.0), up length (2.0), and cant angle (+/-5 deg away from +X).
    for (unsigned eye = 0; eye < 2; ++eye) {
        double fwd[3], up_vec[3];
        for (unsigned i = 0; i < 3; ++i) {
            fwd[i] = (double)eyes[eye].target[i] - eyes[eye].position[i];
            up_vec[i] = eyes[eye].up[i];
        }
        CHECK(near_value(pc_vr_vec3_length(fwd), 6.0, 1e-3));
        CHECK(near_value(pc_vr_vec3_length(up_vec), 2.0, 1e-4));
        const double expected_z = (eye == 0 ? -1.0 : 1.0) * sin(0.08726646) * 6.0;
        CHECK(near_value(fwd[2], expected_z, 1e-3));
    }

    // Invalid inputs leave outputs untouched.
    PcVrCamera sentinel[2];
    memset(sentinel, 0x5a, sizeof sentinel);
    memcpy(eyes, sentinel, sizeof eyes);
    XrPoseSnapshot no_epoch = snapshot;
    no_epoch.calibration.epoch = 0;
    CHECK(!pc_vr_stereo_build_views(&center, &no_epoch, scale, eyes, midpoint));
    CHECK(!pc_vr_stereo_build_views(&center, &snapshot, 0.0, eyes, midpoint));
    CHECK(!pc_vr_stereo_build_views(&center, &snapshot, -5.0, eyes, midpoint));
    CHECK(memcmp(eyes, sentinel, sizeof eyes) == 0);
}

static void test_fov_and_jitter(void) {
    // Quest 3 Link asymmetric FOVs (radians: left, right, up, down).
    const float fovs[2][4] = {
        {-0.9425f, 0.6981f, 0.7679f, -0.9599f},
        {-0.6981f, 0.9425f, 0.7679f, -0.9599f},
    };
    for (unsigned eye = 0; eye < 2; ++eye) {
        float params[7], tangents[4];
        CHECK(pc_vr_stereo_fov_params(fovs[eye], NULL, params, tangents));
        CHECK(near_value(params[1], sin(0.5 * params[0]), 1e-6));
        CHECK(near_value(params[2], cos(0.5 * params[0]), 1e-6));
        CHECK(near_value(params[3], tan(0.5 * params[0]), 1e-6));
        for (unsigned i = 0; i < 4; ++i) CHECK(near_value(tangents[i], tan(fovs[eye][i]), 1e-6));
        check_frustum_corners(fovs[eye], NULL, params);

        // With Halton jitter applied: every phase projects corners shifted by exact jitter_ndc.
        for (uint64_t serial = 1; serial <= 18; ++serial) {
            float jitter[2];
            CHECK(pc_vr_stereo_jitter(serial, 18, 1800, 1920, jitter));
            CHECK(fabsf(jitter[0]) <= 1.0f / 1800.0f + 1e-7f);
            CHECK(fabsf(jitter[1]) <= 1.0f / 1920.0f + 1e-7f);
            CHECK(pc_vr_stereo_fov_params(fovs[eye], jitter, params, NULL));
            check_frustum_corners(fovs[eye], jitter, params);
        }
    }

    // Halton (2, 3) reference points.
    CHECK(near_value(pc_vr_stereo_halton(1, 2), 0.5, 1e-12));
    CHECK(near_value(pc_vr_stereo_halton(2, 2), 0.25, 1e-12));
    CHECK(near_value(pc_vr_stereo_halton(3, 2), 0.75, 1e-12));
    CHECK(near_value(pc_vr_stereo_halton(1, 3), 1.0 / 3.0, 1e-12));
    CHECK(near_value(pc_vr_stereo_halton(2, 3), 2.0 / 3.0, 1e-12));

    // Zero dimensions or phases rejected cleanly.
    float jitter[2] = {7.0f, 9.0f};
    CHECK(!pc_vr_stereo_jitter(1, 0, 100, 100, jitter));
    CHECK(!pc_vr_stereo_jitter(1, 8, 0, 100, jitter));
    CHECK(!pc_vr_stereo_jitter(1, 8, 100, 0, jitter));
    CHECK(jitter[0] == 7.0f && jitter[1] == 9.0f);

    // Reversed or 90-degree frusta rejected atomically.
    float params[7] = {1, 2, 3, 4, 5, 6, 7}, saved[7];
    memcpy(saved, params, sizeof saved);
    const float reversed_x[4] = {0.5f, -0.5f, 0.5f, -0.5f};
    const float collapsed_y[4] = {-0.5f, 0.5f, 0.2f, 0.2f};
    const float wide_90[4] = {-1.6f, 0.5f, 0.5f, -0.5f};
    CHECK(!pc_vr_stereo_fov_params(reversed_x, NULL, params, NULL));
    CHECK(!pc_vr_stereo_fov_params(collapsed_y, NULL, params, NULL));
    CHECK(!pc_vr_stereo_fov_params(wide_90, NULL, params, NULL));
    CHECK(memcmp(params, saved, sizeof saved) == 0);
}

int main(void) {
    test_basis_and_quat();
    test_stereo_views();
    test_fov_and_jitter();
    printf("PC VR stereo math fixture: %u checks passed\n", checks);
    return 0;
}
