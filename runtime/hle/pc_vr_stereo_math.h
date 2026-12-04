// Pure third-person stereo view, asymmetric FOV, and Halton jitter math for PC VR.
// No runtime state, locks, or guest memory access. OpenXR poses stay in meters and
// are converted into game space using the caller's explicit units_per_meter scale.
#ifndef SAVAGEWIND_PC_VR_STEREO_MATH_H
#define SAVAGEWIND_PC_VR_STEREO_MATH_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../xr/xr_runtime.h"

typedef struct {
    float position[3];
    float target[3];
    float up[3];
} PcVrCamera;

static inline double pc_vr_vec3_dot(const double first[3], const double second[3]) {
    return first[0] * second[0] + first[1] * second[1] + first[2] * second[2];
}

static inline void pc_vr_vec3_cross(const double first[3], const double second[3], double out[3]) {
    out[0] = first[1] * second[2] - first[2] * second[1];
    out[1] = first[2] * second[0] - first[0] * second[2];
    out[2] = first[0] * second[1] - first[1] * second[0];
}

static inline double pc_vr_vec3_length(const double vector[3]) {
    return hypot(hypot(vector[0], vector[1]), vector[2]);
}

static inline bool pc_vr_vec3_normalize(double vector[3], double minimum_length) {
    const double length_squared = pc_vr_vec3_dot(vector, vector);
    if (!isfinite(length_squared) || length_squared <= minimum_length * minimum_length) return false;
    const double inverse = 1.0 / sqrt(length_squared);
    for (unsigned i = 0; i < 3; ++i) vector[i] *= inverse;
    return true;
}

// Quaternion-vector product q * (v, 0) * conj(q) for a unit quaternion in xyzw order.
static inline void pc_vr_quat_rotate(const double rotation[4], const double vector[3], double out[3]) {
    const double doubled_cross[3] = {
        2.0 * (rotation[1] * vector[2] - rotation[2] * vector[1]),
        2.0 * (rotation[2] * vector[0] - rotation[0] * vector[2]),
        2.0 * (rotation[0] * vector[1] - rotation[1] * vector[0]),
    };
    out[0] = vector[0] + rotation[3] * doubled_cross[0] +
             rotation[1] * doubled_cross[2] - rotation[2] * doubled_cross[1];
    out[1] = vector[1] + rotation[3] * doubled_cross[1] +
             rotation[2] * doubled_cross[0] - rotation[0] * doubled_cross[2];
    out[2] = vector[2] + rotation[3] * doubled_cross[2] +
             rotation[0] * doubled_cross[1] - rotation[1] * doubled_cross[0];
}

// Right-handed look-at basis matching the game's matrix builder (right, up, back = -forward).
static inline bool pc_vr_camera_basis(const PcVrCamera *camera,
                                      double right[3], double up[3], double back[3]) {
    if (!camera) return false;
    double forward[3], up_hint[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (!isfinite(camera->position[i]) || !isfinite(camera->target[i]) ||
            !isfinite(camera->up[i])) return false;
        forward[i] = (double)camera->target[i] - camera->position[i];
        up_hint[i] = camera->up[i];
    }
    if (!pc_vr_vec3_normalize(forward, 1e-9) || !pc_vr_vec3_normalize(up_hint, 1e-9)) return false;
    pc_vr_vec3_cross(forward, up_hint, right);
    if (!pc_vr_vec3_normalize(right, 1e-6)) return false;
    pc_vr_vec3_cross(right, forward, up);
    for (unsigned i = 0; i < 3; ++i) back[i] = -forward[i];
    return true;
}

static inline void pc_vr_basis_to_world(const double right[3], const double up[3],
                                        const double back[3], const double local[3],
                                        double world[3]) {
    for (unsigned i = 0; i < 3; ++i)
        world[i] = right[i] * local[0] + up[i] * local[1] + back[i] * local[2];
}

