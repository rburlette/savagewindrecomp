// Part of exec.c (D133): PC VR's HUD image (D057) and VR headers for exec.c's translation unit.
// Included where it stands by exec.c, so it compiles in exec.c's translation unit as before.
#include "vr_field_cloud_shader.h"
#include "vr_lens_program.h"
#include "vr_lens_mask.h"
#include "vr_fs_ham.h"
#include "vr_eyes.h"
#include "vr_vrs.h"
#include "../pc_vr_command_tags.h"
#include "../../hle/pc_vr_stereo.h"
#include "../../xr/xr_vulkan.h"
#include "../../pc_vr_tooling.h"
#include "../../pc_vr_hud.h"
#include "../../pc_vr_eye_size.h"

extern VkImageView vk_black_view(void);  // (textures.c vr_textures_eye_scale.inc)
extern const TexBackend *vk_tex_existing(const NvnTexture *texture);  // (textures.c vr_textures_eye_scale.inc)

// D048: the eye-image producer's state (vr_eyes.c). Defined here in exec.c's translation unit so per-draw hooks read
// it directly (vr_eyes.h) and vr_hud_pass_color0 renders flat HUD directly into the active slot's cropped sRGB image.
VrEyes vr_eyes;

// PC VR, D057: flat HUD draws render directly into the active VrEyeSlot::image[2] (VK_FORMAT_R8G8B8A8_SRGB, cropped
// to the 16:9 HUD quad rect capped at 1920x1080) with premultiplied coverage in alpha (vr_hud_blend). Right-half flat
// HUD duplicates are skipped before begin_pass.
// Backdrop snapshot (prior HUD dialogs like ShopInfo_00/DoCommand_00, R8G8B8A8_SRGB) and R8 keep-mask for edge-mask
// panes (MainShortCut_00/ShopBtnList20_00 P_CaptureMask_*), allocated lazily at vr_eyes.hud_width x vr_eyes.hud_height.
typedef struct {
    int state;  // 0 not allocated, 1 ready, -1 off (allocation failed)
    VkImage image;
    VmaAllocation memory;
    VkImageView view;
    uint32_t width, height;
    uint64_t drawn;  // renderer_present_count() + 1 of the frame that last wrote it
} VrHudAuxImage;
static VrHudAuxImage vr_hud_backdrop, vr_hud_mask;
// vr_draw_to_hud_image: the draw being recorded goes to the active slot's HUD image (set per draw by draw_'s routing,
// cleared after its begin_pass), so begin_pass opens a pass into slot->view[2]. vr_pass_to_hud_image: the open pass
// draws into slot->view[2] (set per pass by begin_pass; read by draw_ for vr_hud_blend, viewport crop, and split).
// vr_draw_to_hud_mask / vr_pass_to_hud_mask: the same for a mask draw that restores vr_hud_backdrop instead of erasing.
// vr_draw_to_eye / vr_pass_to_eye: 0 or 1 when eye placement or world-HUD/fade renders directly into slot->view[eye]
// (R8G8B8A8_SRGB) instead of the shared side-by-side combined target; -1 otherwise.
static bool vr_draw_to_hud_image, vr_pass_to_hud_image;
static bool vr_draw_to_hud_mask, vr_pass_to_hud_mask;
static int vr_draw_to_eye = -1, vr_pass_to_eye = -1;
static int vr_draw_vrs_eye = -1, vr_pass_vrs_eye = -1;
static float vr_draw_vrs_fov[4], vr_pass_vrs_fov[4];
static bool vr_pass_vrs_active;

static inline bool vr_ham_passes_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("SAVAGEWIND_PC_VR_NO_HAM_PASSES");
        enabled = !(env && atoi(env) != 0);
    }
    return enabled != 0;
}

// Per-draw Hidden-Area Mask (HAM) state for unmasked full-screen game passes (vr_fs_ham.h):
// prepared in vr_ham_draw_prepare() before begin_pass(), cleared via LOAD_OP_CLEAR in vr_ham_pass_clear_apply()
// (or via vkCmdClearAttachments in vr_ham_after_begin_pass() when a prior clear() already opened the pass),
// and substituted into draw_'s index/vertex path via vr_ham_draw_mesh().
static struct {
    bool pending, ready;
    VrFsHamAction action;
    VrLensDraw lens;
    uint32_t rt_w, rt_h;
    uint64_t hits[4], open_hits[4], total;
} vr_draw_ham;

