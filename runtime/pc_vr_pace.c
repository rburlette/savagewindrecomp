// PC VR: the game's frames paced by the headset, the process's side. What it is for and the grid: runtime/pc_vr_pace.h.
#include "pc_vr_pace.h"

#include <stdatomic.h>
#include <string.h>

#include "hle.h"
#include "kernel.h"
#include "pc_vr_config.h"
#include "pc_vr_tooling.h"
#include "platform.h"
#include "rt.h"
#include "xr/xr_runtime.h"

// The start of the last paced frame, in the XR owner's clock (xr_runtime_pose_clock_ns); 0: none yet. Read and written
// by the game's presenting thread only, as the frame limiter's own state is.
static uint64_t previous_start_ns, previous_awake_xr_ns;
// The same start, game frame length, display-frame cadence, late flag, and adaptive pose-wait budget for the camera thread.
static _Atomic uint64_t shared_start_ns, shared_game_period_ns, shared_pose_wait_budget_ns, shared_pose_waits;
static _Atomic unsigned shared_display_frames;
static _Atomic bool shared_was_late;
// One paced game frame's length, the display frames it takes times the display period; 0: no paced frame yet. Written
// by the presenting thread, read by the thread that runs the game's update (pc_vr_pace_game_period_ns).
static _Atomic uint64_t paced_game_period_ns;

// Presenting-thread-only state for opt-in adaptive pacing (vr_pace_adaptive = 1).
static PcVrPaceAdaptive adapt_state;
static unsigned logged_frames;
static uint64_t logged_period;
static struct {
    bool baseline_valid;
    uint64_t start_delivery, start_pending, start_skipped, start_late_copies, start_pose_waits;
    uint64_t generation, start_repeated, start_mailbox;
    uint64_t last_seen_delivery;
    unsigned frames, on_grid_frames, panel_frames;
    unsigned spare_count, busy_count, age_count;
    uint64_t spare_samples[PC_VR_PACE_ADAPT_WINDOW];
    uint64_t busy_samples[PC_VR_PACE_ADAPT_WINDOW];
    uint64_t pose_age_sum_ns;
    uint64_t windows_logged;
} adapt_win;

static void adapt_win_clear(void) {
    memset(&adapt_win, 0, sizeof adapt_win);
}

static void adapt_win_seed(const XrPaceFeedback *fb) {
    adapt_win.baseline_valid = true;
    adapt_win.generation = fb->generation;
    adapt_win.start_repeated = fb->repeated_count;
    adapt_win.start_mailbox = fb->mailbox_rejections;
    adapt_win.start_delivery = fb->delivery_seq;
    adapt_win.start_pending = fb->pending_count;
    adapt_win.start_skipped = fb->skipped_count;
    adapt_win.start_late_copies = fb->late_copy_count;
    adapt_win.start_pose_waits = atomic_load_explicit(&shared_pose_waits, memory_order_relaxed);
    adapt_win.last_seen_delivery = fb->delivery_seq;
    adapt_win.frames = adapt_win.on_grid_frames = adapt_win.panel_frames = 0;
    adapt_win.spare_count = adapt_win.busy_count = adapt_win.age_count = 0;
    adapt_win.pose_age_sum_ns = 0;
}

static const char *adapt_action_name(PcVrPaceAction action) {
    switch (action) {
    case PC_VR_PACE_ACTION_RETREAT: return "retreat";
    case PC_VR_PACE_ACTION_ADVANCE: return "advance";
    case PC_VR_PACE_ACTION_POSE_ONLY: return "pose-wait";
    default: return "hold";
    }
}

