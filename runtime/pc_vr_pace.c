// PC VR: the game's frames paced by the headset, the process's side. What it is for and the grid: runtime/pc_vr_pace.h.
#include "pc_vr_pace.h"

#include <stdatomic.h>

#include "hle.h"
#include "kernel.h"
#include "pc_vr_config.h"
#include "pc_vr_tooling.h"
#include "platform.h"
#include "rt.h"
#include "xr/xr_runtime.h"

// The start of the last paced frame, in the XR owner's clock (xr_runtime_pose_clock_ns); 0: none yet. Read and written
// by the game's presenting thread only, as the frame limiter's own state is.
static uint64_t previous_start_ns;
// The same start, game frame length, display-frame cadence, and late flag for the pose wait on the camera thread.
static _Atomic uint64_t shared_start_ns, shared_game_period_ns;
static _Atomic unsigned shared_display_frames;
static _Atomic bool shared_was_late;
// One paced game frame's length, the display frames it takes times the display period; 0: no paced frame yet. Written
// by the presenting thread, read by the thread that runs the game's update (pc_vr_pace_game_period_ns).
static _Atomic uint64_t paced_game_period_ns;

RT_ON_RESET(pc_vr_pace_reset) {
    previous_start_ns = 0;
    atomic_store(&shared_start_ns, 0);
    atomic_store(&shared_game_period_ns, 0);
    atomic_store(&shared_display_frames, 0);
    atomic_store(&shared_was_late, false);
    atomic_store(&paced_game_period_ns, 0);
}

uint64_t pc_vr_pace_game_period_ns(void) {
    return pc_vr_pace_on() ? atomic_load(&paced_game_period_ns) : 0;
}

bool pc_vr_pace_on(void) {
    const PcVrConfig *config = pc_vr_config();
    return config->enabled && config->settings.headset_pace;
}

bool pc_vr_pace_frame(uint64_t limit_period_ns, PcVrPacedFrame *paced) {
    if (!pc_vr_pace_on()) return false;
    PcVrDisplayClock clock;
    if (!xr_runtime_display_clock(&clock.frame_start_ns, &clock.period_ns)) {
        previous_start_ns = 0;
        atomic_store(&shared_start_ns, 0);
        atomic_store(&shared_game_period_ns, 0);
        atomic_store(&paced_game_period_ns, 0);
        return false;
    }
    const PcVrConfig *config = pc_vr_config();
    const unsigned display_frames =
        pc_vr_pace_display_frames(config->settings.headset_pace, limit_period_ns, clock.period_ns);
    const uint64_t now_xr_ns = xr_runtime_pose_clock_ns();
    const uint64_t start_xr_ns = pc_vr_pace_frame_start(&clock, config->settings.headset_pace_offset_ns,
        display_frames * clock.period_ns, previous_start_ns, now_xr_ns);
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[pc-vr] headset pace: a game frame every %u display frames of %.3f ms, starting %+.3f ms from one's start\n",
            display_frames, clock.period_ns / 1e6, config->settings.headset_pace_offset_ns / 1e6);
    }
    previous_start_ns = start_xr_ns;
    atomic_store(&shared_game_period_ns, display_frames * clock.period_ns);
    atomic_store(&shared_display_frames, display_frames);
    atomic_store(&shared_was_late, start_xr_ns <= now_xr_ns);
    atomic_store(&shared_start_ns, start_xr_ns);
    atomic_store(&paced_game_period_ns, display_frames * clock.period_ns);
    // The sleep is in the platform's clock: the same wait from now.
    const uint64_t before_ns = plat_now_ns();
    *paced = (PcVrPacedFrame){.started_ns = before_ns};
    if (start_xr_ns > now_xr_ns) {
        paced->started_ns = before_ns + (start_xr_ns - now_xr_ns);
        kernel_sleep_until_ns(paced->started_ns);
        paced->slept_ns = plat_now_ns() - before_ns;
        paced->on_grid = true;
    }
    // (the late-frame trace: the next frame's start)
    pc_vr_frame_trace_started(paced->started_ns, paced->slept_ns, paced->on_grid, display_frames);
    return true;
}

bool pc_vr_pace_pose_wait_on(void) {
    return pc_vr_pace_on() && pc_vr_config()->settings.pose_wait_budget_ns;
}

void pc_vr_pace_pose_wait(void) {
    const uint64_t work_budget_ns = pc_vr_config()->settings.pose_wait_budget_ns;
    if (!pc_vr_pace_pose_wait_on()) return;
    // Never sleep on an already-late frame (starves GPU overlap) or at 1:1 native refresh (no spare beat).
    if (atomic_load(&shared_was_late) || atomic_load(&shared_display_frames) <= 1u) return;
    const uint64_t paced_start_ns = atomic_load(&shared_start_ns);
    PcVrDisplayClock clock;
    if (!paced_start_ns || !xr_runtime_display_clock(&clock.frame_start_ns, &clock.period_ns) || !clock.period_ns) return;
    const uint64_t now_xr_ns = xr_runtime_pose_clock_ns();
    // The game's next present: the start the presenting thread is waiting for, or one game frame after a start that
    // has passed (a late frame did not wait).
    const uint64_t next_present_ns =
        paced_start_ns > now_xr_ns ? paced_start_ns : paced_start_ns + atomic_load(&shared_game_period_ns);
    const uint64_t wait_until_xr_ns = pc_vr_pace_pose_wait_until(&clock, next_present_ns, work_budget_ns, now_xr_ns);
    // (this thread alone: the counts of the line below)
    static uint64_t calls, waits, waited_ns, newer_poses;
    ++calls;
    if (wait_until_xr_ns) {
        XrPoseSnapshot pose = {0};
        xr_runtime_get_pose(&pose);
        const uint64_t display_frame_before = pose.frame_id;
        const uint64_t began_ns = plat_now_ns();
        kernel_sleep_until_ns(began_ns + (wait_until_xr_ns - now_xr_ns));
        // The owner publishes as its display frame starts, a moment after the clock's own grid point.
        // Wait on pose_cond instead of spinning 250 us slices, releasing the guest core once around the wait.
        kernel_host_work_begin();
        const bool got_newer = xr_runtime_wait_newer_pose(display_frame_before, 2000000, &pose);
        kernel_host_work_end();
        ++waits;
        waited_ns += plat_now_ns() - began_ns;
        if (got_newer) ++newer_poses;
    }
    if (calls % 900 == 0) {
        LOG("[pc-vr] pose wait: budget-ms=%.2f calls=%llu waited=%llu newer-pose=%llu mean-wait-ms=%.3f\n",
            work_budget_ns / 1e6, (unsigned long long)calls, (unsigned long long)waits,
            (unsigned long long)newer_poses, waits ? waited_ns / 1e6 / (double)waits : 0.0);
        calls = waits = waited_ns = newer_poses = 0;
    }
}
