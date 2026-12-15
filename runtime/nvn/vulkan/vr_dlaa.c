// PC VR renderer: NVIDIA DLAA on each eye image (an experiment). What it is for, its inputs, what it does not own and
// its conventions: vr_dlaa.h.
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "dlss.h"
#include "vr_dlss_eye.h"
#include "vr_drs.h"
#include "vr_sgsr2.h"
#include "record.h"
#include "vr_dlaa.h"
#include "vr_math.h"
#include "../../rt.h"
#include "../../pc_vr.h"
#include "../../pc_vr_config.h"
#include "../../pc_vr_eye_size.h"

uint64_t renderer_present_count(void);  // (device.c) the presents so far
uint32_t nvn_window_origin(void);       // (objects.c) the game's window origin: 0 lower left
void gp_mark(VkCommandBuffer cb, const char *fmt, ...);  // (exec.c)
// (exec.c) the camera's motion vectors into vectors (RG16F at depth's size), from a camera candidate's floats (the
// view-projection, row-major, at 12 to 27) and the previous frame's view-projection; link / previous_link: Link's
// position now and then (link NULL: none). false: nothing made.
bool vk_camera_motion_vectors(VkCommandBuffer cb, const float *camera, const double *previous_view_projection,
                              const float *link, const float *previous_link, TexBackend *depth, TexBackend *vectors);
// (vr_exec_motion.inc) An eye's motion vectors (and optionally its R8 effects mask via MRT) from its scene's motion
// target (motion: the vectors of the draws that moved, upstream's mvec.c), the camera's motion elsewhere by the
// reprojection (vr_math.h vr_eye_reprojection), the offsets' difference taken out: into vectors (RG16F at depth's size,
// clip-space NDC differences) and effects_mask (when non-NULL, R8 at motion's size).
void vk_object_motion_vectors(VkCommandBuffer cb, TexBackend *motion, TexBackend *depth, const float reprojection[16],
                              const float jitter[2], TexBackend *vectors, TexBackend *effects_mask, unsigned eye,
                              const float fov_tangents[4], uint32_t *vectors_ham_ver, uint32_t *effects_ham_ver);

enum { VR_DLAA_CAMERA_FLOATS = 58 };  // (a camera candidate's floats, exec.c FG_CAMERA_FLOATS)

// Why an eye image was not anti-aliased, counted.
typedef enum { VR_DLAA_SKIP_DEPTH, VR_DLAA_SKIP_CAMERA, VR_DLAA_SKIP_DLSS, VR_DLAA_SKIP_COUNT } VrDlaaSkip;
static const char *const vr_dlaa_skip_names[VR_DLAA_SKIP_COUNT] = {"depth", "camera", "dlss"};

// One eye's history: its camera and Link's position at the frame DLAA last ran for it.
typedef struct {
    VrDlaaCamera camera;
    float link_position[3];
    bool has_link;
    float view[12], device_projection[16];  // (the VrEyeView's, as the eye was drawn: for the object vectors)
    float jitter_ndc[2];                    // (the sub-pixel offset only, independent of any eye FOV centre change)
    uint64_t present;  // renderer_present_count() then
    bool valid;        // false: none, the next frame starts over
} VrDlaaHistory;

static struct {
    VrDlaaHistory eyes[2];
    // Per-eye motion vectors & effects mask (each cleared once per visibility-mask version so steady HAM-masked
    // passes use LOAD_OP_LOAD with zero full-screen clear writes and zero cross-eye leakage into DLSS/SGSR2);
    // output is shared by the eyes in turn with a full barrier between.
    TexBackend vectors[2], output;
    // The eyes' scenes' motion target (vr_dlaa_motion_target), drawn by each eye's scene in turn and read at its
    // placement, before the other eye's scene clears it
    TexBackend motion;
    // The effects mask made from it for each eye's DLSS in turn
    TexBackend effects_mask[2];
    uint32_t vectors_ham_ver[2], effects_ham_ver[2];
    uint64_t runs, resets, first_logged[2], object_vector_runs, effects_mask_runs;
    uint64_t skipped[VR_DLAA_SKIP_COUNT];
} vr_dlaa;

