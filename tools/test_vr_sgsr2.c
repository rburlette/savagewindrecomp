// PC VR SGSR 2 helper math fixture (runtime/nvn/vulkan/vr_sgsr2.h), asset-free.
// Checks compute workgroup dispatch sizing, motion-vector pixel-to-UV scale conversion for object and camera vectors,
// projection tan_half_fov_x extraction/clamping, and DRS output-history allocation invariance.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../runtime/nvn/vulkan/vr_sgsr2.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "VR SGSR2 check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void test_dispatch_groups(void) {
    CHECK(vr_sgsr2_dispatch_groups(0, 8) == 0);
    CHECK(vr_sgsr2_dispatch_groups(1616, 0) == 0);
    CHECK(vr_sgsr2_dispatch_groups(1, 8) == 1);
    CHECK(vr_sgsr2_dispatch_groups(8, 8) == 1);
    CHECK(vr_sgsr2_dispatch_groups(9, 8) == 2);
    CHECK(vr_sgsr2_dispatch_groups(1616, VR_SGSR2_LOCAL_SIZE) == 202);
    CHECK(vr_sgsr2_dispatch_groups(1788, VR_SGSR2_LOCAL_SIZE) == 224);
    CHECK(vr_sgsr2_dispatch_groups(2472, VR_SGSR2_LOCAL_SIZE) == 309);
    CHECK(vr_sgsr2_dispatch_groups(2736, VR_SGSR2_LOCAL_SIZE) == 342);
}

static void test_mv_uv_scale(void) {
    float uv_scale[2] = {0};
    // Object vectors (curr_ndc - prev_ndc): vr_dlaa passes (-0.5*w, +0.5*h) -> UV scale (-0.5, +0.5)
    CHECK(vr_sgsr2_mv_uv_scale(-0.5f * 1616.0f, 0.5f * 1788.0f, 1616, 1788, uv_scale));
    CHECK(fabsf(uv_scale[0] - (-0.5f)) < 1e-6f);
    CHECK(fabsf(uv_scale[1] - 0.5f) < 1e-6f);
    // Camera-only vectors (prev_uv - curr_uv): vr_dlaa passes (w, h) -> UV scale (+1.0, +1.0)
    CHECK(vr_sgsr2_mv_uv_scale(1100.0f, 1216.0f, 1100, 1216, uv_scale));
    CHECK(fabsf(uv_scale[0] - 1.0f) < 1e-6f);
    CHECK(fabsf(uv_scale[1] - 1.0f) < 1e-6f);
    // Degenerate / non-finite rejected
    CHECK(!vr_sgsr2_mv_uv_scale(1.0f, 1.0f, 0, 1216, uv_scale));
    CHECK(!vr_sgsr2_mv_uv_scale(1.0f, 1.0f, 1100, 0, uv_scale));
    CHECK(!vr_sgsr2_mv_uv_scale(NAN, 1.0f, 1100, 1216, uv_scale));
    CHECK(!vr_sgsr2_mv_uv_scale(1.0f, INFINITY, 1100, 1216, uv_scale));
    CHECK(!vr_sgsr2_mv_uv_scale(1.0f, 1.0f, 1100, 1216, NULL));
}

static void test_tan_half_fov(void) {
    // Quest 3 horizontal FOV tangents {-1.3764, +0.8391} -> m00 = 2 / 2.2155 = 0.90273 -> tan_half_fov_x ~= 1.10775
    const float m00 = 2.0f / (0.8391f + 1.3764f);
    CHECK(fabsf(vr_sgsr2_tan_half_fov_x(m00) - 1.10775f) < 1e-4f);
    CHECK(fabsf(vr_sgsr2_tan_half_fov_x(-m00) - 1.10775f) < 1e-4f);
    // Clamping & degenerate fallback
    CHECK(vr_sgsr2_tan_half_fov_x(0.0f) == 1.0f);
    CHECK(vr_sgsr2_tan_half_fov_x(NAN) == 1.0f);
    CHECK(vr_sgsr2_tan_half_fov_x(10.0f) == 0.25f);
    CHECK(vr_sgsr2_tan_half_fov_x(0.05f) == 4.0f);
}

static void test_drs_history_invariance(void) {
    // Same output size and format: no reallocation when render size varies under DRS.
    CHECK(!vr_sgsr2_history_needs_alloc(2472, 2736, 97, 2472, 2736, 97));
    // Output dimension or format change triggers reallocation.
    CHECK(vr_sgsr2_history_needs_alloc(0, 0, 0, 2472, 2736, 97));
    CHECK(vr_sgsr2_history_needs_alloc(2472, 2736, 97, 2496, 2688, 97));
    CHECK(vr_sgsr2_history_needs_alloc(2472, 2736, 97, 2472, 2736, 64));
}

static void test_mip_bias(void) {
    // 1.0x native -> -1.0, 1.5x Quality -> ~-1.585, >=2.0x clamped to -2.0, invalid -> 0.0
    CHECK(fabsf(vr_sgsr2_mip_bias(1.0) - (-1.0f)) < 1e-5f);
    CHECK(fabsf(vr_sgsr2_mip_bias(0.8) - (-1.0f)) < 1e-5f);
    CHECK(fabsf(vr_sgsr2_mip_bias(1.5) - (-1.5849625f)) < 1e-4f);
    CHECK(fabsf(vr_sgsr2_mip_bias(2.0) - (-2.0f)) < 1e-5f);
    CHECK(fabsf(vr_sgsr2_mip_bias(3.0) - (-2.0f)) < 1e-5f);
    CHECK(vr_sgsr2_mip_bias(0.0) == 0.0f);
    CHECK(vr_sgsr2_mip_bias(-1.0) == 0.0f);
    CHECK(vr_sgsr2_mip_bias(NAN) == 0.0f);
}

int main(void) {
    test_dispatch_groups();
    test_mv_uv_scale();
    test_tan_half_fov();
    test_drs_history_invariance();
    test_mip_bias();
    printf("VR SGSR2 fixture: %u checks passed\n", checks);
    return 0;
}
