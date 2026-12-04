// Pure math for PC VR's midpoint-centered sphere-fitted sun shadow cascades and radial shadow
// caster screen-size evaluation (asset-free, unit-tested in tools/test_pc_vr_shadow.c).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Scale BOTW's two near cascade split distances when switching from planar eye-Z to Euclidean
// radial distance around the eye midpoint (8.5 m -> 14.0 m, 25.8 m -> 40.0 m; far 120 m stays
// native). Compensates for the wider full-360 sphere footprint while keeping C0 sharp and
// preventing the C0->C1 quality drop right in front of Link.
#define PC_VR_SHADOW_SPLIT0_SCALE 1.65f
#define PC_VR_SHADOW_SPLIT1_SCALE 1.55f
// Half-IPD (~0.44 m at default world scale) plus snap slack so the sphere centered at the eye
// midpoint encloses every point within `cascade_far` radial distance of either rendered eye.
#define PC_VR_SHADOW_SPHERE_PAD 0.6f
// 5 sphere-extrusion planes plus up to 5 sun-extruded head-frustum planes (BOTW Cascade holds 24).
#define PC_VR_SHADOW_MAX_PLANES 10u

static inline bool pc_vr_shadow_finite_vec(const float *values, unsigned count) {
    for (unsigned index = 0; index < count; ++index)
        if (!isfinite(values[index])) return false;
    return true;
}

// Idempotently scales a 3-cascade sun shadow's inner split distances (splits[1], splits[2]) while
// keeping splits[0] (near) and splits[3] (far) untouched. Because BOTW skips rewriting splits when
// shadow_mgr + 0x444 bit 1 is set, `last_written` prevents compounding across frames while still
// re-applying if the game loads new area/time-of-day split values.
static inline bool pc_vr_shadow_scale_splits(float splits[4], uint32_t cascade_count,
                                             float last_written[2], bool *has_written) {
    if (!splits || !last_written || !has_written || cascade_count != 3u) return false;
    if (!pc_vr_shadow_finite_vec(splits, 4u)) return false;
    if (splits[1] <= 0.0f || splits[2] <= splits[1] || splits[3] <= splits[2]) return false;
    if (*has_written && fabsf(splits[1] - last_written[0]) < 1e-4f &&
        fabsf(splits[2] - last_written[1]) < 1e-4f)
        return false;

    const float far_limit = splits[3];
    float scaled_first = splits[1] * PC_VR_SHADOW_SPLIT0_SCALE;
    if (scaled_first > far_limit * 0.5f) scaled_first = far_limit * 0.5f;
    float scaled_second = splits[2] * PC_VR_SHADOW_SPLIT1_SCALE;
    if (scaled_second > far_limit * 0.85f) scaled_second = far_limit * 0.85f;
    if (scaled_second < scaled_first + 2.0f) scaled_second = scaled_first + 2.0f;
    if (scaled_second >= far_limit) return false;

    splits[1] = scaled_first;
    splits[2] = scaled_second;
    last_written[0] = scaled_first;
    last_written[1] = scaled_second;
    *has_written = true;
    return true;
}

