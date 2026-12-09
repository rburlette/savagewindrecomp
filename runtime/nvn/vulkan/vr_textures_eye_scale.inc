// Part of textures.c (D133): PC VR's eye targets' scale and opaque black dummy view.
// Included where it stands by textures.c, so it compiles in textures.c's translation unit as before.
#include "../../pc_vr.h"
#include "../../pc_vr_eye_size.h"
#include "vr_dlaa.h"

// Distinct from upstream's RS_NONE..RS_MAP (0..4) so upstream's g_rs[4][2] and vk.h's RS_* enum stay untouched.
enum { RS_EYE = 0x80 };
static float vr_eye_rs[2] = {1.0f, 1.0f};

static inline bool vr_display_unscaled(void) {
    // PC VR with vr_desktop_picture=0 skips drawing the desktop window; keep display images unscaled (-104 to -155 MB VRAM).
    const PcVrConfig *config = pc_vr_config();
    return config->enabled && !config->settings.desktop_picture;
}

// A 1x1 2D image view read as opaque black (exec.c: a popup's screen capture on the PC VR HUD panel).
VkImageView vk_black_view(void) {
    static TexBackend black_dummy;
    static VkImageView view;
    if (view) return view;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &black_dummy.image, &black_dummy.mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, black_dummy.image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    rec_CmdClearColorImage(cb, black_dummy.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    black_dummy.format = VK_FORMAT_R8G8B8A8_UNORM;
    black_dummy.levels = 1;
    black_dummy.layers = 1;
    const VkComponentMapping black = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                                      VK_COMPONENT_SWIZZLE_ONE};
    view = vk_image_view(&black_dummy, VK_IMAGE_VIEW_TYPE_2D, black_dummy.format, 0, 1, 0, 1, black,
                         VK_IMAGE_ASPECT_COLOR_BIT);
    return view;
}

// PC VR eye resolution (vr_resolution_scale, PC VR only; 1.0 = exact 1:1 with the OpenXR runtime's recommended
// per-eye view size, range [0.5, 2.0]). The eye chain's shape (0.87..0.91, the 800x900 Labo eye targets and their
// fractions) is otherwise never scaled. One factor per axis aligns each eye's raster to the headset view shape; with
// DLSS (vr_dlaa.h) the eye targets render vr_dlaa_render_ratio times smaller and DLSS upscales to the eye output size.
// Render axes are rounded to multiples of 4 (pc_vr_eye_render_size) so full/half/quarter targets stay exact 2x ratios.
// A changed scale makes the scaled eye targets again at their next use (rs_stale). false: no eye size.
static bool eye_scale_from_size(void) {
    unsigned width, height, render_width, render_height;
    if (!pc_vr_eye_size(&width, &height)) return false;
    const double ratio = vr_dlaa_render_ratio();
    if (!pc_vr_eye_render_size(width, height, ratio, &render_width, &render_height)) return false;
    const float scale_x = (float)render_width / 800.0f, scale_y = (float)render_height / 900.0f;
    if (scale_x == vr_eye_rs[0] && scale_y == vr_eye_rs[1]) return true;
    vr_eye_rs[0] = scale_x;
    vr_eye_rs[1] = scale_y;
    static unsigned eye_scale_logs;
    if (eye_scale_logs++ < 4u) {
        const double scale = pc_vr_config()->settings.resolution_scale;
        LOG("[pc-vr-eye-size] exact eye output %ux%u (runtime recommended x %.4g); final halves match, poses/FOV "
            "unchanged\n", width, height, scale);
        if (ratio > 1)
            LOG("[pc-vr-eye-size] eyes rendered %.4g times smaller (%ux%u), upscaled to %ux%u\n", ratio,
                render_width, render_height, width, height);
    }
    return true;
}

static int eye_scale_state = -1;

static bool eye_scale_on(void) {
    if (eye_scale_state >= 0) return eye_scale_state;
    eye_scale_state = 0;
    const PcVrConfig *config = pc_vr_config();
    if (config->enabled && (config->settings_ignored >> PC_VR_SETTING_RESOLUTION_SCALE & 1))
        LOG("[pc-vr-eye-size] ignored vr_resolution_scale (needs a number from 0.5 to 2)\n");
    if (eye_scale_from_size()) {
        eye_scale_state = 1;
        return eye_scale_state;
    }
    return eye_scale_state;
}

// (vr_dlaa.c, at a present that changed its mode) The eye targets' scale again from the eye size and render ratio now.
void vk_eye_scale_refresh(void) {
    if (eye_scale_from_size()) {
        eye_scale_state = 1;
        return;
    }
    eye_scale_on();
}

// Read-only lookup of an already-tracked TexBackend for an NvnTexture, including freshly initialized aliases
// (such as DynamicCaptureOn headers created each frame over a pooled render-target address before vk_tex() runs).
static TexBackend *keyed_find(const NvnTexture *t);
const TexBackend *vk_tex_existing(const NvnTexture *texture) {
    if (!texture) return NULL;
    if (texture->backend) return (const TexBackend *)texture->backend;
    return texture->addr ? keyed_find(texture) : NULL;
}
