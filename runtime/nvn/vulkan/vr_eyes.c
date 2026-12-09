// PC VR renderer: the eye-image producer (D048 onward). Its life cycle, threading, image ownership and each function's
// preconditions: vr_eyes.h. Moved here from exec.c; the bodies are exec.c's.
#include <SDL3/SDL_timer.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "record.h"
#include "vr_eyes.h"
#include "../renderer.h"
#include "../../pc_vr.h"
#include "../../pc_vr_hud.h"
#include "../../xr/xr_vulkan.h"

uint64_t renderer_present_count(void);  // (device.c) the presents so far: the frame being recorded is this plus one
void renderer_submit(void);             // (exec.c) submits the commands recorded so far

// ------------------------------------------------------------------------------- VR eye images: owned images
// Runs on the XR owner thread once its copy of the slot's images completed (or here, when an offer is not taken):
// hands the slot back.
static void vr_eye_slot_release(void *context) {
    atomic_store_explicit(&((VrEyeSlot *)context)->busy, false, memory_order_release);
}

// Arms the producer on first use. Off (for good) when the GPU cannot blit A2B10G10R10 into sRGB RGBA8 or render into it.
static bool vr_eyes_configure(void) {
    if (vr_eyes.state) return vr_eyes.state > 0;
    vr_eyes.state = -1;
    VkFormatProperties source, target;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &source);
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R8G8B8A8_SRGB, &target);
    const VkFormatFeatureFlags target_need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    if (!(source.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
        (target.optimalTilingFeatures & target_need) != target_need) {
        LOG("[pc-vr-eyes] producer disabled: A2B10G10R10 blit or sRGB RGBA8 blended rendering unsupported\n");
        return false;
    }
    // Rows in the window present's order.
    vr_eyes.flip = renderer_origin_lower_left();
    // The final image holds linear values: the game's lens pass writes it to the display through an sRGB view.
    // Direct sRGB rendering (and fallback blitting) encodes them, which also keeps dark tones' precision in 8 bits.
    vr_eyes.state = 1;
    LOG("[pc-vr-eyes] producer armed source=direct-eye-slots slots=%u format=R8G8B8A8_SRGB encode=linear-to-srgb row_flip=%d\n",
        (unsigned)VR_EYE_SLOTS, vr_eyes.flip);
    return true;
}

