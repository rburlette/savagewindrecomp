// PC VR radial VRS tile-map math (runtime/nvn/vulkan/vr_vrs.h), asset-free.
// Checks R8_UINT rate encoding, texel-size selection, Quest 3 asymmetric optical-axis centering, left/right mirror
// symmetry, anisotropic mid-ring orientation (2x1 on horizontal edges, 1x2 on vertical edges), preset monotonicity,
// device capability fallback, and degenerate/off safety.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_vrs.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "VR VRS check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void test_encoding(void) {
    CHECK(vr_vrs_encode_rate(1, 1) == VR_VRS_RATE_1X1 && VR_VRS_RATE_1X1 == 0x00u);
    CHECK(vr_vrs_encode_rate(1, 2) == VR_VRS_RATE_1X2 && VR_VRS_RATE_1X2 == 0x01u);
    CHECK(vr_vrs_encode_rate(2, 1) == VR_VRS_RATE_2X1 && VR_VRS_RATE_2X1 == 0x04u);
    CHECK(vr_vrs_encode_rate(2, 2) == VR_VRS_RATE_2X2 && VR_VRS_RATE_2X2 == 0x05u);
    CHECK(vr_vrs_encode_rate(2, 4) == VR_VRS_RATE_2X4 && VR_VRS_RATE_2X4 == 0x06u);
    CHECK(vr_vrs_encode_rate(4, 2) == VR_VRS_RATE_4X2 && VR_VRS_RATE_4X2 == 0x09u);
    CHECK(vr_vrs_encode_rate(4, 4) == VR_VRS_RATE_4X4 && VR_VRS_RATE_4X4 == 0x0Au);
}

static void test_texel_size(void) {
    uint32_t w = 0, h = 0;
    // NVIDIA RTX 3060 (fixed 16x16)
    CHECK(vr_vrs_choose_texel_size(16, 16, 16, 16, 1, &w, &h) && w == 16 && h == 16);
    // AMD RDNA (8x8 .. 16x16 -> picks finest 8x8)
    CHECK(vr_vrs_choose_texel_size(8, 8, 16, 16, 2, &w, &h) && w == 8 && h == 8);
    // Non-square minimum expandable to square
    CHECK(vr_vrs_choose_texel_size(8, 16, 16, 16, 1, &w, &h) && w == 16 && h == 16);
    // Intel Iris Xe / unsupported (0x0)
    CHECK(!vr_vrs_choose_texel_size(0, 0, 0, 0, 0, &w, &h));
    // Impossible aspect ratio
    CHECK(!vr_vrs_choose_texel_size(8, 32, 8, 32, 2, &w, &h));
}