// The configured mode (vr_dlaa.h), decided once at the first present (once DLSS availability is known).
static const char *const vr_dlaa_mode_names[VR_DLAA_MODES] = {"none", "DLAA", "DLSS", "SGSR2"};
static int vr_dlaa_mode = VR_DLAA_MODE_NONE;  // the mode now (the thread that replays the commands)
static bool vr_dlaa_decided;                  // the first present has decided it
static _Atomic int vr_dlaa_shown = -1;        // the mode applied (any thread)

// The game's own textures in the eye's draws, biased by log2 of the render size over the output size while DLSS brings
// the eye up (0 at DLAA: as the user judged it). Set by each run; read per texture by exec.c.
static float vr_dlaa_bias;

bool vr_dlaa_enabled(void) { return vr_dlaa_mode != VR_DLAA_MODE_NONE; }

bool vr_dlaa_object_vectors(void) { return atomic_load(&vr_dlaa_shown) > VR_DLAA_MODE_NONE; }

// The DLSS mode's render ratio (vr_dlss_ratio: 1.5, NVIDIA's Quality).
static double vr_dlss_ratio(void) { return pc_vr_config()->settings.dlss_ratio; }

double vr_dlaa_render_ratio(void) {
    if (vr_dlaa_mode == VR_DLAA_MODE_SGSR2) return vr_drs_active_ratio(vr_dlss_ratio());
    return vr_dlaa_mode == VR_DLAA_MODE_DLSS ? vr_dlss_ratio() : 1;
}

float vr_dlaa_mip_bias(void) { return vr_dlaa_bias; }

// (textures.c) The eye targets' scale again from the eye size and the render ratio now.
void vk_eye_scale_refresh(void);
void vr_dlaa_present(void) {
    if (vr_dlaa_decided) return;
    vr_dlaa_decided = true;
    const PcVrConfig *config = pc_vr_config();
    if (!config->enabled || config->settings.antialiasing == PC_VR_ANTIALIASING_OFF) return;
    const PcVrAntialiasing aa = config->settings.antialiasing;
    if (aa != PC_VR_ANTIALIASING_SGSR2 && !vk_dlss_available()) {
        LOG("[pc-vr-dlaa] switched on, but DLSS does not run here: the eye images as they are\n");
        return;
    }
    const int mode = aa == PC_VR_ANTIALIASING_SGSR2 ? VR_DLAA_MODE_SGSR2
                   : aa == PC_VR_ANTIALIASING_DLSS  ? VR_DLAA_MODE_DLSS
                                                    : VR_DLAA_MODE_DLAA;
    vr_dlaa_mode = mode;
    atomic_store(&vr_dlaa_shown, mode);
    // (the sizes: the eye targets follow the render ratio from this frame while eye output stays at the runtime size)
    vk_eye_scale_refresh();
    vr_dlaa_reset();
    vr_dlaa.first_logged[0] = vr_dlaa.first_logged[1] = 0;
    if (mode != VR_DLAA_MODE_DLSS && mode != VR_DLAA_MODE_SGSR2) vr_dlaa_bias = 0;
    unsigned width = 0, height = 0, render_width = 0, render_height = 0;
    pc_vr_eye_size(&width, &height);
    const double ratio = vr_dlaa_render_ratio();
    pc_vr_eye_render_size(width, height, ratio, &render_width, &render_height);
    LOG("[pc-vr-dlaa] mode %s from present %llu: eye images %ux%u, rendered %ux%u\n", vr_dlaa_mode_names[mode],
        (unsigned long long)renderer_present_count(), width, height, render_width, render_height);
}

// NGX's mode for a render size this many times smaller per axis than the output (dlss.h, settings.h UPQ_*: 0 Ultra
// Quality 1.3, 1 Quality 1.5, 2 Balanced 1.72, 3 Performance 2, 4 Ultra Performance 3). At the output's size dlss.c
// makes DLAA, NGX's 1x mode, whatever the mode asked for.
static unsigned vr_dlaa_quality(double ratio) {
    return ratio < 1.4 ? 0 : ratio < 1.6 ? 1 : ratio < 1.85 ? 2 : ratio < 2.5 ? 3 : 4;
}

void vr_dlaa_reset(void) {
    vr_dlaa.eyes[0].valid = vr_dlaa.eyes[1].valid = false;
    vr_dlaa.vectors_ham_ver[0] = vr_dlaa.vectors_ham_ver[1] = 0;
    vr_dlaa.effects_ham_ver[0] = vr_dlaa.effects_ham_ver[1] = 0;
    vr_sgsr2_reset();
    vr_drs_reset();
}