RT_ON_RESET(pc_vr_pace_reset) {
    previous_start_ns = 0;
    previous_awake_xr_ns = 0;
    logged_frames = 0;
    memset(&adapt_state, 0, sizeof adapt_state);
    adapt_win_clear();
    atomic_store(&shared_start_ns, 0);
    atomic_store(&shared_game_period_ns, 0);
    atomic_store(&shared_pose_wait_budget_ns, 0);
    atomic_store(&shared_pose_waits, 0);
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
        previous_awake_xr_ns = 0;
        adapt_win_clear();
        atomic_store(&shared_start_ns, 0);
        atomic_store(&shared_game_period_ns, 0);
        atomic_store(&paced_game_period_ns, 0);
        return false;
    }
    const PcVrConfig *config = pc_vr_config();
    const unsigned display_frames =
        pc_vr_pace_display_frames(config->settings.headset_pace, limit_period_ns, clock.period_ns);
    const uint64_t now_xr_ns = xr_runtime_pose_clock_ns();
    const uint64_t cpu_busy_ns =
        previous_awake_xr_ns && now_xr_ns > previous_awake_xr_ns ? now_xr_ns - previous_awake_xr_ns : 0;

    int64_t offset_ns = config->settings.headset_pace_offset_ns;
    bool slewing = false;
    if (config->settings.pace_adaptive) {
        if (!adapt_state.initialized) {
            pc_vr_pace_adaptive_init(&adapt_state, config->settings.headset_pace_offset_ns,
                                     config->settings.pose_wait_budget_ns);
            atomic_store_explicit(&shared_pose_wait_budget_ns, adapt_state.active_pose_wait_ns, memory_order_release);
        }
        slewing = pc_vr_pace_adaptive_step_slew(&adapt_state, clock.period_ns, display_frames);
        offset_ns = adapt_state.active_offset_ns;
    }

    const uint64_t start_xr_ns = pc_vr_pace_frame_start(&clock, offset_ns,
        display_frames * clock.period_ns, previous_start_ns, now_xr_ns);
    if (display_frames != logged_frames || clock.period_ns > logged_period + PC_VR_PACE_PERIOD_CHANGE_NS ||
        logged_period > clock.period_ns + PC_VR_PACE_PERIOD_CHANGE_NS) {
        // Even a short event can change cadence and return before a full window completes.
        if (logged_frames && adapt_state.initialized) pc_vr_pace_adaptive_reset_hysteresis(&adapt_state);
        logged_frames = display_frames;
        logged_period = clock.period_ns;
        adapt_win.baseline_valid = false;
        LOG("[pc-vr] headset pace: a game frame every %u display frames of %.3f ms, starting %+.3f ms from one's start%s\n",
            display_frames, clock.period_ns / 1e6, offset_ns / 1e6,
            config->settings.pace_adaptive ? " (adaptive)" : "");
    }
    const bool frame_on_grid = start_xr_ns > now_xr_ns;
    if (config->settings.pace_adaptive) {
        XrPaceFeedback fb;
        if (slewing || !xr_runtime_pace_feedback(&fb)) {
            adapt_win.baseline_valid = false;
        } else if (!adapt_win.baseline_valid || fb.generation != adapt_win.generation ||
                   fb.delivery_seq < adapt_win.last_seen_delivery || fb.repeated_count < adapt_win.start_repeated ||
                   fb.mailbox_rejections < adapt_win.start_mailbox) {
            if (fb.generation != adapt_win.generation) pc_vr_pace_adaptive_reset_hysteresis(&adapt_state);
            adapt_win_seed(&fb);
        } else {
            ++adapt_win.frames;
            if (frame_on_grid) ++adapt_win.on_grid_frames;
            if (fb.last_is_panel) ++adapt_win.panel_frames;
            if (previous_awake_xr_ns && adapt_win.busy_count < PC_VR_PACE_ADAPT_WINDOW)
                adapt_win.busy_samples[adapt_win.busy_count++] = cpu_busy_ns;
            if (fb.delivery_seq != adapt_win.last_seen_delivery) {
                adapt_win.last_seen_delivery = fb.delivery_seq;
                // Spare on a carried pair includes the beat it missed.
                if (!fb.last_unfinished && adapt_win.spare_count < PC_VR_PACE_ADAPT_WINDOW)
                    adapt_win.spare_samples[adapt_win.spare_count++] = fb.last_offer_spare_ns;
                if (fb.last_pose_age_ns) {
                    adapt_win.pose_age_sum_ns += fb.last_pose_age_ns;
                    ++adapt_win.age_count;
                }
            }
            if (adapt_win.frames >= PC_VR_PACE_ADAPT_WINDOW) {
                const uint64_t now_waits = atomic_load_explicit(&shared_pose_waits, memory_order_relaxed);
                const PcVrPaceWindow win = {
                    .frames = adapt_win.frames,
                    .on_grid_frames = adapt_win.on_grid_frames,
                    .panel_frames = adapt_win.panel_frames,
                    .deliveries = (unsigned)(fb.delivery_seq - adapt_win.start_delivery),
                    .repeats = (unsigned)(fb.repeated_count - adapt_win.start_repeated),
                    .mailbox_rejections = (unsigned)(fb.mailbox_rejections - adapt_win.start_mailbox),
                    .spare_unavailable = !adapt_win.spare_count,
                    .pending = (unsigned)(fb.pending_count >= adapt_win.start_pending
                        ? fb.pending_count - adapt_win.start_pending : 0),
                    .skipped = (unsigned)(fb.skipped_count >= adapt_win.start_skipped
                        ? fb.skipped_count - adapt_win.start_skipped : 0),
                    .late_copies = (unsigned)(fb.late_copy_count >= adapt_win.start_late_copies
                        ? fb.late_copy_count - adapt_win.start_late_copies : 0),
                    .pose_waits = (unsigned)(now_waits >= adapt_win.start_pose_waits
                        ? now_waits - adapt_win.start_pose_waits : 0),
                    .p10_offer_spare_ns = pc_vr_pace_quantile_u64(adapt_win.spare_samples, adapt_win.spare_count, 1, 10),
                    .p50_cpu_busy_ns = pc_vr_pace_quantile_u64(adapt_win.busy_samples, adapt_win.busy_count, 5, 10),
                    .mean_pose_age_ns = adapt_win.age_count ? adapt_win.pose_age_sum_ns / adapt_win.age_count : 0,
                    .display_period_ns = clock.period_ns,
                    .display_frames = display_frames,
                };
                const PcVrPaceDecision dec = pc_vr_pace_adaptive_update(&adapt_state, &win);
                atomic_store_explicit(&shared_pose_wait_budget_ns, adapt_state.active_pose_wait_ns, memory_order_release);
                ++adapt_win.windows_logged;
                if (dec.action != PC_VR_PACE_ACTION_HOLD ||
                    (win.panel_frames * 2u <= win.frames && adapt_win.windows_logged % 30u == 0u)) {
                    const int64_t old_disp = display_frames <= 1u
                        ? pc_vr_pace_wrap_offset_ns(dec.old_offset_ns, (int64_t)clock.period_ns) : dec.old_offset_ns;
                    const int64_t new_disp = display_frames <= 1u
                        ? pc_vr_pace_wrap_offset_ns(dec.new_offset_ns, (int64_t)clock.period_ns) : dec.new_offset_ns;
                    LOG("[pc-vr-pace] %s: offset %+.2f->%+.2f ms pose-wait %.2f->%.2f ms "
                        "(p10-spare %.2f ms, pend %u, skip %u, busy %.2f ms, age %.1f ms, grid %u/%u, deliv %u, bounce %u) "
                        "repeat %u mailbox %u spare-samples %u\n",
                        adapt_action_name(dec.action), old_disp / 1e6, new_disp / 1e6,
                        dec.old_pose_wait_ns / 1e6, dec.new_pose_wait_ns / 1e6,
                        win.p10_offer_spare_ns / 1e6, win.pending, win.skipped, win.p50_cpu_busy_ns / 1e6,
                        win.mean_pose_age_ns / 1e6, win.on_grid_frames, win.frames, win.deliveries,
                        adapt_state.bounce_level, win.repeats, win.mailbox_rejections, adapt_win.spare_count);
                }
                adapt_win_seed(&fb);
            }
        }
    }

    previous_start_ns = start_xr_ns;
    atomic_store(&shared_game_period_ns, display_frames * clock.period_ns);
    atomic_store(&shared_display_frames, display_frames);
    atomic_store(&shared_was_late, !frame_on_grid);
    atomic_store(&shared_start_ns, start_xr_ns);
    atomic_store(&paced_game_period_ns, display_frames * clock.period_ns);
    // The sleep is in the platform's clock: the same wait from now.
    const uint64_t before_ns = plat_now_ns();
    *paced = (PcVrPacedFrame){.started_ns = before_ns};
    if (frame_on_grid) {
        paced->started_ns = before_ns + (start_xr_ns - now_xr_ns);
        kernel_sleep_until_ns(paced->started_ns);
        paced->slept_ns = plat_now_ns() - before_ns;
        paced->on_grid = true;
    }
    previous_awake_xr_ns = xr_runtime_pose_clock_ns();
    // (the late-frame trace: the next frame's start)
    pc_vr_frame_trace_started(paced->started_ns, paced->slept_ns, paced->on_grid, display_frames);
    return true;
}

