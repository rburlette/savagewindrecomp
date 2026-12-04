// PC VR renderer: each eye's mask from the headset (D114). What it is for, the spaces and the fallback:
// vr_lens_mask.h.
#include <math.h>
#include <stdlib.h>

#include "vr_lens_mask.h"
#include "../../rt.h"
#include "../../pc_vr_config.h"
#include "../../hle/pc_vr_stereo.h"
#include "../../xr/xr_runtime.h"

// An eye's mesh in the game's layout, built from one area for one FOV. A new one is built when either changes (a new
// session, a new mask, another FOV); the last few are kept, because a draw recorded with one may still be copied within
// the submission that recorded it, and the executor's copies are keyed by address.
#define VR_LENS_MESHES 4
typedef struct {
    const XrMaskArea *area;
    const XrMaskArea *visible_area;  // for hidden meshes: the visible area filtered against
    float fov_tangents[4];
    VrLensVertex *vertices;
    uint16_t *indices;
    uint32_t vertex_count, index_count, version;
} VrLensMesh;
static VrLensMesh lens_meshes[2][2][2][VR_LENS_MESHES];  // [hidden][eye][about the view axis]
static unsigned lens_newest[2][2][2];
static uint32_t lens_version = 1;  // monotonic version for GPU-side staging cache invalidation

// Without a mask: the whole image (two triangles) for the screen quad, one empty triangle for the depth mask.
static const VrLensVertex lens_rectangle_vertices[4] = {
    {{-0.5f, 0.5f}, {0, 0, 0, 1}, {0, 0}}, {{0.5f, 0.5f}, {0, 0, 0, 1}, {1, 0}},
    {{-0.5f, -0.5f}, {0, 0, 0, 1}, {0, 1}}, {{0.5f, -0.5f}, {0, 0, 0, 1}, {1, 1}}};
// (counter-clockwise with y up, as Labo's polygon is: passes that cull back faces drop the other winding; clockwise,
// Link 2026-11-13, the whole eye image came out black)
static const uint16_t lens_rectangle_indices[6] = {0, 2, 1, 1, 2, 3};
static const uint16_t lens_empty_indices[3] = {0, 0, 0};

static uint64_t lens_draws[2], lens_masked[2], lens_fallback[2];  // [hidden] (for the log)

// 2D cross product of (b - a) x (c - a) in double precision for exact triangle-overlap tests.
static double mask_cross2(const double a[2], const double b[2], const double c[2]) {
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
}

// True when any directed edge of CCW triangle `tri` separates its interior from `other` (all vertices of `other` lie
// on or outside the edge within `tolerance` tangent units, so shared boundary edges/vertices do not count as overlap).
static bool mask_tri_separated(const double tri[3][2], const double other[3][2], double tolerance) {
    for (unsigned i = 0; i < 3; ++i) {
        const double *p = tri[i], *q = tri[(i + 1) % 3];
        const double dx = q[0] - p[0], dy = q[1] - p[1];
        const double limit = tolerance * sqrt(dx * dx + dy * dy);
        if (mask_cross2(p, q, other[0]) <= limit && mask_cross2(p, q, other[1]) <= limit &&
            mask_cross2(p, q, other[2]) <= limit)
            return true;
    }
    return false;
}