// Allocates the slot's three images (both eyes at width x height, cropped HUD at hud_width x hud_height) and their
// color-attachment views, if it has none yet.
static bool vr_eye_slot_images(VrEyeSlot *slot, VkCommandBuffer commands) {
    if (slot->image[0]) return true;
    for (unsigned i = 0; i < 3; ++i) {
        const bool is_hud = i == 2;
        VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_SRGB,
            .extent = {is_hud ? vr_eyes.hud_width : vr_eyes.width, is_hud ? vr_eyes.hud_height : vr_eyes.height, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        VmaAllocationCreateInfo memory_info = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
#ifdef VK_EXT_memory_priority
        if (g_vk.memory_priority) memory_info.priority = 1.0f;
#endif
        if (vmaCreateImage(g_vk.vma, &image_info, &memory_info, &slot->image[i], &slot->memory[i], NULL) !=
            VK_SUCCESS) {
            // (the images made so far were never recorded into: they can go at once)
            for (unsigned made = 0; made < i; ++made) vmaDestroyImage(g_vk.vma, slot->image[made], slot->memory[made]);
            memset(slot->image, 0, sizeof slot->image);
            memset(slot->memory, 0, sizeof slot->memory);
            return false;
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = slot->image[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_SRGB,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(g_vk.dev, &view_info, NULL, &slot->view[i]) != VK_SUCCESS) {
            for (unsigned made = 0; made < i; ++made) vkDestroyImageView(g_vk.dev, slot->view[made], NULL);
            for (unsigned made = 0; made < 3; ++made) vmaDestroyImage(g_vk.vma, slot->image[made], slot->memory[made]);
            memset(slot->image, 0, sizeof slot->image);
            memset(slot->memory, 0, sizeof slot->memory);
            memset(slot->view, 0, sizeof slot->view);
            return false;
        }
    }
    for (unsigned i = 0; i < 3; ++i) vk_image_init_layout(commands, slot->image[i], VK_IMAGE_ASPECT_COLOR_BIT);
    return true;
}

// ----------------------------------------------------------------------------------- VR eye images: the per-frame copy
// Desired per-eye output dimensions: OpenXR runtime target (pc_vr_eye_size) when available, else combined's half.
static bool vr_eyes_target_size(const TexBackend *combined, uint32_t *out_width, uint32_t *out_height) {
    unsigned eye_w = 0, eye_h = 0;
    if (pc_vr_eye_size(&eye_w, &eye_h) && eye_w && eye_h) {
        *out_width = (uint32_t)eye_w;
        *out_height = (uint32_t)eye_h;
        return true;
    }
    if (!combined || !combined->width || !combined->height) return false;
    *out_width = combined->width / 2;
    *out_height = combined->height;
    return *out_width != 0 && *out_height != 0;
}

// Arms the producer, handles any eye or HUD size change while no slot is held, and claims a free slot into
// vr_eyes.filling (with slot->hud and slot->eyes_drawn cleared). Shared by direct eye/HUD claims and capture claim.
static VrEyeSlot *vr_eyes_claim_slot(const TexBackend *combined) {
    if (!vr_eyes_configure()) return NULL;
    uint32_t half_width = 0, height = 0;
    if (!vr_eyes_target_size(combined, &half_width, &height)) return NULL;
    const bool centred = pc_vr_ui_centred();
    uint32_t hud_width = 0, hud_height = 0;
    vr_eyes_hud_size(half_width, height, centred, &hud_width, &hud_height);
    if (half_width != vr_eyes.width || height != vr_eyes.height || hud_width != vr_eyes.hud_width ||
        hud_height != vr_eyes.hud_height || centred != vr_eyes.hud_centred) {
        // A window resize (or UI parallax change) rescales the owned images. Reallocate only while XR holds none.
        for (unsigned i = 0; i < VR_EYE_SLOTS; ++i) {
            if (atomic_load(&vr_eyes.slots[i].busy)) {
                ++vr_eyes.busy_skips;
                return NULL;
            }
        }
        for (unsigned i = 0; i < VR_EYE_SLOTS; ++i) {
            VrEyeSlot *slot = &vr_eyes.slots[i];
            for (unsigned view_index = 0; view_index < 3; ++view_index)
                if (slot->view[view_index]) vk_defer_view(slot->view[view_index]);
            for (unsigned image = 0; slot->image[0] && image < 3; ++image)
                vk_defer_image(slot->image[image], slot->memory[image]);
            memset(slot->image, 0, sizeof slot->image);
            memset(slot->memory, 0, sizeof slot->memory);
            memset(slot->view, 0, sizeof slot->view);
        }
        if (vr_eyes.width) ++vr_eyes.resized;
        vr_eyes.width = half_width;
        vr_eyes.height = height;
        vr_eyes.hud_width = hud_width;
        vr_eyes.hud_height = hud_height;
        vr_eyes.hud_centred = centred;
        LOG("[pc-vr-eyes] direct targets eye=%ux%u hud=%ux%u format=R8G8B8A8_SRGB centred=%d\n",
            half_width, height, hud_width, hud_height, centred);
    }
    // Claim a slot the XR owner does not hold (images are allocated lazily on first use).
    for (unsigned i = 0; i < VR_EYE_SLOTS && !vr_eyes.filling; ++i) {
        bool expected = false;
        if (atomic_compare_exchange_strong(&vr_eyes.slots[i].busy, &expected, true)) {
            vr_eyes.filling = &vr_eyes.slots[i];
            vr_eyes.filling->eyes_drawn = 0;
            vr_eyes.filling->hud = false;
            vr_eyes.combined_synced = false;
        }
    }
    if (!vr_eyes.filling) {
        ++vr_eyes.busy_skips;
        return NULL;
    }
    return vr_eyes.filling;
}

VrEyeSlot *vr_eyes_claim_eye(const TexBackend *final_image, unsigned eye, VkCommandBuffer commands) {
    if (!final_image || eye >= 2 || !vr_eyes_configure() || vr_eyes.flip) return NULL;
    const uint64_t present = renderer_present_count() + 1;
    if (vr_eyes.eye_skipped_frame == present) return NULL;
    uint32_t target_w = 0, target_h = 0;
    if (!vr_eyes.filling) {
        if (!vr_eyes_claim_slot(final_image)) {
            vr_eyes.eye_skipped_frame = present;
            return NULL;
        }
    } else if (!vr_eyes_target_size(final_image, &target_w, &target_h) ||
               target_w != vr_eyes.width || target_h != vr_eyes.height) {
        vr_eyes.eye_skipped_frame = present;
        return NULL;
    }
    if (!vr_eye_slot_images(vr_eyes.filling, commands)) {
        LOG("[pc-vr-eyes] producer disabled: owned image allocation failed\n");
        vr_eyes.filling->eyes_drawn = 0;
        vr_eyes.filling->hud = false;
        vr_eye_slot_release(vr_eyes.filling);
        vr_eyes.filling = NULL;
        vr_eyes.state = -1;
        return NULL;
    }
    return vr_eyes.filling;
}

VrEyeSlot *vr_eyes_claim_hud(const TexBackend *final_image, VkCommandBuffer commands) {
    if (!final_image || vr_eyes.state <= 0 || vr_eyes.flip) return NULL;
    const uint64_t present = renderer_present_count() + 1;
    if (vr_eyes.hud_skipped_frame == present) return NULL;
    uint32_t target_w = 0, target_h = 0;
    if (!vr_eyes.filling) {
        if (!vr_eyes_claim_slot(final_image)) {
            vr_eyes.hud_skipped_frame = present;
            return NULL;
        }
    } else if (!vr_eyes_target_size(final_image, &target_w, &target_h) ||
               target_w != vr_eyes.width || target_h != vr_eyes.height) {
        vr_eyes.hud_skipped_frame = present;
        return NULL;
    }
    if (!vr_eye_slot_images(vr_eyes.filling, commands)) {
        LOG("[pc-vr-eyes] producer disabled: owned image allocation failed\n");
        vr_eyes.filling->eyes_drawn = 0;
        vr_eyes.filling->hud = false;
        vr_eye_slot_release(vr_eyes.filling);
        vr_eyes.filling = NULL;
        vr_eyes.state = -1;
        return NULL;
    }
    return vr_eyes.filling;
}

void vr_eyes_blit_to_combined(VrEyeSlot *slot, const TexBackend *combined) {
    if (!slot || !combined || !combined->image || !slot->eyes_drawn || vr_eyes.flip) return;
    const uint32_t dst_half = combined->width / 2, dst_height = combined->height;
    if (!dst_half || !dst_height || !vr_eyes.width || !vr_eyes.height) return;
    static VkFormat cached_fmt = VK_FORMAT_UNDEFINED;
    static bool cached_blit_dst;
    if (cached_fmt != combined->format) {
        VkFormatProperties dst_props = {0};
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, combined->format, &dst_props);
        cached_fmt = combined->format;
        cached_blit_dst = (dst_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
    }
    if (!cached_blit_dst) return;
    VkCommandBuffer commands = vk_cmd();
    VkMemoryBarrier2 pre_blit = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkDependencyInfo pre_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                .pMemoryBarriers = &pre_blit};
    rec_CmdPipelineBarrier2(commands, &pre_dep);
    const int32_t src_w = (int32_t)vr_eyes.width, src_h = (int32_t)vr_eyes.height;
    const int32_t dst_w = (int32_t)dst_half, dst_h = (int32_t)dst_height;
    const VkFilter filter = src_w == dst_w && src_h == dst_h ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    for (unsigned eye = 0; eye < 2; ++eye) {
        if (!(slot->eyes_drawn & (1u << eye)) || !slot->image[eye]) continue;
        VkImageBlit blit = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{0, 0, 0}, {src_w, src_h, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{(int32_t)eye * dst_w, 0, 0}, {((int32_t)eye + 1) * dst_w, dst_h, 1}}};
        rec_CmdBlitImage(commands, slot->image[eye], VK_IMAGE_LAYOUT_GENERAL, combined->image, VK_IMAGE_LAYOUT_GENERAL,
                         1, &blit, filter);
    }
    VkMemoryBarrier2 post_blit = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo post_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                 .pMemoryBarriers = &post_blit};
    rec_CmdPipelineBarrier2(commands, &post_dep);
    ++vr_eyes.combined_syncs;
}

