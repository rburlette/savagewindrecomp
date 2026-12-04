// PC VR renderer: the eye-image producer (D048 onward), runtime/nvn/vulkan/vr_eyes.c.
//
// Responsible for: the images the headset is fed. On scene frames each eye's placement and world-tied HUD draws render
// directly into its own sRGB RGBA8 slot image (slot->image[0..1], encoding linear values directly without the shared
// side-by-side combined target or a lens-pass eye blit), while flat HUD draws render directly into the cropped 16:9
// sRGB HUD slot image (slot->image[2], D057). On 2D menu frames (or flipped-row/fallback frames) the lens pass blits
// any unrendered halves from combined into the slot. At the next game present the slot is offered to the XR owner
// thread as an eye pair (vr_frame.h): a scene, a scene with its HUD panel, or a menu panel; or nothing, and the slot
// is handed back. Also the panels' place and size (D056, D068).
//
// Not owned here: recognising the frame's draws (exec.c's draw hooks set vr_eyes.frame and vr_eyes.final_backend), the
// render passes (exec.c ends its pass before a capture), the shots (vr_shots.c), the crosshair's depth sample
// (exec.c), and the swapchains and layers (the XR owner, runtime/xr).
//
// Life cycle of a slot (VrEyeSlot, VR_EYE_SLOTS of them):
//  1. armed: the first eye/HUD claim or capture configures the producer (vr_eyes.state 1), or switches it off (-1);
//  2. claimed: the first direct eye placement (vr_eyes_claim_eye), flat HUD draw (vr_eyes_claim_hud), or lens pass
//     (vr_eyes_capture_claim) takes a slot whose busy flag is clear (compare and swap) into vr_eyes.filling;
//  3. filled: direct eye/HUD passes render into slot->view[0..2]; vr_eyes_capture_fill skips blits when both eyes
//     rendered direct (or blits missing halves from combined); vr_eyes_capture_done notes vr_eyes.ready_seq;
//  4. offered or released: at the next present (vr_eyes_present) the slot goes to the XR owner
//     with the offer, or is released at once (not a game frame, nothing to offer, or the offer refused). The game reset
//     releases a slot still being filled (vr_eyes_game_reset);
//  5. released by the XR owner: once its copy of an accepted pair has completed, the XR owner thread calls the offer's
//     release callback, which clears busy.
// Every slot claimed is offered or released exactly once; busy is never cleared while the XR owner may read the images.
//
// Threading: the capture and the present are serialised by gpu_lock, not bound to one thread: the capture runs inside
// backend_execute's draws, the present inside backend_present, which game threads and the window loop both call. The
// game reset runs without the lock, on the main thread with the guest threads stopped and the device idle
// (backend_reset), so nothing else can be in here. The one field another thread writes is VrEyeSlot.busy: the XR
// owner clears it (release, memory_order_release) when it is done with a slot.
//
// Images: each slot's three images are allocated on first use at the final image's half size, kept for the process,
// and reallocated (the old ones destroyed through vk_defer_image) only when a window resize changes that size while the
// XR owner holds none of them. The XR owner reads them only between an accepted offer and its release call.
//
// The struct is public (extern VrEyes vr_eyes) because exec.c's draw hooks read the producer's state and write the
// frame's findings on the per-draw path, where they must stay plain loads and stores. It is defined in exec.c, the
// translation unit of those hooks, so that their accesses stay direct (with MinGW, clang reaches a global of another
// object through a pointer it loads first); this module's per-frame code takes that indirection instead.
#ifndef SAVAGEWIND_VR_EYES_H
#define SAVAGEWIND_VR_EYES_H

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "vk.h"
#include "vr_frame.h"

// D048: the game centres HUD and menus in each half of its final image on the Labo lens centre: the placement
// polygon's centre, measured at 0.125 of the half's NDC width toward the nose. D068: 2D content reaches the headset
// only on quads (D056 menus, D057 HUD) cropped from the left half, so it stays where the game draws it.
#define VR_LENS_CENTER_NDC 0.125f

