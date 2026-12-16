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

static void test_ham_visible_and_post(void) {
    vr_lens_mask_reset();
    CHECK(vr_lens_hidden_masked_tag() == 0);
    CHECK(sizeof(VrLensPostVertex) == 8);

    const float fov[4] = {-1.3764f, 0.8391f, 0.9657f, -1.4281f};
    const VrEyeTag eye0_tag11 = vr_eye_tag_make(11, 0);
    const VrEyeTag eye1_tag11 = vr_eye_tag_make(11, 1);
    stereo_frame = (VrStereoFrame){0};
    atomic_store(&stereo_frame.serial, 11);
    atomic_store(&stereo_frame.ready_eyes, 3);
    memcpy(stereo_frame.eyes[0].fov_tangents, fov, sizeof fov);
    memcpy(stereo_frame.eyes[1].fov_tangents, fov, sizeof fov);
    stereo_known = true;

    // Symmetric square inside the FOV (centroid exact at tangent (0, 0), plus 1 CW and 1 CCW triangle).
    static const float vis_xy[] = {-0.5f, 0.5f, 0.5f, 0.5f, 0.5f, -0.5f, -0.5f, -0.5f};
    static const uint32_t vis_idx[] = {0, 1, 2, 0, 3, 2};  // tri0 CW, tri1 CCW in y-up
    static const XrMaskArea vis = {4, 6, vis_xy, vis_idx};
    static const float hid_xy[] = {-1.3764f, 0.9657f, -0.9f, 0.9657f, -1.3764f, 0.6f};
    static const uint32_t hid_idx[] = {0, 1, 2};
    static const XrMaskArea hid = {3, 3, hid_xy, hid_idx};

    areas[0][0] = areas[1][0] = areas[0][1] = areas[1][1] = NULL;
    VrLensDraw out;
    // Without masks: both helpers return false, and hidden fallback does not mark hidden_masked_tag.
    CHECK(!vr_lens_visible_draw(0, false, &out));
    CHECK(!vr_lens_visible_draw(eye0_tag11, false, &out));
    CHECK(!vr_lens_visible_draw(eye0_tag11, true, &out));
    CHECK(!vr_lens_post_draw(0, fov, &out));
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye0_tag11, stride, false, &out));
    CHECK(vr_lens_hidden_masked_tag() == 0);

    // With real masks on eye 0: hidden depth mask latches eye0_tag11; visible draw does not clear it.
    areas[0][0] = &vis;
    areas[1][0] = &hid;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_EYE, DEPTH, 48, eye0_tag11, stride, false, &out));
    CHECK(vr_lens_hidden_masked_tag() == eye0_tag11);
    VrLensDraw labo_vis;
    CHECK(vr_lens_draw(PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_EYE, LENS, 48, eye0_tag11, stride, false, &labo_vis));
    CHECK(vr_lens_hidden_masked_tag() == eye0_tag11);

    // Exact visible mesh reuses the cached Labo visible mesh slot directly.
    VrLensDraw exact, padded, padded_again, post, post_again;
    CHECK(vr_lens_visible_draw(eye0_tag11, false, &exact));
    CHECK(exact.vertex_address == labo_vis.vertex_address && exact.index_count == 6 && exact.version == labo_vis.version);

    // Padded visible mesh: distinct buffer, CCW winding, affine-exact UV = (pos.x + 0.5, 0.5 - pos.y),
    // expanded outward from UV centroid by VR_LENS_HAM_PAD_SCALE.
    CHECK(vr_lens_visible_draw(eye0_tag11, true, &padded));
    CHECK(padded.vertex_address != exact.vertex_address && padded.index_count == 6 &&
          padded.vertex_size == 4 * sizeof(VrLensVertex));
    CHECK(vr_lens_visible_draw(eye0_tag11, true, &padded_again) &&
          padded_again.vertex_address == padded.vertex_address && padded_again.version == padded.version);
    const VrLensVertex *pv = (const VrLensVertex *)(uintptr_t)padded.vertex_address;
    const VrLensVertex center_v = vr_lens_vertex(0.0f, 0.0f, fov);
    for (unsigned i = 0; i < 4; ++i) {
        const VrLensVertex base = vr_lens_vertex(vis_xy[2 * i], vis_xy[2 * i + 1], fov);
        const float exp_u = center_v.texture[0] + (base.texture[0] - center_v.texture[0]) * VR_LENS_HAM_PAD_SCALE;
        const float exp_v = center_v.texture[1] + (base.texture[1] - center_v.texture[1]) * VR_LENS_HAM_PAD_SCALE;
        bool matched = false;
        for (unsigned j = 0; j < 4; ++j) {
            if (near(pv[j].texture[0], exp_u) && near(pv[j].texture[1], exp_v)) { matched = true; break; }
        }
        CHECK(matched);
        CHECK(near(pv[i].position[0], pv[i].texture[0] - 0.5f));
        CHECK(near(pv[i].position[1], 0.5f - pv[i].texture[1]));
        CHECK(pv[i].constants[3] == 1.0f);
    }
    // Both triangles wound CCW in y-up space.
    for (unsigned t = 0; t < 6; t += 3) {
        const VrLensVertex *a = &pv[padded.indices[t]];
        const VrLensVertex *b = &pv[padded.indices[t + 1]];
        const VrLensVertex *c = &pv[padded.indices[t + 2]];
        const float cross = (b->position[0] - a->position[0]) * (c->position[1] - a->position[1]) -
                            (b->position[1] - a->position[1]) * (c->position[0] - a->position[0]);
        CHECK(cross > 0.0f);
    }

    // Post-pass mesh: positive-height Vulkan NDC xy = (2*su - 1, 2*sv - 1) matching padded mesh UVs.
    const float bad_fov[4] = {0.5f, 0.5f, 1.0f, -1.0f};
    CHECK(!vr_lens_post_draw(2, fov, &post));
    CHECK(!vr_lens_post_draw(0, NULL, &post));
    CHECK(!vr_lens_post_draw(0, bad_fov, &post));
    CHECK(!vr_lens_post_draw(1, fov, &post));  // eye 1 has no mask
    CHECK(vr_lens_post_draw(0, fov, &post));
    CHECK(post.index_count == 6 && post.vertex_size == 4 * sizeof(VrLensPostVertex));
    CHECK(vr_lens_post_draw(0, fov, &post_again) &&
          post_again.vertex_address == post.vertex_address && post_again.version == post.version);
    const VrLensPostVertex *post_v = (const VrLensPostVertex *)(uintptr_t)post.vertex_address;
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(near(post_v[i].ndc[0], pv[i].texture[0] * 2.0f - 1.0f));
        CHECK(near(post_v[i].ndc[1], pv[i].texture[1] * 2.0f - 1.0f));
    }

    // Changing FOV rebuilds padded & post meshes with bumped versions; eye 1 without mask returns false.
    const float fov2[4] = {-1.2f, 0.9f, 0.95f, -1.3f};
    VrLensDraw post2;
    CHECK(vr_lens_post_draw(0, fov2, &post2) &&
          post2.vertex_address != post.vertex_address && post2.version != post.version);
    CHECK(!vr_lens_visible_draw(eye1_tag11, false, &out));

    // Reset clears hidden_masked_tag.
    vr_lens_mask_reset();
    CHECK(vr_lens_hidden_masked_tag() == 0);
    areas[0][0] = areas[1][0] = NULL;
}

