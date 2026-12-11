// PC VR's configuration (runtime/pc_vr_config.c): its settings and its diagnostics, read once, at the first use, and
// constant after.
//
// The settings are savagewind.ini keys, as upstream's own are (runtime/settings.c hands PC VR the vr* lines it reads
// and asks it to write them back): `vr = 1` is PC VR, in its play configuration, and each other key's default is the
// play value (D130, D132), so a settings file with `vr = 1` alone plays as the play runs do. `savagewind settings set
// vr_resolution_scale 1.2` changes one. A value outside its range is not taken: the default stays and the configuration line
// names it under "ignored".
//
// The diagnostics are launch options (runtime/launch_flags.h), environment flags all off by default: traces, shots,
// timing lines and A/B switches (SAVAGEWIND_PC_VR_<name>). PC VR's configuration is logged once, as
// "[pc-vr] configuration: ...", when PC VR is on.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PC_VR_GAME_UNITS_PER_METER_DEFAULT 14.53
#define PC_VR_MENU_DISTANCE_DEFAULT 0.77  // metres (D056: the user's choice in the headset)
#define PC_VR_MENU_DISTANCE_MIN 0.1
#define PC_VR_MENU_DISTANCE_MAX 20.0
#define PC_VR_HUD_DEPTH_DEFAULT 0.9       // times the camera target's distance (D057: where the user set it by hand)
#define PC_VR_HUD_DEPTH_MIN 0.1
#define PC_VR_HUD_DEPTH_MAX 4.0
// Multiplier on the OpenXR runtime's recommended per-eye resolution (1.0 = exact 1:1 with runtime target).
#define PC_VR_RESOLUTION_SCALE_DEFAULT 1.0
#define PC_VR_RESOLUTION_SCALE_MIN 0.5
#define PC_VR_RESOLUTION_SCALE_MAX 2.0
// (the user's session on Link of 2026-11-18 and two places on the simulator: at 0.8 as many models are detailed as by
// the game's own measure, the depth along the view, and none is coarser within 30 degrees of the view's centre; the
// user's look in the headset decides)
#define PC_VR_MODEL_DISTANCE_DEFAULT 0.8  // times a model's distance, for its level of detail
#define PC_VR_MODEL_DISTANCE_MIN 0.25
#define PC_VR_MODEL_DISTANCE_MAX 2.0
// The headset pace (runtime/pc_vr_pace.h, D130, D143, D153): a game frame every 1 display frame (72 a second at
// 72 Hz), starting 2.5 ms before a display frame's start with adaptive offset & pose-wait budgeting (starting at 7.5 ms).
#define PC_VR_HEADSET_PACE_DEFAULT 1
#define PC_VR_HEADSET_PACE_MAX 6
#define PC_VR_PACE_OFFSET_MS_DEFAULT -2.5
#define PC_VR_PACE_OFFSET_MS_LIMIT 50.0  // either way
#define PC_VR_POSE_WAIT_MS_DEFAULT 7.5
#define PC_VR_POSE_WAIT_MS_MAX 20.0
#define PC_VR_PACE_ADAPTIVE_DEFAULT 1
// DLSS on each eye (D132, D153): rendered vr_dlss_ratio times smaller each way and brought up to the eye output size.
#define PC_VR_DLSS_RATIO_DEFAULT 1.3
#define PC_VR_DLSS_RATIO_MAX 3.0
#define PC_VR_SHOT_PRESENTS 8

// vr_antialiasing: off (the eye images as the game makes them, its FXAA), NVIDIA's DLAA or DLSS, or portable
// compute SGSR 2 on each eye (runtime/nvn/vulkan/vr_dlaa.h, vr_sgsr2.h).
typedef enum {
    PC_VR_ANTIALIASING_OFF, PC_VR_ANTIALIASING_DLAA, PC_VR_ANTIALIASING_DLSS, PC_VR_ANTIALIASING_SGSR2,
    PC_VR_ANTIALIASING_COUNT
} PcVrAntialiasing;
#define PC_VR_ANTIALIASING_DEFAULT PC_VR_ANTIALIASING_DLSS

