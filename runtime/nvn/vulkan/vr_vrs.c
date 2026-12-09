// PC VR renderer: fixed foveated radial Variable Rate Shading (VK_KHR_fragment_shading_rate).
// Generates and caches tiny (~11 KB) per-eye R8_UINT shading-rate attachment images centred on each eye's
// asymmetric optical axis, uploaded once on vk_upload_cmd() and transitioned permanently to
// VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "record.h"
#include "vr_vrs.h"
#include "../../rt.h"

#ifdef VK_KHR_fragment_shading_rate

#define VR_VRS_CACHE_SLOTS 8

typedef struct {
    uint32_t target_w, target_h;
    uint32_t tiles_w, tiles_h;
    float fov_tangents[4];
    PcVrVrs mode;
    VkImage image;
    VmaAllocation mem;
    VkImageView view;
    bool valid;
} VrVrsEntry;

static VrVrsEntry vr_vrs_cache[2][VR_VRS_CACHE_SLOTS];
static unsigned vr_vrs_next_slot[2];
static bool vr_vrs_failed;
static unsigned vr_vrs_logged;

static bool fov_matches(const float a[4], const float b[4]) {
    for (unsigned i = 0; i < 4; ++i)
        if (fabsf(a[i] - b[i]) > 1e-4f) return false;
    return true;
}

static void vr_vrs_destroy_entry(VrVrsEntry *e) {
    if (!e->valid) return;
    if (e->view) vk_defer_view(e->view);
    if (e->image) vk_defer_image(e->image, e->mem);
    memset(e, 0, sizeof *e);
}

