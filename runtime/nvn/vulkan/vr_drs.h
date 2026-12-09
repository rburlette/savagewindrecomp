// PC VR renderer: GPU-time-driven anti-seesaw Dynamic Resolution Scaling (DRS) over SGSR 2.
//
// Ported from Longshot's deterministic anti-seesaw DRS controller (gpu/vk/drs.h) into pure C for PC VR's per-eye
// render-ratio pipeline (vr_dlaa.c / vr_textures_eye_scale.inc). Because SGSR 2 keeps per-eye history at fixed
// output resolution (vr_sgsr2.h), changing the render ratio adjusts RS_EYE targets via vk_eye_scale_refresh() with
// zero vkDeviceWaitIdle stalls and zero temporal history resets.
//
// Policy (per ~1 s gameplay window):
//   - Menu / loading guard: pause whenever draws/frame < VR_DRS_MIN_DRAWS or timing inputs are invalid.
//   - CPU-bound guard: never lower resolution when GPU time < 75% of target frame budget, even if FPS < target.
//   - Fast step-down: 3 consecutive windows of GPU overload (>92% budget and FPS <98.5% target) drop 1 stop;
//     severe overload (>=125% budget) sustained for 2 consecutive windows jumps directly to the sharpest stop whose
//     projected GPU time fits inside 96% of budget (sized from the streak's minimum GPU time, never a single spike).
//   - Conservative step-up (anti-seesaw): only after post-step-down cooldown (10 windows, doubling to 20/40 on bounce
//     and adding +6% headroom margin to the bounce stop; fading after 80 calm windows) AND 10 consecutive windows of
//     clear GPU headroom (<68% budget and projected next-stop GPU time <85% budget).
//
// Pure controller math lives in this header so asset-free C fixtures (tools/test_vr_drs.c) verify all state
// transitions without Vulkan or OpenXR.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    VR_DRS_MAX_STOPS = 8,
    VR_DRS_STEP_DOWN_WINDOWS = 3,
    VR_DRS_SEVERE_STEP_DOWN_WINDOWS = 2,
    VR_DRS_STEP_UP_WINDOWS = 10,
    VR_DRS_COOLDOWN_WINDOWS = 10,
    VR_DRS_MAX_COOLDOWN_WINDOWS = 40,
    VR_DRS_BOUNCE_DECAY_WINDOWS = 80,
};

#define VR_DRS_MIN_DRAWS              2000.0f
#define VR_DRS_CPU_BOUND_GPU_SHARE    0.75f
#define VR_DRS_STEP_DOWN_GPU_SHARE    0.92f
#define VR_DRS_SEVERE_OVERLOAD_SHARE  1.25f
#define VR_DRS_PROJECTED_FIT_SHARE    0.96f
#define VR_DRS_STEP_DOWN_FPS_SHARE    0.985f
#define VR_DRS_STEP_UP_GPU_SHARE      0.68f
#define VR_DRS_PROJECTED_STEP_UP_CAP  0.85f
#define VR_DRS_BOUNCE_HEADROOM_STEP   0.06f
#define VR_DRS_BUDGET_CHANGE_MS       0.05f
#define VR_DRS_MAX_RATIO              2.15f

typedef enum {
    VR_DRS_ACTION_INACTIVE = 0,
    VR_DRS_ACTION_HOLD = 1,
    VR_DRS_ACTION_STEP_DOWN = 2,  // higher ratio = lower render resolution (faster)
    VR_DRS_ACTION_STEP_UP = 3,    // lower ratio  = higher render resolution (sharper)
} VrDrsAction;

typedef struct {
    float gpu_ms;
    float draws_per_frame;
    float native_fps;
    float budget_ms;   // target native game frame budget in ms (e.g. 13.89 ms at 72 Hz pace 1)
    float base_ratio;  // configured vr_dlss_ratio (sharpest ceiling, e.g. 1.50)
    bool enabled;
} VrDrsSample;