// Builds 5 outward unit-normal culling planes for the sphere (midpoint, radius) extruded infinitely
// toward the sun (+light_view row 2). Matches BOTW's sphere/AABB plane test (culled when
// dot(normal, center) - distance > sphere_radius): planes are (-X, +X, -Y, +Y, -Z) with
// distance = dot(normal, midpoint) + radius. Omitting +Z keeps tall sun-side shadow casters.
static inline bool pc_vr_shadow_sphere_planes(const float light_view[12], const float midpoint[3],
                                              float radius, float planes[5][4]) {
    if (!light_view || !midpoint || !planes || !isfinite(radius) || radius <= 0.0f) return false;
    if (!pc_vr_shadow_finite_vec(light_view, 12u) || !pc_vr_shadow_finite_vec(midpoint, 3u)) return false;

    static const int row_index[5] = {0, 0, 1, 1, 2};
    static const float row_sign[5] = {-1.0f, 1.0f, -1.0f, 1.0f, -1.0f};
    for (unsigned plane = 0; plane < 5u; ++plane) {
        const float *row = &light_view[row_index[plane] * 4];
        const float sign = row_sign[plane];
        const float raw_x = sign * row[0], raw_y = sign * row[1], raw_z = sign * row[2];
        const float length = sqrtf(raw_x * raw_x + raw_y * raw_y + raw_z * raw_z);
        if (!isfinite(length) || length < 1e-5f) return false;
        const float inv_length = 1.0f / length;
        const float normal_x = raw_x * inv_length;
        const float normal_y = raw_y * inv_length;
        const float normal_z = raw_z * inv_length;
        planes[plane][0] = normal_x;
        planes[plane][1] = normal_y;
        planes[plane][2] = normal_z;
        planes[plane][3] = normal_x * midpoint[0] + normal_y * midpoint[1] + normal_z * midpoint[2] + radius;
    }
    return true;
}

// Appends outward unit-normal frustum planes (near, left, right, top, bottom) of the symmetric
// head culling view that face away from the sun (dot(normal, +sun_dir) <= 0, where +sun_dir is
// light_view row 2). Matches BOTW's native shadow-volume extrusion (f_7001043b68): any caster
// strictly outside such a plane casts shadows further outside along -sun_dir and can never shadow
// the headset view, while sun-facing planes (such as near when the sun is behind the head) are
// omitted so off-screen casters still cast shadows into view.
static inline unsigned pc_vr_shadow_append_frustum_planes(const float light_view[12],
                                                          const float head_view[12],
                                                          float head_fovy_rad, float head_aspect,
                                                          float planes[][4], unsigned base_count,
                                                          unsigned capacity) {
    if (!light_view || !head_view || !planes || base_count >= capacity) return base_count;
    if (!pc_vr_shadow_finite_vec(light_view, 12u) || !pc_vr_shadow_finite_vec(head_view, 12u)) return base_count;
    if (!isfinite(head_fovy_rad) || head_fovy_rad < 0.1f || head_fovy_rad > 2.9f ||
        !isfinite(head_aspect) || head_aspect < 0.2f || head_aspect > 5.0f)
        return base_count;

    const float sun_len = sqrtf(light_view[8] * light_view[8] + light_view[9] * light_view[9] +
                                light_view[10] * light_view[10]);
    if (!isfinite(sun_len) || sun_len < 1e-5f) return base_count;
    const float sun_dir[3] = {light_view[8] / sun_len, light_view[9] / sun_len, light_view[10] / sun_len};

    const float *right = &head_view[0];
    const float *up = &head_view[4];
    const float *back = &head_view[8];
    const float apex[3] = {
        -(head_view[3] * right[0] + head_view[7] * up[0] + head_view[11] * back[0]),
        -(head_view[3] * right[1] + head_view[7] * up[1] + head_view[11] * back[1]),
        -(head_view[3] * right[2] + head_view[7] * up[2] + head_view[11] * back[2]),
    };
    if (!pc_vr_shadow_finite_vec(apex, 3u)) return base_count;

    const float tan_vertical = tanf(0.5f * head_fovy_rad);
    const float tan_horizontal = tan_vertical * head_aspect;
    if (!isfinite(tan_vertical) || tan_vertical < 1e-4f || !isfinite(tan_horizontal) || tan_horizontal < 1e-4f)
        return base_count;

    // Outward normals in view space (x right, y up, z back):
    //   near: (0, 0, 1), right: (1, 0, tan_h), left: (-1, 0, tan_h),
    //   top: (0, 1, tan_v), bottom: (0, -1, tan_v).
    const float coeffs[5][3] = {
        {0.0f, 0.0f, 1.0f},
        {1.0f, 0.0f, tan_horizontal},
        {-1.0f, 0.0f, tan_horizontal},
        {0.0f, 1.0f, tan_vertical},
        {0.0f, -1.0f, tan_vertical},
    };
    unsigned count = base_count;
    for (unsigned face = 0; face < 5u && count < capacity; ++face) {
        const float coeff_r = coeffs[face][0];
        const float coeff_u = coeffs[face][1];
        const float coeff_b = coeffs[face][2];
        const float raw_x = coeff_r * right[0] + coeff_u * up[0] + coeff_b * back[0];
        const float raw_y = coeff_r * right[1] + coeff_u * up[1] + coeff_b * back[1];
        const float raw_z = coeff_r * right[2] + coeff_u * up[2] + coeff_b * back[2];
        const float length = sqrtf(raw_x * raw_x + raw_y * raw_y + raw_z * raw_z);
        if (!isfinite(length) || length < 1e-5f) continue;
        const float inv_length = 1.0f / length;
        const float normal_x = raw_x * inv_length;
        const float normal_y = raw_y * inv_length;
        const float normal_z = raw_z * inv_length;
        const float sun_dot = normal_x * sun_dir[0] + normal_y * sun_dir[1] + normal_z * sun_dir[2];
        if (sun_dot > 0.0f) continue;
        planes[count][0] = normal_x;
        planes[count][1] = normal_y;
        planes[count][2] = normal_z;
        planes[count][3] = normal_x * apex[0] + normal_y * apex[1] + normal_z * apex[2];
        ++count;
    }
    return count;
}

