// PC VR GPU-time anti-seesaw DRS controller fixture (runtime/nvn/vulkan/vr_drs.h), asset-free.
// Checks stop table construction, GPU projection math, menu/low-draw pause, CPU-bound guard, 3-window step-down,
// 2-window severe overload multi-stop jump, post-step-down cooldown, 10-window conservative step-up, bounce backoff
// + extra headroom margin, calm decay, and budget-change hysteresis reset.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../runtime/nvn/vulkan/vr_drs.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "VR DRS check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static VrDrsSample make_sample(float gpu_ms, float fps, float budget_ms) {
    return (VrDrsSample){
        .gpu_ms = gpu_ms,
        .draws_per_frame = 9500.0f,
        .native_fps = fps,
        .budget_ms = budget_ms,
        .base_ratio = 1.50f,
        .enabled = true,
    };
}

static void test_stops_and_projection(void) {
    float stops[VR_DRS_MAX_STOPS] = {0};
    const int n = vr_drs_build_stops(1.50f, stops);
    CHECK(n == 6);
    CHECK(fabsf(stops[0] - 1.50f) < 1e-4f);
    CHECK(fabsf(stops[1] - 1.60f) < 1e-4f);
    CHECK(fabsf(stops[2] - 1.72f) < 1e-4f);
    CHECK(fabsf(stops[3] - 1.85f) < 1e-4f);
    CHECK(fabsf(stops[4] - 2.00f) < 1e-4f);
    CHECK(fabsf(stops[5] - 2.15f) < 1e-4f);

    // Lower base_ratio exposes sharper stops first
    const int n2 = vr_drs_build_stops(1.25f, stops);
    CHECK(n2 == 8 && fabsf(stops[0] - 1.25f) < 1e-4f && fabsf(stops[1] - 1.35f) < 1e-4f);
    CHECK(vr_drs_build_stops(0.5f, stops) == 0);
    CHECK(vr_drs_build_stops(NAN, stops) == 0);

    // 1.50 -> 2.00: scale = 0.75, factor = 0.35 + 0.65 * 0.5625 = 0.715625
    const float proj = vr_drs_project_gpu_ms(20.0f, 1.50f, 2.00f);
    CHECK(fabsf(proj - 14.3125f) < 1e-3f);
}

static void test_cpu_bound_and_menu_guards(void) {
    VrDrsState st = {0};
    const float budget = 1000.0f / 72.0f;  // 13.889 ms

    // CPU-bound: FPS is low (55 fps) but GPU is <75% budget (9.0 ms < 10.4 ms) -> never step down.
    for (int i = 0; i < 10; ++i) {
        const VrDrsSample s = make_sample(9.0f, 55.0f, budget);
        const VrDrsResult r = vr_drs_update(&st, &s);
        CHECK(r.action == VR_DRS_ACTION_HOLD);
        CHECK(fabsf(r.new_ratio - 1.50f) < 1e-4f);
    }

    // Menu/loading (<2000 draws/f): pauses overload accumulation without stepping down.
    for (int i = 0; i < 10; ++i) {
        VrDrsSample s = make_sample(16.0f, 55.0f, budget);
        s.draws_per_frame = 800.0f;
        const VrDrsResult r = vr_drs_update(&st, &s);
        CHECK(r.action == VR_DRS_ACTION_HOLD && fabsf(r.new_ratio - 1.50f) < 1e-4f);
    }
}