typedef struct {
    VrDrsAction action;
    float old_ratio;
    float new_ratio;
    float budget_ms;
} VrDrsResult;

typedef struct {
    int stop_idx;            // index into vr_drs_build_stops() (0 = sharpest base_ratio, higher = lower res)
    float active_ratio;      // current render ratio (0 = uninitialized)
    float base_ratio;        // base_ratio this state was initialized for
    int over_windows;        // consecutive GPU-overloaded play windows
    int under_windows;       // consecutive clear-headroom play windows
    int cooldown_windows;    // remaining play windows after step-down before step-up may accumulate
    int last_step_up_age;    // play windows since last step-up (-1 = none)
    int bounce_level;        // doubles cooldown if a step-up quickly bounces back down (0..2)
    int bounce_stop_idx;     // stop index that bounce landed on (-1 = none)
    int calm_windows;        // post-cooldown windows without overload, fading bounce_level
    int severe_windows;      // consecutive windows of severe overload
    float sustained_gpu_ms;  // lowest GPU time across the current overload streak
    float last_budget_ms;    // frame budget the hysteresis was earned under
} VrDrsState;

// Builds ascending render-ratio stops (index 0 = sharpest `base_ratio`, higher index = lower render resolution up to
// VR_DRS_MAX_RATIO). Returns stop count (1..VR_DRS_MAX_STOPS), or 0 for invalid base_ratio.
static inline int vr_drs_build_stops(float base_ratio, float out[VR_DRS_MAX_STOPS]) {
    if (!out || !isfinite(base_ratio) || base_ratio < 1.0f || base_ratio > 3.0f) return 0;
    static const float canonical[] = {1.25f, 1.35f, 1.50f, 1.60f, 1.72f, 1.85f, 2.00f, 2.15f};
    int count = 0;
    out[count++] = base_ratio;
    for (unsigned i = 0; i < sizeof canonical / sizeof canonical[0] && count < VR_DRS_MAX_STOPS; ++i) {
        if (canonical[i] > base_ratio + 0.03f && canonical[i] <= VR_DRS_MAX_RATIO + 1e-4f)
            out[count++] = canonical[i];
    }
    return count;
}

// Projects GPU frame time from `cur_ratio` to `next_ratio` assuming 35% fixed + 65% pixel-rate-scaled GPU cost.
// Render pixel count scales inversely with ratio^2, so linear scale = cur_ratio / next_ratio.
static inline float vr_drs_project_gpu_ms(float gpu_ms, float cur_ratio, float next_ratio) {
    if (!(cur_ratio > 0.0f) || !(next_ratio > 0.0f) || !isfinite(gpu_ms)) return gpu_ms;
    const float scale = cur_ratio / next_ratio;
    return gpu_ms * (0.35f + 0.65f * scale * scale);
}

static inline void vr_drs_reset_hysteresis(VrDrsState *st) {
    st->over_windows = 0;
    st->under_windows = 0;
    st->cooldown_windows = 0;
    st->last_step_up_age = -1;
    st->bounce_level = 0;
    st->bounce_stop_idx = -1;
    st->calm_windows = 0;
    st->severe_windows = 0;
    st->sustained_gpu_ms = 0.0f;
}

static inline void vr_drs_state_reset(VrDrsState *st) {
    if (!st) return;
    st->stop_idx = 0;
    st->active_ratio = 0.0f;
    st->base_ratio = 0.0f;
    vr_drs_reset_hysteresis(st);
    st->last_budget_ms = 0.0f;
}

