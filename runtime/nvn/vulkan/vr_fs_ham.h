// PC VR renderer: Hidden-Area Mask (HAM) classification for BOTW 1.9.0's unmasked 3-vertex full-screen eye passes.
//
// Labo VR masks its lens-quad passes (48-index polygon) and opaque scene depth pre-pass (hidden depth mask at z = 0),
// but leaves three full-screen 3-vertex VrLensVertex passes unmasked (~0.56 ms/frame on RTX 3060 Laptop):
//  - 12830618e610fcbb (4x/fr, 800x900 R32F/R16F): linearizes scene depth; outputs exact 0.0f where hidden depth = 0.
//  - c93c917911a2356d (4x/fr, 400x450 R32F + D32F): downsamples & linearizes depth; outputs exact 0.0f color & depth.
//  - 2be2b4c654bc45c0 (6x/fr, 800x900 & 400x450 D16): copies masked G-buffer material ID into D16; outputs exact 0.0f
//    where hidden G-buffer RT0 = 0, preserving Early-Z/ZCull rejection across all downstream deferred lighting passes.
//
// On VK_IMAGE_LAYOUT_GENERAL color targets (NVIDIA IMR), per-frame LOAD_OP_CLEAR expands to a full-screen ROP fill
// that costs more than the masked pixel savings, so lin_depth and down_depth omit the per-frame clear and render the
// 1.008x outer-enclosing 12-gon (all downstream consumers stay inside the exact visible polygon). mat_depth clears D16
// to 0.0f via LOAD_OP_CLEAR on full-res 800x900 (exact MWT visible polygon) and half-res depth-only passes (padded
// 12-gon), skipping the tiny half-res 6-MRT variant where D16 clear overhead outweighed the cut.
// SAVAGEWIND_PC_VR_NO_HAM_PASSES=1 disables HAM masking on both game passes and PC VR post passes (A/B opt-out).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define VR_FS_HAM_HASH_LIN_DEPTH   UINT64_C(0x12830618e610fcbb)
#define VR_FS_HAM_HASH_DOWN_DEPTH  UINT64_C(0xc93c917911a2356d)
#define VR_FS_HAM_HASH_MAT_DEPTH   UINT64_C(0x2be2b4c654bc45c0)

#define VR_FS_HAM_RS_EYE           0x80u
#define VR_FS_HAM_VERTEX_STRIDE    32u
#define VR_FS_HAM_PAD_THRESHOLD    700u

typedef enum {
    VR_FS_HAM_NONE = 0,
    VR_FS_HAM_LIN_DEPTH,
    VR_FS_HAM_DOWN_DEPTH,
    VR_FS_HAM_MAT_DEPTH,
} VrFsHamKind;

typedef struct {
    VrFsHamKind kind;
    bool clear_color0;  // clear color attachment 0 to (0, 0, 0, 0) before the masked draw
    bool clear_depth;   // clear depth attachment to 0.0f before the masked draw
    bool padded;        // use VR_LENS_HAM_PAD_SCALE (1.008f) for sub-full-res (<700) targets
} VrFsHamAction;

typedef struct {
    uint64_t fs_hash;
    bool indexed;
    uint32_t mode;            // NVN primitive mode (4 = triangles)
    uint32_t count;           // index count (3 = full-screen triangle)
    uint32_t vs_attr_mask;    // pr->vi->attr_mask (0x3 = pos + uv)
    uint32_t stream0_stride;  // st.stream[0][0] (must equal sizeof(VrLensVertex) == 32)
    uint32_t stream0_div;     // st.stream[0][1] (must be 0)
    bool attrs_stream0;       // attributes 0 and 1 are enabled and bound to stream 0
    int fs_ntex;              // pr->fi->ntex (must be 1)
    uint32_t fs_out_mask;     // pr->fi->out_mask
    bool fs_writes_depth;     // pr->fi->writes_depth
    bool fs_uses_discard;     // pr->fi->uses_discard
    int ncolor;               // st.rt.ncolor
    bool has_color0;
    uint32_t color0_format;   // NVN format (0x0a R32F, 0x05 R16F)
    uint8_t color0_rs_group;  // vk_texture_scale_group(color0) (0x80 = RS_EYE)
    bool color0_ok;           // 2D, 1x MSAA, non-linear-RT, level 0, layer 0
    uint32_t color0_w, color0_h;
    bool has_depth;
    uint32_t depth_format;    // NVN format (0x34 D32F, 0x32 D16_UNORM)
    uint8_t depth_rs_group;   // vk_texture_scale_group(depth) (0x80 = RS_EYE)
    bool depth_ok;            // 2D, 1x MSAA, level 0, layer 0
    uint32_t depth_w, depth_h;
    uint32_t color_state0;    // st.color_state[0] (bit 0 = blend enable on color0)
    uint32_t channel_mask;    // st.channel_mask (4 bits per color attachment)
    uint8_t ds_test;          // st.ds[0]
    uint8_t ds_write;         // st.ds[1]
    uint8_t ds_func;          // st.ds[2] (8 = ALWAYS)
    uint8_t ds_stencil;       // st.ds[3]
    float vp[4];              // st.viewport[0]
    int32_t scissor[4];       // st.scissor[0]
} VrFsHamQuery;

static inline bool vr_fs_ham_is_candidate_hash(uint64_t fs_hash) {
    return fs_hash == VR_FS_HAM_HASH_LIN_DEPTH ||
           fs_hash == VR_FS_HAM_HASH_DOWN_DEPTH ||
           fs_hash == VR_FS_HAM_HASH_MAT_DEPTH;
}

