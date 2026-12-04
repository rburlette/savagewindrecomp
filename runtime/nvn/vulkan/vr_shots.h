// PC VR renderer: diagnostic image shots (D048 onward), runtime/nvn/vulkan/vr_shots.c.
//
// A shot saves one GPU image of the PC VR path as a PNG under build/ (in the data folder), to see without a headset
// what the eye images, the HUD's own image and the panels hold at a chosen moment. Diagnostics only: nothing here is
// part of what the headset shows, and with neither setting below a call costs a few string compares and a counter.
//
// When shots are taken:
//  - SAVAGEWIND_PC_VR_SHOT=<present>[,<present>...] (at most 8 presents): at the first frame at or after
//    each listed present, each kind of image is saved once, as build/vr-shot-<kind>-<present>.png. The kinds, named by
//    the call sites in exec.c: submit0/1 (the slot's eye images, as the XR owner copies them), combined (the final
//    image), hud and hud-alpha (the slot's cropped HUD image, and its coverage as grey),
//    hdr-eye0/1 and eye0/1 (a tagged stereo eye's HDR scene and finished image, at its scene-final draw), hdr-scene0/1 and
//    scene0/1 (the same without a stereo tag, the eyes named only by the order of their images).
//  - The controller's capture button, in any PC VR run (pc_vr_eye_shot_request, runtime/pc_vr.h): the next frame's
//    eye images as the XR owner copies them, as build/vr-shot-mark<n>-submit0/1-<present>.png, n the press's number.
// "Present" is the renderer's present count plus one, the frame being recorded (renderer_present_count, device.c).
//
// Cost: each saved image is copied, the frame's commands so far are submitted, and the render thread waits for the GPU
// (a GPU that does not finish within 10 seconds stops the process) and then encodes and writes the file. A shot frame
// stalls; frames without one are not touched.
//
// Threading and preconditions: every call is serialised by gpu_lock (from backend_execute's draws and the lens pass,
// and from backend_present, which game threads and the window loop both call), so the module's state needs no lock of
// its own. No render pass may be open
// when a shot can save: exec.c ends its pass first (vr_shot_after_draw after a draw; vr_capture_eyes has ended it before
// its copies). The images are in VK_IMAGE_LAYOUT_GENERAL, as every image of this backend is, and stay alive through
// the call, which waits for the GPU before it returns.
//
// State and reset: the module keeps its state in vr_shots.c and has no reset owner. It lives for the process, which is
// right for all of it: the schedule comes from the configuration (read once, pc_vr_config.h) and names presents of
// the renderer's count, which runs on through a game reset (device.c never restarts it), so a requested present means the same moment across a
// reboot; the eye naming of the scene shots starts again at the next present.
#ifndef SAVAGEWIND_VR_SHOTS_H
#define SAVAGEWIND_VR_SHOTS_H

#include <stdbool.h>
#include <stdint.h>

#include "vk.h"

// Whether vr_shot can save this image: a single-sample 2D image of at most 4096x4096 in A2B10G10R10, B10G11R11, sRGB
// RGBA8 or D32 depth. exec.c asks before ending its render pass for a shot, so that a pass ends exactly when an image
// will be saved.
bool vr_shot_image_savable(const TexBackend *src);

// Whether vr_shot(name) would save this frame: a requested present has been reached and this kind is not saved for it
// yet. For call sites that must prepare something first (a copy, a log line, the end of a render pass).
bool vr_shot_due(const char *name);

// Saves image as the shot `name` for each requested present it is due for. HDR inputs use labo_premask_rgb8's finite
// x/(1+x) preview mapping, LDR and composed images the headset's sRGB encoding: compare what HDR and LDR images cover,
// not their brightness. alpha_as_grey: save an RGBA8 image's alpha (the HUD's coverage) as grey instead of its colour.
void vr_shot(TexBackend *image, const char *name, bool alpha_as_grey);

// Which side (0 or 1) the finished image output_serial is in this frame's untagged scene shots, the eyes being known
// only by the order of their images; -1 when both sides already have other images. Called at each scene-final draw
// without a stereo tag, which then shoots hdr-scene<side> and scene<side>.
int vr_shot_scene_side(uint64_t output_serial);

// The shots of the slot's images at the lens pass, after vr_capture_eyes filled them (slot_images: the left eye, the
// right eye at half_width x height, and the cropped HUD image at hud_width x hud_height; all sRGB RGBA8): submit0/1...
void vr_shot_slot_eyes(const VkImage slot_images[3], uint32_t half_width, uint32_t height);
// ... and, when the slot holds this frame's HUD, hud and hud-alpha.
void vr_shot_slot_hud(const VkImage slot_images[3], uint32_t hud_width, uint32_t hud_height);

#endif