static void test_mwt_and_outer_hull_fan(void) {
    // Real Quest 3 eye-0 48-spoke radial fan (49 verts, 48 tris, including 2 slight concavities at v14 & v36):
    //  - Exact visible mesh retriangulates into 46 hub-free CCW triangles with identical area and >40% less interior edge.
    //  - Padded & post meshes simplify to <=12 vertices (<=10 CCW triangles) strictly enclosing every 1.008x-padded ring vertex.
    static const float q3_xy[98] = {
         0.0000f,-0.4625f,  0.0000f, 0.9657f,  0.1765f, 0.8781f,  0.3364f, 0.7931f,  0.4822f, 0.7016f,
         0.6098f, 0.5938f,  0.7096f, 0.4623f,  0.7672f, 0.3048f,  0.7937f, 0.1466f,  0.8141f, 0.0075f,
         0.8303f,-0.1185f,  0.8391f,-0.2369f,  0.8391f,-0.3510f,  0.8391f,-0.4625f,  0.8324f,-0.5721f,
         0.8309f,-0.6851f,  0.8263f,-0.8047f,  0.8096f,-0.9299f,  0.7728f,-1.0555f,  0.7106f,-1.1731f,
         0.6175f,-1.2671f,  0.5010f,-1.3302f,  0.3753f,-1.3684f,  0.2491f,-1.3921f,  0.1253f,-1.4140f,
         0.0000f,-1.4281f, -0.1340f,-1.4281f, -0.2761f,-1.4281f, -0.4241f,-1.4281f, -0.5766f,-1.4281f,
        -0.7333f,-1.4181f, -0.8945f,-1.3569f, -1.0395f,-1.2601f, -1.1470f,-1.1247f, -1.2224f,-0.9688f,
        -1.2766f,-0.8045f, -1.3241f,-0.6368f, -1.3764f,-0.4625f, -1.3764f,-0.2739f, -1.3764f,-0.0728f,
        -1.3764f, 0.1345f, -1.3764f, 0.3401f, -1.2994f, 0.5346f, -1.1703f, 0.7078f, -1.0089f, 0.8524f,
        -0.8231f, 0.9633f, -0.6199f, 0.9657f, -0.4080f, 0.9657f, -0.1976f, 0.9657f,
    };
    uint32_t q3_idx[144];
    for (uint32_t i = 0; i < 48u; ++i) {
        q3_idx[3 * i + 0] = i + 1u;
        q3_idx[3 * i + 1] = 0u;
        q3_idx[3 * i + 2] = (i == 47u) ? 1u : (i + 2u);
    }
    const XrMaskArea q3_vis = {49u, 144u, q3_xy, q3_idx};
    const float fov[4] = {-1.3764f, 0.8391f, 0.9657f, -1.4281f};
    const VrEyeTag tag = vr_eye_tag_make(12, 0);
    stereo_frame = (VrStereoFrame){0};
    atomic_store(&stereo_frame.serial, 12);
    atomic_store(&stereo_frame.ready_eyes, 3);
    memcpy(stereo_frame.eyes[0].fov_tangents, fov, sizeof fov);
    stereo_known = true;
    areas[0][0] = &q3_vis;
    areas[1][0] = areas[0][1] = areas[1][1] = NULL;

    // 1. Exact visible MWT: 46 triangles (138 indices), hub vertex 0 unused, all CCW, exact area preserved.
    VrLensDraw exact;
    CHECK(vr_lens_visible_draw(tag, false, &exact));
    CHECK(exact.index_count == 46u * 3u);
    const VrLensVertex *ev = (const VrLensVertex *)(uintptr_t)exact.vertex_address;
    double mwt_area = 0.0, fan_area = 0.0;
    bool uses_hub = false;
    for (uint32_t i = 0; i < exact.index_count; i += 3u) {
        const uint16_t a = exact.indices[i], b = exact.indices[i + 1], c = exact.indices[i + 2];
        if (a == 0 || b == 0 || c == 0) uses_hub = true;
        const double pa[2] = {ev[a].position[0], ev[a].position[1]};
        const double pb[2] = {ev[b].position[0], ev[b].position[1]};
        const double pc[2] = {ev[c].position[0], ev[c].position[1]};
        const double cr = mask_cross2(pa, pb, pc);
        CHECK(cr > 0.0);
        mwt_area += 0.5 * cr;
    }
    CHECK(!uses_hub);
    for (uint32_t i = 0; i < 48u; ++i) {
        const uint32_t a = q3_idx[3 * i], b = q3_idx[3 * i + 1], c = q3_idx[3 * i + 2];
        const double pa[2] = {ev[a].position[0], ev[a].position[1]};
        const double pb[2] = {ev[b].position[0], ev[b].position[1]};
        const double pc[2] = {ev[c].position[0], ev[c].position[1]};
        fan_area += 0.5 * fabs(mask_cross2(pa, pb, pc));
    }
    CHECK(fabs(mwt_area - fan_area) < 1e-5);

    // 2. Padded & post outer 12-gon: <=12 vertices, <=10 CCW triangles, strictly encloses all 48 padded ring vertices.
    VrLensDraw padded, post;
    CHECK(vr_lens_visible_draw(tag, true, &padded));
    CHECK(vr_lens_post_draw(0, fov, &post));
    const uint32_t nv = (uint32_t)(padded.vertex_size / sizeof(VrLensVertex));
    CHECK(nv >= 4u && nv <= VR_LENS_OUTER_MAX_VERTS);
    CHECK(padded.index_count == (nv - 2u) * 3u);
    CHECK(post.vertex_size == nv * sizeof(VrLensPostVertex) && post.index_count == padded.index_count);
    const VrLensVertex *pv = (const VrLensVertex *)(uintptr_t)padded.vertex_address;
    const VrLensPostVertex *postv = (const VrLensPostVertex *)(uintptr_t)post.vertex_address;
    for (uint32_t i = 0; i < nv; ++i) {
        CHECK(near(pv[i].position[0], pv[i].texture[0] - 0.5f));
        CHECK(near(pv[i].position[1], 0.5f - pv[i].texture[1]));
        CHECK(near(postv[i].ndc[0], pv[i].texture[0] * 2.0f - 1.0f));
        CHECK(near(postv[i].ndc[1], pv[i].texture[1] * 2.0f - 1.0f));
    }
    // Every 1.008x-padded ring vertex lies inside or on the boundary of the CCW outer polygon pv[0..nv-1].
    float cu = 0.5f, cv = 0.5f;
    lens_uv_centroid(&q3_vis, fov, &cu, &cv);
    const float sx = fov[1] - fov[0], sy = fov[2] - fov[3];
    for (uint32_t k = 1u; k <= 48u; ++k) {
        const float u = (q3_xy[2 * k] - fov[0]) / sx;
        const float v = (fov[2] - q3_xy[2 * k + 1]) / sy;
        const double su = cu + (u - cu) * VR_LENS_HAM_PAD_SCALE;
        const double sv = cv + (v - cv) * VR_LENS_HAM_PAD_SCALE;
        const double pt[2] = {su - 0.5, 0.5 - sv};
        for (uint32_t e = 0; e < nv; ++e) {
            const uint32_t e2 = (e + 1u) % nv;
            const double a[2] = {pv[e].position[0], pv[e].position[1]};
            const double b[2] = {pv[e2].position[0], pv[e2].position[1]};
            CHECK(mask_cross2(a, b, pt) >= -1e-5);
        }
    }
    areas[0][0] = NULL;
}

