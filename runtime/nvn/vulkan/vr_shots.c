// PC VR renderer: diagnostic image shots (D048 onward). What a shot is, when one is taken, what it costs and the
// preconditions: vr_shots.h. Moved here from exec.c; the bodies are exec.c's.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "vk.h"
#include "record.h"
#include "vr_shots.h"
#include "../labo_premask_capture.h"
#include "../../pc_vr.h"
#include "../../pc_vr_config.h"
#include "../../platform.h"
#include "../../xr/xr_runtime.h"

uint64_t renderer_present_count(void);  // (device.c) the presents so far: the frame being recorded is this plus one
void renderer_submit(void);             // (exec.c) submits the commands recorded so far
bool rt_save_png(const char *path, const uint8_t *rgba, int w, int h);  // (main.c)

#define VR_SHOT_REQUESTS PC_VR_SHOT_PRESENTS  // SAVAGEWIND_PC_VR_SHOT: the most presents one run can ask for

// Everything the shots remember, for the process (vr_shots.h: why there is no reset).
static struct {
    // SAVAGEWIND_PC_VR_SHOT (the configuration's shot_presents): per requested present, a bit for each kind of shot
    // already saved for it (vr_shot_bit).
    unsigned kinds_saved[VR_SHOT_REQUESTS];
    // The untagged scene shots (vr_shot_scene_side): the present they name sides in, and the finished image (by
    // serial) that took each side in it (0: none yet).
    uint64_t scene_side_present;
    uint64_t scene_side_outputs[2];
    // The capture button's eye shot requests served so far (pc_vr_eye_shot_requests).
    unsigned eye_shot_requests_served;
} vr_shots;

// ------------------------------------------------------------------------------------------------- saving an image
// One 10-bit channel as an 8-bit PNG value: rescaled, or sRGB-encoded when srgb is set (encode A2B10G10R10 values,
// which are linear, as the headset shows them).
static uint8_t vr_shot_encode(uint32_t channel, bool srgb) {
    if (!srgb) return (uint8_t)((channel * 255u + 511u) / 1023u);
    const double linear = channel / 1023.0;
    const double encoded = linear <= 0.0031308 ? 12.92 * linear : 1.055 * pow(linear, 1 / 2.4) - 0.055;
    return (uint8_t)lround(fmin(1.0, fmax(0.0, encoded)) * 255.0);
}

bool vr_shot_image_savable(const TexBackend *src) {
    const bool depth = src && src->format == VK_FORMAT_D32_SFLOAT && src->aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    if (!src || !src->image || (src->format != VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
        src->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && src->format != VK_FORMAT_R8G8B8A8_SRGB && !depth) ||
        src->samples != 1 || src->layers != 1 || src->depth != 1 ||
        (!depth && src->aspect != VK_IMAGE_ASPECT_COLOR_BIT) || !src->width || !src->height ||
        src->width > 4096 || src->height > 4096) return false;
    return true;
}

// Saves src as a PNG at path: a single-sample 2D image of at most 4096x4096 in A2B10G10R10, B10G11R11 (HDR, through
// labo_premask_rgb8's preview mapping), sRGB RGBA8 or D32 depth (as grey, with a pixel census in the log). Copies the
// image first, so later reuse of its memory cannot change the pixels, then waits for the GPU; a GPU that does not
// finish within 10 seconds stops the process. srgb: encode A2B10G10R10 values to sRGB (vr_shot_encode); alpha: save an
// RGBA8 image's alpha as grey (the PNGs here are written opaque). No render pass may be open. Returns whether the file
// was written; with in_background, whether its pixels were read: a thread of its own encodes and writes the file
// (about a second and a half for an eye image, which would otherwise hold the frame), logging when it is done, so a
// game closed right after may leave it unwritten.
typedef struct {
    char path[80];
    uint8_t *rgba;
    uint32_t width, height;
} VrShotWrite;

static void *vr_shot_write_thread(void *argument) {
    VrShotWrite *write = argument;
    vk_save_png(write->path, write->rgba, write->width, write->height);
    free(write->rgba);
    free(write);
    return NULL;
}

