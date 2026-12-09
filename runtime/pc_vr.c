// PC VR launch and startup (vr = 1 in savagewind.ini). Interface: runtime/pc_vr.h.
//
// What this file does:
//  - answers the launch settings, from the process's configuration (runtime/pc_vr_config.h);
//  - starts the game straight into its own Labo VR mode (D033 to D035): at the title screen it makes the call the
//    game's Options menu makes when the player confirms "VR mode on", without the game's dialog
//    (pc_vr_startup_tick), then checks that VR mode and the motion sensors became active within 20 seconds
//    (pc_vr_startup_poll); the process stops if they do not, rather than running without VR;
//  - redirects two SDK calls of the game's VR lifecycle, from the game's own call sites, while it is in Labo mode 2
//    (pc_vr_lifecycle_lookup): BeginVrMode in place of EndVrMode, and a reset of the motion sensor's timestamps in
//    place of EnableRecording;
//  - answers the configured distance settings of the 2D panels (menus and HUD).
#include "pc_vr.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "gamelib.h"
#include "game_sites.h"
#include "pc_vr_eye_size.h"
#include "pc_vr_main.h"
#include "hle.h"
#include "rt.h"
#include "hle/labo_guest_memory.h"
#include "hle/pc_vr_motion_contract.h"
#include "services/labo_motion_state.h"
#include "xr/xr_runtime.h"

bool pc_vr_enabled(void) { return pc_vr_config()->enabled; }
bool pc_vr_shader_variants(void) { return pc_vr_config()->shader_variants; }

bool pc_vr_controller_without_focus(void) { return pc_vr_enabled(); }

// In PC VR, the OpenXR runtime's recommended per-eye size times vr_resolution_scale, bounded by the runtime's
// maxImageRectWidth/Height (pc_vr_eye_size_for_view), known from discovery on, which comes before the Vulkan device
// and any render target.
bool pc_vr_eye_size(unsigned *width, unsigned *height) {
    if (width) *width = 0;
    if (height) *height = 0;
    if (!width || !height) return false;
    const PcVrConfig *config = pc_vr_config();
    unsigned view_width = 0, view_height = 0;
    if (!config->enabled || !xr_runtime_recommended_eye_size(&view_width, &view_height)) return false;
    unsigned max_width = 0, max_height = 0;
    xr_runtime_max_eye_size(&max_width, &max_height);
    return pc_vr_eye_size_for_view(config->settings.resolution_scale, view_width, view_height,
                                   max_width, max_height, width, height);
}

// Output scale for PC VR (nvn/output_scale.c): never reshapes the 16:9 layout or widens FOV. Direct-to-slot eyes
// size themselves from pc_vr_eye_size() directly, so RS_OUT (combined/menu-panel) caps at 2.0x (3840x2160, keeping
// the cropped 16:9 menu quad at ~1080p) and flat 16:9 RS_SCENE (Title/Camera Rune/Scope/PauseMenu 3D) caps at 1.2x
// (exact 1920x1080), saving ~80-170 MB VRAM on 6 GB GPUs.
bool pc_vr_output_scale(double drawable_width, double drawable_height, OutScale *out) {
    if (!pc_vr_enabled()) return false;
    const double max_tex = 16384.0;
    const double scene_factor = 1080.0 / 900.0;
    unsigned eye_width = 0, eye_height = 0;
    double scale_x, scale_y, view_width, view_height;
    if (pc_vr_eye_size(&eye_width, &eye_height)) {
        scale_x = fmin(2.0 * eye_width / 1920.0, 2.0);
        scale_y = fmin(eye_height / 1080.0, 2.0);
        const double eye_fit = fmin(drawable_width / (2.0 * eye_width), drawable_height / eye_height);
        view_width = 2.0 * eye_width * eye_fit;
        view_height = eye_height * eye_fit;
    } else {
        const double fit = fmin(drawable_width / 1920.0, drawable_height / 1080.0);
        const char *forced_env = getenv("SAVAGEWIND_SCALE");
        const double forced = forced_env ? atof(forced_env) : 0.0;
        scale_x = scale_y = fmax(forced > 0.0 ? forced : fit, 0.1);
        view_width = 1920.0 * fit;
        view_height = 1080.0 * fit;
    }
    const double cap = fmin(max_tex / (1920.0 * scale_x), max_tex / (1080.0 * scale_y));
    if (cap < 1.0) { scale_x *= cap; scale_y *= cap; }
    out->sx = scale_x;
    out->sy = scale_y;
    out->shape = 1.0;
    out->scene_sx = fmin(scale_x * scene_factor, scene_factor);
    out->scene_sy = fmin(scale_y * scene_factor, scene_factor);
    const double scene_cap = fmin(max_tex / (1920.0 * out->scene_sx), max_tex / (1080.0 * out->scene_sy));
    if (scene_cap < 1.0) { out->scene_sx *= scene_cap; out->scene_sy *= scene_cap; }
    out->vw = view_width;
    out->vh = view_height;
    out->vx = (drawable_width - view_width) / 2.0;
    out->vy = (drawable_height - view_height) / 2.0;
    out->crop[0] = out->crop[1] = 0.0;
    out->crop[2] = out->crop[3] = 1.0;
    return true;
}