static void vr_ham_note_hit(bool open_pass) {
    const VrFsHamKind kind = vr_draw_ham.action.kind;
    if ((unsigned)kind >= 4u) return;
    const uint64_t n = ++vr_draw_ham.hits[kind];
    if (open_pass) ++vr_draw_ham.open_hits[kind];
    const uint64_t total = ++vr_draw_ham.total;
    if (n == 1) {
        const char *via = (!vr_draw_ham.action.clear_color0 && !vr_draw_ham.action.clear_depth)
            ? "no_clear" : (open_pass ? "clear_attachments" : "load_op_clear");
        LOG("[pc-vr-ham] first game pass masked: %s %ux%u padded=%d via=%s\n",
            vr_fs_ham_kind_name(kind), vr_draw_ham.rt_w, vr_draw_ham.rt_h,
            (int)vr_draw_ham.action.padded, via);
    }
    else if (total >= 16384 && !(total & (total - 1)))
        LOG("[pc-vr-ham] game passes masked=%llu (lin_depth=%llu down_depth=%llu[in_pass=%llu] mat_depth=%llu)\n",
            (unsigned long long)total,
            (unsigned long long)vr_draw_ham.hits[VR_FS_HAM_LIN_DEPTH],
            (unsigned long long)vr_draw_ham.hits[VR_FS_HAM_DOWN_DEPTH],
            (unsigned long long)vr_draw_ham.open_hits[VR_FS_HAM_DOWN_DEPTH],
            (unsigned long long)vr_draw_ham.hits[VR_FS_HAM_MAT_DEPTH]);
}