// At the lens pass, which reads the finished final image (combined): finishes eye capture into a free slot once per
// frame (reusing vr_eyes.filling if direct eye or HUD draws already claimed it). When both eyes were rendered directly
// into slot->image[0..1], records zero eye blits; otherwise blits only the missing half(s) from combined.
VrEyeSlot *vr_eyes_capture_claim(const TexBackend *combined) {
    uint32_t target_w = 0, target_h = 0;
    if (vr_eyes.filling) {
        if (vr_eyes_target_size(combined, &target_w, &target_h) &&
            target_w == vr_eyes.width && target_h == vr_eyes.height &&
            pc_vr_ui_centred() == vr_eyes.hud_centred)
            return vr_eyes.filling;
        vr_eyes.filling->eyes_drawn = 0;
        vr_eyes.filling->hud = false;
        vr_eyes.combined_synced = false;
        vr_eye_slot_release(vr_eyes.filling);
        vr_eyes.filling = NULL;
    }
    return vr_eyes_claim_slot(combined);
}

bool vr_eyes_capture_fill(VrEyeSlot *slot, const TexBackend *combined) {
    const uint32_t src_half = combined->width / 2, src_height = combined->height;
    VkCommandBuffer commands = vk_cmd();
    if (!vr_eye_slot_images(slot, commands)) {
        LOG("[pc-vr-eyes] producer disabled: owned image allocation failed\n");
        slot->eyes_drawn = 0;
        slot->hud = false;
        vr_eye_slot_release(slot);
        vr_eyes.filling = NULL;
        vr_eyes.state = -1;
        return false;
    }
    if ((slot->eyes_drawn & 3u) == 3u) {
        // Both eyes (and any direct HUD) were rendered directly into slot->image[0..2]; cross-queue XR copies sync via
        // the timeline semaphore and same-queue readers (vr_shots, vr_mirror) emit their own barriers.
        ++vr_eyes.direct_eyes;
        return true;
    }
    // Sync color/transfer writes to combined before blitting any unrendered eye half(s) into the slot's eye images.
    VkMemoryBarrier2 pre_blit = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkDependencyInfo pre_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                .pMemoryBarriers = &pre_blit};
    rec_CmdPipelineBarrier2(commands, &pre_dep);
    const int32_t src_w = (int32_t)src_half, src_h = (int32_t)src_height;
    const int32_t dst_w = (int32_t)vr_eyes.width, dst_h = (int32_t)vr_eyes.height;
    const VkFilter filter = src_w == dst_w && src_h == dst_h ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    for (unsigned eye = 0; eye < 2; ++eye) {
        if (slot->eyes_drawn & (1u << eye)) continue;
        VkImageBlit blit = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{(int32_t)eye * src_w, 0, 0}, {((int32_t)eye + 1) * src_w, src_h, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{0, vr_eyes.flip ? dst_h : 0, 0},
                           {dst_w, vr_eyes.flip ? 0 : dst_h, 1}}};
        rec_CmdBlitImage(commands, combined->image, VK_IMAGE_LAYOUT_GENERAL, slot->image[eye], VK_IMAGE_LAYOUT_GENERAL,
                       1, &blit, filter);
    }
    // Make eye blit writes and any direct HUD color-attachment writes visible to same-queue transfer/shader readers
    // (diagnostic shots); cross-queue XR copies sync via the timeline semaphore.
    VkMemoryBarrier2 post_blit = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT};
    VkDependencyInfo post_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                 .pMemoryBarriers = &post_blit};
    rec_CmdPipelineBarrier2(commands, &post_dep);
    return true;
}

