// Asset-free fixture for PC VR's game full-screen Hidden-Area Mask (HAM) classifier (vr_fs_ham.h).
#include <stdio.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_fs_ham.h"

static unsigned checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; if (failures < 20) fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static VrFsHamQuery make_lin_depth_query(void) {
    return (VrFsHamQuery){
        .fs_hash = VR_FS_HAM_HASH_LIN_DEPTH,
        .indexed = true,
        .mode = 4u,
        .count = 3u,
        .vs_attr_mask = 0x3u,
        .stream0_stride = 32u,
        .stream0_div = 0u,
        .attrs_stream0 = true,
        .fs_ntex = 1,
        .fs_out_mask = 0xFu,
        .fs_writes_depth = false,
        .fs_uses_discard = false,
        .ncolor = 1,
        .has_color0 = true,
        .color0_format = 0x0au,
        .color0_rs_group = VR_FS_HAM_RS_EYE,
        .color0_ok = true,
        .color0_w = 800u,
        .color0_h = 900u,
        .has_depth = true,
        .depth_format = 0x34u,
        .depth_rs_group = VR_FS_HAM_RS_EYE,
        .depth_ok = true,
        .depth_w = 800u,
        .depth_h = 900u,
        .color_state0 = 0u,
        .channel_mask = 0xffffff0fu,
        .ds_test = 0u,
        .ds_write = 0u,
        .ds_func = 4u,
        .ds_stencil = 0u,
        .vp = {0.0f, 0.0f, 800.0f, 900.0f},
        .scissor = {0, 0, 800, 900},
    };
}

static VrFsHamQuery make_down_depth_query(void) {
    return (VrFsHamQuery){
        .fs_hash = VR_FS_HAM_HASH_DOWN_DEPTH,
        .indexed = true,
        .mode = 4u,
        .count = 3u,
        .vs_attr_mask = 0x3u,
        .stream0_stride = 32u,
        .stream0_div = 0u,
        .attrs_stream0 = true,
        .fs_ntex = 1,
        .fs_out_mask = 0xFu,
        .fs_writes_depth = true,
        .fs_uses_discard = false,
        .ncolor = 1,
        .has_color0 = true,
        .color0_format = 0x0au,
        .color0_rs_group = VR_FS_HAM_RS_EYE,
        .color0_ok = true,
        .color0_w = 400u,
        .color0_h = 450u,
        .has_depth = true,
        .depth_format = 0x34u,
        .depth_rs_group = VR_FS_HAM_RS_EYE,
        .depth_ok = true,
        .depth_w = 400u,
        .depth_h = 450u,
        .color_state0 = 0u,
        .channel_mask = 0x0000000fu,
        .ds_test = 1u,
        .ds_write = 1u,
        .ds_func = 8u,
        .ds_stencil = 0u,
        .vp = {0.0f, 0.0f, 400.0f, 450.0f},
        .scissor = {0, 0, 400, 450},
    };
}

static VrFsHamQuery make_mat_depth_query(uint32_t w, uint32_t h, int ncolor) {
    return (VrFsHamQuery){
        .fs_hash = VR_FS_HAM_HASH_MAT_DEPTH,
        .indexed = true,
        .mode = 4u,
        .count = 3u,
        .vs_attr_mask = 0x3u,
        .stream0_stride = 32u,
        .stream0_div = 0u,
        .attrs_stream0 = true,
        .fs_ntex = 1,
        .fs_out_mask = 0u,
        .fs_writes_depth = true,
        .fs_uses_discard = false,
        .ncolor = ncolor,
        .has_color0 = ncolor > 0,
        .color0_format = 0x25u,
        .color0_rs_group = VR_FS_HAM_RS_EYE,
        .color0_ok = ncolor > 0,
        .color0_w = w,
        .color0_h = h,
        .has_depth = true,
        .depth_format = 0x32u,
        .depth_rs_group = VR_FS_HAM_RS_EYE,
        .depth_ok = true,
        .depth_w = w,
        .depth_h = h,
        .color_state0 = 0u,
        .channel_mask = 0u,
        .ds_test = 1u,
        .ds_write = 1u,
        .ds_func = 8u,
        .ds_stencil = 0u,
        .vp = {0.0f, 0.0f, (float)w, (float)h},
        .scissor = {0, 0, (int32_t)w, (int32_t)h},
    };
}