// D056, D057, D068: 2D content on a world-locked quad, a virtual screen. Menus (frames without a scene) and the
// gameplay HUD (its own image) show the left eye's screen, cropped from its half, to both eyes on one quad layer in
// LOCAL space at the D053 calibration: `distance` metres ahead along the calibrated heading (menus: their setting;
// the HUD: pc_vr_hud_distance of its setting), centred on the eye FOV's vertical centre. Leaning toward it brings it
// closer.
//
// One image for both eyes: the game draws its Labo menus and HUD with their own per-eye offsets (the inventory's text
// about 31 eye pixels, the gameplay hearts about 52, its 3D Link and blurred world backdrop by other amounts), which
// on a flat panel fused each layer at a different depth. Cropping also cuts the layers that reach past the screen.
//
// The screen, in guest pixels of a 960x1080 half: centred on the lens centre, reaching the nasal edge (the outer
// edge, 3 pixels further out, is cut to keep the rectangle centred), rows 293.5 to 786.5 (from title, inventory and
// pause captures). The quad is 16:9 and VR_SCREEN_WIDTH metres wide per metre of distance (about 80 degrees):
// the size the former D050 transform gave the screen on the Quest 3's projection layer, where the menu and HUD
// distances were chosen. (exec.c's world-tied HUD sizes its markers from the same screen.)
#define VR_SCREEN_HALF_W (480.0 * (1.0 - VR_LENS_CENTER_NDC))
#define VR_SCREEN_HALF_H 246.5
#define VR_SCREEN_WIDTH 1.666
// Tangent (metres per metre of distance) per square guest pixel of the 16:9 virtual screen: keeps the centred 16:9
// panel at VR_SCREEN_WIDTH x (VR_SCREEN_WIDTH * 9/16) and matches world-tied HUD markers to the same pixel scale.
#define VR_SCREEN_TAN_PER_PIXEL ((VR_SCREEN_WIDTH * 9.0 / 16.0) / (2.0 * VR_SCREEN_HALF_H))

// Maximum resolution of the cropped 16:9 HUD quad image (24-25 PPD on Quest 3 at 80 degrees; BOTW UI is 1280x720).
#define VR_HUD_MAX_WIDTH 1920u
#define VR_HUD_MAX_HEIGHT 1080u

// The HUD quad's guest-pixel crop rectangle inside the 960x1080 left half.
static inline void vr_eyes_hud_crop(bool centred, double *crop_x0, double *crop_y0,
                                    double *crop_width, double *crop_height) {
    const double center_x = centred ? 480.0 : 480.0 * (1.0 + VR_LENS_CENTER_NDC);
    const double half_w = centred ? VR_SCREEN_HALF_H * 16.0 / 9.0 : VR_SCREEN_HALF_W;
    *crop_x0 = center_x - half_w;
    *crop_y0 = 540.0 - VR_SCREEN_HALF_H;
    *crop_width = 2.0 * half_w;
    *crop_height = 2.0 * VR_SCREEN_HALF_H;
}

// Cropped HUD target pixel dimensions for one eye half of eye_width x eye_height: matches eye density up to
// VR_HUD_MAX_WIDTH x VR_HUD_MAX_HEIGHT with square guest pixels.
static inline void vr_eyes_hud_size(uint32_t eye_width, uint32_t eye_height, bool centred,
                                    uint32_t *hud_width, uint32_t *hud_height) {
    double crop_x0, crop_y0, crop_width, crop_height;
    vr_eyes_hud_crop(centred, &crop_x0, &crop_y0, &crop_width, &crop_height);
    const double scale_eye = fmax((double)eye_width / 960.0, (double)eye_height / 1080.0);
    const double scale_max = fmin((double)VR_HUD_MAX_WIDTH / crop_width, (double)VR_HUD_MAX_HEIGHT / crop_height);
    const double scale = fmin(scale_eye, scale_max);
    long width = lround(crop_width * scale);
    long height = lround(crop_height * scale);
    if (width < 2) width = 2;
    if (height < 2) height = 2;
    if (width > (long)VR_HUD_MAX_WIDTH) width = (long)VR_HUD_MAX_WIDTH;
    if (height > (long)VR_HUD_MAX_HEIGHT) height = (long)VR_HUD_MAX_HEIGHT;
    *hud_width = (uint32_t)width;
    *hud_height = (uint32_t)height;
}