static inline bool pc_vr_shadow_aabb_valid(const float aabb[6]) {
    if (!pc_vr_shadow_finite_vec(aabb, 6u)) return false;
    for (unsigned axis = 0; axis < 3u; ++axis) {
        if (aabb[axis] > aabb[axis + 3u]) return false;
        if (fabsf(aabb[axis]) > 1e6f || fabsf(aabb[axis + 3u]) > 1e6f) return false;
    }
    return true;
}

// Replaces the cascade's light-clip XY bounds with the square circumscribing the sphere
// (midpoint, radius) in affine light_proj * light_view space, and unions Z with both the existing
// frustum clip Z and (when non-NULL and valid) the surviving casters' light-view AABB so tall
// sun-side casters are never near-clipped.
static inline bool pc_vr_shadow_sphere_clip_aabb(const float light_view[12], const float light_proj[16],
                                                 const float midpoint[3], float radius,
                                                 const float *caster_view_aabb,
                                                 float clip_aabb[6], float *diameter_out) {
    if (!light_view || !light_proj || !midpoint || !clip_aabb || !isfinite(radius) || radius <= 0.0f) return false;
    if (!pc_vr_shadow_finite_vec(light_view, 12u) || !pc_vr_shadow_finite_vec(light_proj, 16u) ||
        !pc_vr_shadow_finite_vec(midpoint, 3u))
        return false;
    // Directional sun cascades use an affine light_proj (row 3 == [0, 0, 0, 1]).
    if (fabsf(light_proj[12]) > 1e-5f || fabsf(light_proj[13]) > 1e-5f ||
        fabsf(light_proj[14]) > 1e-5f || fabsf(light_proj[15] - 1.0f) > 1e-4f)
        return false;

    float mid_view[3];
    for (unsigned row = 0; row < 3u; ++row) {
        const float *view_row = &light_view[row * 4u];
        mid_view[row] = view_row[0] * midpoint[0] + view_row[1] * midpoint[1] +
                        view_row[2] * midpoint[2] + view_row[3];
    }

    float mid_clip[3], half_extent[3];
    for (unsigned row = 0; row < 3u; ++row) {
        const float *proj_row = &light_proj[row * 4u];
        mid_clip[row] = proj_row[0] * mid_view[0] + proj_row[1] * mid_view[1] +
                        proj_row[2] * mid_view[2] + proj_row[3];
        const float row_norm = sqrtf(proj_row[0] * proj_row[0] + proj_row[1] * proj_row[1] +
                                     proj_row[2] * proj_row[2]);
        half_extent[row] = row_norm * radius;
        if (!isfinite(mid_clip[row]) || !isfinite(half_extent[row]) || half_extent[row] <= 1e-6f)
            return false;
    }

    float min_z = mid_clip[2] - half_extent[2];
    float max_z = mid_clip[2] + half_extent[2];
    if (isfinite(clip_aabb[2]) && isfinite(clip_aabb[5]) && clip_aabb[2] <= clip_aabb[5] &&
        fabsf(clip_aabb[2]) <= 1e6f && fabsf(clip_aabb[5]) <= 1e6f) {
        if (clip_aabb[2] < min_z) min_z = clip_aabb[2];
        if (clip_aabb[5] > max_z) max_z = clip_aabb[5];
    }

    if (caster_view_aabb && pc_vr_shadow_aabb_valid(caster_view_aabb)) {
        const float *proj_z = &light_proj[8];
        float caster_min_z = proj_z[3];
        float caster_max_z = proj_z[3];
        for (unsigned axis = 0; axis < 3u; ++axis) {
            const float coeff = proj_z[axis];
            const float lo = caster_view_aabb[axis];
            const float hi = caster_view_aabb[axis + 3u];
            caster_min_z += coeff >= 0.0f ? coeff * lo : coeff * hi;
            caster_max_z += coeff >= 0.0f ? coeff * hi : coeff * lo;
        }
        if (isfinite(caster_min_z) && isfinite(caster_max_z) && caster_min_z <= caster_max_z) {
            if (caster_min_z < min_z) min_z = caster_min_z;
            if (caster_max_z > max_z) max_z = caster_max_z;
        }
    }

    clip_aabb[0] = mid_clip[0] - half_extent[0];
    clip_aabb[1] = mid_clip[1] - half_extent[1];
    clip_aabb[2] = min_z;
    clip_aabb[3] = mid_clip[0] + half_extent[0];
    clip_aabb[4] = mid_clip[1] + half_extent[1];
    clip_aabb[5] = max_z;
    if (diameter_out) *diameter_out = 2.0f * fmaxf(half_extent[0], half_extent[1]);
    return true;
}

