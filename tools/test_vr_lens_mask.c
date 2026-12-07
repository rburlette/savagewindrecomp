// Asset-free check of the eye masks from the headset (runtime/nvn/vulkan/vr_lens_mask.c, compiled here as it is): a
// tangent becomes the game's lens-polygon vertex through the eye's FOV (edges to the square's edges, y up to v down,
// texture = position + 0.5 with v flipped); only the two lens geometries are replaced (named by the tagged draws,
// then recognised by their index buffer and count whatever the call), and only at the layout's vertex stride; a
// tagged stereo eye with a mask gets its visible area for the screen quad (each triangle counter-clockwise) and its hidden
// area for the depth mask, at its own FOV, and a new FOV builds a new mesh while the old one stays; without a stereo tag or a mask
// the screen quad covers the whole image and the depth mask nothing. A draw whose program lays the polygon out about the
// view axis (the light-shaft slices) gets the visible area, or without a mask the whole view, in that layout: the
// tangent over the view's width and height, which an off-centre projection puts at the image's own fraction.
//
// The stubs below stand for what the module calls (the stereo frame lookup and the XR owner's mask areas). No
// GPU, OpenXR runtime or game is involved.
#include "test_pc_vr_rt_log.h"
#include "../runtime/nvn/vulkan/vr_lens_mask.c"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(condition) do { checks++; if (!(condition)) { failures++; if (failures < 10) printf("FAIL line %d: %s\n", __LINE__, #condition); } } while (0)

// ------------------------------------------------------------------------------------------------- what the module calls
static VrStereoFrame stereo_frame;
static bool stereo_known;
static const XrMaskArea *areas[2][2];  // [hidden][eye]

const VrStereoFrame *pc_vr_stereo_frame(uint64_t serial, unsigned eye) {
    if (!stereo_known || eye >= 2u || serial != atomic_load(&stereo_frame.serial)) return NULL;
    return &stereo_frame;
}
const XrMaskArea *xr_runtime_mask_area(unsigned eye, bool hidden) { return eye < 2 ? areas[hidden][eye] : NULL; }
static PcVrConfig configuration;
const PcVrConfig *pc_vr_config(void) { return &configuration; }

static bool near(float value, float expected) { return fabsf(value - expected) < 1e-5f; }
static const uint32_t stride = sizeof(VrLensVertex);
static const uint64_t LENS = 0x72d3abdb88, DEPTH = 0x72d3abdc48;  // (the game's two index buffers)

// ------------------------------------------------------------------------------------------------------------- checks
static void test_vertex(void) {
    const float fov[4] = {-1.0f, 0.5f, 0.75f, -1.25f};  // left, right, up, down
    VrLensVertex corner = vr_lens_vertex(-1.0f, 0.75f, fov);  // the top left corner
    CHECK(near(corner.position[0], -0.5f) && near(corner.position[1], 0.5f));
    CHECK(near(corner.texture[0], 0) && near(corner.texture[1], 0));
    corner = vr_lens_vertex(0.5f, -1.25f, fov);  // the bottom right corner
    CHECK(near(corner.position[0], 0.5f) && near(corner.position[1], -0.5f));
    CHECK(near(corner.texture[0], 1) && near(corner.texture[1], 1));
    const VrLensVertex straight_ahead = vr_lens_vertex(0, 0, fov);  // nearer the right and top edges
    CHECK(near(straight_ahead.texture[0], 1.0f / 1.5f) && near(straight_ahead.texture[1], 0.75f / 2.0f));
    CHECK(near(straight_ahead.position[0], straight_ahead.texture[0] - 0.5f));
    CHECK(near(straight_ahead.position[1], 0.5f - straight_ahead.texture[1]));
    CHECK(straight_ahead.constants[0] == 0 && straight_ahead.constants[1] == 0 && straight_ahead.constants[2] == 0 &&
          straight_ahead.constants[3] == 1);
    CHECK(sizeof(VrLensVertex) == 32);  // (the game's vertex stride)
    // About the view axis: the axis is the origin, the texture coordinates stay the image's, and the eye's projection
    // (scale 2 / width, centre term (right + left) / width) puts the corner at the image's corner.
    const VrLensVertex axis = vr_lens_vertex_about_axis(0, 0, fov);
    CHECK(near(axis.position[0], 0) && near(axis.position[1], 0));
    CHECK(near(axis.texture[0], straight_ahead.texture[0]) && near(axis.texture[1], straight_ahead.texture[1]));
    const VrLensVertex axis_corner = vr_lens_vertex_about_axis(-1.0f, 0.75f, fov);  // the top left corner
    CHECK(near(axis_corner.position[0], -1.0f / 1.5f) && near(axis_corner.position[1], 0.75f / 2.0f));
    CHECK(near(axis_corner.texture[0], 0) && near(axis_corner.texture[1], 0));
    const float centre_x = (fov[1] + fov[0]) / (fov[1] - fov[0]), centre_y = (fov[2] + fov[3]) / (fov[2] - fov[3]);
    CHECK(near(2 * axis_corner.position[0] - centre_x, -1) && near(2 * axis_corner.position[1] - centre_y, 1));
}