static void test_asymmetric_fov_and_mirror(void) {
    // Measured Quest 3 asymmetric FOV tangents {left, right, up, down}.
    const float fov_left[4] = {-1.3764f, 0.8391f, 0.9657f, -1.4281f};
    const float fov_right[4] = {-0.8391f, 1.3764f, 0.9657f, -1.4281f};
    const uint32_t target_w = 1616, target_h = 1788, texel = 16;
    const uint32_t tiles_w = (target_w + texel - 1) / texel;   // 101
    const uint32_t tiles_h = (target_h + texel - 1) / texel;   // 112
    const uint32_t full_mask = vr_vrs_rate_bit(VR_VRS_RATE_1X1) | vr_vrs_rate_bit(VR_VRS_RATE_1X2) |
                               vr_vrs_rate_bit(VR_VRS_RATE_2X1) | vr_vrs_rate_bit(VR_VRS_RATE_2X2) |
                               vr_vrs_rate_bit(VR_VRS_RATE_2X4) | vr_vrs_rate_bit(VR_VRS_RATE_4X2) |
                               vr_vrs_rate_bit(VR_VRS_RATE_4X4);

    uint8_t *map_l = calloc(tiles_w * tiles_h, 1);
    uint8_t *map_r = calloc(tiles_w * tiles_h, 1);
    CHECK(map_l && map_r);

    // Optical axis (0, 0) lands at u = 1.3764 / (1.3764 + 0.8391) = 0.6213, v = 0.9657 / (0.9657 + 1.4281) = 0.4034
    // for eye 0, and mirrored u = 0.3787, v = 0.4034 for eye 1.
    const uint32_t opt_lx = (uint32_t)(0.6213f * tiles_w);
    const uint32_t opt_rx = (uint32_t)(0.3787f * tiles_w);
    const uint32_t opt_y = (uint32_t)(0.4034f * tiles_h);

    VrVrsStats stats_low, stats_med, stats_high, stats_r;
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_LOW, full_mask, &stats_low);
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_MEDIUM, full_mask, &stats_med);
    vr_vrs_fill_map(map_r, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_right, PC_VR_VRS_MEDIUM, full_mask, &stats_r);

    // Optical-axis tile must be 1x1 on both eyes; corners must be 2x2.
    CHECK(map_l[opt_y * tiles_w + opt_lx] == VR_VRS_RATE_1X1);
    CHECK(map_r[opt_y * tiles_w + opt_rx] == VR_VRS_RATE_1X1);
    CHECK(map_l[0] == VR_VRS_RATE_2X2);
    CHECK(map_l[(tiles_h - 1) * tiles_w + (tiles_w - 1)] == VR_VRS_RATE_2X2);
    CHECK(map_r[0] == VR_VRS_RATE_2X2);

    // Left/right eye maps have nearly identical zone counts (exact mirror up to half-tile rounding on odd 101 width).
    CHECK(stats_med.tiles_total == tiles_w * tiles_h);
    CHECK(stats_med.tiles_1x1 + stats_med.tiles_2x1_1x2 + stats_med.tiles_2x2 + stats_med.tiles_coarse ==
          stats_med.tiles_total);
    CHECK(stats_med.tiles_coarse == 0);
    CHECK(abs((int)stats_med.tiles_1x1 - (int)stats_r.tiles_1x1) <= (int)tiles_h);
    CHECK(abs((int)stats_med.tiles_2x2 - (int)stats_r.tiles_2x2) <= (int)tiles_h);

    // Mid ring orientation: horizontal displacement from optical axis uses 2x1; vertical displacement uses 1x2.
    // On eye 0 medium (tan_inner=0.488, tan_mid=0.781): tan_x = -0.60, tan_y = 0 -> u = (1.3764 - 0.60)/2.2155 = 0.3504.
    const uint32_t mid_hx = (uint32_t)(0.3504f * tiles_w);
    CHECK(map_l[opt_y * tiles_w + mid_hx] == VR_VRS_RATE_2X1);
    // Vertical displacement: tan_x = 0, tan_y = -0.60 -> v = (0.9657 + 0.60)/2.3938 = 0.6541.
    const uint32_t mid_vy = (uint32_t)(0.6541f * tiles_h);
    CHECK(map_l[mid_vy * tiles_w + opt_lx] == VR_VRS_RATE_1X2);

    // Exact mirror symmetry on even tile grid with symmetric dimensions.
    const uint32_t even_w = 1600, even_h = 1600, even_tw = 100, even_th = 100;
    vr_vrs_fill_map(map_l, even_tw, even_th, even_w, even_h, texel, texel,
                    fov_left, PC_VR_VRS_MEDIUM, full_mask, NULL);
    vr_vrs_fill_map(map_r, even_tw, even_th, even_w, even_h, texel, texel,
                    fov_right, PC_VR_VRS_MEDIUM, full_mask, NULL);
    for (uint32_t y = 0; y < even_th; ++y)
        for (uint32_t x = 0; x < even_tw; ++x)
            CHECK(map_l[y * even_tw + x] == map_r[y * even_tw + (even_tw - 1u - x)]);

    // High preset uses 4x2/2x4 in outer corners and strictly fewer 1x1 tiles than medium, which has fewer than low.
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_HIGH, full_mask, &stats_high);
    CHECK(stats_low.tiles_1x1 > stats_med.tiles_1x1);
    CHECK(stats_med.tiles_1x1 > stats_high.tiles_1x1);
    CHECK(stats_high.tiles_coarse > 0);
    CHECK(map_l[0] == VR_VRS_RATE_4X2 || map_l[0] == VR_VRS_RATE_2X4);

    // Ultra preset tightens 1x1 further and uses 4x4 in extreme outer corners, falling back to 4x2/2x4 without 4x4 bit.
    VrVrsStats stats_ultra, stats_ultra_no44;
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_ULTRA, full_mask, &stats_ultra);
    CHECK(stats_high.tiles_1x1 > stats_ultra.tiles_1x1);
    CHECK(stats_ultra.tiles_coarse > stats_high.tiles_coarse);
    CHECK(map_l[0] == VR_VRS_RATE_4X4);
    const uint32_t no_4x4_mask = full_mask & ~vr_vrs_rate_bit(VR_VRS_RATE_4X4);
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_ULTRA, no_4x4_mask, &stats_ultra_no44);
    CHECK(map_l[0] == VR_VRS_RATE_4X2 || map_l[0] == VR_VRS_RATE_2X4);
    CHECK(stats_ultra_no44.tiles_coarse == stats_ultra.tiles_coarse);

    // Fallback when device lacks 4x2/2x4 (only 1x1, 1x2, 2x1, 2x2 supported): outer corners fall back to 2x2.
    const uint32_t no_4x_mask = vr_vrs_rate_bit(VR_VRS_RATE_1X1) | vr_vrs_rate_bit(VR_VRS_RATE_1X2) |
                                vr_vrs_rate_bit(VR_VRS_RATE_2X1) | vr_vrs_rate_bit(VR_VRS_RATE_2X2);
    VrVrsStats stats_no4x;
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_HIGH, no_4x_mask, &stats_no4x);
    CHECK(stats_no4x.tiles_coarse == 0 && stats_no4x.tiles_2x2 == stats_high.tiles_2x2 + stats_high.tiles_coarse);

    // Fallback when device lacks anisotropic 2x1/1x2 (only 1x1 and 2x2): mid ring stays 1x1, outer stays 2x2.
    const uint32_t only_2x2_mask = vr_vrs_rate_bit(VR_VRS_RATE_1X1) | vr_vrs_rate_bit(VR_VRS_RATE_2X2);
    VrVrsStats stats_only2x2;
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_MEDIUM, only_2x2_mask, &stats_only2x2);
    CHECK(stats_only2x2.tiles_2x1_1x2 == 0 && stats_only2x2.tiles_2x2 == stats_med.tiles_2x2);

    // OFF mode or degenerate FOV fills 1x1 everywhere.
    const float bad_fov[4] = {0.0f, 0.0f, 1.0f, -1.0f};
    VrVrsStats stats_off, stats_bad;
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    fov_left, PC_VR_VRS_OFF, full_mask, &stats_off);
    CHECK(stats_off.tiles_1x1 == stats_off.tiles_total);
    vr_vrs_fill_map(map_l, tiles_w, tiles_h, target_w, target_h, texel, texel,
                    bad_fov, PC_VR_VRS_MEDIUM, full_mask, &stats_bad);
    CHECK(stats_bad.tiles_1x1 == stats_bad.tiles_total);

    free(map_l);
    free(map_r);
}

int main(void) {
    test_encoding();
    test_texel_size();
    test_asymmetric_fov_and_mirror();
    printf("VR VRS fixture: %u checks passed\n", checks);
    return 0;
}
