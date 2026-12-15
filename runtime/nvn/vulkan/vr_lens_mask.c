// PC VR renderer: each eye's mask from the headset (D114). What it is for, the spaces and the fallback:
// vr_lens_mask.h.
#include <math.h>
#include <stdlib.h>
#include <string.h>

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

#define VR_LENS_MAX_RING 96u
#define VR_LENS_OUTER_MAX_VERTS 12u
static bool lens_fov_valid(const float fov[4]);
static uint32_t lens_extract_boundary_ring(const XrMaskArea *area, uint16_t *ring_out);
static uint32_t lens_triangulate_mwt(const double (*poly)[2], uint32_t n, const uint16_t *vert_map,
                                     uint16_t *indices_out);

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
    // other winding (the runtime's mesh need not be wound that way). For visible-area meshes with >= 6 triangles,
    // retriangulate the exact outer boundary ring via Minimum-Weight Triangulation to eliminate central hub fans
    // (halving interior quad-helper edge length across all ~370 Labo full-screen draws/frame with identical silhouette).
    // For the hidden depth mask, drop degenerate triangles and any triangle whose interior overlaps the visible area.
    uint32_t out_indices = 0;
    uint32_t dropped_overlap = 0, dropped_degenerate = 0;
    if (!hidden && lens_fov_valid(fov_tangents)) {
        uint16_t ring[VR_LENS_MAX_RING];
        const uint32_t ring_n = lens_extract_boundary_ring(area, ring);
        if (ring_n >= 4u && (ring_n - 2u) * 3u <= area->index_count) {
            double poly_uv[VR_LENS_MAX_RING][2];
            const double sx = (double)fov_tangents[1] - (double)fov_tangents[0];
            const double sy = (double)fov_tangents[2] - (double)fov_tangents[3];
            for (uint32_t i = 0; i < ring_n; ++i) {
                const uint32_t vi = ring[i];
                poly_uv[i][0] = ((double)area->tangents_xy[2 * vi] - (double)fov_tangents[0]) / sx;
                poly_uv[i][1] = ((double)area->tangents_xy[2 * vi + 1] - (double)fov_tangents[3]) / sy;
            }
            out_indices = lens_triangulate_mwt(poly_uv, ring_n, ring, indices);
        }
    }
    if (out_indices == 0) {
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
static uint64_t lens_hidden_masked_tag;             // last VrEyeTag that received a real headset hidden depth mask

typedef struct {
    const XrMaskArea *area;
    float fov_tangents[4];
    VrLensVertex *vertices;
    uint16_t *indices;
    uint32_t vertex_count, index_count, version;
} VrLensPaddedMesh;
static VrLensPaddedMesh lens_padded_meshes[2][VR_LENS_MESHES];
static unsigned lens_padded_newest[2];

typedef struct {
    const XrMaskArea *area;
    float fov_tangents[4];
    VrLensPostVertex *vertices;
    uint16_t *indices;
    uint32_t vertex_count, index_count, version;
} VrLensPostMesh;
static VrLensPostMesh lens_post_meshes[2][VR_LENS_MESHES];
static unsigned lens_post_newest[2];

static bool lens_fov_valid(const float fov[4]) {
    if (!fov) return false;
    const float sx = fov[1] - fov[0], sy = fov[2] - fov[3];
    return isfinite(sx) && isfinite(sy) && sx > 1e-6f && sy > 1e-6f && isfinite(fov[0]) && isfinite(fov[2]);
}

static bool lens_point_in_poly(const double (*poly)[2], uint32_t n, double px, double py) {
    bool inside = false;
    for (uint32_t i = 0, j = n - 1; i < n; j = i++) {
        const double yi = poly[i][1], yj = poly[j][1];
        if ((yi > py) != (yj > py)) {
            const double xi = poly[i][0], xj = poly[j][0];
            if (px < (xj - xi) * (py - yi) / (yj - yi) + xi) inside = !inside;
        }
    }
    return inside;
}

static bool lens_chord_valid(const double (*poly)[2], uint32_t n, uint32_t i, uint32_t j) {
    const double *a = poly[i], *b = poly[j];
    const double mx = 0.5 * (a[0] + b[0]), my = 0.5 * (a[1] + b[1]);
    if (!lens_point_in_poly(poly, n, mx, my)) return false;
    const double abx = b[0] - a[0], aby = b[1] - a[1];
    const double ab2 = abx * abx + aby * aby;
    if (ab2 <= 1e-18) return false;
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t k2 = (k + 1u) % n;
        if (k != i && k != j) {
            const double cr = mask_cross2(a, b, poly[k]);
            if (fabs(cr) <= 1e-10 * sqrt(ab2)) {
                const double t = ((poly[k][0] - a[0]) * abx + (poly[k][1] - a[1]) * aby) / ab2;
                if (t >= -1e-9 && t <= 1.0 + 1e-9) return false;
            }
        }
        if (k == i || k == j || k2 == i || k2 == j) continue;
        const double *c = poly[k], *d = poly[k2];
        const double c1 = mask_cross2(a, b, c), c2 = mask_cross2(a, b, d);
        const double c3 = mask_cross2(c, d, a), c4 = mask_cross2(c, d, b);
        if (((c1 > 0.0 && c2 < 0.0) || (c1 < 0.0 && c2 > 0.0)) &&
            ((c3 > 0.0 && c4 < 0.0) || (c3 < 0.0 && c4 > 0.0)))
            return false;
    }
    return true;
}