// Radial flat-TV-FOV screen-size estimate for shadow caster culling (f_70010350e0).
// Native BOTW computes `cot(eye_fovy/2) * radius / (-view_z)`, which shrinks 2.5x-3.06x in VR and
// is smallest at center FOV where cos(theta) == 1. Replacing with `cot(base_fovy/2) * radius /
// distance(center, midpoint)` (while preserving native >= 1.0 sentinels for behind-camera / forced
// casters) restores yaw-invariant flat-TV caster distances across the headset FOV.
static inline float pc_vr_shadow_caster_size(const float sphere[4], const float midpoint[3],
                                             float base_fovy_rad, float native_size) {
    if (!sphere || !midpoint || !isfinite(native_size) || native_size >= 1.0f) return native_size;
    if (!pc_vr_shadow_finite_vec(sphere, 4u) || !pc_vr_shadow_finite_vec(midpoint, 3u)) return native_size;
    const float radius = sphere[3];
    if (radius <= 0.0f || !isfinite(base_fovy_rad) || base_fovy_rad < 0.1f || base_fovy_rad > 2.5f)
        return native_size;
    const float delta_x = sphere[0] - midpoint[0];
    const float delta_y = sphere[1] - midpoint[1];
    const float delta_z = sphere[2] - midpoint[2];
    const float distance = sqrtf(delta_x * delta_x + delta_y * delta_y + delta_z * delta_z);
    const float half_tan = tanf(0.5f * base_fovy_rad);
    if (!isfinite(distance) || distance <= 1e-4f || !isfinite(half_tan) || half_tan <= 1e-4f)
        return native_size;
    const float radial_size = radius / (distance * half_tan);
    if (!isfinite(radial_size)) return native_size;
    return radial_size > native_size ? radial_size : native_size;
}