// A projection's dirty flag as its matrix getters read it (tools/patches.py _proj_update). Desktop takes it as always
// set so every matrix follows window shape and FOV; PC VR keeps the game's own flag to avoid unnecessary per-eye
// projection rebuilds.
uint32_t rt_proj_dirty(uint64_t proj) {
    return pc_vr_enabled() ? *(const uint8_t *)(uintptr_t)(proj + 8) : 1;
}

bool pc_vr_main_compatible(void) {
    return pc_vr_main_layout(gamelib_tables(), loader_module("main"));
}

static atomic_bool startup_requested, startup_active_logged;
static atomic_uint_fast64_t startup_seen_at, startup_request_at;
static unsigned lifecycle_redirect_logs;

RT_ON_RESET(pc_vr_startup_reset) {
    atomic_store(&startup_requested, false);
    atomic_store(&startup_active_logged, false);
    atomic_store(&startup_seen_at, 0);
    atomic_store(&startup_request_at, 0);
    lifecycle_redirect_logs = 0;
}

// The game's Labo VR object, through its platform manager. Guest layout (1.8.2 and 1.9.0):
//   [g_site.labo_manager_slot] -> manager slot -> manager; manager + 0x380: the VR object; manager + 0x11be: the
//   Labo mode (uint8); VR object + 0x10: active (uint8, 0 or 1); VR object + 0x300: two pending request flags.
#define MANAGER_VR_OBJECT 0x380
#define MANAGER_LABO_MODE 0x11be
#define VR_ACTIVE 0x10
#define VR_REQUESTS 0x300

// Reads the VR object's address, checking every pointer on the way and reading the chain twice, so a manager being
// replaced meanwhile is not used. False while the platform manager is not ready.
static bool pc_vr_object(uint64_t *out) {
    // The original Options confirmation path dereferences this singleton
    // twice (1.8.2 main+0xd1c9dc/e0), then reads manager+0x380 (in 1.9.0 too).
    uint64_t manager_slot = 0, manager = 0, vr = 0;
    uint64_t manager_slot_check = 0, manager_check = 0, vr_check = 0;
    uint8_t active = 0, request[2] = {0};
    if (!labo_guest_copy(g_site.labo_manager_slot, &manager_slot, sizeof manager_slot, false) ||
        manager_slot < GUEST_LO || manager_slot >= GUEST_HI - sizeof manager ||
        (manager_slot & 7) ||
        !labo_guest_copy(manager_slot, &manager, sizeof manager, false) ||
        manager < GUEST_LO || manager >= GUEST_HI - (MANAGER_VR_OBJECT + sizeof vr) || (manager & 7) ||
        !labo_guest_copy(manager + MANAGER_VR_OBJECT, &vr, sizeof vr, false) ||
        vr < GUEST_LO || vr >= GUEST_HI - (VR_REQUESTS + sizeof request) || (vr & 7) ||
        !labo_guest_copy(vr + VR_ACTIVE, &active, sizeof active, false) ||
        !labo_guest_copy(vr + VR_REQUESTS, request, sizeof request, false) ||
        active > 1 || request[0] > 1 || request[1] > 1 ||
        !labo_guest_copy(g_site.labo_manager_slot, &manager_slot_check,
                         sizeof manager_slot_check, false) ||
        !labo_guest_copy(manager_slot, &manager_check, sizeof manager_check, false) ||
        !labo_guest_copy(manager + MANAGER_VR_OBJECT, &vr_check, sizeof vr_check, false) ||
        manager_slot != manager_slot_check || manager != manager_check || vr != vr_check)
        return false;
    *out = vr;
    return true;
}