// Exact Minimum-Weight Triangulation of a simple CCW polygon poly[0..n-1] (4 <= n <= VR_LENS_MAX_RING).
// Eliminates Oculus's 48-spoke central hub vertex and halves interior quad-helper edge length.
static uint32_t lens_triangulate_mwt(const double (*poly)[2], uint32_t n, const uint16_t *vert_map,
                                     uint16_t *indices_out) {
    if (n < 3u || n > VR_LENS_MAX_RING) return 0;
    if (n == 3u) {
        if (mask_cross2(poly[0], poly[1], poly[2]) <= 1e-12) return 0;
        indices_out[0] = vert_map[0];
        indices_out[1] = vert_map[1];
        indices_out[2] = vert_map[2];
        return 3u;
    }
    bool valid[VR_LENS_MAX_RING][VR_LENS_MAX_RING];
    double dp[VR_LENS_MAX_RING][VR_LENS_MAX_RING];
    int8_t split[VR_LENS_MAX_RING][VR_LENS_MAX_RING];
    memset(valid, 0, sizeof valid);
    memset(split, -1, sizeof split);
    for (uint32_t i = 0; i < n; ++i) {
        if (i + 1u < n) {
            valid[i][i + 1u] = true;
            dp[i][i + 1u] = 0.0;
        }
        for (uint32_t j = i + 2u; j < n; ++j) {
            if (i == 0u && j == n - 1u) valid[i][j] = true;
            else valid[i][j] = lens_chord_valid(poly, n, i, j);
            dp[i][j] = 1e30;
        }
    }
    for (uint32_t len = 2u; len < n; ++len) {
        for (uint32_t i = 0u; i + len < n; ++i) {
            const uint32_t j = i + len;
            if (!valid[i][j]) continue;
            const double chord = (i == 0u && j == n - 1u) ? 0.0
                : hypot(poly[i][0] - poly[j][0], poly[i][1] - poly[j][1]);
            double best = 1e30;
            int8_t best_k = -1;
            for (uint32_t k = i + 1u; k < j; ++k) {
                if (!valid[i][k] || !valid[k][j]) continue;
                if (mask_cross2(poly[i], poly[k], poly[j]) <= 1e-12) continue;
                const double cost = dp[i][k] + dp[k][j] + chord;
                if (cost < best) {
                    best = cost;
                    best_k = (int8_t)k;
                }
            }
            dp[i][j] = best;
            split[i][j] = best_k;
        }
    }
    if (split[0][n - 1u] < 0 || dp[0][n - 1u] >= 1e29) return 0;
    uint8_t stk[VR_LENS_MAX_RING * 2u][2];
    uint32_t sp = 0, out_n = 0;
    stk[sp][0] = 0u;
    stk[sp][1] = (uint8_t)(n - 1u);
    ++sp;
    while (sp > 0) {
        --sp;
        const uint32_t i = stk[sp][0], j = stk[sp][1];
        const int8_t k = split[i][j];
        if (k < 0) return 0;
        indices_out[out_n++] = vert_map[i];
        indices_out[out_n++] = vert_map[(uint32_t)k];
        indices_out[out_n++] = vert_map[j];
        if ((uint32_t)k > i + 1u) { stk[sp][0] = (uint8_t)i; stk[sp][1] = (uint8_t)k; ++sp; }
        if (j > (uint32_t)k + 1u) { stk[sp][0] = (uint8_t)k; stk[sp][1] = (uint8_t)j; ++sp; }
    }
    return out_n == (n - 2u) * 3u ? out_n : 0u;
}