bool pc_vr_pace_pose_wait_on(void) {
    return pc_vr_pace_on() && pc_vr_config()->settings.pose_wait_budget_ns;
}

void pc_vr_pace_pose_wait(void) {
    if (!pc_vr_pace_pose_wait_on()) return;
    const PcVrConfig *config = pc_vr_config();
    const bool adaptive = config->settings.pace_adaptive;
    const uint64_t adaptive_budget = adaptive
        ? atomic_load_explicit(&shared_pose_wait_budget_ns, memory_order_acquire) : 0;
    const uint64_t work_budget_ns = adaptive_budget ? adaptive_budget : config->settings.pose_wait_budget_ns;
    // Never sleep on an already-late frame (starves GPU overlap). Without adaptive pacing, keep 1:1 disabled.
    if (atomic_load(&shared_was_late) || (!adaptive && atomic_load(&shared_display_frames) <= 1u)) return;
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
        // Skip sleeping if the target display beat's pose already arrived in the tiny race window after reading clock.
        if (!pose.published_monotonic_ns || pose.published_monotonic_ns + clock.period_ns / 2 < wait_until_xr_ns) {
            const uint64_t display_frame_before = pose.frame_id;
            const uint64_t began_ns = plat_now_ns();
            kernel_sleep_until_ns(began_ns + (wait_until_xr_ns - now_xr_ns));
            // The owner publishes as its display frame starts, a moment after the clock's own grid point.
            // Wait on pose_cond instead of spinning 250 us slices, releasing the guest core once around the wait.
            kernel_host_work_begin();
            const bool got_newer = xr_runtime_wait_newer_pose(display_frame_before, 2000000, &pose);
            kernel_host_work_end();
            ++waits;
            atomic_fetch_add_explicit(&shared_pose_waits, 1u, memory_order_relaxed);
            waited_ns += plat_now_ns() - began_ns;
            if (got_newer) ++newer_poses;
        }
    }
    if (calls % 900 == 0) {
        LOG("[pc-vr] pose wait: budget-ms=%.2f calls=%llu waited=%llu newer-pose=%llu mean-wait-ms=%.3f\n",
            work_budget_ns / 1e6, (unsigned long long)calls, (unsigned long long)waits,
            (unsigned long long)newer_poses, waits ? waited_ns / 1e6 / (double)waits : 0.0);
        calls = waits = waited_ns = newer_poses = 0;
    }
}