void vr_eyes_capture_done(void) {
    vr_eyes.filling_eyes = true;
    vr_eyes.ready_seq = vk_pending_seq();
    ++vr_eyes.captured;
}

// ---------------------------------------------------------------------------------------- VR eye images: the 2D panels
// (The screen and its size: VR_SCREEN_HALF_W, VR_SCREEN_HALF_H, VR_SCREEN_WIDTH in vr_eyes.h.)
// Fills *out with the panel for `which` (menu or HUD) at `distance` metres from the anchor pose. `setting` is the
// panel's setting, for the log. False: no panel (distance 0, no images yet, or no calibration).
static bool vr_panel(const XrPoseSnapshot *anchor, double distance, double setting, PcVrPanel which,
                     XrEyePanel *out) {
    const bool hud = which == PC_VR_PANEL_HUD;
    if (!distance || !vr_eyes.width || !vr_eyes.height || (hud && (!vr_eyes.hud_width || !vr_eyes.hud_height)))
        return false;
    // Without the game's UI parallax (runtime/pc_vr_hud.c rt_ui_parallax) the screen lies about the half's centre and
    // all of its 16:9 width is inside the half. With it (a game library without the patch), about the lens centre,
    // reaching the half's nasal edge: center_x + VR_SCREEN_HALF_W.
    const bool centred = hud ? vr_eyes.hud_centred : pc_vr_ui_centred();
    const double half_w = centred ? VR_SCREEN_HALF_H * 16.0 / 9.0 : VR_SCREEN_HALF_W;
    XrEyePanel panel = {.valid = true, .eye = 0};
    if (hud) {
        // The HUD image is rendered directly into the cropped 16:9 quad rect at hud_width x hud_height.
        panel.rect[0] = 0;
        panel.rect[1] = 0;
        panel.rect[2] = (int32_t)vr_eyes.hud_width;
        panel.rect[3] = (int32_t)vr_eyes.hud_height;
    } else {
        // Menu frames show the cropped left eye image directly from slot->image[0].
        double crop_x0, crop_y0, crop_width, crop_height;
        vr_eyes_hud_crop(centred, &crop_x0, &crop_y0, &crop_width, &crop_height);
        const double scale_x = vr_eyes.width / 960.0, scale_y = vr_eyes.height / 1080.0;
        const long left = lround(crop_x0 * scale_x);
        const long right = lround((crop_x0 + crop_width) * scale_x);
        const long top = lround(crop_y0 * scale_y);
        const long bottom = lround((crop_y0 + crop_height) * scale_y);
        panel.rect[0] = (int32_t)left;
        panel.rect[1] = (int32_t)top;
        panel.rect[2] = (int32_t)(right - left);
        panel.rect[3] = (int32_t)(bottom - top);
    }
    // Square guest pixels: exact 16:9 (VR_SCREEN_WIDTH x VR_SCREEN_WIDTH * 9/16) when centred, and narrower by the
    // same ratio if cropped uncentred so circles stay round in either mode.
    panel.width_m = (float)(distance * VR_SCREEN_TAN_PER_PIXEL * 2.0 * half_w);
    panel.height_m = (float)(distance * VR_SCREEN_WIDTH * 9.0 / 16.0);
    // (at the vertical centre of the eye's FOV: fov[2] and fov[3] are the angles of its top and bottom edges)
    const float *fov = anchor->eyes[0].fov_left_right_up_down;
    const double rise = distance * 0.5 * (tan(fov[2]) + tan(fov[3]));
    if (!xr_calibration_panel(&anchor->calibration, (float)distance, (float)rise,
                              panel.position_xyz, panel.orientation_xyzw)) return false;
    // Logged twice, after each setting change, and for the HUD every 600th panel, with the camera target's distance
    // (near Link) at the current world scale, which the HUD distance follows.
    static unsigned logged[2];
    static double logged_setting[2];
    if (logged[hud] < 2 || setting != logged_setting[hud] || (hud && !(logged[hud] % 600))) {
        logged_setting[hud] = setting;
        LOG("[pc-vr-eyes] %s panel distance_m=%.2f size_m=%.3fx%.3f rise_m=%.3f rect=%d,%d,%dx%d image=%ux%u camera_target_m=%.3f\n",
            hud ? "hud" : "ui", distance, panel.width_m, panel.height_m, rise, panel.rect[0], panel.rect[1],
            panel.rect[2], panel.rect[3], hud ? vr_eyes.hud_width : vr_eyes.width,
            hud ? vr_eyes.hud_height : vr_eyes.height, pc_vr_camera_focus_distance());
    }
    ++logged[hud];
    *out = panel;
    return true;
}