static bool vr_save_png(TexBackend *src, const char *path, bool srgb, bool alpha, bool in_background) {
    const bool depth = src && src->format == VK_FORMAT_D32_SFLOAT && src->aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    if (!vr_shot_image_savable(src)) return false;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
        .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo image_memory = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &image_info, &image_memory, &image, &allocation, NULL) != VK_SUCCESS) return false;
    const uint64_t pixels = (uint64_t)src->width * src->height;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation buffer_allocation = VK_NULL_HANDLE;
    VmaAllocationInfo buffer_info;
    VkBufferCreateInfo buffer_create = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = pixels * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo buffer_memory = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (vmaCreateBuffer(g_vk.vma, &buffer_create, &buffer_memory, &buffer, &buffer_allocation, &buffer_info) !=
        VK_SUCCESS) {
        vmaDestroyImage(g_vk.vma, image, allocation);
        return false;
    }
    VkCommandBuffer commands = vk_cmd();
    vk_image_init_layout(commands, image, src->aspect);
    vk_full_barrier(commands);
    VkImageCopy copy = {.srcSubresource = {src->aspect, 0, 0, 1},
        .dstSubresource = {src->aspect, 0, 0, 1},
        .extent = {src->width, src->height, 1}};
    rec_CmdCopyImage(commands, src->image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vk_full_barrier(commands);
    VkBufferImageCopy read = {
        .imageSubresource = {src->aspect, 0, 0, 1},
        .imageExtent = {src->width, src->height, 1}};
    rec_CmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &read);
    VkMemoryBarrier2 host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &host};
    rec_CmdPipelineBarrier2(commands, &dependency);
    const uint64_t ready = vk_pending_seq();
    renderer_submit();
    rec_wait_submitted(ready);  // (the recorder hands it to the driver first)
    VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1, .pSemaphores = &g_vk.timeline, .pValues = &ready};
    const VkResult result = vkWaitSemaphores(g_vk.dev, &wait, 10000000000ull);
    if (result != VK_SUCCESS) {
        // Never inspect staging, recycle it, or destroy pending resources. This
        // bounded diagnostic stops the process on GPU timeout/device loss.
        FATAL("[labo-candidate] GPU readback wait failed: %d\n", result);
    }
    uint8_t *rgba = malloc((size_t)pixels * 4);
    bool saved = false;
    if (rgba) {
        VK_CHECK(vmaInvalidateAllocation(g_vk.vma, buffer_allocation, 0, VK_WHOLE_SIZE));
        const uint32_t *packed = buffer_info.pMappedData;
        uint64_t zero = 0, one = 0, invalid = 0;
        for (uint64_t i = 0; i < pixels; ++i) {
            if (depth) {
                float value;
                memcpy(&value, packed + i, sizeof value);
                zero += value == 0.0f; one += value == 1.0f;
                invalid += !isfinite(value) || value < 0 || value > 1;
                labo_mask_depth_rgb8(value, rgba + i*4);
            } else if (src->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
                labo_premask_rgb8(packed[i], rgba + i*4);
            } else if (src->format == VK_FORMAT_R8G8B8A8_SRGB) {  // (the eye-image producer's own images: their bytes)
                memcpy(rgba + i*4, packed + i, 4);
                if (alpha) rgba[i*4] = rgba[i*4+1] = rgba[i*4+2] = rgba[i*4+3];
            } else {
                rgba[i*4] = vr_shot_encode(packed[i] & 1023u, srgb);
                rgba[i*4+1] = vr_shot_encode((packed[i] >> 10) & 1023u, srgb);
                rgba[i*4+2] = vr_shot_encode((packed[i] >> 20) & 1023u, srgb);
                rgba[i*4+3] = (uint8_t)((packed[i] >> 30) * 85u);
            }
        }
        // Ensure build/ exists before saving so shots taken on a fresh data root do not silently fail.
        if (!strncmp(path, "build/", 6)) mkdir("build", 0755);
        // Raw Vulkan row orientation: no crop, UV transform or distortion.
        VrShotWrite *write = in_background ? malloc(sizeof *write) : NULL;
        pthread_t writer;
        pthread_attr_t detached;
        bool handed_over = false;
        if (write && snprintf(write->path, sizeof write->path, "%s", path) < (int)sizeof write->path &&
            !pthread_attr_init(&detached)) {
            write->rgba = rgba, write->width = src->width, write->height = src->height;
            pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
            handed_over = !pthread_create(&writer, &detached, vr_shot_write_thread, write);
            pthread_attr_destroy(&detached);
        }
        bool written_ok = handed_over;
        if (!handed_over) {
            free(write);
            written_ok = rt_save_png(path, rgba, (int)src->width, (int)src->height);
            if (written_ok) LOG("[vk] saved %s (%ux%u)\n", path, src->width, src->height);
            else LOG("[vk] saving %s failed\n", path);
        }
        if (depth) LOG("[labo-depth-pixels] pixels=%llu zero=%llu one=%llu invalid=%llu path=%s\n",
            (unsigned long long)pixels, (unsigned long long)zero,
            (unsigned long long)one, (unsigned long long)invalid, path);
        if (!handed_over) free(rgba);
        saved = written_ok;
    }
    vmaDestroyBuffer(g_vk.vma, buffer, buffer_allocation);
    vmaDestroyImage(g_vk.vma, image, allocation);
    return saved;
}