static void test_step_down_cooldown_step_up_and_bounce(void) {
    VrDrsState st = {0};
    const float budget = 1000.0f / 72.0f;  // 13.889 ms

    // 2 overload windows hold, 3rd steps down 1.50 -> 1.60.
    const VrDrsSample over = make_sample(15.0f, 62.0f, budget);
    CHECK(vr_drs_update(&st, &over).action == VR_DRS_ACTION_HOLD);
    CHECK(vr_drs_update(&st, &over).action == VR_DRS_ACTION_HOLD);
    const VrDrsResult down = vr_drs_update(&st, &over);
    CHECK(down.action == VR_DRS_ACTION_STEP_DOWN);
    CHECK(fabsf(down.old_ratio - 1.50f) < 1e-4f && fabsf(down.new_ratio - 1.60f) < 1e-4f);
    CHECK(st.cooldown_windows == VR_DRS_COOLDOWN_WINDOWS);

    // 10 cooldown windows + 9 under-budget windows must hold; 10th post-cooldown under window steps up 1.60 -> 1.50.
    const VrDrsSample light = make_sample(8.0f, 72.0f, budget);
    for (int i = 0; i < VR_DRS_COOLDOWN_WINDOWS + VR_DRS_STEP_UP_WINDOWS - 1; ++i)
        CHECK(vr_drs_update(&st, &light).action == VR_DRS_ACTION_HOLD);
    const VrDrsResult up = vr_drs_update(&st, &light);
    CHECK(up.action == VR_DRS_ACTION_STEP_UP);
    CHECK(fabsf(up.old_ratio - 1.60f) < 1e-4f && fabsf(up.new_ratio - 1.50f) < 1e-4f);

    // Immediate overload after step-up triggers bounce backoff: cooldown doubles (20) & bounce_stop_idx = 1.
    CHECK(vr_drs_update(&st, &over).action == VR_DRS_ACTION_HOLD);
    CHECK(vr_drs_update(&st, &over).action == VR_DRS_ACTION_HOLD);
    const VrDrsResult bounce = vr_drs_update(&st, &over);
    CHECK(bounce.action == VR_DRS_ACTION_STEP_DOWN && fabsf(bounce.new_ratio - 1.60f) < 1e-4f);
    CHECK(st.bounce_level == 1 && st.bounce_stop_idx == 1 && st.cooldown_windows == 20);

    // On the bounce stop, 65% budget (9.03 ms) is below normal 68% (9.44 ms) but above bounce-adjusted 62% (8.61 ms),
    // so it must NOT seesaw back up even after 20 cooldown + 15 windows!
    const VrDrsSample borderline = make_sample(9.0f, 72.0f, budget);
    for (int i = 0; i < 35; ++i)
        CHECK(vr_drs_update(&st, &borderline).action == VR_DRS_ACTION_HOLD);

    // After VR_DRS_BOUNCE_DECAY_WINDOWS calm windows post-cooldown, bounce decays and 9.0 ms can climb again.
    for (int i = 0; i < VR_DRS_BOUNCE_DECAY_WINDOWS; ++i) {
        if (vr_drs_update(&st, &borderline).action == VR_DRS_ACTION_STEP_UP) break;
    }
    CHECK(fabsf(st.active_ratio - 1.50f) < 1e-4f);
}

static void test_severe_overload_multi_stop_jump(void) {
    VrDrsState st = {0};
    const float budget = 1000.0f / 72.0f;  // 13.889 ms (125% = 17.36 ms, 96% = 13.33 ms)

    // 2 consecutive windows >= 17.36 ms (20.0 ms, 19.0 ms -> min 19.0 ms) jumps straight past 1.60/1.72/1.85 -> 2.15!
    const VrDrsSample s1 = make_sample(20.0f, 50.0f, budget);
    const VrDrsSample s2 = make_sample(19.0f, 52.0f, budget);
    CHECK(vr_drs_update(&st, &s1).action == VR_DRS_ACTION_HOLD);
    const VrDrsResult jump = vr_drs_update(&st, &s2);
    CHECK(jump.action == VR_DRS_ACTION_STEP_DOWN);
    // 19.0 * (0.35 + 0.65 * (1.5/2.0)^2) = 13.60 > 13.33; 19.0 * (0.35 + 0.65 * (1.5/2.15)^2) = 12.66 <= 13.33 -> 2.15
    CHECK(fabsf(jump.new_ratio - 2.15f) < 1e-4f);
}

static void test_budget_change_resets_hysteresis(void) {
    VrDrsState st = {0};
    const float b72 = 1000.0f / 72.0f;
    const float b90 = 1000.0f / 90.0f;
    const VrDrsSample over72 = make_sample(15.0f, 60.0f, b72);
    CHECK(vr_drs_update(&st, &over72).action == VR_DRS_ACTION_HOLD);
    CHECK(vr_drs_update(&st, &over72).action == VR_DRS_ACTION_HOLD);
    CHECK(vr_drs_update(&st, &over72).action == VR_DRS_ACTION_STEP_DOWN);
    CHECK(st.cooldown_windows > 0);

    // Switch to 90 Hz budget -> cooldown resets to 0 while keeping active stop 1.60.
    const VrDrsSample ok90 = make_sample(8.0f, 90.0f, b90);
    CHECK(vr_drs_update(&st, &ok90).action == VR_DRS_ACTION_HOLD);
    CHECK(st.cooldown_windows == 0 && fabsf(st.active_ratio - 1.60f) < 1e-4f);
}

int main(void) {
    test_stops_and_projection();
    test_cpu_bound_and_menu_guards();
    test_step_down_cooldown_step_up_and_bounce();
    test_severe_overload_multi_stop_jump();
    test_budget_change_resets_hysteresis();
    printf("VR DRS fixture: %u checks passed\n", checks);
    return 0;
}
