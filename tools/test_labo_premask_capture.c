#include "../runtime/nvn/labo_premask_capture.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    uint8_t rgba[4];
    labo_mask_depth_rgb8(0, rgba);
    assert(rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255);
    labo_mask_depth_rgb8(1, rgba);
    assert(rgba[0] == 255 && rgba[1] == 255 && rgba[2] == 255);
    labo_mask_depth_rgb8(0.5f, rgba);
    assert(rgba[0] == 128 && rgba[1] == 128 && rgba[2] == 128);
    labo_mask_depth_rgb8(NAN, rgba);
    assert(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 255);
    labo_mask_depth_rgb8(-0.01f, rgba);
    assert(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 255);
    labo_mask_depth_rgb8(1.01f, rgba);
    assert(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 255);

    labo_premask_rgb8(0, rgba);
    assert(rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255);
    const uint32_t one = (15u << 6) | (15u << 17) | (15u << 27);
    labo_premask_rgb8(one, rgba);
    assert(rgba[0] == 128 && rgba[1] == 128 && rgba[2] == 128 && rgba[3] == 255);
    const uint32_t three = ((16u << 6) | 32u) |
        (((16u << 6) | 32u) << 11) | (((16u << 5) | 16u) << 22);
    labo_premask_rgb8(three, rgba);
    assert(rgba[0] == 191 && rgba[1] == 191 && rgba[2] == 191);
    labo_premask_rgb8(1u, rgba); // smallest positive subnormal cannot become exact black
    assert(rgba[0] == 1 && rgba[1] == 0 && rgba[2] == 0);
    labo_premask_rgb8(31u << 6, rgba); // positive infinity signals invalid HDR
    assert(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 255 && rgba[3] == 255);
    labo_premask_rgb8((31u << 6) | 1u, rgba); // NaN signals invalid HDR
    assert(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 255);
    puts("labo premask HDR/depth visualization: 12 checks passed");
}