// ----------------------------------------------------------------------------- VR eye images: offering the frame to XR
// At each present, after the present's submission (so this frame's draws come before it in queue order): takes this
// frame's findings, resets them for the next frame, classifies the frame (vr_frame_classify, vr_frame.h) and offers the
// filled slot to the XR owner thread as one of:
//   scene             both eyes rendered by one stereo frame and each placed in its own half: the eye images,
//                     with the pose they were rendered for;
//   scene-hud         the same, with the HUD's image on its panel over them (D057);
//   menu-panel        no scene: the left half on the menu panel, anchored at the calibration (D056).
// Anything else (an incomplete, unbound, or misplaced scene, or no pose for a menu) is not offered, and the slot is released.
// vr_eyes_present runs three steps: take, check, offer.

// Hands over this frame's slot (NULL: none filled), eye-capture flag, and findings (*frame), and clears them.
static VrEyeSlot *vr_eyes_present_take(VrFrameFindings *frame, bool *captured_eyes) {
    VrEyeSlot *slot = vr_eyes.filling;
    *captured_eyes = vr_eyes.filling_eyes;
    *frame = vr_eyes.frame;  // (this frame's findings, kept for its classification)
    // Reset for the next frame.
    vr_eyes.filling = NULL;
    vr_eyes.filling_eyes = false;
    vr_eyes.combined_synced = false;
    vr_frame_findings_reset(&vr_eyes.frame);
    return slot;
}