// True when two 2D triangles have strictly overlapping interiors (SAT on all 6 edge normals). Used to keep a runtime's
// hidden-area depth mask strictly disjoint from its visible-area polygon: any hidden triangle that cuts into the
// visible area writes near-plane depth (z = 0) inside BOTW's DepthAnalyzer region, pinning mNear at 0.1 and cutting
// distant depth precision by ~9x (observed on VirtualDesktopXR 1.1.0 bottom-edge triangles 0 and 51).
static bool mask_tris_overlap_interior(const double a_in[3][2], const double b_in[3][2]) {
    static const double area_eps = 1e-9;
    static const double edge_tol = 1e-5;
    double a[3][2] = {{a_in[0][0], a_in[0][1]}, {a_in[1][0], a_in[1][1]}, {a_in[2][0], a_in[2][1]}};
    double b[3][2] = {{b_in[0][0], b_in[0][1]}, {b_in[1][0], b_in[1][1]}, {b_in[2][0], b_in[2][1]}};
    const double ca = mask_cross2(a[0], a[1], a[2]);
    const double cb = mask_cross2(b[0], b[1], b[2]);
    if (fabs(ca) <= area_eps || fabs(cb) <= area_eps) return false;
    // Fast AABB rejection before SAT.
    const double ax_min = fmin(a[0][0], fmin(a[1][0], a[2][0])), ax_max = fmax(a[0][0], fmax(a[1][0], a[2][0]));
    const double bx_min = fmin(b[0][0], fmin(b[1][0], b[2][0])), bx_max = fmax(b[0][0], fmax(b[1][0], b[2][0]));
    if (ax_max <= bx_min + edge_tol || bx_max <= ax_min + edge_tol) return false;
    const double ay_min = fmin(a[0][1], fmin(a[1][1], a[2][1])), ay_max = fmax(a[0][1], fmax(a[1][1], a[2][1]));
    const double by_min = fmin(b[0][1], fmin(b[1][1], b[2][1])), by_max = fmax(b[0][1], fmax(b[1][1], b[2][1]));
    if (ay_max <= by_min + edge_tol || by_max <= ay_min + edge_tol) return false;
    if (ca < 0) {
        const double tx = a[1][0], ty = a[1][1];
        a[1][0] = a[2][0]; a[1][1] = a[2][1];
        a[2][0] = tx; a[2][1] = ty;
    }
    if (cb < 0) {
        const double tx = b[1][0], ty = b[1][1];
        b[1][0] = b[2][0]; b[1][1] = b[2][1];
        b[2][0] = tx; b[2][1] = ty;
    }
    return !mask_tri_separated(a, b, edge_tol) && !mask_tri_separated(b, a, edge_tol);
}

static bool hidden_tri_overlaps_visible(const double htri[3][2], const XrMaskArea *visible) {
    if (!visible || !visible->tangents_xy || !visible->indices) return false;
    for (uint32_t i = 0; i + 2 < visible->index_count; i += 3) {
        const uint32_t ia = visible->indices[i], ib = visible->indices[i + 1], ic = visible->indices[i + 2];
        if (ia >= visible->vertex_count || ib >= visible->vertex_count || ic >= visible->vertex_count) continue;
        const double vtri[3][2] = {
            {visible->tangents_xy[2 * ia], visible->tangents_xy[2 * ia + 1]},
            {visible->tangents_xy[2 * ib], visible->tangents_xy[2 * ib + 1]},
            {visible->tangents_xy[2 * ic], visible->tangents_xy[2 * ic + 1]},
        };
        if (mask_tris_overlap_interior(htri, vtri)) return true;
    }
    return false;
}