static void test_draw(void) {
    VrLensDraw draw;
    const uint64_t rectangle = (uint64_t)(uintptr_t)lens_rectangle_vertices;
    const VrEyeTag eye1_tag7 = vr_eye_tag_make(7, 1);
    const VrEyeTag eye1_tag8 = vr_eye_tag_make(8, 1);
    const VrEyeTag eye0_tag9 = vr_eye_tag_make(9, 0);
    // Not a lens draw, or another vertex stride: left alone.
    CHECK(!vr_lens_draw(PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_EYE, 0x5000, 3, eye1_tag7, stride, false, &draw));
    CHECK(!vr_lens_draw(PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_EYE, LENS, 48, eye1_tag7, 16, false, &draw));
    // Without a stereo frame: the whole image for the screen quad, nothing for the depth mask.
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_EYE, LENS, 48, eye1_tag7, stride, false, &draw));
    CHECK(draw.index_count == 6 && draw.vertex_address == rectangle);
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye1_tag7, stride, false, &draw));
    CHECK(draw.index_count == 3 && draw.indices[0] == 0 && draw.indices[1] == 0 && draw.indices[2] == 0);
    // Eye 1 with both areas: the visible one for the screen quad, the hidden one for the depth mask.
    static const float visible_tangents[] = {0, 0, -1, 1, 1, 1, 1, -1};
    static const uint32_t visible_indices[] = {0, 1, 2, 0, 2, 3};
    static const XrMaskArea visible = {4, 6, visible_tangents, visible_indices};
    static const float hidden_tangents[] = {-2, 2, -1, 2, -2, 1};
    static const uint32_t hidden_indices[] = {0, 1, 2};
    static const XrMaskArea hidden = {3, 3, hidden_tangents, hidden_indices};
    areas[0][1] = &visible;
    areas[1][1] = &hidden;
    stereo_frame = (VrStereoFrame){0};
    atomic_store(&stereo_frame.serial, 7);
    atomic_store(&stereo_frame.ready_eyes, 3);
    const float angles[4] = {-0.9f, 0.7f, 0.8f, -0.95f};
    const float fov[4] = {tanf(angles[0]), tanf(angles[1]), tanf(angles[2]), tanf(angles[3])};
    memcpy(stereo_frame.eyes[1].fov_tangents, fov, sizeof fov);
    stereo_known = true;
    // The screen quad: the eye's visible area at its FOV, each triangle turned counter-clockwise (y up) as Labo's
    // polygon is (the fixture's two are clockwise).
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_EYE, LENS, 48, eye1_tag7, stride, false, &draw));
    CHECK(draw.index_count == 6 && draw.vertex_address != rectangle && draw.vertex_size == 4 * sizeof(VrLensVertex));
    CHECK(draw.indices[0] == 0 && draw.indices[1] == 2 && draw.indices[2] == 1);
    CHECK(draw.indices[3] == 0 && draw.indices[4] == 3 && draw.indices[5] == 2);
    const VrLensVertex visible_expected = vr_lens_vertex(-1, 1, fov);
    const VrLensVertex *visible_vertices = (const VrLensVertex *)(uintptr_t)draw.vertex_address;
    CHECK(near(visible_vertices[1].position[0], visible_expected.position[0]) &&
          near(visible_vertices[1].texture[1], visible_expected.texture[1]));
    // The depth mask: the eye's hidden area at its FOV.
    VrLensDraw depth;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye1_tag7, stride, false, &depth));
    CHECK(depth.index_count == 3 && depth.vertex_size == 3 * sizeof(VrLensVertex) && depth.vertex_address != rectangle);
    const VrLensVertex hidden_expected = vr_lens_vertex(-2, 2, fov);
    const VrLensVertex *hidden_vertices = (const VrLensVertex *)(uintptr_t)depth.vertex_address;
    CHECK(near(hidden_vertices[0].position[0], hidden_expected.position[0]));
    CHECK(near(hidden_vertices[0].position[1], hidden_expected.position[1]));
    // A program that lays the polygon out about the view axis: the same visible area in that layout, another mesh; the
    // depth mask is never drawn that way.
    VrLensDraw about_axis;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_EYE, LENS, 48, eye1_tag7, stride, true, &about_axis));
    CHECK(about_axis.index_count == 6 && about_axis.vertex_address != draw.vertex_address &&
          about_axis.vertex_address != rectangle && about_axis.vertex_size == draw.vertex_size);
    const VrLensVertex axis_expected = vr_lens_vertex_about_axis(-1, 1, fov);
    const VrLensVertex *axis_vertices = (const VrLensVertex *)(uintptr_t)about_axis.vertex_address;
    CHECK(near(axis_vertices[0].position[0], 0) && near(axis_vertices[0].position[1], 0));  // (the axis itself)
    CHECK(near(axis_vertices[1].position[0], axis_expected.position[0]) &&
          near(axis_vertices[1].position[1], axis_expected.position[1]));
    CHECK(near(axis_vertices[1].texture[0], visible_expected.texture[0]) &&
          near(axis_vertices[1].texture[1], visible_expected.texture[1]));
    CHECK(near(visible_vertices[1].position[0], visible_expected.position[0]));  // (the image's layout is untouched)
    VrLensDraw depth_about_axis;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN, DEPTH, 48, eye1_tag7, stride, true, &depth_about_axis) &&
          depth_about_axis.vertex_address == depth.vertex_address);
    // Untagged draws of the same geometries (another call drawing the lens polygon or the depth mask): treated the
    // same; another buffer, or the same buffer with another count, is not one of them.
    VrLensDraw untagged;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_EYE, LENS, 48, eye1_tag7, stride, false, &untagged) &&
          untagged.vertex_address == draw.vertex_address);
    CHECK(vr_lens_draw(0, DEPTH, 48, eye1_tag7, stride, false, &untagged) && untagged.vertex_address == depth.vertex_address);
    CHECK(!vr_lens_draw(0, LENS + 0x100, 48, eye1_tag7, stride, false, &untagged));
    CHECK(!vr_lens_draw(0, LENS, 3, eye1_tag7, stride, false, &untagged));
    // Light-shaft slices laid out about the view axis when Labo cleared its mask flag (falling back to the 3-index
    // full-screen triangle): replaced with the eye's visible area for a tagged stereo eye without caching the
    // fallback triangle as the lens polygon, and left alone without a stereo frame or with the wrong vertex stride.
    VrLensDraw about_axis_fallback;
    CHECK(vr_lens_draw(0, LENS + 0x200, 3, eye1_tag7, stride, true, &about_axis_fallback) &&
          about_axis_fallback.vertex_address == about_axis.vertex_address && about_axis_fallback.index_count == 6);
    CHECK(!vr_lens_is_polygon(0, LENS + 0x200, 3));
    CHECK(!vr_lens_draw(0, LENS + 0x200, 3, 0, stride, true, &about_axis_fallback));
    CHECK(!vr_lens_draw(0, LENS + 0x200, 3, eye1_tag7, 16, true, &about_axis_fallback));
    // The same eye and FOV again: reuses the cached mesh slot. Another FOV (a new serial): builds a new mesh while keeping the old.
    VrLensDraw again;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN, DEPTH, 48, eye1_tag7, stride, false, &again) &&
          again.vertex_address == depth.vertex_address && again.version == depth.version);
    atomic_store(&stereo_frame.serial, 8);
    stereo_frame.eyes[1].fov_tangents[0] = tanf(-1.0f);
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN, DEPTH, 48, eye1_tag8, stride, false, &again) &&
          again.vertex_address != depth.vertex_address && again.version != depth.version);
    CHECK(near(hidden_vertices[0].position[0], hidden_expected.position[0]));
    // Eye 0 has no mask: the fallbacks.
    atomic_store(&stereo_frame.serial, 9);
    memcpy(stereo_frame.eyes[0].fov_tangents, fov, sizeof fov);
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS, LENS, 48, eye0_tag9, stride, false, &draw) && draw.vertex_address == rectangle);
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN, DEPTH, 48, eye0_tag9, stride, false, &draw) && draw.index_count == 3 &&
          draw.indices[2] == 0);
    // Eye 0 without a headset mask, about-axis fallback triangle: replaced with the full-FOV axis rectangle,
    // and repeated draws with the same FOV keep the same version so vr_lens_gpu_cache hits.
    CHECK(vr_lens_draw(0, LENS + 0x200, 3, eye0_tag9, stride, true, &about_axis_fallback) &&
          about_axis_fallback.index_count == 6 && about_axis_fallback.vertex_address != rectangle);
    CHECK(vr_lens_draw(0, LENS + 0x200, 3, eye0_tag9, stride, true, &again) &&
          again.vertex_address == about_axis_fallback.vertex_address &&
          again.version == about_axis_fallback.version);
    const VrLensVertex axis_rect_tl = vr_lens_vertex_about_axis(fov[0], fov[2], fov);
    const VrLensVertex *axis_rect_vertices = (const VrLensVertex *)(uintptr_t)about_axis_fallback.vertex_address;
    CHECK(near(axis_rect_vertices[0].position[0], axis_rect_tl.position[0]) &&
          near(axis_rect_vertices[0].position[1], axis_rect_tl.position[1]));
    // Recognising lens-polygon draws for fullscreen/reactive-mask classification, and resetting cached guest addresses.
    CHECK(vr_lens_is_polygon(PC_VR_LAYER_DRAW_LENS, 0x1000, 48));
    CHECK(vr_lens_is_polygon(PC_VR_LAYER_DRAW_LENS_HIDDEN, 0x2000, 48));
    CHECK(vr_lens_is_polygon(0, LENS, 48));
    CHECK(vr_lens_is_polygon(0, DEPTH, 48));
    CHECK(!vr_lens_is_polygon(0, LENS, 6));
    CHECK(!vr_lens_is_polygon(0, 0, 48));
    vr_lens_mask_reset();
    CHECK(!vr_lens_is_polygon(0, LENS, 48));
    CHECK(!vr_lens_is_polygon(0, DEPTH, 48));
    CHECK(vr_lens_is_polygon(PC_VR_LAYER_DRAW_LENS, LENS, 48));
    // A zero-count mask falls back cleanly without calling realloc(..., 0).
    static const XrMaskArea empty_mask = {0, 0, NULL, NULL};
    areas[0][0] = &empty_mask;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS, LENS, 48, eye0_tag9, stride, false, &draw) && draw.vertex_address == rectangle);
    areas[0][0] = NULL;
}