// Calls the guest function at address with (x0, x1) on this guest thread, restoring its registers after.
static void pc_vr_call(Cpu *cpu, const Cpu *saved, uint64_t address, uint64_t x0, uint64_t x1) {
    *cpu = *saved;
    cpu->x[0] = x0;
    cpu->x[1] = x1;
    guest_call(cpu, address);
    *cpu = *saved;
}

// Stops the process when VR mode did not become active within 20 seconds of the title screen (or of the request).
void pc_vr_startup_poll(void) {
    if (!pc_vr_enabled()) return;
#ifndef _WIN32
    FATAL("PC VR (vr = 1) requires native Windows for this prototype\n");
#endif
    uint64_t seen = atomic_load(&startup_seen_at);
    if (!seen) return; // The original title-menu hook has not run yet.
    if (atomic_load(&startup_active_logged)) return;
    if (!pc_vr_main_compatible())
        FATAL("PC VR startup requires a game version with its PC VR sites (tools/game_sites.py)\n");
    bool requested = atomic_load_explicit(&startup_requested, memory_order_acquire);
    uint64_t deadline_from = requested ? atomic_load_explicit(&startup_request_at, memory_order_relaxed) : seen;
    uint64_t now = plat_now_ns();
    uint64_t vr;
    uint8_t active = 0;
    if (pc_vr_object(&vr) &&
        labo_guest_copy(vr + VR_ACTIVE, &active, sizeof active, false) &&
        active && labo_motion_active()) {
        if (!atomic_exchange(&startup_active_logged, true))
            LOG("[pc-vr] original VR and sensor lifecycle active\n");
        return;
    }
    if (!requested && atomic_load_explicit(&startup_requested, memory_order_acquire)) {
        requested = true;
        deadline_from = atomic_load_explicit(&startup_request_at, memory_order_relaxed);
    }
    if (now > deadline_from && now - deadline_from > 20000000000ull) {
        if (requested) FATAL("PC VR original VR/sensor transition did not become active\n");
        FATAL("PC VR original platform manager did not become ready at title\n");
    }
}

// At the title screen: once the VR object exists, request VR mode as the Options menu does.
void pc_vr_startup_tick(void) {
    if (!pc_vr_enabled()) return;
    if (!pc_vr_main_compatible())
        FATAL("PC VR startup requires a game version with its PC VR sites (tools/game_sites.py)\n");
    uint64_t now = plat_now_ns();
    uint64_t expected = 0;
    atomic_compare_exchange_strong(&startup_seen_at, &expected, now);
    pc_vr_startup_poll();
    if (atomic_load(&startup_active_logged) || atomic_load(&startup_requested)) return;
    uint64_t vr;
    if (pc_vr_object(&vr)) {
        Cpu *cpu = kernel_current_cpu();
        if (!cpu) FATAL("PC VR startup has no guest thread context\n");
        Cpu saved = *cpu;
        // Original confirmed-enable branch in Options::update (1.8.2 main+0xd1c9e8):
        // queue the VR-object transition, then notify the two game managers.
        // The prior Nintendo dialog is intentionally omitted for explicit PC VR launch.
        pc_vr_call(cpu, &saved, g_site.labo_set_vr, vr, 1);
        pc_vr_call(cpu, &saved, g_site.labo_vr_notify_1, 1, 0);
        pc_vr_call(cpu, &saved, g_site.labo_vr_notify_2, 1, 0);
        atomic_store_explicit(&startup_request_at, plat_now_ns(), memory_order_relaxed);
        atomic_store_explicit(&startup_requested, true, memory_order_release);
        LOG("[pc-vr] requested original VR transition at title readiness\n");
    }
}