// vr_vrs: fixed foveated radial Variable Rate Shading (VK_KHR_fragment_shading_rate) on full-res eye scene passes,
// centred on each eye's optical axis (runtime/nvn/vulkan/vr_vrs.h, D151: high by default; ultra adds 4x4 outer ring).
typedef enum {
    PC_VR_VRS_OFF, PC_VR_VRS_LOW, PC_VR_VRS_MEDIUM, PC_VR_VRS_HIGH, PC_VR_VRS_ULTRA, PC_VR_VRS_COUNT
} PcVrVrs;
#define PC_VR_VRS_DEFAULT PC_VR_VRS_HIGH

// The savagewind.ini keys, in the order they are written; a bit each in PcVrConfig's settings_ignored when a value
// was given and not taken.
enum {
    PC_VR_SETTING_VR, PC_VR_SETTING_RESOLUTION_SCALE, PC_VR_SETTING_GAME_UNITS_PER_METER, PC_VR_SETTING_MENU_DISTANCE,
    PC_VR_SETTING_HUD_DEPTH, PC_VR_SETTING_MODEL_DISTANCE, PC_VR_SETTING_HEADSET_PACE, PC_VR_SETTING_PACE_OFFSET_MS,
    PC_VR_SETTING_POSE_WAIT_MS, PC_VR_SETTING_DESKTOP_PICTURE, PC_VR_SETTING_ANTIALIASING, PC_VR_SETTING_DLSS_RATIO,
    PC_VR_SETTING_VRS, PC_VR_SETTING_SOUND_HRTF, PC_VR_SETTING_DRS, PC_VR_SETTING_PACE_ADAPTIVE, PC_VR_SETTING_COUNT
};
// (runtime/pc_vr_settings.inc) The keys ("vr", "vr_resolution_scale", ...) and enum words ("off", "dlaa", "dlss" /
// "off", "low", "medium", "high")
extern const char *const pc_vr_setting_keys[PC_VR_SETTING_COUNT];
extern const char *const pc_vr_antialiasing_names[PC_VR_ANTIALIASING_COUNT];
extern const char *const pc_vr_vrs_names[PC_VR_VRS_COUNT];