// Feeds one ~1 s native-present measurement window and returns whether DRS held, stepped down, or stepped up.
static inline VrDrsResult vr_drs_update(VrDrsState *st, const VrDrsSample *s) {
    if (!st || !s || !s->enabled) {
        if (st) vr_drs_state_reset(st);
        const float r = s && isfinite(s->base_ratio) ? s->base_ratio : 1.5f;
        return (VrDrsResult){VR_DRS_ACTION_INACTIVE, r, r, 0.0f};
    }

    float stops[VR_DRS_MAX_STOPS];
    const int count = vr_drs_build_stops(s->base_ratio, stops);
    if (count <= 0) {
        vr_drs_state_reset(st);
        return (VrDrsResult){VR_DRS_ACTION_INACTIVE, s->base_ratio, s->base_ratio, 0.0f};
    }

    if (!(st->active_ratio > 0.0f) || fabsf(st->base_ratio - s->base_ratio) > 1e-4f) {
        vr_drs_state_reset(st);
        st->base_ratio = s->base_ratio;
        st->stop_idx = 0;
        st->active_ratio = stops[0];
    }
    if (st->stop_idx < 0) st->stop_idx = 0;
    if (st->stop_idx >= count) st->stop_idx = count - 1;

    const float cur_ratio = stops[st->stop_idx];
    st->active_ratio = cur_ratio;

    const float budget = s->budget_ms;
    if (!(budget > 1.0f) || !isfinite(budget)) {
        return (VrDrsResult){VR_DRS_ACTION_HOLD, cur_ratio, cur_ratio, 0.0f};
    }
    const float target_fps = 1000.0f / budget;

    // A changed frame budget (e.g. headset refresh or pace change) resets hysteresis while preserving active stop.
    if (st->last_budget_ms > 0.0f && fabsf(budget - st->last_budget_ms) > VR_DRS_BUDGET_CHANGE_MS)
        vr_drs_reset_hysteresis(st);
    st->last_budget_ms = budget;

    // Pause during menus, loading screens, or invalid timing windows without consuming cooldown.
    if (s->draws_per_frame < VR_DRS_MIN_DRAWS || !(s->gpu_ms > 0.0f) || !(s->native_fps > 0.0f) ||
        !isfinite(s->gpu_ms) || !isfinite(s->native_fps)) {
        st->over_windows = 0;
        st->under_windows = 0;
        st->severe_windows = 0;
        st->sustained_gpu_ms = 0.0f;
        return (VrDrsResult){VR_DRS_ACTION_HOLD, cur_ratio, cur_ratio, budget};
    }

    if (st->last_step_up_age >= 0 && ++st->last_step_up_age > VR_DRS_STEP_UP_WINDOWS + VR_DRS_STEP_DOWN_WINDOWS + 2) {
        st->bounce_level = 0;
        st->bounce_stop_idx = -1;
        st->last_step_up_age = -1;
    }

    const bool cooling = st->cooldown_windows > 0;
    if (cooling) --st->cooldown_windows;

    // CPU-bound guard: never step down when GPU time is <75% of budget even if FPS < target.
    const bool gpu_low = s->gpu_ms < VR_DRS_CPU_BOUND_GPU_SHARE * budget;
    const bool overloaded = !gpu_low && s->gpu_ms > VR_DRS_STEP_DOWN_GPU_SHARE * budget &&
                            s->native_fps < VR_DRS_STEP_DOWN_FPS_SHARE * target_fps;

    if (overloaded) {
        st->under_windows = 0;
        st->calm_windows = 0;
        if (st->stop_idx + 1 < count) {
            const bool severe = s->gpu_ms >= VR_DRS_SEVERE_OVERLOAD_SHARE * budget;
            st->severe_windows = severe ? st->severe_windows + 1 : 0;
            st->sustained_gpu_ms = st->over_windows == 0 ? s->gpu_ms : fminf(st->sustained_gpu_ms, s->gpu_ms);
            const bool fast = st->severe_windows >= VR_DRS_SEVERE_STEP_DOWN_WINDOWS;
            if (++st->over_windows >= VR_DRS_STEP_DOWN_WINDOWS || fast) {
                int next_idx = st->stop_idx + 1;
                if (st->sustained_gpu_ms >= VR_DRS_SEVERE_OVERLOAD_SHARE * budget) {
                    next_idx = count - 1;  // nothing fits: drop to floor
                    for (int j = st->stop_idx + 1; j < count; ++j) {
                        if (vr_drs_project_gpu_ms(st->sustained_gpu_ms, cur_ratio, stops[j]) <=
                            VR_DRS_PROJECTED_FIT_SHARE * budget) {
                            next_idx = j;
                            break;
                        }
                    }
                }
                if (st->last_step_up_age >= 0 &&
                    st->last_step_up_age <= VR_DRS_STEP_UP_WINDOWS + VR_DRS_STEP_DOWN_WINDOWS + 2) {
                    st->bounce_level = st->bounce_level < 2 ? st->bounce_level + 1 : 2;
                    st->bounce_stop_idx = next_idx;
                } else if (next_idx != st->bounce_stop_idx) {
                    st->bounce_level = 0;
                    st->bounce_stop_idx = -1;
                }
                const float next_ratio = stops[next_idx];
                st->stop_idx = next_idx;
                st->active_ratio = next_ratio;
                st->over_windows = 0;
                st->under_windows = 0;
                st->severe_windows = 0;
                st->sustained_gpu_ms = 0.0f;
                const int cd = VR_DRS_COOLDOWN_WINDOWS << st->bounce_level;
                st->cooldown_windows = cd > VR_DRS_MAX_COOLDOWN_WINDOWS ? VR_DRS_MAX_COOLDOWN_WINDOWS : cd;
                st->last_step_up_age = -1;
                return (VrDrsResult){VR_DRS_ACTION_STEP_DOWN, cur_ratio, next_ratio, budget};
            }
        } else {
            st->over_windows = 0;
            st->severe_windows = 0;
            st->sustained_gpu_ms = 0.0f;
        }
        return (VrDrsResult){VR_DRS_ACTION_HOLD, cur_ratio, cur_ratio, budget};
    }

    st->over_windows = 0;
    st->severe_windows = 0;
    st->sustained_gpu_ms = 0.0f;

    if (!cooling && st->bounce_level > 0 && ++st->calm_windows >= VR_DRS_BOUNCE_DECAY_WINDOWS) {
        --st->bounce_level;
        st->calm_windows = 0;
        if (st->bounce_level == 0) st->bounce_stop_idx = -1;
    }

    // Conservative step-up: only after cooldown, with clear GPU headroom and projected sharper stop inside budget.
    if (st->stop_idx > 0 && !cooling) {
        const int next_idx = st->stop_idx - 1;
        const float next_ratio = stops[next_idx];
        const float projected_gpu = vr_drs_project_gpu_ms(s->gpu_ms, cur_ratio, next_ratio);
        const float bounce_margin = st->stop_idx == st->bounce_stop_idx ? VR_DRS_BOUNCE_HEADROOM_STEP : 0.0f;
        const bool clear_headroom = s->gpu_ms < (VR_DRS_STEP_UP_GPU_SHARE - bounce_margin) * budget &&
                                    projected_gpu < (VR_DRS_PROJECTED_STEP_UP_CAP - bounce_margin) * budget;
        if (clear_headroom) {
            if (++st->under_windows >= VR_DRS_STEP_UP_WINDOWS) {
                st->stop_idx = next_idx;
                st->active_ratio = next_ratio;
                st->under_windows = 0;
                st->over_windows = 0;
                st->last_step_up_age = 0;
                return (VrDrsResult){VR_DRS_ACTION_STEP_UP, cur_ratio, next_ratio, budget};
            }
            return (VrDrsResult){VR_DRS_ACTION_HOLD, cur_ratio, cur_ratio, budget};
        }
        st->under_windows = 0;
    } else {
        st->under_windows = 0;
    }

    return (VrDrsResult){VR_DRS_ACTION_HOLD, cur_ratio, cur_ratio, budget};
}

// Runtime hooks (vr_drs.c):
bool vr_drs_enabled(void);
double vr_drs_active_ratio(double base_ratio);
void vr_drs_on_present(uint64_t gpu_ns_delta, uint64_t cum_draws);
void vr_drs_reset(void);

#ifdef __cplusplus
}
#endif