// ------------------------------------------------------------------------------------- SAVAGEWIND_PC_VR_SHOT shots
// SAVAGEWIND_PC_VR_SHOT=<present>[,<present>...] (at most VR_SHOT_REQUESTS; the configuration's shot_presents): at the
// first frame at or after each of those presents, every kind of image is saved once as
// build/vr-shot-<kind>-<present>.png. vr_shots.kinds_saved holds, per requested present, a bit for each kind already
// saved.

// The bit for a kind of shot.
static unsigned vr_shot_bit(const char *name) {
    return !strcmp(name, "submit0") ? 4096 : !strcmp(name, "submit1") ? 8192 :
        !strcmp(name, "hdr-eye0") ? 32 : !strcmp(name, "hdr-eye1") ? 64 :
        !strcmp(name, "hdr-scene0") ? 128 : !strcmp(name, "hdr-scene1") ? 256 :
        !strcmp(name, "scene0") ? 512 : !strcmp(name, "scene1") ? 1024 :
        !strcmp(name, "hud-alpha") ? 16 : name[0] == 'h' ? 8 : name[0] == 'c' ? 4 :
        name[strlen(name) - 1] == '1' ? 2 : 1;
}

bool vr_shot_due(const char *name) {
    const PcVrConfig *config = pc_vr_config();
    const unsigned bit = vr_shot_bit(name);
    const uint64_t present = renderer_present_count() + 1;
    for (unsigned request = 0; request < config->diagnostics.shot_count; ++request)
        if (present >= config->diagnostics.shot_presents[request] && !(vr_shots.kinds_saved[request] & bit))
            return true;
    return false;
}

void vr_shot(TexBackend *image, const char *name, bool alpha_as_grey) {
    const PcVrConfig *config = pc_vr_config();
    const uint64_t *requested = config->diagnostics.shot_presents;
    unsigned *done = vr_shots.kinds_saved;
    const unsigned bit = vr_shot_bit(name), requests = config->diagnostics.shot_count;
    const uint64_t present = renderer_present_count() + 1;
    for (unsigned request = 0; request < requests; ++request) {
        if (present < requested[request] || (done[request] & bit)) continue;
        done[request] |= bit;
        char path[80];
        snprintf(path, sizeof path, "build/vr-shot-%s-%llu.png", name, (unsigned long long)requested[request]);
        const bool saved = vr_save_png(image, path, true, alpha_as_grey, false);
        LOG("[pc-vr-eyes] shot %s present=%llu requested=%llu source=%ux%u saved=%d path=%s\n", name,
            (unsigned long long)present, (unsigned long long)requested[request], image->width, image->height, saved,
            path);
    }
}

int vr_shot_scene_side(uint64_t output_serial) {
    const uint64_t present = renderer_present_count() + 1;
    if (vr_shots.scene_side_present != present) {
        vr_shots.scene_side_present = present;
        memset(vr_shots.scene_side_outputs, 0, sizeof vr_shots.scene_side_outputs);
    }
    for (unsigned side = 0; side < 2; ++side) {
        if (vr_shots.scene_side_outputs[side] && vr_shots.scene_side_outputs[side] != output_serial) continue;
        vr_shots.scene_side_outputs[side] = output_serial;
        return (int)side;
    }
    return -1;
}