typedef struct {
    bool enabled;  // vr = 1: PC VR, in its play configuration
    bool shader_variants;  // PC VR's own shader translations (the field haze): with PC VR, or without its session by
                           // SAVAGEWIND_PC_VR_SHADERS=1 (the shader precompilation and the pipeline seed's export)
    // The settings, savagewind.ini's vr_<name>.
    struct {
        double resolution_scale;  // vr_resolution_scale: multiplier on OpenXR recommended per-eye size, within [0.5, 2]
        double native_view_units_per_meter;  // vr_game_units_per_meter: the world scale
        double menu_distance;     // vr_menu_distance: the menus' quad, metres ahead
        double hud_depth;         // vr_hud_depth: the HUD's quad, times the camera target's distance
        double model_distance;    // vr_model_distance: a model's level of detail by its distance from the point between
                                  // the eyes times this (runtime/hle/pc_vr_cull_view.c), within [0.25, 2]; 0: by the
                                  // game's own measure, the depth along the view, which changes as the head turns
        unsigned headset_pace;    // vr_headset_pace, 0 to 6: the game's frames on the headset's grid, each at least
                                  // this many display frames (runtime/pc_vr_pace.h); 0: off, the game's own pacing
        int64_t headset_pace_offset_ns;  // vr_pace_offset_ms, -50 to 50: with the pace, a frame starts this long after
                                         // a display frame does, before it when negative
        uint64_t pose_wait_budget_ns;    // vr_pose_wait_ms, 0 to 20: with the pace, the frame's first eye call waits
                                         // for the latest display frame's pose that leaves the game this long before
                                         // its next present (runtime/pc_vr_pace.h); 0: no wait
        bool desktop_picture;     // vr_desktop_picture: the left eye drawn in the desktop window; 0: nothing is drawn
                                  // there, as while it is minimised, and the left eye is not copied for it
        PcVrAntialiasing antialiasing;  // vr_antialiasing: off, dlaa, dlss or sgsr2
        double dlss_ratio;        // vr_dlss_ratio, above 1 to 3: the DLSS/SGSR2 modes' eyes rendered this many times
                                  // smaller per axis
        PcVrVrs vrs;              // vr_vrs: off, low, medium, high or ultra radial VRS on full-res eye scene passes
        bool sound_hrtf;          // vr_sound_hrtf, on by default: each positional sound rendered binaurally at its
                                  // own position (runtime/hle/pc_vr_sound_hrtf.c; with audio_output = headphones_3d);
                                  // 0: the game's panning only
        bool drs;                 // vr_drs, off by default (opt-in): GPU-time-driven anti-seesaw dynamic resolution
                                  // scaling over SGSR 2 (runtime/nvn/vulkan/vr_drs.h)
        bool pace_adaptive;       // vr_pace_adaptive, on by default (D153): adapts vr_pace_offset_ms and
                                  // vr_pose_wait_ms from live XR delivery feedback (runtime/pc_vr_pace.h)
    } settings;
    // Not settings of their own: the head pose reaches the game every display frame with the pace (or, without it, by
    // SAVAGEWIND_PC_VR_DISPLAY_RATE_TRACKING=1), and pace 2 with it targets alternate refreshes (D128).
    bool display_rate_tracking;
    bool target_refresh;
    // The diagnostics, launch options SAVAGEWIND_PC_VR_<name>, all off by default.
    struct {
        bool perf;                // PERF, any value: the XR owner's timing windows
        bool stall_sampler;       // STALL_SAMPLER=1: opt-in 500 Hz SuspendThread watchdog (off by default even with PERF)
        uint64_t shot_presents[PC_VR_SHOT_PRESENTS];  // SHOT=<present>[,...]
        unsigned shot_count;
        bool bench_head_requested;  // BENCH_HEAD given (benchmark only)
        uint64_t bench_head_start;  // its game present, 1..100000; 0: off, or not a present in that range
        bool log_panes;           // SAVAGEWIND_LOG_PANES: a number above 0
        bool log_screens;         // SAVAGEWIND_LOG_SCREENS: a number above 0
    } diagnostics;
    unsigned settings_ignored;  // a bit per setting whose value was not taken
} PcVrConfig;

// The configuration from a name lookup: lookup(context, name) is the value of a savagewind.ini key ("vr_resolution_scale")
// or of a launch option ("SAVAGEWIND_PC_VR_SHOT"), or NULL when it is not set. A pure function of what the lookup
// answers; the process's lookup is savagewind.ini's lines and the environment (pc_vr_config).
typedef const char *(*PcVrConfigLookup)(const void *context, const char *name);
void pc_vr_config_parse(PcVrConfigLookup lookup, const void *context, PcVrConfig *out);

// The configuration as the "[pc-vr] configuration:" line shows it (without that prefix), into text (size bytes, cut
// off when longer). Returns the length it needed.
size_t pc_vr_config_describe(const PcVrConfig *config, char *text, size_t size);

// (runtime/pc_vr_settings.inc, a part of runtime/settings.c) A line of savagewind.ini that is PC VR's: kept for the
// process's configuration. False for any other key.
bool pc_vr_settings_take(const char *key, const char *value);
// Logs a one-time deprecation warning when removed D149 keys (vr_eye_scale / vr_dlss_eye_scale) are seen.
void pc_vr_warn_removed_setting(const char *key);
// Clears previously loaded PC VR lines (settings_reload).
void pc_vr_settings_reset(void);
// Validates a CLI `settings set` value for a PC VR key (true for non-VR keys or valid VR values; rejects unknown vr_*).
bool pc_vr_setting_valid(const char *key, const char *value);
// The value savagewind.ini gave a key, or NULL when the file does not have it
const char *pc_vr_settings_value(const char *key);
// PC VR's lines, written into savagewind.ini: every key, as read, or with its default when the file did not have it
void pc_vr_settings_write(FILE *file);

// The process's configuration, read at the first call (any thread; savagewind.ini is loaded first) and constant after.
const PcVrConfig *pc_vr_config(void);

#ifdef __cplusplus
}
#endif