static __attribute__((noinline)) void vr_ham_pass_clear_apply_slow(VkRenderingAttachmentInfo *ca, uint32_t ncolor,
                                                                   int mvec_slot, VkRenderingAttachmentInfo *da,
                                                                   bool has_d) {
    vr_draw_ham.pending = false;
    vr_draw_ham.ready = false;
    const VrFsHamAction *a = &vr_draw_ham.action;
    if (a->clear_color0 && (!ncolor || !ca[0].imageView || mvec_slot == 0)) return;
    if (a->clear_depth && (!has_d || !da || !da->imageView)) return;
    if (a->clear_color0) {
        ca[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca[0].clearValue.color = (VkClearColorValue){.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
    }
    if (a->clear_depth) {
        da->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        da->clearValue.depthStencil.depth = 0.0f;
    }
    vr_draw_ham.ready = true;
    vr_ham_note_hit(false);
}

static inline void vr_ham_pass_clear_apply(VkRenderingAttachmentInfo *ca, uint32_t ncolor, int mvec_slot,
                                           VkRenderingAttachmentInfo *da, bool has_d) {
    if (__builtin_expect(!vr_draw_ham.pending, 1)) return;
    vr_ham_pass_clear_apply_slow(ca, ncolor, mvec_slot, da, has_d);
}

static bool vr_hud_alloc_image(VrHudAuxImage *target, uint32_t width, uint32_t height, VkFormat format,
                               VkImageUsageFlags usage, VkCommandBuffer commands) {
    if (target->state < 0) return false;
    if (target->image && target->width == width && target->height == height) return true;
    if (target->image) {
        vk_defer_view(target->view);
        vk_defer_image(target->image, target->memory);
    }
    memset(target, 0, sizeof *target);
    target->state = -1;
    VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                    .imageType = VK_IMAGE_TYPE_2D,
                                    .format = format,
                                    .extent = {width, height, 1},
                                    .mipLevels = 1,
                                    .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage = usage};
    VmaAllocationCreateInfo memory_info = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage image;
    VmaAllocation memory;
    if (vmaCreateImage(g_vk.vma, &image_info, &memory_info, &image, &memory, NULL) != VK_SUCCESS) return false;
    VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    if (vkCreateImageView(g_vk.dev, &view_info, NULL, &view) != VK_SUCCESS) {
        vmaDestroyImage(g_vk.vma, image, memory);
        return false;
    }
    vk_image_init_layout(commands, image, VK_IMAGE_ASPECT_COLOR_BIT);
    *target = (VrHudAuxImage){.state = 1, .image = image, .memory = memory, .view = view,
                              .width = width, .height = height};
    return true;
}

static bool vr_hud_backdrop_target(VkCommandBuffer commands) {
    if (!vr_eyes.hud_width || !vr_eyes.hud_height) return false;
    return vr_hud_alloc_image(&vr_hud_backdrop, vr_eyes.hud_width, vr_eyes.hud_height, VK_FORMAT_R8G8B8A8_SRGB,
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, commands);
}

static bool vr_hud_mask_target(VkCommandBuffer commands) {
    if (!vr_eyes.hud_width || !vr_eyes.hud_height) return false;
    return vr_hud_alloc_image(&vr_hud_mask, vr_eyes.hud_width, vr_eyes.hud_height, VK_FORMAT_R8_UNORM,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, commands);
}

static inline void vr_screen_capture_note_clear(NvnTexture *target) {
    if (target && target->backend) ((TexBackend *)target->backend)->vr_screen_capture = false;
}

static inline bool vr_vrs_fov_matches(const float a[4], const float b[4]) {
    return fabsf(a[0] - b[0]) <= 1e-4f && fabsf(a[1] - b[1]) <= 1e-4f &&
           fabsf(a[2] - b[2]) <= 1e-4f && fabsf(a[3] - b[3]) <= 1e-4f;
}

static inline bool vr_hud_pass_matches(void) {
    return vr_pass_to_hud_image == vr_draw_to_hud_image && vr_pass_to_hud_mask == vr_draw_to_hud_mask &&
           vr_pass_to_eye == vr_draw_to_eye && vr_pass_vrs_eye == vr_draw_vrs_eye &&
           (vr_pass_vrs_eye < 0 || vr_vrs_fov_matches(vr_pass_vrs_fov, vr_draw_vrs_fov));
}

static inline void vr_hud_pass_sync(void) {
    vr_pass_to_hud_image = vr_draw_to_hud_image;
    vr_pass_to_hud_mask = vr_draw_to_hud_mask;
    vr_pass_to_eye = vr_draw_to_eye;
    vr_pass_vrs_eye = vr_draw_vrs_eye;
    if (vr_pass_vrs_eye >= 0) memcpy(vr_pass_vrs_fov, vr_draw_vrs_fov, sizeof vr_pass_vrs_fov);
    vr_pass_vrs_active = false;
}

static inline bool vr_pass_redirected(void) {
    return vr_pass_to_hud_image || vr_pass_to_hud_mask || vr_pass_to_eye >= 0;
}

#ifdef VK_KHR_fragment_shading_rate
static void vr_vrs_pass_attach(uint32_t width, uint32_t height, uint32_t samples, int nlinear, int nblock,
                               VkRenderingFragmentShadingRateAttachmentInfoKHR *fsr, VkRenderingInfo *ri) {
    vr_pass_vrs_active = false;
    if (vr_pass_vrs_eye < 0 || !g_vk.vrs || samples != 1 || nlinear || nblock || vr_pass_redirected() ||
        !width || !height)
        return;
    const VkImageView view = vr_vrs_image_view((unsigned)vr_pass_vrs_eye, width, height, vr_pass_vrs_fov);
    if (!view) return;
    *fsr = (VkRenderingFragmentShadingRateAttachmentInfoKHR){
        .sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
        .pNext = ri->pNext,
        .imageView = view,
        .imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        .shadingRateAttachmentTexelSize = g_vk.vrs_texel_size,
    };
    ri->pNext = fsr;
    vr_pass_vrs_active = true;
}
#endif

static inline bool vr_capture_needs_aspect_crop(void) {
    return output_capture_needs_aspect_crop(pc_vr_enabled(), vr_eyes.frame.placement_seen);
}

// Applies the guest-to-direct-target viewport/scissor/rscale transform when the active pass renders directly into a
// per-eye slot image (shifting right-half guest coordinates into [0..eye_width]) or the cropped HUD image/mask.
static inline void vr_hud_viewport_apply(float *vp_sx, float *vp_sy, float *vp_ox, float *vp_oy) {
    if (vr_pass_to_eye >= 0) {
        if (st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->width && st.rt.color[0]->height) {
            *vp_sx = (float)((double)vr_eyes.width / ((double)st.rt.color[0]->width * 0.5));
            *vp_sy = (float)((double)vr_eyes.height / (double)st.rt.color[0]->height);
        }
        *vp_ox = vr_pass_to_eye == 1 ? -(float)vr_eyes.width : 0.0f;
        *vp_oy = 0.0f;
        return;
    }
    if (!vr_pass_to_hud_image && !vr_pass_to_hud_mask) return;
    vr_eyes_hud_transform(vr_eyes.hud_width, vr_eyes.hud_height, vr_eyes.hud_centred, vp_sx, vp_sy, vp_ox, vp_oy);
}

// Redirects color attachment 0 directly into VrEyeSlot::view[0..1] (per-eye sRGB), VrEyeSlot::view[2] (cropped HUD
// sRGB), or vr_hud_mask (R8_UNORM) when the current pass is a PC VR direct-target pass. Returns true when redirected
// and writes the redirected attachment extent into *extent_width / *extent_height for renderArea.
static bool vr_hud_pass_color0(TexBackend *target_backend, VkCommandBuffer commands,
                               VkRenderingAttachmentInfo *attachment, VkFormat *color_format,
                               uint32_t *extent_width, uint32_t *extent_height) {
    VrEyeSlot *slot = NULL;
    if (vr_pass_to_eye >= 0) {
        slot = vr_eyes_claim_eye(target_backend, (unsigned)vr_pass_to_eye, commands);
        if (!slot) vr_pass_to_eye = -1;
    } else if (vr_pass_to_hud_image) {
        slot = vr_eyes_claim_hud(target_backend, commands);
        if (!slot) vr_pass_to_hud_image = false;
    }
    if (vr_pass_to_hud_mask && (!vr_eyes.filling || !vr_hud_mask_target(commands))) vr_pass_to_hud_mask = false;
    if (vr_pass_to_eye < 0 && !vr_pass_to_hud_image && !vr_pass_to_hud_mask) return false;
    attachment->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    attachment->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (vr_pass_to_eye >= 0) {
        const unsigned eye = (unsigned)vr_pass_to_eye;
        attachment->imageView = slot->view[eye];
        pass_barrier_note_image(slot->image[eye], VK_IMAGE_ASPECT_COLOR_BIT);
        if (!(slot->eyes_drawn & (1u << eye))) {
            attachment->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment->clearValue.color = (VkClearColorValue){.float32 = {0.0f, 0.0f, 0.0f, 1.0f}};
            slot->eyes_drawn |= (uint8_t)(1u << eye);
        }
        vr_eyes.combined_synced = false;
        *color_format = VK_FORMAT_R8G8B8A8_SRGB;
        *extent_width = vr_eyes.width;
        *extent_height = vr_eyes.height;
    } else if (vr_pass_to_hud_mask) {
        attachment->imageView = vr_hud_mask.view;
        pass_barrier_note_image(vr_hud_mask.image, VK_IMAGE_ASPECT_COLOR_BIT);
        attachment->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment->clearValue.color = (VkClearColorValue){.float32 = {1.0f, 1.0f, 1.0f, 1.0f}};
        *color_format = VK_FORMAT_R8_UNORM;
        *extent_width = vr_hud_mask.width;
        *extent_height = vr_hud_mask.height;
    } else {
        attachment->imageView = slot->view[2];
        pass_barrier_note_image(slot->image[2], VK_IMAGE_ASPECT_COLOR_BIT);
        if (!slot->hud) {
            attachment->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment->clearValue.color = (VkClearColorValue){.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
            slot->hud = true;
        }
        *color_format = VK_FORMAT_R8G8B8A8_SRGB;
        *extent_width = vr_eyes.hud_width;
        *extent_height = vr_eyes.hud_height;
    }
    return true;
}