static const VrLensMesh *lens_mesh(unsigned hidden, unsigned eye, bool about_axis, const XrMaskArea *area,
                                   const XrMaskArea *visible_area, const float fov_tangents[4]) {
    VrLensMesh *newest = &lens_meshes[hidden][eye][about_axis][lens_newest[hidden][eye][about_axis]];
    bool same = newest->area == area && (!hidden || newest->visible_area == visible_area);
    for (unsigned i = 0; i < 4 && same; ++i) same = fabsf(newest->fov_tangents[i] - fov_tangents[i]) < 1e-5f;
    if (same) return newest;
    if (area->vertex_count == 0 || area->index_count < 3 || area->vertex_count > 65535) return NULL;
    // (the oldest slot: its arrays are reused once the slot comes round again)
    const unsigned slot = (lens_newest[hidden][eye][about_axis] + 1) % VR_LENS_MESHES;
    VrLensMesh *mesh = &lens_meshes[hidden][eye][about_axis][slot];
    VrLensVertex *vertices = realloc(mesh->vertices, area->vertex_count * sizeof *vertices);
    if (vertices) mesh->vertices = vertices;
    uint16_t *indices = realloc(mesh->indices, area->index_count * sizeof *indices);
    if (indices) mesh->indices = indices;
    if (!vertices || !indices) return NULL;
    for (uint32_t i = 0; i < area->vertex_count; ++i)
        vertices[i] = (about_axis ? vr_lens_vertex_about_axis : vr_lens_vertex)(area->tangents_xy[2 * i],
                                                                               area->tangents_xy[2 * i + 1], fov_tangents);
    // Each triangle counter-clockwise with y up, as Labo's polygon is: the game's passes that cull back faces drop the
    // other winding (the runtime's mesh need not be wound that way). For the hidden depth mask, also drop degenerate
    // triangles and any triangle whose interior overlaps the visible area.
    uint32_t out_indices = 0;
    uint32_t dropped_overlap = 0, dropped_degenerate = 0;
    for (uint32_t i = 0; i + 2 < area->index_count; i += 3) {
        const uint32_t a = area->indices[i], b = area->indices[i + 1], c = area->indices[i + 2];
        if (a >= area->vertex_count || b >= area->vertex_count || c >= area->vertex_count) continue;
        const float *pa = &area->tangents_xy[2 * a], *pb = &area->tangents_xy[2 * b], *pc = &area->tangents_xy[2 * c];
        const double htri[3][2] = {{pa[0], pa[1]}, {pb[0], pb[1]}, {pc[0], pc[1]}};
        const double cross = mask_cross2(htri[0], htri[1], htri[2]);
        if (hidden) {
            if (fabs(cross) <= 1e-9) {
                ++dropped_degenerate;
                continue;
            }
            if (hidden_tri_overlaps_visible(htri, visible_area)) {
                ++dropped_overlap;
                continue;
            }
        }
        const bool clockwise = cross < 0;
        indices[out_indices++] = (uint16_t)a;
        indices[out_indices++] = (uint16_t)(clockwise ? c : b);
        indices[out_indices++] = (uint16_t)(clockwise ? b : c);
    }
    mesh->area = area;
    mesh->visible_area = hidden ? visible_area : NULL;
    for (unsigned i = 0; i < 4; ++i) mesh->fov_tangents[i] = fov_tangents[i];
    mesh->vertex_count = area->vertex_count;
    mesh->index_count = out_indices;
    mesh->version = ++lens_version;
    lens_newest[hidden][eye][about_axis] = slot;
    // The area's own points, once per eye and kind, so a capture can be compared with where the mesh should fall.
    static const XrMaskArea *points_logged[2][2];
    if (points_logged[hidden][eye] != area) {
        points_logged[hidden][eye] = area;
        char text[4096] = "";
        size_t used = 0;
        for (uint32_t i = 0; i < area->vertex_count && used + 1 < sizeof text; ++i) {
            const int written = snprintf(text + used, sizeof text - used, " %.4f,%.4f", area->tangents_xy[2 * i],
                                         area->tangents_xy[2 * i + 1]);
            if (written <= 0) break;
            used += (size_t)written < sizeof text - used ? (size_t)written : sizeof text - used - 1;
        }
        LOG("[pc-vr-lens] eye=%u %s area tangents:%s\n", eye, hidden ? "hidden" : "visible", text);
        text[0] = '\0';
        used = 0;
        for (uint32_t i = 0; i < area->index_count && used + 1 < sizeof text; ++i) {
            const int written = snprintf(text + used, sizeof text - used, " %u", area->indices[i]);
            if (written <= 0) break;
            used += (size_t)written < sizeof text - used ? (size_t)written : sizeof text - used - 1;
        }
        LOG("[pc-vr-lens] eye=%u %s area indices:%s\n", eye, hidden ? "hidden" : "visible", text);
        unsigned counter_clockwise = 0, clockwise = 0;  // (with y up)
        for (uint32_t i = 0; i + 2 < area->index_count; i += 3) {
            const float *a = &area->tangents_xy[2 * area->indices[i]], *b = &area->tangents_xy[2 * area->indices[i + 1]];
            const float *c = &area->tangents_xy[2 * area->indices[i + 2]];
            const float cross = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
            counter_clockwise += cross > 0;
            clockwise += cross < 0;
        }
        LOG("[pc-vr-lens] eye=%u %s area winding: %u counter-clockwise, %u clockwise (y up)\n", eye,
            hidden ? "hidden" : "visible", counter_clockwise, clockwise);
        if (hidden && (dropped_overlap || dropped_degenerate))
            LOG("[pc-vr-lens] eye=%u hidden area trimmed: kept %u of %u triangles (%u overlapped visible, %u degenerate)\n",
                eye, out_indices / 3, area->index_count / 3, dropped_overlap, dropped_degenerate);
    }
    static unsigned logged;
    if (logged++ < 16)
        LOG("[pc-vr-lens] eye=%u headset %s area%s %u vertices, %u triangles, fov_tan_lrud=%.4f,%.4f,%.4f,%.4f\n", eye,
            hidden ? "hidden" : "visible", about_axis ? " about the view axis" : "", mesh->vertex_count,
            mesh->index_count / 3, fov_tangents[0], fov_tangents[1], fov_tangents[2], fov_tangents[3]);
    return mesh;
}