// Extracts the single closed CCW boundary vertex ring of a visible-area triangle mesh (returns 0 if not a simple loop).
static uint32_t lens_extract_boundary_ring(const XrMaskArea *area, uint16_t *ring_out) {
    if (!area || !area->tangents_xy || !area->indices || area->vertex_count < 4u ||
        area->vertex_count > 256u || area->index_count < 18u || area->index_count > 768u)
        return 0;
    uint16_t e_u[768], e_v[768];
    uint32_t ne = 0;
    double tri_area_sum = 0.0;
    for (uint32_t i = 0; i + 2u < area->index_count; i += 3u) {
        const uint32_t a = area->indices[i], b = area->indices[i + 1u], c = area->indices[i + 2u];
        if (a >= area->vertex_count || b >= area->vertex_count || c >= area->vertex_count) return 0;
        const double pa[2] = {area->tangents_xy[2 * a], area->tangents_xy[2 * a + 1]};
        const double pb[2] = {area->tangents_xy[2 * b], area->tangents_xy[2 * b + 1]};
        const double pc[2] = {area->tangents_xy[2 * c], area->tangents_xy[2 * c + 1]};
        const double cr = mask_cross2(pa, pb, pc);
        if (fabs(cr) <= 1e-12) continue;
        tri_area_sum += 0.5 * fabs(cr);
        const uint16_t v0 = (uint16_t)a, v1 = (uint16_t)(cr < 0.0 ? c : b), v2 = (uint16_t)(cr < 0.0 ? b : c);
        e_u[ne] = v0; e_v[ne] = v1; ++ne;
        e_u[ne] = v1; e_v[ne] = v2; ++ne;
        e_u[ne] = v2; e_v[ne] = v0; ++ne;
    }
    if (ne < 9u || tri_area_sum <= 1e-9) return 0;
    uint16_t next_v[256];
    for (uint32_t i = 0; i < area->vertex_count; ++i) next_v[i] = 0xFFFFu;
    uint32_t bcount = 0;
    uint16_t start = 0xFFFFu;
    for (uint32_t i = 0; i < ne; ++i) {
        bool has_twin = false;
        for (uint32_t j = 0; j < ne; ++j) {
            if (e_u[j] == e_v[i] && e_v[j] == e_u[i]) { has_twin = true; break; }
        }
        if (has_twin) continue;
        if (next_v[e_u[i]] != 0xFFFFu) return 0;  // non-manifold boundary vertex
        next_v[e_u[i]] = e_v[i];
        if (start == 0xFFFFu) start = e_u[i];
        ++bcount;
    }
    if (bcount < 4u || bcount > VR_LENS_MAX_RING || start == 0xFFFFu) return 0;
    uint32_t n = 0;
    uint16_t cur = start;
    do {
        if (n >= bcount) return 0;
        ring_out[n++] = cur;
        cur = next_v[cur];
        if (cur == 0xFFFFu) return 0;
    } while (cur != start);
    if (n != bcount) return 0;
    double ring_area = 0.0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t a = ring_out[i], b = ring_out[(i + 1u) % n];
        ring_area += (double)area->tangents_xy[2 * a] * (double)area->tangents_xy[2 * b + 1] -
                     (double)area->tangents_xy[2 * b] * (double)area->tangents_xy[2 * a + 1];
    }
    ring_area *= 0.5;
    if (ring_area <= 1e-9 || fabs(ring_area - tri_area_sum) > 1e-3 * tri_area_sum) return 0;
    return n;
}