static inline const char *vr_fs_ham_kind_name(VrFsHamKind kind) {
    switch (kind) {
    case VR_FS_HAM_LIN_DEPTH:  return "lin_depth";
    case VR_FS_HAM_DOWN_DEPTH: return "down_depth";
    case VR_FS_HAM_MAT_DEPTH:  return "mat_depth";
    default:                   return "none";
    }
}

static inline bool vr_fs_ham_classify(const VrFsHamQuery *q, VrFsHamAction *out) {
    if (!out) return false;
    *out = (VrFsHamAction){0};
    if (!q || !vr_fs_ham_is_candidate_hash(q->fs_hash)) return false;
    if (!q->indexed || q->mode != 4u || q->count != 3u) return false;
    if (q->vs_attr_mask != 0x3u || !q->attrs_stream0 ||
        q->stream0_stride != VR_FS_HAM_VERTEX_STRIDE || q->stream0_div != 0u)
        return false;
    if (q->fs_ntex != 1 || q->fs_uses_discard || q->ds_stencil != 0u) return false;

    uint32_t rt_w = 0, rt_h = 0;
    VrFsHamKind kind = VR_FS_HAM_NONE;
    bool clear_color0 = false, clear_depth = false, padded = false;

    if (q->fs_hash == VR_FS_HAM_HASH_LIN_DEPTH) {
        if (q->fs_writes_depth || q->fs_out_mask != 0xFu) return false;
        if (q->ncolor != 1 || !q->has_color0 || !q->color0_ok || q->color0_rs_group != VR_FS_HAM_RS_EYE) return false;
        if (q->color0_format != 0x0au && q->color0_format != 0x05u) return false;
        if ((q->color_state0 & 1u) != 0u || (q->channel_mask & 0xFu) != 0xFu) return false;
        if (q->ds_test != 0u) return false;
        rt_w = q->color0_w;
        rt_h = q->color0_h;
        kind = VR_FS_HAM_LIN_DEPTH;
        // Skip per-frame LOAD_OP_CLEAR on VK_IMAGE_LAYOUT_GENERAL color targets (full-screen ROP write outweighs
        // the pixel cut); use the 10-triangle padded outer polygon (~6 px guard band) since all consumers stay inside
        // the exact visible area.
        padded = true;
    } else if (q->fs_hash == VR_FS_HAM_HASH_DOWN_DEPTH) {
        if (!q->fs_writes_depth || q->fs_out_mask != 0xFu) return false;
        if (q->ncolor != 1 || !q->has_color0 || !q->color0_ok || q->color0_rs_group != VR_FS_HAM_RS_EYE) return false;
        if (q->color0_format != 0x0au && q->color0_format != 0x05u) return false;
        if (!q->has_depth || !q->depth_ok || q->depth_rs_group != VR_FS_HAM_RS_EYE || q->depth_format != 0x34u)
            return false;
        if (q->color0_w != q->depth_w || q->color0_h != q->depth_h) return false;
        if ((q->color_state0 & 1u) != 0u || (q->channel_mask & 0xFu) != 0xFu) return false;
        if (q->ds_test != 1u || q->ds_write != 1u || q->ds_func != 8u) return false;
        rt_w = q->color0_w;
        rt_h = q->color0_h;
        kind = VR_FS_HAM_DOWN_DEPTH;
        padded = true;
    } else if (q->fs_hash == VR_FS_HAM_HASH_MAT_DEPTH) {
        if (!q->fs_writes_depth || q->fs_out_mask != 0u) return false;
        if (!q->has_depth || !q->depth_ok || q->depth_rs_group != VR_FS_HAM_RS_EYE || q->depth_format != 0x32u)
            return false;
        if (q->channel_mask != 0u) return false;
        if (q->ds_test != 1u || q->ds_write != 1u || q->ds_func != 8u) return false;
        rt_w = q->depth_w;
        rt_h = q->depth_h;
        // Skip the tiny half-res 6-MRT pass (0.070 ms total) where D16 LOAD_OP_CLEAR alongside 6 color attachments
        // costs more than the pixel cut; keep full-res 800x900 (where D16 clear feeds 9 full-res deferred passes)
        // and half-res depth-only passes.
        if ((rt_w < VR_FS_HAM_PAD_THRESHOLD || rt_h < VR_FS_HAM_PAD_THRESHOLD) && q->ncolor > 0) return false;
        kind = VR_FS_HAM_MAT_DEPTH;
        clear_depth = true;
        padded = (rt_w < VR_FS_HAM_PAD_THRESHOLD || rt_h < VR_FS_HAM_PAD_THRESHOLD);
    } else {
        return false;
    }

    if (!rt_w || !rt_h) return false;
    const float vp_w_diff = q->vp[2] - (float)rt_w;
    const float vp_h_diff = q->vp[3] - (float)rt_h;
    if (q->vp[0] != 0.0f || q->vp[1] != 0.0f ||
        vp_w_diff < -1.0f || vp_w_diff > 1.0f ||
        vp_h_diff < -1.0f || vp_h_diff > 1.0f)
        return false;
    if (q->scissor[0] > 0 || q->scissor[1] > 0 ||
        (int64_t)q->scissor[0] + (int64_t)q->scissor[2] < (int64_t)rt_w ||
        (int64_t)q->scissor[1] + (int64_t)q->scissor[3] < (int64_t)rt_h)
        return false;

    out->kind = kind;
    out->clear_color0 = clear_color0;
    out->clear_depth = clear_depth;
    out->padded = padded;
    return true;
}