void vr_shot_slot_eyes(const VkImage slot_images[3], uint32_t half_width, uint32_t height) {
    // The capture button's requests not served yet (pc_vr_eye_shot_request): one pair for them, this frame's.
    const unsigned requests = pc_vr_eye_shot_requests();
    const bool requested = requests != vr_shots.eye_shot_requests_served;
    vr_shots.eye_shot_requests_served = requests;
    const uint64_t present = renderer_present_count() + 1;
    for (unsigned eye = 0; eye < 2; ++eye) {
        TexBackend eye_image = {.image = slot_images[eye], .format = VK_FORMAT_R8G8B8A8_SRGB, .width = half_width,
            .height = height, .depth = 1, .layers = 1, .levels = 1, .samples = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT};
        vr_shot(&eye_image, eye ? "submit1" : "submit0", false);
        if (!requested) continue;
        char path[80];
        snprintf(path, sizeof path, "build/vr-shot-mark%u-submit%u-%llu.png", requests, eye, (unsigned long long)present);
        // (read: the pixels are taken; the writer thread's "[vk] saved <path>" says the file is written)
        const bool read = vr_save_png(&eye_image, path, true, false, true);
        LOG("[pc-vr-eyes] shot of eye shot request %u present=%llu source=%ux%u read=%d path=%s\n", requests,
            (unsigned long long)present, half_width, height, read, path);
    }
}

void vr_shot_slot_hud(const VkImage slot_images[3], uint32_t hud_width, uint32_t hud_height) {
    TexBackend hud = {.image = slot_images[2], .format = VK_FORMAT_R8G8B8A8_SRGB, .width = hud_width,
        .height = hud_height, .depth = 1, .layers = 1, .levels = 1, .samples = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT};
    vr_shot(&hud, "hud", false);
    vr_shot(&hud, "hud-alpha", true);
}

static _Atomic unsigned eye_shot_requests;

void pc_vr_eye_shot_request(void) {
    if (!pc_vr_enabled()) return;
    const unsigned request = atomic_fetch_add_explicit(&eye_shot_requests, 1, memory_order_relaxed) + 1;
    // Where the pair was taken, for going back to it: the player's place and the game camera as `pos` gives them (a
    // line `goto` takes), and the head as the XR runtime last located it (LOCAL space, with the calibration the eye
    // cameras are placed from).
    extern bool control_place_line(char *line, size_t size);
    char place[160] = "not in the world";
    control_place_line(place, sizeof place);
    XrPoseSnapshot pose = {0};
    const bool tracked = xr_runtime_get_pose(&pose) == XR_POSE_VALID;
    LOG("[pc-vr] eye shot %u requested: place %s; head %s xyzw %.5f %.5f %.5f %.5f; eyes at %.4f %.4f %.4f / "
        "%.4f %.4f %.4f; calibration heading xyzw %.5f %.5f %.5f %.5f origin %.4f %.4f %.4f\n", request, place,
        tracked ? "tracked" : "not tracked", pose.orientation_xyzw[0], pose.orientation_xyzw[1],
        pose.orientation_xyzw[2], pose.orientation_xyzw[3], pose.eyes[0].position_xyz[0],
        pose.eyes[0].position_xyz[1], pose.eyes[0].position_xyz[2], pose.eyes[1].position_xyz[0],
        pose.eyes[1].position_xyz[1], pose.eyes[1].position_xyz[2], pose.calibration.heading_xyzw[0],
        pose.calibration.heading_xyzw[1], pose.calibration.heading_xyzw[2], pose.calibration.heading_xyzw[3],
        pose.calibration.origin_xyz[0], pose.calibration.origin_xyz[1], pose.calibration.origin_xyz[2]);
}

// The eye shot's keyboard key, Right Ctrl, read from the keyboard's own state and not from the window's events: in
// the headset the game's desktop window often lacks the focus, and Windows keeps an Xbox controller's Share button
// for its own screenshots.
#ifdef _WIN32
__declspec(dllimport) short __stdcall GetAsyncKeyState(int virtual_key);  // (user32; windows.h is not wanted here)
#endif
void pc_vr_eye_shot_key_poll(void) {
#ifdef _WIN32
    enum { VIRTUAL_KEY_RIGHT_CONTROL = 0xA3 };
    if (!pc_vr_enabled()) return;
    static bool was_down;  // (the input thread alone)
    const bool down = (GetAsyncKeyState(VIRTUAL_KEY_RIGHT_CONTROL) & 0x8000) != 0;
    if (down && !was_down) pc_vr_eye_shot_request();
    was_down = down;
#endif
}

unsigned pc_vr_eye_shot_requests(void) { return atomic_load_explicit(&eye_shot_requests, memory_order_relaxed); }