// Builds both game-space eye cameras from one base third-person camera and one OpenXR pose
// snapshot (calibrated by snapshot->calibration heading & origin):
//   position_i = base_pos + units_per_meter * B * inverse(heading) * (eye_pos_i - origin)
//   forward_i  = B * inverse(heading) * eye_orient_i * (0, 0, -1)
//   up_i       = B * inverse(heading) * eye_orient_i * (0, 1, 0)
// Preserves the base camera's look radius and up-vector magnitude, as well as canted per-eye
// orientations. Writes outputs atomically only on success.
static inline bool pc_vr_stereo_build_views(const PcVrCamera *center,
                                            const XrPoseSnapshot *snapshot,
                                            double units_per_meter,
                                            PcVrCamera eyes_out[2],
                                            float midpoint_out[3]) {
    if (!center || !snapshot || !eyes_out || !isfinite(units_per_meter) ||
        !(units_per_meter > 0.0) || !snapshot->calibration.epoch)
        return false;
    double right[3], up[3], back[3];
    if (!pc_vr_camera_basis(center, right, up, back)) return false;

    double original_forward[3], original_up[3];
    for (unsigned i = 0; i < 3; ++i) {
        original_forward[i] = (double)center->target[i] - center->position[i];
        original_up[i] = center->up[i];
    }
    const double look_radius = pc_vr_vec3_length(original_forward);
    const double up_length = pc_vr_vec3_length(original_up);
    if (!isfinite(look_radius) || !isfinite(up_length) || !(look_radius > 0.0 && up_length > 0.0))
        return false;

    const double inverse_heading[4] = {
        -(double)snapshot->calibration.heading_xyzw[0],
        -(double)snapshot->calibration.heading_xyzw[1],
        -(double)snapshot->calibration.heading_xyzw[2],
        (double)snapshot->calibration.heading_xyzw[3],
    };
    const double local_forward[3] = {0.0, 0.0, -1.0};
    const double local_up[3] = {0.0, 1.0, 0.0};

    PcVrCamera built[2];
    for (unsigned eye = 0; eye < 2; ++eye) {
        const double eye_orientation[4] = {
            snapshot->eyes[eye].orientation_xyzw[0],
            snapshot->eyes[eye].orientation_xyzw[1],
            snapshot->eyes[eye].orientation_xyzw[2],
            snapshot->eyes[eye].orientation_xyzw[3],
        };
        double local_offset[3], neutral_offset[3], world_offset[3];
        for (unsigned i = 0; i < 3; ++i)
            local_offset[i] = (double)snapshot->eyes[eye].position_xyz[i] - snapshot->calibration.origin_xyz[i];
        pc_vr_quat_rotate(inverse_heading, local_offset, neutral_offset);
        pc_vr_basis_to_world(right, up, back, neutral_offset, world_offset);

        double eye_forward[3], eye_up[3], neutral_forward[3], neutral_up[3];
        double world_forward[3], world_up[3];
        pc_vr_quat_rotate(eye_orientation, local_forward, eye_forward);
        pc_vr_quat_rotate(eye_orientation, local_up, eye_up);
        pc_vr_quat_rotate(inverse_heading, eye_forward, neutral_forward);
        pc_vr_quat_rotate(inverse_heading, eye_up, neutral_up);
        pc_vr_basis_to_world(right, up, back, neutral_forward, world_forward);
        pc_vr_basis_to_world(right, up, back, neutral_up, world_up);

        for (unsigned i = 0; i < 3; ++i) {
            const double position = (double)center->position[i] + units_per_meter * world_offset[i];
            const double target = position + look_radius * world_forward[i];
            const double up_component = up_length * world_up[i];
            if (!isfinite((float)position) || !isfinite((float)target) || !isfinite((float)up_component))
                return false;
            built[eye].position[i] = (float)position;
            built[eye].target[i] = (float)target;
            built[eye].up[i] = (float)up_component;
        }
        double check_right[3], check_up[3], check_back[3];
        if (!pc_vr_camera_basis(&built[eye], check_right, check_up, check_back)) return false;
    }

    memcpy(eyes_out, built, sizeof built);
    if (midpoint_out) {
        for (unsigned i = 0; i < 3; ++i)
            midpoint_out[i] = (float)(0.5 * ((double)built[0].position[i] + built[1].position[i]));
    }
    return true;
}

// Radical inverse of `index` in `base` (Halton sequence), in [0, 1).
static inline double pc_vr_stereo_halton(uint64_t index, unsigned base) {
    double fraction = 1.0, result = 0.0;
    for (; index; index /= base) {
        fraction /= base;
        result += fraction * (double)(index % base);
    }
    return result;
}

// Sub-pixel temporal anti-aliasing offset in NDC (2 / dimension per pixel), from a 1-based
// Halton (2, 3) sequence of length `phases` over [-0.5, 0.5] pixels.
static inline bool pc_vr_stereo_jitter(uint64_t serial, unsigned phases,
                                       unsigned width, unsigned height, float out[2]) {
    if (!out || !phases || !width || !height) return false;
    const uint64_t index = serial % phases + 1;
    out[0] = (float)((pc_vr_stereo_halton(index, 2) - 0.5) * 2.0 / width);
    out[1] = (float)((pc_vr_stereo_halton(index, 3) - 0.5) * 2.0 / height);
    return true;
}

// Maps OpenXR asymmetric FOV angles (left, right, up, down in radians) and an optional
// NDC jitter offset into sead::PerspectiveProjection's 7 cached floats at +0xa0:
//   [fovy, sin(fovy/2), cos(fovy/2), tan(fovy/2), aspect, center_x, center_y]
// Rejects reversed or collapsed frusta. Writes outputs atomically only on success.
static inline bool pc_vr_stereo_fov_params(const float fov[4], const float jitter_ndc[2],
                                           float params_out[7], float tangents_out[4]) {
    if (!fov || !params_out) return false;
    const double jitter_x = jitter_ndc ? jitter_ndc[0] : 0.0;
    const double jitter_y = jitter_ndc ? jitter_ndc[1] : 0.0;
    if (!isfinite(jitter_x) || !isfinite(jitter_y)) return false;

    double tangents[4];
    for (unsigned i = 0; i < 4; ++i) {
        if (!isfinite(fov[i]) || !(fov[i] > -1.5707963267948966 && fov[i] < 1.5707963267948966))
            return false;
        tangents[i] = tan(fov[i]);
    }
    const double width = tangents[1] - tangents[0];
    const double height = tangents[2] - tangents[3];
    if (!(width > 0.0 && height > 0.0)) return false;

    const float fovy = (float)(2.0 * atan(height * 0.5));
    const double half_fovy = 0.5 * (double)fovy;
    const float result[7] = {
        fovy,
        (float)sin(half_fovy),
        (float)cos(half_fovy),
        (float)tan(half_fovy),
        (float)(width / height),
        (float)((tangents[1] + tangents[0]) / (2.0 * width) - 0.5 * jitter_x),
        (float)((tangents[2] + tangents[3]) / (2.0 * height) - 0.5 * jitter_y),
    };
    if (!(result[0] > 0.0f && result[1] > 0.0f && result[2] > 0.0f && result[3] > 0.0f &&
          result[4] > 0.0f) || !isfinite(result[5]) || !isfinite(result[6]))
        return false;

    memcpy(params_out, result, sizeof result);
    if (tangents_out) {
        for (unsigned i = 0; i < 4; ++i) tangents_out[i] = (float)tangents[i];
    }
    return true;
}

#endif