// Guest-pixel to cropped HUD pixel transform: x_px = x_guest * scale_x + offset_x, y_px = y_guest * scale_y + offset_y.
static inline void vr_eyes_hud_transform(uint32_t hud_width, uint32_t hud_height, bool centred,
                                         float *scale_x, float *scale_y, float *offset_x, float *offset_y) {
    double crop_x0, crop_y0, crop_width, crop_height;
    vr_eyes_hud_crop(centred, &crop_x0, &crop_y0, &crop_width, &crop_height);
    const double sx = (double)hud_width / crop_width;
    const double sy = (double)hud_height / crop_height;
    *scale_x = (float)sx;
    *scale_y = (float)sy;
    *offset_x = (float)(-crop_x0 * sx);
    *offset_y = (float)(-crop_y0 * sy);
}

// One set of owned images. VR_EYE_SLOTS of them: the one being filled, the one XR shows, and two queued behind
// it (D081: with the GPU overlap on, the game can run a frame ahead).
enum { VR_EYE_SLOTS = 4 };
typedef struct {
    VkImage image[3];      // left eye, right eye (width x height), cropped HUD (hud_width x hud_height, R8G8B8A8_SRGB)
    VmaAllocation memory[3];
    VkImageView view[3];   // color-attachment views of image[0..2] for direct sRGB eye & HUD rendering
    uint8_t eyes_drawn;    // bit 0/1: image[0]/image[1] rendered directly this frame (skips lens-pass eye blit)
    bool hud;              // image[2] holds this frame's HUD (set on first HUD draw or 3D overlay of the frame)
    atomic_bool busy;      // set while it is being filled or the XR owner holds it (until vr_eye_slot_release)
} VrEyeSlot;

// The producer's state. Each field says who writes it; "survives the game reset" means vr_eyes_game_reset leaves it.
typedef struct {
    // Written by this module. Survive the game reset: the GPU's blit support and the window's row order do not change
    // with the game.
    int state;  // 0 not configured yet, 1 armed, -1 off (read by exec.c's draw hooks)
    bool flip;  // flip rows when copying (the window present's row order)
    // Written by this module at a capture that follows a resize. Survive the game reset with the images they describe.
    uint32_t width, height;          // one half of the final image, in allocated pixels: the eye images' size
    uint32_t hud_width, hud_height;  // cropped 16:9 HUD quad size (capped at VR_HUD_MAX_WIDTH x VR_HUD_MAX_HEIGHT)
    bool hud_centred;                // pc_vr_ui_centred() when hud_width/hud_height were chosen
    // Written by this module (busy also by the XR owner thread). Survive the game reset: the device and the images live
    // on, and the XR owner may still hold a slot it will release.
    VrEyeSlot slots[VR_EYE_SLOTS];

    // The frame being recorded; handed over and cleared at each present (vr_eyes_present). The slot is the frame's
    // claim on owned images: it is offered or released, never just forgotten, so it is not one of the findings.
    // Written by this module; filling is released and cleared by the game reset. Claimed by the first direct eye
    // placement (vr_eyes_claim_eye), the first flat HUD draw (vr_eyes_claim_hud), or at the lens pass
    // (vr_eyes_capture_claim).
    VrEyeSlot *filling;       // the slot being filled this frame (NULL until first eye/HUD draw or lens pass)
    bool filling_eyes;        // true once the lens pass finished eye capture into filling
    bool combined_synced;     // true once direct eye images were blitted back to combined for an on-demand reader
    uint64_t eye_skipped_frame;  // present+1 when a direct eye claim failed, so the frame falls back consistently
    uint64_t hud_skipped_frame;  // present+1 when a HUD slot claim failed, so the frame falls back consistently
    uint64_t ready_seq;       // the GPU submission after which the writes/copies into filling are complete
    // Written by exec.c's draw hooks during the frame (vr_frame.h says which hook sets which field); copied and reset
    // by this module at each present and at the game reset.
    VrFrameFindings frame;  // what this frame's draws established (vr_frame.h); reset at each present and game reset

    // Written by exec.c's draw hooks (the eye placement, the display draw, the window mirror), read by its
    // vr_is_final_image. Survives the game reset, as it always has: the next placement or lens pass renews it, and until
    // then it is only compared, never dereferenced.
    // The final image: the image the lens pass samples (NULL until the first lens pass). Kept as the backend image,
    // not the texture object: textures made over the same memory share it (textures.c).
    const void *final_backend;
    // Written by this module at a scene present with the HUD (D057); survive the game reset, so the next scene's HUD
    // eases from where it was.
    double hud_distance_m;   // the HUD panel's eased distance, metres (0: never placed)
    uint64_t hud_placed_ns;  // when it was last eased (SDL_GetTicksNS; 0: never)
    // Written by this module: the kind log (each change of kind, for the first 200). Survive the game reset.
    const char *last_kind;  // the previous offer's kind name (NULL before the first)
    unsigned kind_changes;  // the changes logged so far
    // Counts, for the log; written by this module, for the whole run.
    uint64_t captured, offered, accepted, rejected, busy_skips, incomplete, misplaced_frames, menu_pairs, resized;
    uint64_t direct_eyes;     // captured frames where both eyes rendered directly into slot->image[0..1] (0 lens-pass blits)
    uint64_t combined_syncs;  // on-demand blits back to combined for unexpected gameplay readers/writers
    uint64_t unbound;  // scene frames drawn only with the game's own camera (VR_FRAME_REJECTED_UNBOUND)
    uint64_t unbound_stretches;  // runs of them (a load, a lost binding)
    uint64_t unbound_since;      // the present the current run began at (0: none)
} VrEyes;