VkImageView vr_vrs_image_view(unsigned eye, uint32_t target_width, uint32_t target_height,
                              const float fov_tangents[4]) {
    if (vr_vrs_failed || !g_vk.vrs || eye >= 2 || !target_width || !target_height || !fov_tangents)
        return VK_NULL_HANDLE;
    const PcVrVrs mode = pc_vr_config()->settings.vrs;
    if (mode == PC_VR_VRS_OFF) return VK_NULL_HANDLE;
    const uint32_t texel_w = g_vk.vrs_texel_size.width;
    const uint32_t texel_h = g_vk.vrs_texel_size.height;
    if (!texel_w || !texel_h) return VK_NULL_HANDLE;

    const uint32_t tiles_w = (target_width + texel_w - 1u) / texel_w;
    const uint32_t tiles_h = (target_height + texel_h - 1u) / texel_h;
    if (!tiles_w || !tiles_h) return VK_NULL_HANDLE;

    // Fast path: match cached image for this eye, size, FOV, and mode.
    for (unsigned i = 0; i < VR_VRS_CACHE_SLOTS; ++i) {
        const VrVrsEntry *e = &vr_vrs_cache[eye][i];
        if (e->valid && e->target_w == target_width && e->target_h == target_height &&
            e->tiles_w == tiles_w && e->tiles_h == tiles_h && e->mode == mode &&
            fov_matches(e->fov_tangents, fov_tangents))
            return e->view;
    }

    // Reuse an existing slot of the same dimensions if FOV changed, else round-robin.
    unsigned slot = vr_vrs_next_slot[eye] % VR_VRS_CACHE_SLOTS;
    for (unsigned i = 0; i < VR_VRS_CACHE_SLOTS; ++i) {
        if (!vr_vrs_cache[eye][i].valid) { slot = i; break; }
        if (vr_vrs_cache[eye][i].target_w == target_width && vr_vrs_cache[eye][i].target_h == target_height) {
            slot = i;
            break;
        }
    }
    vr_vrs_next_slot[eye] = (slot + 1u) % VR_VRS_CACHE_SLOTS;
    VrVrsEntry *entry = &vr_vrs_cache[eye][slot];
    vr_vrs_destroy_entry(entry);

    const size_t bytes = (size_t)tiles_w * (size_t)tiles_h;
    uint8_t *pattern = malloc(bytes);
    if (!pattern) return VK_NULL_HANDLE;
    VrVrsStats stats;
    vr_vrs_fill_map(pattern, tiles_w, tiles_h, target_width, target_height, texel_w, texel_h,
                    fov_tangents, mode, g_vk.vrs_rates_mask, &stats);

    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {tiles_w, tiles_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation mem = VK_NULL_HANDLE;
    VkResult res = vmaCreateImage(g_vk.vma, &ci, &ai, &image, &mem, NULL);
    if (res != VK_SUCCESS) {
        free(pattern);
        vr_vrs_failed = true;
        LOG("[pc-vr-vrs] shading-rate image allocation failed (%d); falling back to 1x1\n", (int)res);
        return VK_NULL_HANDLE;
    }

    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView view = VK_NULL_HANDLE;
    res = vkCreateImageView(g_vk.dev, &vci, NULL, &view);
    if (res != VK_SUCCESS) {
        free(pattern);
        vmaDestroyImage(g_vk.vma, image, mem);
        vr_vrs_failed = true;
        LOG("[pc-vr-vrs] shading-rate image view creation failed (%d); falling back to 1x1\n", (int)res);
        return VK_NULL_HANDLE;
    }

    // Upload on vk_upload_cmd() so the image is populated and transitioned before this submission's main_cb begins.
    VkSpan staging = vk_transient_copy(pattern, bytes, 4);
    free(pattern);

    VkCommandBuffer upload = vk_upload_cmd();
    VkImageMemoryBarrier2 to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
        .srcAccessMask = VK_ACCESS_2_NONE,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkDependencyInfo dep_dst = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &to_dst,
    };
    rec_CmdPipelineBarrier2(upload, &dep_dst);

    VkBufferImageCopy region = {
        .bufferOffset = staging.off,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {tiles_w, tiles_h, 1},
    };
    rec_CmdCopyBufferToImage(upload, staging.buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier2 to_fsr = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
        .dstAccessMask = VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkDependencyInfo dep_fsr = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &to_fsr,
    };
    rec_CmdPipelineBarrier2(upload, &dep_fsr);

    entry->target_w = target_width;
    entry->target_h = target_height;
    entry->tiles_w = tiles_w;
    entry->tiles_h = tiles_h;
    memcpy(entry->fov_tangents, fov_tangents, sizeof entry->fov_tangents);
    entry->mode = mode;
    entry->image = image;
    entry->mem = mem;
    entry->view = view;
    entry->valid = true;

    if (vr_vrs_logged++ < 16) {
        const double total = stats.tiles_total ? (double)stats.tiles_total : 1.0;
        LOG("[pc-vr-vrs] eye=%u target=%ux%u tiles=%ux%u (%ux%u px, %.1f KB) mode=%s fov=%.4f,%.4f,%.4f,%.4f "
            "zones: 1x1=%.1f%% 2x1/1x2=%.1f%% 2x2=%.1f%% 4x=%.1f%%\n",
            eye, target_width, target_height, tiles_w, tiles_h, texel_w, texel_h, bytes / 1024.0,
            pc_vr_vrs_names[mode], fov_tangents[0], fov_tangents[1], fov_tangents[2], fov_tangents[3],
            100.0 * stats.tiles_1x1 / total, 100.0 * stats.tiles_2x1_1x2 / total,
            100.0 * stats.tiles_2x2 / total, 100.0 * stats.tiles_coarse / total);
    }
    return view;
}

void vr_vrs_reset(void) {
    vr_vrs_logged = 0;
}

#else

VkImageView vr_vrs_image_view(unsigned eye, uint32_t target_width, uint32_t target_height,
                              const float fov_tangents[4]) {
    (void)eye; (void)target_width; (void)target_height; (void)fov_tangents;
    return VK_NULL_HANDLE;
}

void vr_vrs_reset(void) {}

#endif
