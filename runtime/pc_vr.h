// PC VR, switched on by vr = 1 in savagewind.ini: the switch and launch settings shared by the
// launcher, the game hooks and the renderer, the startup into the game's Labo VR mode, and the 2D panels' distances
// (runtime/pc_vr.c). Every setting, and its default: the configuration (runtime/pc_vr_config.h). The other parts: the
// XR owner (runtime/xr/), head look and native eye views (runtime/hle/pc_vr_*), the renderer's eye images and panels
// (runtime/nvn/vulkan/exec.c, the vr_ functions), the world-tied HUD (pc_vr_hud.h).
#pragma once
#include <stdbool.h>
#include "cpu.h"
#include "nvn/output_scale.h"
#include "pc_vr_config.h"

#ifdef __cplusplus
extern "C" {
#endif

// Depth setting of a world-locked 2D panel (pc_vr.c), 0 while PC VR is off: the menus' distance in metres
// (D056, 0.1..20) or the gameplay HUD's distance as a multiple of the camera target's (D057, 0.1..4).
typedef enum { PC_VR_PANEL_MENU, PC_VR_PANEL_HUD } PcVrPanel;

// Optional import wrappers for the pinned original mode-2 tracking lifecycle.
// Returns NULL for all other imports, including ordinary desktop launch.
typedef void (*PcVrHostFn)(Cpu *);

#ifdef SAVAGEWIND_PC_VR

// Strict, process-latched opt-in shared by launcher, game hooks and renderer (pc_vr_config()->enabled).
bool pc_vr_enabled(void);

// PC VR's own shader translations are used (pc_vr_config()->shader_variants): always in PC VR, and in a run that only
// prepares its shaders, which needs neither the OpenXR runtime nor the headset.
bool pc_vr_shader_variants(void);

// The controller keeps working while the game's desktop window lacks the focus (runtime/hle/input.c): in PC VR the
// headset is the display, and a desktop window brought to the front would otherwise silence the controller mid-play.
// The keyboard and mouse still follow the window's focus.
bool pc_vr_controller_without_focus(void);

// The controller's capture button (the free-fly binding; runtime/hle/input.c, any thread) asks for the eye images the
// headset is given in the next frame, saved at full size as build/vr-shot-mark<n>-submit0/1-<present>.png in the data
// folder (runtime/nvn/vulkan/vr_shots.c, Commit 5 tooling). No-ops when vr_shots.h is absent from the standalone core.
#if defined(__has_include) && __has_include("nvn/vulkan/vr_shots.h")
void pc_vr_eye_shot_request(void);
void pc_vr_eye_shot_key_poll(void);
unsigned pc_vr_eye_shot_requests(void);
#else
static inline void pc_vr_eye_shot_request(void) {}
static inline void pc_vr_eye_shot_key_poll(void) {}
static inline unsigned pc_vr_eye_shot_requests(void) { return 0; }
#endif

// The exact raster size for both eye rendering and submission, PC VR only: the eye scale's pixels in the OpenXR
// runtime's view shape once discovery has run (pc_vr_eye_size.h). False: the eye targets keep Labo's shape (EyeScale alone, or none). Poses/FOV remain runtime-derived.
bool pc_vr_eye_size(unsigned *width, unsigned *height);
// While playing, an eye scale in place of the configuration's for pc_vr_eye_size (runtime/nvn/vulkan/vr_dlaa.c: its
// DLSS mode's), from the next frame: the renderer's scaled targets and the headset's images follow the size; 0 or 1: the
// configuration's again.
void pc_vr_eye_scale_override(double scale);
// When PC VR is enabled, populates `out` with the exact eye-backed or unreshaped 16:9 scale and returns true.
bool pc_vr_output_scale(double drawable_width, double drawable_height, OutScale *out);

// The game version's PC VR sites are there (runtime/game_sites.h GAME_SITES_PC_VR; a version tools/game_sites.py
// finds them all in) and main is laid out as they were found: the hooks take their addresses from g_site.
bool pc_vr_main_compatible(void);

// Pinned BOTW 1.8.2 lifecycle predicate. The caller must additionally check
// the SDK import's exact return site before changing that call's behavior.
bool pc_vr_labo_mode2_tracking(const Cpu *cpu);

PcVrHostFn pc_vr_lifecycle_lookup(const char *name);

// Called from the existing original title-menu update hook on the guest thread.
// Requests the original VR-object transition once the platform manager exists.
void pc_vr_startup_tick(void);

// Read-only completion/timeout poll from the game's persistent frame-wait
// hook. No original guest function is called from this path.
void pc_vr_startup_poll(void);

double pc_vr_panel_depth(PcVrPanel which);

// D057: the HUD quad's distance in metres, `depth` times the camera target's distance `focus_m` (near Link, so it
// follows the camera's zoom and the world scale), eased from `previous_m` over `dt_s` seconds in log distance (time
// constant 0.25 s, so a camera cut moves it smoothly; `previous_m` 0 starts at the target), within 0.1..20 m. Without
// a focus distance it keeps `previous_m`, or 0.77 m.
double pc_vr_hud_distance(double depth, double focus_m, double previous_m, double dt_s);

// D057: how far ahead the game camera's target (near Link) appears, in metres at the current world scale; 0 until the
// stereo views have run (hle/pc_vr_stereo.c).
double pc_vr_camera_focus_distance(void);

// Thread-local handoff carrying the CPU game_present_id from nvn/objects.c to vulkan/device.c backend_present()
// without altering upstream's backend_present(NvnTexture *) signature (UI replays on the main thread see 0).
void pc_vr_present_set_id(uint64_t game_present_id);
uint64_t pc_vr_present_take_id(void);

// Split long Vulkan G-buffer passes while GPU is idle (D063; PC VR default; SAVAGEWIND_VK_SPLIT_PASSES=0/1).
bool pc_vr_split_passes_on(void);
int pc_vr_submit_draw_count(void);

// Decouples grass reach distance from VR's wide lateral culling tan(fovy/2) (hle/pc_vr_cull_view.c).
float pc_vr_grass_distance_tan(uint64_t volume, float volume_tan);

#else

static inline bool pc_vr_enabled(void) { return false; }
static inline bool pc_vr_shader_variants(void) { return false; }
static inline bool pc_vr_controller_without_focus(void) { return false; }
static inline void pc_vr_eye_shot_request(void) {}
static inline void pc_vr_eye_shot_key_poll(void) {}
static inline unsigned pc_vr_eye_shot_requests(void) { return 0; }
static inline bool pc_vr_eye_size(unsigned *width, unsigned *height) {
    if (width) *width = 0;
    if (height) *height = 0;
    return false;
}
static inline void pc_vr_eye_scale_override(double scale) { (void)scale; }
static inline bool pc_vr_output_scale(double drawable_width, double drawable_height, OutScale *out) {
    (void)drawable_width; (void)drawable_height; (void)out;
    return false;
}
static inline bool pc_vr_main_compatible(void) { return false; }
static inline bool pc_vr_labo_mode2_tracking(const Cpu *cpu) { (void)cpu; return false; }
static inline PcVrHostFn pc_vr_lifecycle_lookup(const char *name) { (void)name; return NULL; }
static inline void pc_vr_startup_tick(void) {}
static inline void pc_vr_startup_poll(void) {}
static inline double pc_vr_panel_depth(PcVrPanel which) { (void)which; return 0; }
static inline double pc_vr_hud_distance(double depth, double focus_m, double previous_m, double dt_s) {
    (void)depth; (void)focus_m; (void)previous_m; (void)dt_s;
    return 0.77;
}
static inline double pc_vr_camera_focus_distance(void) { return 0; }
static inline void pc_vr_present_set_id(uint64_t game_present_id) { (void)game_present_id; }
static inline uint64_t pc_vr_present_take_id(void) { return 0; }
static inline bool pc_vr_split_passes_on(void) { return false; }
static inline int pc_vr_submit_draw_count(void) { return 300; }
static inline float pc_vr_grass_distance_tan(uint64_t volume, float volume_tan) { (void)volume; return volume_tan; }

#endif

#ifdef __cplusplus
}
#endif