static void test_positive_matches(void) {
    VrFsHamAction a;

    // 1. 12830618e610fcbb: 800x900 R32F and R16F (padded 10-tri outer polygon, no per-frame clear).
    VrFsHamQuery q = make_lin_depth_query();
    CHECK(vr_fs_ham_is_candidate_hash(q.fs_hash));
    CHECK(vr_fs_ham_classify(&q, &a));
    CHECK(a.kind == VR_FS_HAM_LIN_DEPTH && !a.clear_color0 && !a.clear_depth && a.padded);

    q.color0_format = 0x05u;  // R16F variant
    CHECK(vr_fs_ham_classify(&q, &a));
    CHECK(a.kind == VR_FS_HAM_LIN_DEPTH && !a.clear_color0 && !a.clear_depth && a.padded);

    // 2. c93c917911a2356d: 400x450 R32F + D32F (padded 10-tri outer polygon, no per-frame clear).
    q = make_down_depth_query();
    CHECK(vr_fs_ham_is_candidate_hash(q.fs_hash));
    CHECK(vr_fs_ham_classify(&q, &a));
    CHECK(a.kind == VR_FS_HAM_DOWN_DEPTH && !a.clear_color0 && !a.clear_depth && a.padded);

    // 3. 2be2b4c654bc45c0: 800x900 D16 with 1 color RT (exact MWT, clear depth only),
    //    400x450 D16 with 0 color RTs (padded 10-tri, clear depth only); 400x450 with 6 color RTs is skipped.
    q = make_mat_depth_query(800u, 900u, 1);
    CHECK(vr_fs_ham_is_candidate_hash(q.fs_hash));
    CHECK(vr_fs_ham_classify(&q, &a));
    CHECK(a.kind == VR_FS_HAM_MAT_DEPTH && !a.clear_color0 && a.clear_depth && !a.padded);

    q = make_mat_depth_query(400u, 450u, 0);
    CHECK(vr_fs_ham_classify(&q, &a));
    CHECK(a.kind == VR_FS_HAM_MAT_DEPTH && !a.clear_color0 && a.clear_depth && a.padded);

    q = make_mat_depth_query(400u, 450u, 6);
    CHECK(!vr_fs_ham_classify(&q, &a));
}

static void test_rejections(void) {
    VrFsHamAction a;

    // Non-candidate hash (e.g. deferred lighting / quarter-res depth).
    CHECK(!vr_fs_ham_is_candidate_hash(UINT64_C(0x713a8d1b2e7da299)));
    CHECK(!vr_fs_ham_is_candidate_hash(UINT64_C(0xf607b5ab4c2f0720)));
    CHECK(!vr_fs_ham_classify(NULL, &a));
    CHECK(!vr_fs_ham_classify(&(VrFsHamQuery){0}, NULL));

    // Common geometry/state rejections on lin_depth.
    VrFsHamQuery base = make_lin_depth_query(), q;
    q = base; q.fs_hash = UINT64_C(0x713a8d1b2e7da299); CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.indexed = false; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.mode = 5u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.count = 48u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vs_attr_mask = 0u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.attrs_stream0 = false; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.stream0_stride = 16u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.stream0_div = 1u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.fs_ntex = 2; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.fs_uses_discard = true; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.ds_stencil = 1u; CHECK(!vr_fs_ham_classify(&q, &a));

    // lin_depth-specific rejections.
    q = base; q.fs_writes_depth = true; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.fs_out_mask = 0xFFu; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.ncolor = 2; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.color0_rs_group = 0x40u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.color0_ok = false; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.color0_format = 0x25u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.color_state0 = 1u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.channel_mask = 0x7u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.ds_test = 1u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[0] = 10.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[2] = 400.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[2] = 792.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[2] = 1600.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[3] = 891.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[3] = 1800.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[2] = 799.5f; q.vp[3] = 900.5f; CHECK(vr_fs_ham_classify(&q, &a));
    q = base; q.scissor[2] = 700; CHECK(!vr_fs_ham_classify(&q, &a));

    // down_depth-specific rejections.
    base = make_down_depth_query();
    q = base; q.fs_writes_depth = false; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.has_depth = false; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.depth_format = 0x32u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.depth_w = 800u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.ds_write = 0u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.ds_func = 4u; CHECK(!vr_fs_ham_classify(&q, &a));

    // mat_depth-specific rejections.
    base = make_mat_depth_query(800u, 900u, 1);
    q = base; q.fs_out_mask = 0xFu; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.channel_mask = 0xFu; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.depth_format = 0x34u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.depth_rs_group = 0u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.depth_ok = false; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.ds_func = 3u; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[2] = 792.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.vp[2] = 1600.0f; CHECK(!vr_fs_ham_classify(&q, &a));
    q = base; q.scissor[0] = 4; CHECK(!vr_fs_ham_classify(&q, &a));
}

int main(void) {
    test_positive_matches();
    test_rejections();
    printf("vr_fs_ham fixture: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
