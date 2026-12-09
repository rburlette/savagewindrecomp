// PC VR renderer: runtime driver for GPU-time-driven anti-seesaw Dynamic Resolution Scaling (vr_drs.h).
#include "vr_drs.h"

#include <math.h>
#include <stdint.h>

#include "../../pc_vr_config.h"
#include "../../pc_vr_pace.h"
#include "../../platform.h"
#include "../../rt.h"
#include "../../xr/xr_runtime.h"

void vk_eye_scale_refresh(void);  // (textures.c / vr_textures_eye_scale.inc)

static struct {
    VrDrsState ctrl;
    uint64_t win_start_ns;
    uint64_t win_gpu_ns;
    uint64_t win_prev_draws;
    uint32_t win_frames;
    bool initialized;
    bool warned_non_sgsr2;
} vr_drs;

bool vr_drs_enabled(void) {
    const PcVrConfig *config = pc_vr_config();
    return config->enabled && config->settings.drs && config->settings.antialiasing == PC_VR_ANTIALIASING_SGSR2;
}

double vr_drs_active_ratio(double base_ratio) {
    if (!vr_drs_enabled()) return base_ratio;
    if (vr_drs.ctrl.active_ratio > 0.0f && fabsf(vr_drs.ctrl.base_ratio - (float)base_ratio) < 1e-4f)
        return (double)vr_drs.ctrl.active_ratio;
    return base_ratio;
}

void vr_drs_reset(void) {
    vr_drs_state_reset(&vr_drs.ctrl);
    vr_drs.win_start_ns = 0;
    vr_drs.win_gpu_ns = 0;
    vr_drs.win_prev_draws = 0;
    vr_drs.win_frames = 0;
    vr_drs.initialized = false;
}

static float vr_drs_target_budget_ms(void) {
    // Follow the active headset pace period when enabled (e.g. 13.89 ms at 72 Hz pace 1, 22.22 ms at 90 Hz pace 2).
    const uint64_t paced_ns = pc_vr_pace_game_period_ns();
    if (paced_ns > 0) return (float)((double)paced_ns / 1e6);
    // Otherwise target the headset's native display refresh period directly (1:1).
    uint64_t start_ns = 0, period_ns = 0;
    if (xr_runtime_display_clock(&start_ns, &period_ns) && period_ns > 0)
        return (float)((double)period_ns / 1e6);
    return 1000.0f / 72.0f;
}

void vr_drs_on_present(uint64_t gpu_ns_delta, uint64_t cum_draws) {
    const PcVrConfig *config = pc_vr_config();
    if (!config->enabled || !config->settings.drs) return;
    if (config->settings.antialiasing != PC_VR_ANTIALIASING_SGSR2) {
        if (!vr_drs.warned_non_sgsr2) {
            vr_drs.warned_non_sgsr2 = true;
            LOG("[pc-vr-drs] vr_drs=1 currently requires vr_antialiasing=sgsr2 (skipping DRS to avoid DLSS resize stalls)\n");
        }
        return;
    }

    const uint64_t now_ns = plat_now_ns();
    if (!vr_drs.initialized) {
        vr_drs.initialized = true;
        vr_drs.win_start_ns = now_ns;
        vr_drs.win_gpu_ns = 0;
        vr_drs.win_prev_draws = cum_draws;
        vr_drs.win_frames = 0;
        return;
    }

    vr_drs.win_gpu_ns += gpu_ns_delta;
    ++vr_drs.win_frames;

    const uint64_t elapsed_ns = now_ns > vr_drs.win_start_ns ? now_ns - vr_drs.win_start_ns : 0;
    if (elapsed_ns < 1000000000ull || vr_drs.win_frames < 10u) return;

    const uint64_t win_draws = cum_draws >= vr_drs.win_prev_draws ? cum_draws - vr_drs.win_prev_draws : 0;
    const float gpu_ms = (float)((double)vr_drs.win_gpu_ns / 1e6 / (double)vr_drs.win_frames);
    const float dpf = (float)((double)win_draws / (double)vr_drs.win_frames);
    const float fps = (float)((double)vr_drs.win_frames / ((double)elapsed_ns / 1e9));
    const float budget_ms = vr_drs_target_budget_ms();

    vr_drs.win_start_ns = now_ns;
    vr_drs.win_gpu_ns = 0;
    vr_drs.win_prev_draws = cum_draws;
    vr_drs.win_frames = 0;

    const VrDrsSample sample = {
        .gpu_ms = gpu_ms,
        .draws_per_frame = dpf,
        .native_fps = fps,
        .budget_ms = budget_ms,
        .base_ratio = (float)config->settings.dlss_ratio,
        .enabled = true,
    };
    const VrDrsResult res = vr_drs_update(&vr_drs.ctrl, &sample);
    if (res.action == VR_DRS_ACTION_STEP_DOWN || res.action == VR_DRS_ACTION_STEP_UP) {
        LOG("[pc-vr-drs] step %s: render ratio %.2f -> %.2f (gpu %.2f ms / budget %.2f ms, %.1f / %.1f fps, %.0f draws/f)\n",
            res.action == VR_DRS_ACTION_STEP_DOWN ? "down" : "up",
            res.old_ratio, res.new_ratio, gpu_ms, res.budget_ms, fps, 1000.0f / res.budget_ms, dpf);
        vk_eye_scale_refresh();
    }
}