static bool lens_line_intersect(const double a[2], const double b[2], const double c[2], const double d[2],
                                double out[2]) {
    const double ax = b[0] - a[0], ay = b[1] - a[1];
    const double cx = d[0] - c[0], cy = d[1] - c[1];
    const double denom = ax * cy - ay * cx;
    if (fabs(denom) <= 1e-12) return false;
    const double t = ((c[0] - a[0]) * cy - (c[1] - a[1]) * cx) / denom;
    out[0] = a[0] + t * ax;
    out[1] = a[1] + t * ay;
    return isfinite(out[0]) && isfinite(out[1]);
}

// Builds a tight CCW convex polygon of at most max_verts vertices strictly enclosing in_pts[0..in_n-1]
// (in y-up (u, 1-v) coordinates). Guarantees every input vertex remains inside or on the boundary.
static uint32_t lens_outer_enclosing_poly(const double (*in_pts)[2], uint32_t in_n, uint32_t max_verts,
                                          double (*out_pts)[2]) {
    if (in_n < 3u || in_n > VR_LENS_MAX_RING || max_verts < 4u) return 0;
    double sorted[VR_LENS_MAX_RING][2];
    memcpy(sorted, in_pts, in_n * sizeof sorted[0]);
    for (uint32_t i = 1u; i < in_n; ++i) {
        const double kx = sorted[i][0], ky = sorted[i][1];
        uint32_t j = i;
        while (j > 0u && (sorted[j - 1u][0] > kx || (sorted[j - 1u][0] == kx && sorted[j - 1u][1] > ky))) {
            sorted[j][0] = sorted[j - 1u][0];
            sorted[j][1] = sorted[j - 1u][1];
            --j;
        }
        sorted[j][0] = kx;
        sorted[j][1] = ky;
    }
    double hull[VR_LENS_MAX_RING * 2u][2];
    uint32_t k = 0;
    for (uint32_t i = 0; i < in_n; ++i) {
        while (k >= 2u && mask_cross2(hull[k - 2u], hull[k - 1u], sorted[i]) <= 1e-12) --k;
        hull[k][0] = sorted[i][0];
        hull[k][1] = sorted[i][1];
        ++k;
    }
    const uint32_t t = k + 1u;
    for (int32_t i = (int32_t)in_n - 2; i >= 0; --i) {
        while (k >= t && mask_cross2(hull[k - 2u], hull[k - 1u], sorted[i]) <= 1e-12) --k;
        hull[k][0] = sorted[i][0];
        hull[k][1] = sorted[i][1];
        ++k;
    }
    uint32_t n = k > 0u ? k - 1u : 0u;
    if (n < 3u || n > VR_LENS_MAX_RING) return 0;
    // Greedily merge edges by intersecting adjacent lines outward until n <= max_verts.
    while (n > max_verts) {
        double best_area = 1e30, best_x[2] = {0, 0};
        int32_t best_i = -1;
        for (uint32_t i = 0; i < n; ++i) {
            const double *p0 = hull[(i + n - 1u) % n], *p1 = hull[i];
            const double *p2 = hull[(i + 1u) % n], *p3 = hull[(i + 2u) % n];
            double x[2];
            if (!lens_line_intersect(p0, p1, p2, p3, x)) continue;
            if (mask_cross2(p1, p2, x) >= -1e-12) continue;  // must lie strictly outward of CCW edge p1->p2
            if ((x[0] - p1[0]) * (p1[0] - p0[0]) + (x[1] - p1[1]) * (p1[1] - p0[1]) < -1e-9) continue;
            if ((x[0] - p2[0]) * (p2[0] - p3[0]) + (x[1] - p2[1]) * (p2[1] - p3[1]) < -1e-9) continue;
            if (fabs(x[0] - 0.5) > 2.0 || fabs(x[1] - 0.5) > 2.0) continue;
            const double area = 0.5 * fabs(mask_cross2(p1, x, p2));
            if (area < best_area) {
                best_area = area;
                best_i = (int32_t)i;
                best_x[0] = x[0];
                best_x[1] = x[1];
            }
        }
        if (best_i < 0) break;
        const uint32_t bi = (uint32_t)best_i;
        if (bi + 1u < n) {
            hull[bi][0] = best_x[0];
            hull[bi][1] = best_x[1];
            memmove(&hull[bi + 1u], &hull[bi + 2u], (n - bi - 2u) * sizeof hull[0]);
        } else {
            hull[0][0] = best_x[0];
            hull[0][1] = best_x[1];
        }
        --n;
    }
    memcpy(out_pts, hull, n * sizeof out_pts[0]);
    return n;
}