static void test_concave_and_fallback_masks(void) {
    // 1. Concave 4-triangle L-shape (bottom-right quarter cut away below v=0.25): scaling the raw mesh about its
    //    centroid shrinks the right arm inward, whereas the convex hull strictly encloses every original vertex.
    const float fov[4] = {-1.0f, 1.0f, 1.0f, -1.0f};
    const VrEyeTag tag = vr_eye_tag_make(13, 0);
    stereo_frame = (VrStereoFrame){0};
    atomic_store(&stereo_frame.serial, 13);
    atomic_store(&stereo_frame.ready_eyes, 3);
    memcpy(stereo_frame.eyes[0].fov_tangents, fov, sizeof fov);
    stereo_known = true;
    static const float l_xy[] = {-1, 1, 1, 1, 1, 0.5f, 0.5f, 0.5f, 0.5f, -1, -1, -1};
    static const uint32_t l_idx[] = {0, 2, 1, 0, 3, 2, 0, 4, 3, 0, 5, 4};
    static const XrMaskArea l_vis = {6, 12, l_xy, l_idx};
    areas[0][0] = &l_vis;
    areas[1][0] = NULL;

    VrLensDraw padded, post;
    CHECK(vr_lens_visible_draw(tag, true, &padded));
    CHECK(vr_lens_post_draw(0, fov, &post));
    const uint32_t nv = (uint32_t)(padded.vertex_size / sizeof(VrLensVertex));
    CHECK(nv >= 3u && nv <= VR_LENS_OUTER_MAX_VERTS);
    CHECK(post.vertex_size == nv * sizeof(VrLensPostVertex) && post.index_count == padded.index_count);
    const VrLensVertex *pv = (const VrLensVertex *)(uintptr_t)padded.vertex_address;
    const VrLensPostVertex *postv = (const VrLensPostVertex *)(uintptr_t)post.vertex_address;
    for (uint32_t k = 0; k < 6u; ++k) {
        const VrLensVertex orig = vr_lens_vertex(l_xy[2 * k], l_xy[2 * k + 1], fov);
        const double pt[2] = {orig.position[0], orig.position[1]};
        const double post_pt[2] = {orig.texture[0] * 2.0 - 1.0, 1.0 - orig.texture[1] * 2.0};
        for (uint32_t e = 0; e < nv; ++e) {
            const uint32_t e2 = (e + 1u) % nv;
            const double a[2] = {pv[e].position[0], pv[e].position[1]};
            const double b[2] = {pv[e2].position[0], pv[e2].position[1]};
            CHECK(mask_cross2(a, b, pt) > 0.0);
            const double pa[2] = {postv[e].ndc[0], -postv[e].ndc[1]};
            const double pb[2] = {postv[e2].ndc[0], -postv[e2].ndc[1]};
            CHECK(mask_cross2(pa, pb, post_pt) > 0.0);
        }
    }

    // 2. Mesh exceeding VR_LENS_MAX_HULL_IN unique vertices falls back conservatively to the full-screen quad.
    static float big_xy[260 * 2];
    static uint32_t big_idx[258 * 3];
    big_xy[0] = 0.0f; big_xy[1] = 0.0f;
    for (uint32_t i = 1; i < 260u; ++i) {
        const double ang = (double)(i - 1u) * (6.283185307179586 / 259.0);
        big_xy[2 * i] = (float)(0.8 * cos(ang));
        big_xy[2 * i + 1] = (float)(0.8 * sin(ang));
    }
    for (uint32_t i = 0; i < 258u; ++i) {
        big_idx[3 * i + 0] = 0u;
        big_idx[3 * i + 1] = i + 1u;
        big_idx[3 * i + 2] = i + 2u;
    }
    static const XrMaskArea big_vis = {260u, 258u * 3u, big_xy, big_idx};
    areas[0][0] = &big_vis;
    VrLensDraw fb_pad, fb_post;
    CHECK(vr_lens_visible_draw(tag, true, &fb_pad));
    CHECK(vr_lens_post_draw(0, fov, &fb_post));
    CHECK(fb_pad.vertex_size == 4u * sizeof(VrLensVertex) && fb_pad.index_count == 6u);
    CHECK(fb_post.vertex_size == 4u * sizeof(VrLensPostVertex) && fb_post.index_count == 6u);
    const VrLensVertex *fv = (const VrLensVertex *)(uintptr_t)fb_pad.vertex_address;
    CHECK(near(fv[0].texture[0], 0.0f) && near(fv[0].texture[1], 0.0f));
    CHECK(near(fv[3].texture[0], 1.0f) && near(fv[3].texture[1], 1.0f));
    const VrLensPostVertex *fpv = (const VrLensPostVertex *)(uintptr_t)fb_post.vertex_address;
    CHECK(near(fpv[0].ndc[0], -1.0f) && near(fpv[0].ndc[1], -1.0f));
    CHECK(near(fpv[3].ndc[0], 1.0f) && near(fpv[3].ndc[1], 1.0f));
    areas[0][0] = NULL;
}

int main(void) {
    test_vertex();
    test_draw();
    test_hidden_overlap_filter();
    test_ham_visible_and_post();
    test_mwt_and_outer_hull_fan();
    test_concave_and_fallback_masks();
    printf("vr_lens_mask fixture: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