// The game's two lens geometries, by their index buffer and count, as the draws its tagged calls issue show them: [0]
// the lens polygon, [1] the depth mask. Every draw of the same buffer and count is one of them, whichever call issues
// it (Link, 2026-11-13: 21 calls draw the polygon, among them about 370 draws a frame from one); a new session's
// first tagged draws replace them.
static struct { uint64_t indices, count; } lens_geometry[2];

// The whole view as a rectangle about the view axis, for an eye without a mask: per eye, cached by its FOV tangents
// so vr_lens_gpu_cache reuses the staged vertices across every axis-aligned draw while the FOV is unchanged.
static VrLensVertex lens_axis_rectangle[2][4];
static float lens_axis_fov[2][4];
static bool lens_axis_valid[2];
static uint32_t lens_axis_version[2];
static uint64_t lens_axis_draws, lens_axis_masked;  // (for the log)

bool vr_lens_draw(uint32_t layer_draw, uint64_t index_address, uint64_t index_count, uint64_t eye_tag,
                  uint32_t vertex_stride, bool about_axis, VrLensDraw *out) {
    const VrStereoFrame *stereo = NULL;
    unsigned hidden;
    if (layer_draw & (PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_LENS_HIDDEN)) {
        hidden = (layer_draw & PC_VR_LAYER_DRAW_LENS_HIDDEN) != 0;
        if (lens_geometry[hidden].indices != index_address || lens_geometry[hidden].count != index_count) {
            static unsigned logged;
            if (logged++ < 8)
                LOG("[pc-vr-lens] the game's %s: indices %#llx, %llu of them\n", hidden ? "depth mask" : "lens polygon",
                    (unsigned long long)index_address, (unsigned long long)index_count);
            lens_geometry[hidden].indices = index_address;
            lens_geometry[hidden].count = index_count;
        }
    } else if (index_address && index_address == lens_geometry[0].indices && index_count == lens_geometry[0].count) {
        hidden = 0;
    } else if (index_address && index_address == lens_geometry[1].indices && index_count == lens_geometry[1].count) {
        hidden = 1;
    } else if (about_axis && (stereo = pc_vr_stereo_frame_of(eye_tag)) != NULL) {
        // Light-shaft slices lay their quad out about the view axis (vr_lens_program.h). When Labo clears its
        // mask flag (menu, map, cutscene), the game falls back from the 48-index lens polygon to its 3-index
        // full-screen triangle (x in [-0.5, +1.5]), whose left edge clips an asymmetric VR eye's outer FOV.
        // Replace any stereo eye's axis-laid-out draw with that eye's visible area (or full-FOV axis
        // rectangle) without caching the fallback triangle in lens_geometry[0].
        hidden = 0;
    } else {
        return false;
    }
    if (vertex_stride != sizeof(VrLensVertex)) {
        static unsigned logged[2];
        if (logged[hidden]++ < 4)
            LOG("[pc-vr-lens] %s draw with vertex stride %u, not %u: left as the game drew it\n",
                hidden ? "depth mask" : "screen quad", vertex_stride, (unsigned)sizeof(VrLensVertex));
        return false;
    }
    ++lens_draws[hidden];
    const VrLensMesh *mesh = NULL;
    bool usable = false;
    const VrLensVertex *axis_rectangle = NULL;
    uint32_t draw_version = 1;  // static fallback geometry version
    about_axis = about_axis && !hidden;
    if (!stereo) stereo = pc_vr_stereo_frame_of(eye_tag);
    if (stereo) {
        const unsigned eye = vr_eye_tag_eye(eye_tag);
        const float *fov_tangents = stereo->eyes[eye].fov_tangents;
        const XrMaskArea *area = xr_runtime_mask_area(eye, hidden);
        const XrMaskArea *visible_area = hidden ? xr_runtime_mask_area(eye, false) : NULL;
        if (area) mesh = lens_mesh(hidden, eye, about_axis, area, visible_area, fov_tangents);
        usable = mesh && mesh->index_count >= 3;
        if (!usable && about_axis) {  // (the fallback rectangle's corners, rebuilt only when this eye's FOV changes)
            axis_rectangle = lens_axis_rectangle[eye];
            if (!lens_axis_valid[eye] || memcmp(lens_axis_fov[eye], fov_tangents, sizeof lens_axis_fov[eye]) != 0) {
                lens_axis_rectangle[eye][0] = vr_lens_vertex_about_axis(fov_tangents[0], fov_tangents[2], fov_tangents);
                lens_axis_rectangle[eye][1] = vr_lens_vertex_about_axis(fov_tangents[1], fov_tangents[2], fov_tangents);
                lens_axis_rectangle[eye][2] = vr_lens_vertex_about_axis(fov_tangents[0], fov_tangents[3], fov_tangents);
                lens_axis_rectangle[eye][3] = vr_lens_vertex_about_axis(fov_tangents[1], fov_tangents[3], fov_tangents);
                memcpy(lens_axis_fov[eye], fov_tangents, sizeof lens_axis_fov[eye]);
                lens_axis_valid[eye] = true;
                lens_axis_version[eye] = ++lens_version;
            }
            draw_version = lens_axis_version[eye];
        }
    }
    if (about_axis) {
        ++lens_axis_draws;
        lens_axis_masked += usable;
        if (lens_axis_draws == 1 || (lens_axis_draws >= 65536 && !(lens_axis_draws & (lens_axis_draws - 1))))
            LOG("[pc-vr-lens] screen quad draws about the view axis %llu: headset mask %llu\n",
                (unsigned long long)lens_axis_draws, (unsigned long long)lens_axis_masked);
    }
    if (usable) {
        ++lens_masked[hidden];
        *out = (VrLensDraw){mesh->indices, mesh->index_count, (uint64_t)(uintptr_t)mesh->vertices,
                            mesh->vertex_count * sizeof *mesh->vertices, mesh->version};
    } else {
        ++lens_fallback[hidden];
        *out = (VrLensDraw){hidden ? lens_empty_indices : lens_rectangle_indices, hidden ? 3 : 6,
                            (uint64_t)(uintptr_t)(axis_rectangle ? axis_rectangle : lens_rectangle_vertices),
                            sizeof lens_rectangle_vertices, hidden ? 1u : draw_version};
    }
    const uint64_t draws = lens_draws[hidden];
    if (draws == 1 || (draws >= 4096 && !(draws & (draws - 1))))  // (at 1, 4096, 8192, ...)
        LOG("[pc-vr-lens] %s draws %llu: headset mask %llu, without one %llu\n", hidden ? "depth mask" : "screen quad",
            (unsigned long long)lens_draws[hidden], (unsigned long long)lens_masked[hidden],
            (unsigned long long)lens_fallback[hidden]);
    return true;
}

bool vr_lens_is_polygon(uint32_t layer_draw, uint64_t index_address, uint64_t index_count) {
    if (layer_draw & (PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_LENS_HIDDEN)) return true;
    if (!index_address) return false;
    return (index_address == lens_geometry[0].indices && index_count == lens_geometry[0].count) ||
           (index_address == lens_geometry[1].indices && index_count == lens_geometry[1].count);
}

void vr_lens_mask_reset(void) {
    memset(lens_geometry, 0, sizeof lens_geometry);
    memset(lens_axis_valid, 0, sizeof lens_axis_valid);
}