static void lens_uv_centroid(const XrMaskArea *area, const float fov_tangents[4], float *cu_out, float *cv_out) {
    const float span_x = fov_tangents[1] - fov_tangents[0];
    const float span_y = fov_tangents[2] - fov_tangents[3];
    double area_sum = 0.0, su = 0.0, sv = 0.0;
    for (uint32_t i = 0; i + 2 < area->index_count; i += 3) {
        const uint32_t a = area->indices[i], b = area->indices[i + 1], c = area->indices[i + 2];
        if (a >= area->vertex_count || b >= area->vertex_count || c >= area->vertex_count) continue;
        const double ua = (area->tangents_xy[2 * a] - fov_tangents[0]) / span_x;
        const double va = (fov_tangents[2] - area->tangents_xy[2 * a + 1]) / span_y;
        const double ub = (area->tangents_xy[2 * b] - fov_tangents[0]) / span_x;
        const double vb = (fov_tangents[2] - area->tangents_xy[2 * b + 1]) / span_y;
        const double uc = (area->tangents_xy[2 * c] - fov_tangents[0]) / span_x;
        const double vc = (fov_tangents[2] - area->tangents_xy[2 * c + 1]) / span_y;
        const double tri_area = 0.5 * fabs((ub - ua) * (vc - va) - (vb - va) * (uc - ua));
        area_sum += tri_area;
        su += tri_area * (ua + ub + uc) / 3.0;
        sv += tri_area * (va + vb + vc) / 3.0;
    }
    if (area_sum > 1e-9) {
        *cu_out = (float)(su / area_sum);
        *cv_out = (float)(sv / area_sum);
    } else {
        *cu_out = 0.5f;
        *cv_out = 0.5f;
    }
}

static uint32_t lens_copy_ccw_indices(const XrMaskArea *area, uint16_t *indices) {
    uint32_t out_indices = 0;
    for (uint32_t i = 0; i + 2 < area->index_count; i += 3) {
        const uint32_t a = area->indices[i], b = area->indices[i + 1], c = area->indices[i + 2];
        if (a >= area->vertex_count || b >= area->vertex_count || c >= area->vertex_count) continue;
        const float *pa = &area->tangents_xy[2 * a], *pb = &area->tangents_xy[2 * b], *pc = &area->tangents_xy[2 * c];
        const double htri[3][2] = {{pa[0], pa[1]}, {pb[0], pb[1]}, {pc[0], pc[1]}};
        const bool clockwise = mask_cross2(htri[0], htri[1], htri[2]) < 0;
        indices[out_indices++] = (uint16_t)a;
        indices[out_indices++] = (uint16_t)(clockwise ? c : b);
        indices[out_indices++] = (uint16_t)(clockwise ? b : c);
    }
    return out_indices;
}