extern VrEyes vr_eyes;  // (defined in exec.c: see above)

// ---- Direct-to-slot eye & HUD claim (exec.c vr_hud_pass_color0 / vr_handle_overlay_placement):
// Claims a free slot into vr_eyes.filling (or reuses it) and ensures its images and views are allocated so eye
// placements and world-HUD draws render directly into slot->image[eye] (R8G8B8A8_SRGB, width x height) with zero
// combined-image eye blit. NULL: unavailable this frame (producer off, flipped rows, resize blocked, or all slots busy).
VrEyeSlot *vr_eyes_claim_eye(const TexBackend *final_image, unsigned eye, VkCommandBuffer commands);
// Same for flat HUD draws rendering directly into slot->image[2] (R8G8B8A8_SRGB, cropped hud_width x hud_height).
VrEyeSlot *vr_eyes_claim_hud(const TexBackend *final_image, VkCommandBuffer commands);
// On-demand fallback sync: blits any directly rendered eye images in slot back into combined's halves so an unexpected
// gameplay reader/writer of combined sees up-to-date pixels. Precondition: no render pass open.
void vr_eyes_blit_to_combined(VrEyeSlot *slot, const TexBackend *combined);

// ---- At the lens pass (exec.c vr_capture_eyes), which reads the finished final image `combined`, in this order:
// Arms the producer on first use, follows a window resize (reallocating the slots' images only while the XR owner holds
// none of them), and reuses vr_eyes.filling if HUD already claimed it or claims a free slot. Records no GPU command.
// NULL: nothing is captured this frame (producer off, no size, images still held after a resize, or every slot busy).
VrEyeSlot *vr_eyes_capture_claim(const TexBackend *combined);
// Copies both halves of combined into the claimed slot's eye images (slot->image[2] already holds any HUD drawn this
// frame directly). Precondition: no render pass open. False: the slot's images could not be allocated; the producer is
// off for good and the slot is released.
bool vr_eyes_capture_fill(VrEyeSlot *slot, const TexBackend *combined);
// After the hub's other lens pass work (shots, the crosshair's depth): marks filling_eyes and notes vr_eyes.ready_seq.
void vr_eyes_capture_done(void);

// ---- At each present (exec.c vk_vr_present, from backend_present after the present's submission):
// Hands over this frame's slot and findings and clears both for the next frame; then, for a captured game frame,
// classifies it (vr_frame.h) and offers the slot to the XR owner, or releases it: submits the copies first when they are
// not submitted yet (submitted_seq: the executor's last submitted number, read by the caller), queries the pose for a
// frame without a scene, builds the panel the kind needs, eases the HUD distance on a scene with its HUD, counts and
// logs. A UI re-presentation (game_present_id 0) has its slot released unoffered. Returns whether the frame was a
// captured game frame (a slot filled at a game present, offered or released here), the frames the quick menu shots
// count. The caller reads anything it needs of vr_eyes.frame before the call, which resets it.
bool vr_eyes_present(uint64_t game_present_id, uint64_t submitted_seq);

// ---- At the in-place reboot (exec.c vk_exec_reset, GPU idle): releases a slot still being filled and forgets the
// frame in progress and the held scene. Pairs the XR owner accepted come back through its release callback.
void vr_eyes_game_reset(void);

#endif