// Fills *inputs with the classification's inputs that need no query (vr_frame.h) and says whether the frame goes on to
// an offer: false when nothing was captured, and for a UI re-presentation (game_present_id 0), whose slot is released
// here. frame must stay alive until vr_eyes_present_offer returns (inputs points to it).
static bool vr_eyes_present_check(VrEyeSlot *slot, const VrFrameFindings *frame, uint64_t game_present_id,
                                  VrFrameInputs *inputs) {
    // The classification's inputs that need no query; the pose and the HUD setting follow once the frame is known to
    // offer something.
    *inputs = (VrFrameInputs){.findings = frame, .producer_armed = vr_eyes.state > 0, .slot_filled = slot != NULL,
        .slot_has_hud = slot && slot->hud, .game_present_id = game_present_id};
    const VrFrameRejection not_offered = vr_frame_not_offered(inputs);
    if (not_offered == VR_FRAME_REJECTED_NOT_CAPTURED) return false;
    if (not_offered == VR_FRAME_REJECTED_NOT_A_GAME_FRAME) {  // (a UI re-presentation, not a game frame)
        vr_eye_slot_release(slot);
        return false;
    }
    return true;
}

// Classifies the frame and offers the slot to the XR owner, or releases it: submits the copies first when they are not
// submitted yet (submitted_seq: the executor's last submitted number), queries the pose for a frame without a scene,
// builds the panel the kind needs, eases the HUD distance on a scene with its HUD, counts and logs. Only after
// vr_eyes_present_check returned true.
static void vr_eyes_present_offer(VrEyeSlot *slot, VrFrameInputs inputs, uint64_t submitted_seq) {
    const VrFrameFindings *frame = inputs.findings;
    const uint64_t game_present_id = inputs.game_present_id;
    if (submitted_seq < vr_eyes.ready_seq) renderer_submit();  // (the copies must be submitted before XR waits)
    XrOwnedEyePair offer = {.images = {slot->image[0], slot->image[1]}, .format = VK_FORMAT_R8G8B8A8_SRGB,
        .width = vr_eyes.width, .height = vr_eyes.height,
        .ready_timeline = g_vk.timeline, .ready_value = vr_eyes.ready_seq,
        .game_present_id = game_present_id, .release = vr_eye_slot_release, .context = slot};
    if (!frame->scene_seen) {
        // Menus (D053): world-locked at the calibration pose, where the game's forward is, through tracking
        // loss and reopening; each offer carries the current tracking generation. Shown only as quads (D056, D068):
        // the game's Labo halves would ask the eyes to diverge on the projection layer. (A scene frame queries no pose.)
        XrPoseSnapshot pose;
        inputs.pose_valid = xr_runtime_get_pose(&pose) == XR_POSE_VALID;
        inputs.pose_native_views = inputs.pose_valid && pose.native_views_valid;
        inputs.anchor_built = inputs.pose_native_views && xr_calibration_anchor(&pose, &offer.render_pose);
        offer.anchored = inputs.anchor_built;
    }
    // The HUD setting, read for a scene pair with this frame's HUD.
    if (frame->scene_seen && slot->hud && vr_frame_eyes_agree(frame))
        inputs.hud_panel_depth = pc_vr_panel_depth(PC_VR_PANEL_HUD);
    VrFrameOutcome outcome = vr_frame_classify(&inputs);
    // Resolve the single latched VrStereoFrame once for a scene frame; if the slot already rotated out, reject.
    if (outcome.kind == VR_FRAME_SCENE || outcome.kind == VR_FRAME_SCENE_WITH_HUD) {
        const VrStereoFrame *stereo = pc_vr_stereo_frame(frame->eye_serial[0], 0);
        if (!stereo) outcome = vr_frame_rejects(VR_FRAME_REJECTED_INCOMPLETE);
        else offer.render_pose = stereo->pose;
    }
    if (outcome.kind == VR_FRAME_SCENE_WITH_HUD) {
        // D057: the HUD drawn into its own image goes on a quad over the scene, at its setting times the camera
        // target's distance (near Link), eased between presents.
        const uint64_t now = SDL_GetTicksNS();
        vr_eyes.hud_distance_m = pc_vr_hud_distance(inputs.hud_panel_depth, pc_vr_camera_focus_distance(),
            vr_eyes.hud_distance_m, vr_eyes.hud_placed_ns ? (now - vr_eyes.hud_placed_ns) * 1e-9 : INFINITY);
        vr_eyes.hud_placed_ns = now;
        if (vr_panel(&offer.render_pose, vr_eyes.hud_distance_m, inputs.hud_panel_depth, PC_VR_PANEL_HUD, &offer.hud)) {
            offer.hud_image = slot->image[2];
            offer.hud_width = vr_eyes.hud_width;
            offer.hud_height = vr_eyes.hud_height;
        } else {
            outcome = vr_frame_without_panel(outcome);
        }
    }
    if (outcome.kind == VR_FRAME_MENU_PANEL) {
        const double menu_distance = pc_vr_panel_depth(PC_VR_PANEL_MENU);
        if (!vr_panel(&offer.render_pose, menu_distance, menu_distance, PC_VR_PANEL_MENU, &offer.panel))
            outcome = vr_frame_without_panel(outcome);
    }
    if (outcome.kind == VR_FRAME_MENU_PANEL) ++vr_eyes.menu_pairs;
    else if (outcome.rejection == VR_FRAME_REJECTED_MISPLACED) ++vr_eyes.misplaced_frames;
    else if (outcome.rejection == VR_FRAME_REJECTED_INCOMPLETE) ++vr_eyes.incomplete;
    const bool ready = outcome.kind != VR_FRAME_REJECTED;
    const char *kind = vr_frame_kind_name(outcome);
    const bool accepted = ready && xr_runtime_offer_eye_pair(&offer);
    ++vr_eyes.offered;
    if (accepted) {
        ++vr_eyes.accepted;
    } else {
        if (outcome.rejection == VR_FRAME_REJECTED_UNBOUND) ++vr_eyes.unbound;  // (not a refusal)
        else ++vr_eyes.rejected;
        vr_eye_slot_release(slot);
    }
    // Stretches of unbound frames (a scene drawn with the game's own camera: a load before head look binds it, or a
    // binding that is lost), each counted and logged where it starts and ends, the first 32: a stretch that never
    // ends, a frozen headset image, shows as a start with no end (the independent review of the cleanup, finding 1).
    const bool unbound_frame = outcome.rejection == VR_FRAME_REJECTED_UNBOUND;
    if (unbound_frame && !vr_eyes.unbound_since) {
        vr_eyes.unbound_since = game_present_id;
        if (++vr_eyes.unbound_stretches <= 32)
            LOG("[pc-vr-eyes] unbound from present=%llu (stretch %llu): drawn with the game's own camera\n",
                (unsigned long long)game_present_id, (unsigned long long)vr_eyes.unbound_stretches);
    } else if (!unbound_frame && vr_eyes.unbound_since) {
        if (vr_eyes.unbound_stretches <= 32)
            LOG("[pc-vr-eyes] unbound until present=%llu (stretch %llu, %llu presents)\n",
                (unsigned long long)game_present_id, (unsigned long long)vr_eyes.unbound_stretches,
                (unsigned long long)(game_present_id - vr_eyes.unbound_since));
        vr_eyes.unbound_since = 0;
    }
    // Each change of kind, for the first 200 (the menus' frames between the periodic lines).
    if (kind != vr_eyes.last_kind && vr_eyes.kind_changes < 200) {
        extern uint32_t framepace_pause_state(void);
        ++vr_eyes.kind_changes;
        LOG("[pc-vr-eyes] kind %s -> %s at present=%llu accepted=%d pause_state=%u\n",
            vr_eyes.last_kind ? vr_eyes.last_kind : "none", kind, (unsigned long long)game_present_id, accepted,
            framepace_pause_state());
    }
    vr_eyes.last_kind = kind;
    // (the first refusals; unbound frames are not refusals and log only at the first frame of each stretch)
    const bool unbound = outcome.rejection == VR_FRAME_REJECTED_UNBOUND;
    if (vr_eyes.offered <= 8 || !(vr_eyes.offered % 120) || (!accepted && !unbound && vr_eyes.rejected <= 16))
        LOG("[pc-vr-eyes] offer=%llu present=%llu kind=%s serial=%llu generation=%llu accepted=%d accepted_total=%llu rejected=%llu menu_pairs=%llu incomplete=%llu misplaced=%llu unbound=%llu unbound_stretches=%llu busy_skips=%llu resized=%llu half=%ux%u direct_eyes=%llu combined_syncs=%llu\n",
            (unsigned long long)vr_eyes.offered, (unsigned long long)game_present_id, kind,
            (unsigned long long)(frame->scene_seen ? frame->eye_serial[0] : 0),
            (unsigned long long)offer.render_pose.generation, accepted,
            (unsigned long long)vr_eyes.accepted, (unsigned long long)vr_eyes.rejected,
            (unsigned long long)vr_eyes.menu_pairs, (unsigned long long)vr_eyes.incomplete,
            (unsigned long long)vr_eyes.misplaced_frames, (unsigned long long)vr_eyes.unbound,
            (unsigned long long)vr_eyes.unbound_stretches,
            (unsigned long long)vr_eyes.busy_skips,
            (unsigned long long)vr_eyes.resized, vr_eyes.width, vr_eyes.height,
            (unsigned long long)vr_eyes.direct_eyes, (unsigned long long)vr_eyes.combined_syncs);
}