// At the lifecycle call sites: x19 holds the manager and x21 its mode's address. True in Labo mode 2 with VR on.
bool pc_vr_labo_mode2_tracking(const Cpu *cpu) {
    if (!pc_vr_enabled() || !cpu || !pc_vr_main_compatible()) return false;
    uint64_t manager = cpu->x[19], vr = 0;
    uint8_t mode = 0, enabled = 0;
    if (manager < GUEST_LO || manager >= GUEST_HI - 0x11bf ||
        (manager & 7) || cpu->x[21] != manager + MANAGER_LABO_MODE ||
        !labo_guest_copy(manager + MANAGER_LABO_MODE, &mode, sizeof mode, false) ||
        !labo_guest_copy(manager + MANAGER_VR_OBJECT, &vr, sizeof vr, false) ||
        vr < GUEST_LO || vr >= GUEST_HI - (VR_ACTIVE + sizeof enabled) || (vr & 7) ||
        !labo_guest_copy(vr + VR_ACTIVE, &enabled, sizeof enabled, false))
        return false;
    return mode == 2 && enabled != 0;
}

// Calls the SDK function `original`, or `redirect` instead when the call comes from expected_return (the game's own
// call site) in Labo mode 2. Returns whether it redirected.
static bool pc_vr_lifecycle_call(Cpu *cpu, const char *original, const char *redirect,
                                 uint64_t expected_return, const char *label) {
    const uint64_t lr = cpu->x[30];
    bool adapt = lr == expected_return && pc_vr_labo_mode2_tracking(cpu);
    const char *symbol = adapt ? redirect : original;
    uint64_t sdk_addr = loader_find_symbol_in("sdk", symbol);
    if (!sdk_addr) FATAL("PC VR lifecycle SDK export missing (%s)\n", label);
    if (adapt && lifecycle_redirect_logs++ < 8)
        LOG("[pc-vr] pinned mode2 lifecycle: %s\n", label);
    guest_call(cpu, sdk_addr);
    cpu->x[30] = lr;
    return adapt;
}

static void pc_vr_end_vr_mode(Cpu *cpu) {
    pc_vr_lifecycle_call(cpu, "_ZN2nn2pl9EndVrModeEv", "_ZN2nn2pl11BeginVrModeEv",
                         g_site.labo_end_vr_call, "EndVrMode -> BeginVrMode");
}

static void pc_vr_enable_recording(Cpu *cpu) {
    if (pc_vr_lifecycle_call(cpu, "_ZN2nn2oe15EnableRecordingEv",
                             "_ZN2nn3hid32ResetSevenSixAxisSensorTimestampEv",
                             g_site.labo_enable_rec_call, "EnableRecording -> ResetSevenSixTimestamp"))
        pc_vr_motion_contract_timestamp_reset();
}

PcVrHostFn pc_vr_lifecycle_lookup(const char *name) {
    // Without PC VR, NULL lets import resolution select the guest SDK directly.
    if (!pc_vr_enabled()) return NULL;
    if (!strcmp(name, "_ZN2nn2pl9EndVrModeEv")) return pc_vr_end_vr_mode;
    if (!strcmp(name, "_ZN2nn2oe15EnableRecordingEv")) return pc_vr_enable_recording;
    return NULL;
}