// Builds the padded enclosing polygon in y-up (u, 1-v) space for padded game/post HAM passes.
// For multi-triangle meshes (>= 6 tris), produces a tight <=12-vertex outer convex polygon (<=10 MWT triangles,
// strictly enclosing 100% of the 1.008x-padded visible ring while cutting quad-helper edges by ~70%).
static uint32_t lens_build_padded_poly(const XrMaskArea *area, const float fov_tangents[4],
                                       double (*uv_yup_out)[2], uint16_t *indices_out, uint32_t *index_count_out) {
    float cu = 0.5f, cv = 0.5f;
    lens_uv_centroid(area, fov_tangents, &cu, &cv);
    const double span_x = (double)fov_tangents[1] - (double)fov_tangents[0];
    const double span_y = (double)fov_tangents[2] - (double)fov_tangents[3];
    uint16_t ring[VR_LENS_MAX_RING];
    const uint32_t ring_n = lens_extract_boundary_ring(area, ring);
    if (ring_n >= 4u) {
        double scaled[VR_LENS_MAX_RING][2];
        for (uint32_t i = 0; i < ring_n; ++i) {
            const uint32_t vi = ring[i];
            const double u = ((double)area->tangents_xy[2 * vi] - (double)fov_tangents[0]) / span_x;
            const double v = ((double)fov_tangents[2] - (double)area->tangents_xy[2 * vi + 1]) / span_y;
            const double su = (double)cu + (u - (double)cu) * (double)VR_LENS_HAM_PAD_SCALE;
            const double sv = (double)cv + (v - (double)cv) * (double)VR_LENS_HAM_PAD_SCALE;
            scaled[i][0] = su;
            scaled[i][1] = 1.0 - sv;
        }
        const uint32_t outer_n = lens_outer_enclosing_poly(scaled, ring_n, VR_LENS_OUTER_MAX_VERTS, uv_yup_out);
        if (outer_n >= 3u) {
            uint16_t identity[VR_LENS_MAX_RING];
            for (uint32_t i = 0; i < outer_n; ++i) identity[i] = (uint16_t)i;
            const uint32_t ic = lens_triangulate_mwt(uv_yup_out, outer_n, identity, indices_out);
            if (ic >= 3u) {
                *index_count_out = ic;
                return outer_n;
            }
        }
    }
    return 0;
}