// One of the module's images at this size and format, made again when either changes (exec.c post_image_ex's way):
// sampled, drawn into and copied from, with extra usages.
static TexBackend *vr_dlaa_image(TexBackend *image, uint32_t width, uint32_t height, VkFormat format,
                                 VkImageUsageFlags extra) {
    if (image->image && (image->width != width || image->height != height || image->format != format)) {
        vk_views_forget(image);
        vk_defer_image(image->image, image->mem);
        image->image = VK_NULL_HANDLE;
        image->mem = VK_NULL_HANDLE;
    }
    if (!image->image) {
        VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = format, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     extra};
        VmaAllocationCreateInfo allocation = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &info, &allocation, &image->image, &image->mem, NULL) != VK_SUCCESS) {
            allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (no room in VRAM: slower, no abort)
            VK_CHECK(vmaCreateImage(g_vk.vma, &info, &allocation, &image->image, &image->mem, NULL));
        }
        image->format = format; image->width = width; image->height = height; image->depth = 1; image->layers = 1;
        image->levels = 1; image->samples = 1; image->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        image->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), image->image, image->aspect);
    }
    return image;
}

TexBackend *vr_dlaa_motion_target(uint32_t width, uint32_t height) {
    return vr_dlaa_image(&vr_dlaa.motion, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, 0);
}

// An eye image not anti-aliased: counted, the eye's history ended.
static TexBackend *vr_dlaa_skip(unsigned eye, VrDlaaSkip why) {
    if (eye < 2) vr_dlaa.eyes[eye].valid = false;
    if (vr_dlaa.skipped[why]++ < 8)
        LOG("[pc-vr-dlaa] eye %u not anti-aliased (%s) present=%llu (line %llu of 8 for that reason)\n", eye,
            vr_dlaa_skip_names[why], (unsigned long long)renderer_present_count(),
            (unsigned long long)vr_dlaa.skipped[why]);
    return NULL;
}

// Upstream's switch for its DLSS's effects mask (SAVAGEWIND_DLSS_REACTIVE=0: without it, for testing) holds for the
// eyes' too.
static bool vr_dlaa_effects_mask_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) {
        const char *value = getenv("SAVAGEWIND_DLSS_REACTIVE");
        wanted = !value || atoi(value) != 0;
    }
    return wanted;
}