bool vr_eyes_present(uint64_t game_present_id, uint64_t submitted_seq) {
    VrFrameFindings frame;  // (this frame's findings, kept for its classification)
    bool captured_eyes = false;
    VrEyeSlot *slot = vr_eyes_present_take(&frame, &captured_eyes);
    if (slot && !captured_eyes) {
        // Direct eye or HUD draws claimed a slot earlier in the frame, but the lens pass never ran before present.
        slot->eyes_drawn = 0;
        slot->hud = false;
        vr_eye_slot_release(slot);
        return false;
    }
    VrFrameInputs inputs;  // (the classification's inputs: vr_eyes_present_check fills them, _offer completes them)
    if (!vr_eyes_present_check(slot, &frame, game_present_id, &inputs)) return false;
    vr_eyes_present_offer(slot, inputs, submitted_seq);
    return true;
}

// ------------------------------------------------------------------------------------------------- the game reset
void vr_eyes_game_reset(void) {
    // PC VR: forget the frame in progress and the previous frame's eyes. (Pairs the XR owner accepted come back
    // through its release callback.)
    if (vr_eyes.filling) {
        vr_eyes.filling->eyes_drawn = 0;
        vr_eyes.filling->hud = false;
        vr_eye_slot_release(vr_eyes.filling);
    }
    vr_eyes.filling = NULL;
    vr_eyes.filling_eyes = false;
    vr_eyes.combined_synced = false;
    vr_eyes.eye_skipped_frame = 0;
    vr_eyes.hud_skipped_frame = 0;
    vr_eyes.unbound_since = 0;
    vr_eyes.final_backend = NULL;
    vr_frame_findings_reset(&vr_eyes.frame);
}