static const VrLensPaddedMesh *lens_padded_mesh(unsigned eye, const XrMaskArea *area, const float fov_tangents[4]) {
    VrLensPaddedMesh *newest = &lens_padded_meshes[eye][lens_padded_newest[eye]];
    bool same = newest->area == area;
    for (unsigned i = 0; i < 4 && same; ++i) same = fabsf(newest->fov_tangents[i] - fov_tangents[i]) < 1e-5f;
    if (same) return newest;
    if (!area || area->vertex_count == 0 || area->index_count < 3 || area->vertex_count > 65535 ||
        !lens_fov_valid(fov_tangents))
        return NULL;
    const unsigned slot = (lens_padded_newest[eye] + 1) % VR_LENS_MESHES;
    VrLensPaddedMesh *mesh = &lens_padded_meshes[eye][slot];

    double outer_uv[VR_LENS_MAX_RING][2];
    uint16_t outer_idx[VR_LENS_MAX_RING * 3u];
    uint32_t outer_ic = 0;
    const uint32_t outer_n = lens_build_padded_poly(area, fov_tangents, outer_uv, outer_idx, &outer_ic);
    const uint32_t vcount = outer_n ? outer_n : area->vertex_count;
    const uint32_t icount = outer_n ? outer_ic : area->index_count;

    VrLensVertex *vertices = realloc(mesh->vertices, vcount * sizeof *vertices);
    if (vertices) mesh->vertices = vertices;
    uint16_t *indices = realloc(mesh->indices, icount * sizeof *indices);
    if (indices) mesh->indices = indices;
    if (!vertices || !indices) return NULL;
    if (outer_n) {
        for (uint32_t i = 0; i < outer_n; ++i) {
            const float su = (float)outer_uv[i][0];
            const float sv = (float)(1.0 - outer_uv[i][1]);
            vertices[i] = (VrLensVertex){{su - 0.5f, 0.5f - sv}, {0, 0, 0, 1}, {su, sv}};
        }
        memcpy(indices, outer_idx, outer_ic * sizeof *indices);
        mesh->index_count = outer_ic;
    } else {
        float cu = 0.5f, cv = 0.5f;
        lens_uv_centroid(area, fov_tangents, &cu, &cv);
        const float span_x = fov_tangents[1] - fov_tangents[0];
        const float span_y = fov_tangents[2] - fov_tangents[3];
        for (uint32_t i = 0; i < area->vertex_count; ++i) {
            const float u = (area->tangents_xy[2 * i] - fov_tangents[0]) / span_x;
            const float v = (fov_tangents[2] - area->tangents_xy[2 * i + 1]) / span_y;
            const float su = cu + (u - cu) * VR_LENS_HAM_PAD_SCALE;
            const float sv = cv + (v - cv) * VR_LENS_HAM_PAD_SCALE;
            vertices[i] = (VrLensVertex){{su - 0.5f, 0.5f - sv}, {0, 0, 0, 1}, {su, sv}};
        }
        mesh->index_count = lens_copy_ccw_indices(area, indices);
    }
    mesh->area = area;
    memcpy(mesh->fov_tangents, fov_tangents, sizeof mesh->fov_tangents);
    mesh->vertex_count = vcount;
    mesh->version = ++lens_version;
    lens_padded_newest[eye] = slot;
    return mesh;
}

static const VrLensPostMesh *lens_post_mesh(unsigned eye, const XrMaskArea *area, const float fov_tangents[4]) {
    VrLensPostMesh *newest = &lens_post_meshes[eye][lens_post_newest[eye]];
    bool same = newest->area == area;
    for (unsigned i = 0; i < 4 && same; ++i) same = fabsf(newest->fov_tangents[i] - fov_tangents[i]) < 1e-5f;
    if (same) return newest;
    if (!area || area->vertex_count == 0 || area->index_count < 3 || area->vertex_count > 65535 ||
        !lens_fov_valid(fov_tangents))
        return NULL;
    const unsigned slot = (lens_post_newest[eye] + 1) % VR_LENS_MESHES;
    VrLensPostMesh *mesh = &lens_post_meshes[eye][slot];

    double outer_uv[VR_LENS_MAX_RING][2];
    uint16_t outer_idx[VR_LENS_MAX_RING * 3u];
    uint32_t outer_ic = 0;
    const uint32_t outer_n = lens_build_padded_poly(area, fov_tangents, outer_uv, outer_idx, &outer_ic);
    const uint32_t vcount = outer_n ? outer_n : area->vertex_count;
    const uint32_t icount = outer_n ? outer_ic : area->index_count;

    VrLensPostVertex *vertices = realloc(mesh->vertices, vcount * sizeof *vertices);
    if (vertices) mesh->vertices = vertices;
    uint16_t *indices = realloc(mesh->indices, icount * sizeof *indices);
    if (indices) mesh->indices = indices;
    if (!vertices || !indices) return NULL;
    if (outer_n) {
        for (uint32_t i = 0; i < outer_n; ++i) {
            const float su = (float)outer_uv[i][0];
            const float sv = (float)(1.0 - outer_uv[i][1]);
            vertices[i] = (VrLensPostVertex){{su * 2.0f - 1.0f, sv * 2.0f - 1.0f}};
        }
        memcpy(indices, outer_idx, outer_ic * sizeof *indices);
        mesh->index_count = outer_ic;
    } else {
        float cu = 0.5f, cv = 0.5f;
        lens_uv_centroid(area, fov_tangents, &cu, &cv);
        const float span_x = fov_tangents[1] - fov_tangents[0];
        const float span_y = fov_tangents[2] - fov_tangents[3];
        for (uint32_t i = 0; i < area->vertex_count; ++i) {
            const float u = (area->tangents_xy[2 * i] - fov_tangents[0]) / span_x;
            const float v = (fov_tangents[2] - area->tangents_xy[2 * i + 1]) / span_y;
            const float su = cu + (u - cu) * VR_LENS_HAM_PAD_SCALE;
            const float sv = cv + (v - cv) * VR_LENS_HAM_PAD_SCALE;
            vertices[i] = (VrLensPostVertex){{su * 2.0f - 1.0f, sv * 2.0f - 1.0f}};
        }
        mesh->index_count = lens_copy_ccw_indices(area, indices);
    }
    mesh->area = area;
    memcpy(mesh->fov_tangents, fov_tangents, sizeof mesh->fov_tangents);
    mesh->vertex_count = vcount;
    mesh->version = ++lens_version;
    lens_post_newest[eye] = slot;
    return mesh;
}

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
        if (hidden && eye_tag) lens_hidden_masked_tag = eye_tag;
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