// DLSS on an eye image with that eye's depth at its size and stereo frame, to output_width x output_height: the module's
// output image (RGBA16F, valid until the other eye's run), or NULL: not run, why counted and logged now and then.
static TexBackend *vr_dlaa_run(VkCommandBuffer cb, unsigned eye, TexBackend *color, TexBackend *depth,
                               TexBackend *object_motion, const VrStereoFrame *stereo,
                               uint32_t output_width, uint32_t output_height) {
    const uint32_t width = color->width, height = color->height;
    const double ratio = (double)output_width / width;
    const VrEyeView *eye_view = &stereo->eyes[eye];
    if (!depth || !depth->image || !(depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || depth->width != width ||
        depth->height != height)
        return vr_dlaa_skip(eye, VR_DLAA_SKIP_DEPTH);
    float device_projection[16];
    vr_eye_view_load_projection(eye_view, device_projection);
    VrDlaaCamera camera;
    if (!vr_dlaa_camera(eye_view->view, device_projection, stereo->jitter_ndc, &camera))
        return vr_dlaa_skip(eye, VR_DLAA_SKIP_CAMERA);
    VrDlaaHistory *history = &vr_dlaa.eyes[eye];
    const uint64_t present = renderer_present_count();
    bool reset = !history->valid || history->present + 1 != present || vr_dlaa_cut(&camera, &history->camera);
    // The camera vectors: this frame's view-projection against the eye's previous one (this one's at a reset).
    float camera_floats[VR_DLAA_CAMERA_FLOATS] = {0};
    for (unsigned i = 0; i < 16; ++i) camera_floats[12 + i] = (float)camera.view_projection[i];
    const double *previous = reset ? camera.view_projection : history->camera.view_projection;
    const bool link = !reset && stereo->has_link && history->has_link;
    const VkImage prev_vec_img = vr_dlaa.vectors[eye].image;
    TexBackend *vectors = vr_dlaa_image(&vr_dlaa.vectors[eye], width, height, VK_FORMAT_R16G16_SFLOAT,
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (vectors->image != prev_vec_img) vr_dlaa.vectors_ham_ver[eye] = 0;
    // The object vectors when this eye's scene drew the motion target this frame and its previous frame is known: the
    // draws that moved carry their own (upstream's mvec.c), the rest the camera's motion by the reprojection.
    float reprojection[16], offset_change[2];
    const bool objects = object_motion && !reset && object_motion->width == width && object_motion->height == height &&
        vr_eye_reprojection(eye_view->view, device_projection, history->view,
                            history->device_projection, reprojection, offset_change);
    if (objects) {
        // Use the stereo frame's sub-pixel offsets directly: device_projection[2]/[6] also carry the eye's off-centre
        // FOV terms, which are real image motion if the headset FOV shifts between frames.
        offset_change[0] = stereo->jitter_ndc[0] - history->jitter_ndc[0];
        offset_change[1] = stereo->jitter_ndc[1] - history->jitter_ndc[1];
    }
    // With the object vectors, fuse the effects mask (DLSS Bias Current Color) into the same MRT pass.
    TexBackend *effects_mask = NULL;
    bool moved = true;
    if (objects) {
        if (vr_dlaa_effects_mask_wanted()) {
            const VkImage prev_mask_img = vr_dlaa.effects_mask[eye].image;
            effects_mask = vr_dlaa_image(&vr_dlaa.effects_mask[eye], width, height, VK_FORMAT_R8_UNORM, 0);
            if (effects_mask->image != prev_mask_img) vr_dlaa.effects_ham_ver[eye] = 0;
        }
        vk_object_motion_vectors(cb, object_motion, depth, reprojection, offset_change, vectors, effects_mask,
                                 eye, eye_view->fov_tangents, &vr_dlaa.vectors_ham_ver[eye],
                                 effects_mask ? &vr_dlaa.effects_ham_ver[eye] : NULL);
    } else {
        vr_dlaa.vectors_ham_ver[eye] = 0;
        moved = vk_camera_motion_vectors(cb, camera_floats, previous, link ? stereo->link_position : NULL,
                                         history->link_position, depth, vectors);
    }
    if (!moved) {  // (zero vectors and no history)
        VkMemoryBarrier2 clear_barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo clear_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                      .pMemoryBarriers = &clear_barrier};
        rec_CmdPipelineBarrier2(cb, &clear_dep);
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rec_CmdClearColorImage(cb, vectors->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        reset = true;
    }
    history->camera = camera;
    memcpy(history->link_position, stereo->link_position, sizeof history->link_position);
    history->has_link = stereo->has_link;
    memcpy(history->view, eye_view->view, sizeof history->view);
    memcpy(history->device_projection, device_projection, sizeof history->device_projection);
    history->jitter_ndc[0] = stereo->jitter_ndc[0];
    history->jitter_ndc[1] = stereo->jitter_ndc[1];
    history->present = present;
    history->valid = moved;
    float jitter[2];
    vr_dlaa_jitter_pixels(stereo->jitter_ndc, width, height, nvn_window_origin(), jitter);
    // The vectors' scale: the object vectors are clip-space NDC differences, which upstream's DLSS scales so (exec.c
    // dlss_scene); the camera vectors are in the image's own units.
    const float vector_scale_x = objects ? -0.5f * (float)width : (float)vectors->width;
    const float vector_scale_y = objects ? 0.5f * (float)height : (float)vectors->height;
    TexBackend *output = NULL;
    bool ran = false;
    if (vr_dlaa_mode == VR_DLAA_MODE_SGSR2) {
        // Sync scene color/depth, motion vectors, effects mask, and prior eye placement reads before compute SGSR 2.
        VkMemoryBarrier2 sgsr_barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                             VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        VkDependencyInfo sgsr_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                     .pMemoryBarriers = &sgsr_barrier};
        rec_CmdPipelineBarrier2(cb, &sgsr_dep);
        output = vr_sgsr2_eye_apply(cb, eye, color, depth, vectors, effects_mask, output_width, output_height,
                                    jitter[0], jitter[1], vector_scale_x, vector_scale_y,
                                    vr_sgsr2_tan_half_fov_x(device_projection[0]), reset);
        ran = output != NULL;
    } else {
        // (NGX writes its output as a storage image, whatever the eye image's format)
        output = vr_dlaa_image(&vr_dlaa.output, output_width, output_height, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_STORAGE_BIT);
        // Sync scene color/depth, motion vectors, effects mask, and the previous eye's placement read of output before NGX.
        VkMemoryBarrier2 dlss_barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                            VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                             VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
        VkDependencyInfo dlss_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                     .pMemoryBarriers = &dlss_barrier};
        rec_CmdPipelineBarrier2(cb, &dlss_dep);
        gp_mark(cb, "PC VR: eye %u %s", eye, vr_dlaa_mode_names[vr_dlaa_mode]);
        ran = vr_dlss_eye_apply(cb, eye, color, depth, vectors, effects_mask, output,
                                vr_dlaa_quality(ratio), jitter[0], jitter[1], vector_scale_x, vector_scale_y,
                                reset);
        vk_dyn_forget();
    }
    if (!ran) {
        if (vr_dlaa_mode != VR_DLAA_MODE_SGSR2 && !vk_dlss_available()) {
            vr_dlaa_mode = VR_DLAA_MODE_NONE;
            atomic_store(&vr_dlaa_shown, VR_DLAA_MODE_NONE);
            vr_dlaa_bias = 0;
            pc_vr_stereo_set_jitter(0, 0, 0);
            vk_eye_scale_refresh();
        }
        return vr_dlaa_skip(eye, VR_DLAA_SKIP_DLSS);
    }
    // (the offset for the frames to come, over NVIDIA's 8 times the upscale's area; and the textures' bias)
    pc_vr_stereo_set_jitter(width, height, (uint32_t)ceil(8 * ratio * ratio - 1e-9));
    vr_dlaa_bias = vr_dlaa_mode == VR_DLAA_MODE_SGSR2 ? vr_sgsr2_mip_bias(ratio)
                 : ratio > 1 ? (float)log2(1 / ratio) : 0;
    ++vr_dlaa.runs;
    vr_dlaa.resets += reset;
    vr_dlaa.object_vector_runs += objects;
    vr_dlaa.effects_mask_runs += effects_mask != NULL;
    if (vr_dlaa.first_logged[eye]++ == 0)
        LOG("[pc-vr-dlaa] eye %u: first %s %ux%u -> %ux%u (format %d), depth format %d, offset %.3f, %.3f pixels, "
            "texture bias %.2f, %s\n", eye, vr_dlaa_mode_names[vr_dlaa_mode], width, height, output_width,
            output_height, (int)color->format, (int)depth->format, jitter[0], jitter[1], vr_dlaa_bias,
            effects_mask ? "object vectors and the effects mask" : objects ? "object vectors"
            : link ? "Link's box moving" : "camera vectors only");
    if (vr_dlaa.runs % 4000 == 0)
        LOG("[pc-vr-dlaa] %llu eye images anti-aliased, %llu with object vectors, %llu with the effects mask, %llu "
            "with the history started over; not run: %llu depth, %llu camera, %llu dlss\n",
            (unsigned long long)vr_dlaa.runs,
            (unsigned long long)vr_dlaa.object_vector_runs, (unsigned long long)vr_dlaa.effects_mask_runs,
            (unsigned long long)vr_dlaa.resets,
            (unsigned long long)vr_dlaa.skipped[VR_DLAA_SKIP_DEPTH],
            (unsigned long long)vr_dlaa.skipped[VR_DLAA_SKIP_CAMERA],
            (unsigned long long)vr_dlaa.skipped[VR_DLAA_SKIP_DLSS]);
    return output;
}

TexBackend *vr_dlaa_eye(VkCommandBuffer cb, TexBackend *color, TexBackend *depth, TexBackend *object_motion,
                        const VrStereoFrame *stereo, unsigned eye, uint32_t output_width, uint32_t output_height) {
    if (!stereo || eye >= 2u || !output_width || !output_height) return NULL;
    // (within a pixel of the eye image's own size: DLAA at that size; the placement's size is rounded)
    if (output_width <= color->width + 1 && output_height <= color->height + 1)
        output_width = color->width, output_height = color->height;
    return vr_dlaa_run(cb, eye, color, depth, object_motion, stereo, output_width, output_height);
}