// The PC VR 2D content as world-locked quads, its only way to the headset (D068): menus (D056)
// vr_menu_distance metres ahead (default 0.77, the user's choice in the headset), the gameplay HUD (D057)
// at vr_hud_depth times the camera target's distance (default 0.9: where the user set it by hand, at or a
// little in front of Link); both from the process-latched configuration (pc_vr_config.h).
double pc_vr_panel_depth(PcVrPanel which) {
    const PcVrConfig *config = pc_vr_config();
    if (!config->enabled) return 0;
    if (which == PC_VR_PANEL_MENU) return config->settings.menu_distance;
    if (which == PC_VR_PANEL_HUD) return config->settings.hud_depth;
    return 0;
}

double pc_vr_hud_distance(double depth, double focus_m, double previous_m, double dt_s) {
    double target = depth * focus_m;
    if (!(target > 0) || !isfinite(target)) target = previous_m > 0 ? previous_m : 0.77;
    target = target < 0.1 ? 0.1 : target > 20 ? 20 : target;
    if (!(previous_m > 0) || !(dt_s >= 0)) return target;
    // (exponential easing in log distance: the fraction of the way covered in dt_s, with a 0.25 s time constant)
    const double eased = 1 - exp(-dt_s / 0.25);
    return exp(log(previous_m) + eased * (log(target) - log(previous_m)));
}

static _Thread_local uint64_t pending_present_id;

void pc_vr_present_set_id(uint64_t game_present_id) {
    pending_present_id = game_present_id;
}

uint64_t pc_vr_present_take_id(void) {
    const uint64_t id = pending_present_id;
    pending_present_id = 0;
    return id;
}

bool pc_vr_split_passes_on(void) {
    static _Atomic int split = -1;
    int value = atomic_load_explicit(&split, memory_order_relaxed);
    if (value < 0) {
        const char *option = getenv("SAVAGEWIND_VK_SPLIT_PASSES");
        // Retired post-D147 (GPU_OVERLAP=1): mid-G-buffer splits store/reload 7 MRTs and wipe setc ~12x/frame.
        value = option ? (atoi(option) != 0) : 0;
        atomic_store_explicit(&split, value, memory_order_relaxed);
    }
    return value != 0;
}

int pc_vr_submit_draw_count(void) {
    static _Atomic int count = -1;
    int value = atomic_load_explicit(&count, memory_order_relaxed);
    if (value < 0) {
        const char *option = getenv("SAVAGEWIND_VK_SUBMIT_DRAWS");
        value = option ? atoi(option) : -2;  // (-2: adaptive ramp in pc_vr_adaptive_submit_draws)
        atomic_store_explicit(&count, value, memory_order_relaxed);
    }
    return value == -2 ? 1024 : value;
}

int pc_vr_adaptive_submit_draws(uint32_t frame_submits) {
    static _Atomic int override = -2;
    int value = atomic_load_explicit(&override, memory_order_relaxed);
    if (value == -2) {
        const char *option = getenv("SAVAGEWIND_VK_SUBMIT_DRAWS");
        value = option ? atoi(option) : -1;
        atomic_store_explicit(&override, value, memory_order_relaxed);
    }
    if (value >= 0) return value;
    // Adaptive part ramp: feed GPU quickly at frame start (32 draws), then widen chunks to preserve setc/cache.
    static const int ramp[5] = {32, 120, 240, 512, 1024};
    return ramp[frame_submits < 5u ? frame_submits : 4u];
}

double pc_vr_upscale_ratio(void) {
    const PcVrConfig *config = pc_vr_config();
    if (!config->enabled) return 1.0;
    const PcVrAntialiasing aa = config->settings.antialiasing;
    if (aa != PC_VR_ANTIALIASING_DLSS && aa != PC_VR_ANTIALIASING_SGSR2) return 1.0;
    return config->settings.dlss_ratio > 1.0 ? config->settings.dlss_ratio : 1.0;
}