bool vr_lens_visible_draw(uint64_t eye_tag, bool padded, VrLensDraw *out) {
    if (!eye_tag || !out) return false;
    const VrStereoFrame *stereo = pc_vr_stereo_frame_of(eye_tag);
    if (!stereo) return false;
    const unsigned eye = vr_eye_tag_eye(eye_tag);
    if (eye >= 2u) return false;
    const XrMaskArea *area = xr_runtime_mask_area(eye, false);
    if (!area) return false;
    const float *fov_tangents = stereo->eyes[eye].fov_tangents;
    if (!lens_fov_valid(fov_tangents)) return false;
    if (padded) {
        const VrLensPaddedMesh *mesh = lens_padded_mesh(eye, area, fov_tangents);
        if (!mesh || mesh->index_count < 3) return false;
        *out = (VrLensDraw){mesh->indices, mesh->index_count, (uint64_t)(uintptr_t)mesh->vertices,
                            mesh->vertex_count * sizeof *mesh->vertices, mesh->version};
        return true;
    }
    const VrLensMesh *mesh = lens_mesh(0, eye, false, area, NULL, fov_tangents);
    if (!mesh || mesh->index_count < 3) return false;
    *out = (VrLensDraw){mesh->indices, mesh->index_count, (uint64_t)(uintptr_t)mesh->vertices,
                        mesh->vertex_count * sizeof *mesh->vertices, mesh->version};
    return true;
}

bool vr_lens_post_draw(unsigned eye, const float fov_tangents[4], VrLensDraw *out) {
    if (eye >= 2u || !out || !lens_fov_valid(fov_tangents)) return false;
    const XrMaskArea *area = xr_runtime_mask_area(eye, false);
    if (!area) return false;
    const VrLensPostMesh *mesh = lens_post_mesh(eye, area, fov_tangents);
    if (!mesh || mesh->index_count < 3) return false;
    *out = (VrLensDraw){mesh->indices, mesh->index_count, (uint64_t)(uintptr_t)mesh->vertices,
                        mesh->vertex_count * sizeof *mesh->vertices, mesh->version};
    return true;
}

uint64_t vr_lens_hidden_masked_tag(void) { return lens_hidden_masked_tag; }

bool vr_lens_is_polygon(uint32_t layer_draw, uint64_t index_address, uint64_t index_count) {
    if (layer_draw & (PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_LENS_HIDDEN)) return true;
    if (!index_address) return false;
    return (index_address == lens_geometry[0].indices && index_count == lens_geometry[0].count) ||
           (index_address == lens_geometry[1].indices && index_count == lens_geometry[1].count);
}

void vr_lens_mask_reset(void) {
    memset(lens_geometry, 0, sizeof lens_geometry);
    memset(lens_axis_valid, 0, sizeof lens_axis_valid);
    lens_hidden_masked_tag = 0;
}