static void test_hidden_overlap_filter(void) {
    // Hidden-area depth mask triangles whose interior overlaps the visible polygon (such as VirtualDesktopXR 1.1.0's
    // bottom-edge triangles 0 and 51) or that are degenerate are dropped, while disjoint shared-edge triangles stay.
    VrLensDraw draw;
    const VrEyeTag eye0_tag10 = vr_eye_tag_make(10, 0);
    const float fov[4] = {-1.3764f, 0.8391f, 0.9657f, -1.4281f};
    stereo_frame = (VrStereoFrame){0};
    atomic_store(&stereo_frame.serial, 10);
    atomic_store(&stereo_frame.ready_eyes, 3);
    memcpy(stereo_frame.eyes[0].fov_tangents, fov, sizeof fov);
    stereo_known = true;

    // Visible polygon covering the bottom-center region (matches VDXR eye 0 bottom vertices 0, 1, 45..48).
    static const float vis_xy[] = {
        0.0f, 0.0f,         // 0: center
        0.0f, -1.3900f,     // 1: bottom-center step
        0.8391f, -0.8450f,  // 2: bottom-right rim
        -1.0287f, -1.3407f, // 3: bottom-left slope
        -0.8293f, -1.4281f, // 4: bottom edge
        -0.1921f, -1.4281f, // 5: bottom edge near center
    };
    static const uint32_t vis_idx[] = {
        0, 1, 2,
        0, 3, 4,
        0, 4, 5,
        0, 5, 1,
    };
    static const XrMaskArea vis = {6, 12, vis_xy, vis_idx};

    // Hidden mesh containing:
    //   tri 0 (overlapping VDXR [4, 0, 3]): cuts straight across visible vertices 4 and 5
    //   tri 1 (valid shared-edge bottom-right corner): strictly outside visible
    //   tri 2 (valid shared-edge bottom-left corner): strictly outside visible
    //   tri 3 (degenerate collinear bottom-edge triangle): zero area
    //   tri 4 (overlapping VDXR [3, 51, 4]): cuts across visible vertex 4 with opposite winding
    //   tri 5 (edge-crossing-only overlap with no vertex inside visible): crosses visible interior horizontally
    static const float hid_xy[] = {
        0.8391f, -1.4281f,  // 0: bottom-right FOV corner
        -1.3764f, -1.4281f, // 1: bottom-left FOV corner
        0.0f, -1.3900f,     // 2: visible v1
        0.8391f, -0.8450f,  // 3: visible v2
        -1.0287f, -1.3407f, // 4: visible v3
        -0.8293f, -1.4281f, // 5: visible v4
        -0.1921f, -1.4281f, // 6: visible v5
        -1.35f, -0.50f,     // 7: left outside visible
        0.82f, -0.50f,      // 8: right outside visible
        0.82f, -0.60f,      // 9: right outside visible (edge 7-8 / 7-9 slices through visible interior)
    };
    static const uint32_t hid_idx[] = {
        2, 0, 1,  // tri 0: overlaps visible (dropped)
        0, 2, 3,  // tri 1: valid bottom-right corner (kept, turned CCW)
        1, 4, 5,  // tri 2: valid bottom-left corner (kept, turned CCW)
        1, 5, 6,  // tri 3: degenerate collinear on y = -1.4281 (dropped)
        1, 6, 2,  // tri 4: overlaps visible (dropped)
        7, 8, 9,  // tri 5: edge-crossing overlap with no vertex inside visible (dropped)
    };
    static const XrMaskArea hid = {10, 18, hid_xy, hid_idx};

    areas[0][0] = &vis;
    areas[1][0] = &hid;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye0_tag10, stride, false, &draw));
    // Only the two valid disjoint corner triangles (6 indices) survive, both wound CCW.
    CHECK(draw.index_count == 6 && draw.vertex_size == 10 * sizeof(VrLensVertex));
    CHECK(draw.indices[0] == 0 && draw.indices[1] == 3 && draw.indices[2] == 2);
    CHECK(draw.indices[3] == 1 && draw.indices[4] == 5 && draw.indices[5] == 4);

    // If every hidden triangle overlaps visible, the depth mask falls back cleanly to the empty triangle.
    static const uint32_t all_overlap_idx[] = {2, 0, 1, 1, 6, 2};
    static const XrMaskArea all_overlap = {10, 6, hid_xy, all_overlap_idx};
    areas[1][0] = &all_overlap;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye0_tag10, stride, false, &draw));
    CHECK(draw.index_count == 3 && draw.indices[0] == 0 && draw.indices[1] == 0 && draw.indices[2] == 0);

    // Publishing a new visible mask invalidates the cached hidden mesh for the same hidden area pointer.
    static const float small_vis_xy[] = {-0.1f, 0.5f, 0.1f, 0.5f, 0.0f, 0.7f};
    static const uint32_t small_vis_idx[] = {0, 1, 2};
    static const XrMaskArea small_vis = {3, 3, small_vis_xy, small_vis_idx};
    areas[0][0] = &small_vis;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye0_tag10, stride, false, &draw));
    CHECK(draw.index_count == 6);  // neither triangle overlaps small_vis at y in [0.5, 0.7]
    areas[0][0] = areas[1][0] = NULL;
}

int main(void) {
    test_vertex();
    test_draw();
    test_hidden_overlap_filter();
    printf("vr_lens_mask fixture: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
