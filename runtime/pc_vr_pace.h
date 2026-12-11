// PC VR: headset-paced game frames. The 72 Hz play profile targets one display beat per frame.
// With pace off the upstream frame limiter applies.
//
// Why. The frame limiter keeps a grid of its own, a frame every 1 / frame rate from wherever the first one fell, and
// waits at the present, before the frame's image is offered to the headset. With the headset at 90 Hz and the game at
// 45 frames a second each image is shown for two display frames, but a finished image waits out the limiter before
// the XR owner can take it, and where a frame starts within a display frame is chance. Measured on Link with the
// frame time to spare (eye scale 2.4 and 2.7): each image's head pose 57 ms old when shown, five display frames.
//
// What this does instead:
//  - the game's frame starts on the headset's grid: a whole number of display frames after the last one, and a set
//    time (the offset) from a display frame's start, which is when the XR owner takes the finished images and
//    publishes the head pose the next frame reads. An earlier start (a negative offset) gives the frame's image more
//    room before the display frame that should take it, as long as the frame still reads its pose after that
//    display frame's publication;
//  - the wait comes after the present has been handed on (objects.c nvnQueuePresentTexture), so a finished frame's
//    image goes to the headset at once and the spare time is spent before the next frame reads its pose;
//  - a late frame never waits: it starts at once, and the grid carries on from the display frame it fell in.
// The game's clock follows the frames' real lengths as before (framepace_presented). The head pose should reach the
// game every display frame with it (the configuration's display_rate_tracking, on with the pace), or the pose read
// after the wait is the one published for the present before it.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The headset's display clock as the XR owner last saw it, in one monotonic clock (nanoseconds).
typedef struct {
    uint64_t frame_start_ns;  // when its latest display frame started (xrWaitFrame returned)
    uint64_t period_ns;       // one display period; 0: no display frame yet
} PcVrDisplayClock;

// How many display frames one game frame takes: at least `least` (the setting), and enough that the game runs no
// faster than the frame limiter allows (limit_period_ns: its period; 0: none). A limit up to 1% of a display period
// over a whole number of them is that number: 45 frames a second at 90 Hz is two, the default 60 is two as well (it
// cannot be one and a half), an event held at 30 is three.
static inline unsigned pc_vr_pace_display_frames(unsigned least, uint64_t limit_period_ns, uint64_t display_period_ns) {
    unsigned display_frames = least ? least : 1;
    if (limit_period_ns && display_period_ns) {
        const uint64_t tolerance = display_period_ns / 100;
        const uint64_t limited = limit_period_ns > tolerance ? limit_period_ns - tolerance : 0;
        const uint64_t needed = (limited + display_period_ns - 1) / display_period_ns;  // (rounded up)
        if (needed > display_frames) display_frames = needed > 1000 ? 1000 : (unsigned)needed;
    }
    return display_frames;
}

// (the grid point at or before `time`: grid points are origin + a whole number of periods, either side of origin)
static inline int64_t pc_vr_pace_grid_floor(int64_t time, int64_t origin, int64_t period) {
    int64_t steps = (time - origin) / period;
    if ((time - origin) % period < 0) --steps;
    return origin + steps * period;
}

// When the game's next frame starts, in the display clock's time. Grid points lie offset_ns after each display frame's
// start (before it when negative). The answer is the grid point nearest to game_period_ns after the previous frame's
// start (previous_start_ns; 0: no previous frame, the nearest to now_ns) when that is still ahead; otherwise the grid
// point now_ns falls in, which is at or before now_ns: a late frame does not wait. Needs clock->period_ns above 0.
static inline uint64_t pc_vr_pace_frame_start(const PcVrDisplayClock *clock, int64_t offset_ns,
                                              uint64_t game_period_ns, uint64_t previous_start_ns, uint64_t now_ns) {
    if (!clock || !clock->period_ns) return now_ns;
    const int64_t period = (int64_t)clock->period_ns;
    const int64_t origin = (int64_t)clock->frame_start_ns + offset_ns % period;
    const int64_t wanted = previous_start_ns ? (int64_t)(previous_start_ns + game_period_ns) : (int64_t)now_ns;
    int64_t start = pc_vr_pace_grid_floor(wanted + period / 2, origin, period);  // (the nearest grid point)
    if (start < (int64_t)now_ns) start = pc_vr_pace_grid_floor((int64_t)now_ns, origin, period);
    return start > 0 ? (uint64_t)start : 0;
}

// The pose wait (2026-11-23, vr_pose_wait_ms: 7.5 since D143; 0 turns it off). The game builds
// its eye cameras on its own thread a few milliseconds after the present before, while the presenting thread still
// waits out the pace above: measured on Link, a frame's pose is read about 19 ms before its command lists are handed
// on, of which the game's work is about 7 ms and the rest is waiting, after the pose is taken. This moves that wait
// in front of the pose: the frame's first eye call waits for the latest display frame that still leaves the game its
// work budget before its next present, and reads the pose published then.
//
// The display frame start to wait for, in the display clock's time: the latest one at least work_budget_ns before
// next_present_ns, or 0 when that one has already started (nothing to wait for). Needs clock->period_ns above 0.
static inline uint64_t pc_vr_pace_pose_wait_until(const PcVrDisplayClock *clock, uint64_t next_present_ns,
                                                  uint64_t work_budget_ns, uint64_t now_ns) {
    if (next_present_ns < work_budget_ns) return 0;
    const int64_t display_start = pc_vr_pace_grid_floor((int64_t)(next_present_ns - work_budget_ns),
        (int64_t)clock->frame_start_ns, (int64_t)clock->period_ns);
    return display_start > (int64_t)now_ns ? (uint64_t)display_start : 0;
}

// ---- The process's pace (runtime/pc_vr_pace.c), for the frame limiter's two call sites in runtime/nvn/objects.c.

// PC VR with the headset pace set: the frame's wait comes after its present is handed on, not before.
bool pc_vr_pace_on(void);

// What the wait did, for the frame limiter's own bookkeeping.
typedef struct {
    uint64_t started_ns;  // when the next frame starts (plat_now_ns): the grid point waited for, or now when late
    uint64_t slept_ns;    // how long this call slept
    bool on_grid;         // the frame waited for its grid point (a late one did not)
} PcVrPacedFrame;

// Waits for the next frame's start on the headset's grid (limit_period_ns: the frame limiter's period, 0 for none).
// False, having done nothing: the pace is off or the headset has shown no display frame yet; the frame limiter then
// paces as without it. The game's presenting thread only.
bool pc_vr_pace_frame(uint64_t limit_period_ns, PcVrPacedFrame *paced);

// The pose wait, for the frame's first eye call (hle/pc_vr_stereo.c), on the thread that builds the eye cameras and
// before it takes the frame's pose: waits as pc_vr_pace_pose_wait_until says, then up to 2 ms more for the XR owner's
// publication of that display frame. pc_vr_pace_pose_wait_on: the pace and the budget are both set.
bool pc_vr_pace_pose_wait_on(void);
void pc_vr_pace_pose_wait(void);

// One paced game frame's length in nanoseconds (13.89 ms at the 72 Hz play settings); 0 without the pace or before its first frame. For the game's clock (hle/framepace.c rt_vfr_update), on the
// thread that runs the game's update: a frame that keeps the pace is this long, not the frame limiter's period. With
// the limiter's 60 frames a second in its place the game's time ran at about 94% of real time at 45 frames a second
// and about 73% at 36, since the clock makes up only what it owes below a quarter second (the user saw slow motion
// at 72 Hz, 2026-11-23).
uint64_t pc_vr_pace_game_period_ns(void);

// ---- Opt-in adaptive headset pacing (vr_pace_adaptive = 1). Pure controller math here so asset-free C fixtures
// (tools/test_pc_vr_pace.c) verify all transitions, slew continuity, circular phase wrap, anti-seesaw bounce memory,
// and coupled pose-wait budget adaptation without OpenXR or Vulkan.
//
// Policy (per 24-game-frame decision window, slewed smoothly per frame):
//  - Menu / loading guard: pause whenever >50% of the window is 2D panels or fewer than half the frames delivered.
//  - Throughput-bound guard: hold steady when genuinely slower than pace (late on >25% of frames, or <75% deliveries
//    with zero skips); shifting grid phase cannot fix a frame that takes longer than its display budget.
//  - Fast retreat earlier (-1.5 ms on beat collisions: pending/skips >= 4 or late copies, or sustained >= 2; -0.5 ms when
//    p10 offer-to-beat spare < 2.5 ms), slewed at -0.10 ms/frame (<= 0.9% of 90 Hz / 0.72% of 72 Hz). At 1:1 cadence
//    (display_frames == 1), phase wraps seamlessly modulo period_ns with a 1-period continuous-retreat cap so an
//    un-paceable scene stops retreating instead of spinning. At display_frames >= 2, offset stays bounded around the
//    alternate-refresh target [-period/2, +period/4].
//  - Conservative advance later (+0.5 ms after 3 clean headroom windows with p10 offer spare > 5.5 ms + learned bounce
//    margin; +1.0 ms after 2 clean windows when spare exceeds the threshold by >= 3 ms, smoothly draining an extra beat of
//    mailbox latency without crossing the prior beat), slewed at +0.05 ms/frame. Bouncing from advance straight into
//    retreat doubles cooldown and adds +1.0 ms (up to +4.0 ms) to the spare threshold, fading after 60 calm windows.
//  - Adaptive pose-wait budget (when vr_pose_wait_ms > 0, active at both 1:1 and multi-beat cadences): fast +1.0 ms
//    backoff when the presenting thread waits on the camera thread (median CPU busy > 2.5 ms for two windows with waits),
//    gentle -0.5 ms tightening after 4 clean low-busy windows (< 1.5 ms) down to 5.5 ms.

enum {
    PC_VR_PACE_ADAPT_WINDOW = 24,
    PC_VR_PACE_ADAPT_SETTLE_FRAMES = 8,
    PC_VR_PACE_ADAPT_MILD_PRESSURE_STREAK = 2,
    PC_VR_PACE_ADAPT_ADVANCE_STREAK = 3,
    PC_VR_PACE_ADAPT_FAST_ADVANCE_STREAK = 2,
    PC_VR_PACE_ADAPT_COOLDOWN_BASE = 6,
    PC_VR_PACE_ADAPT_COOLDOWN_MAX = 24,
    PC_VR_PACE_ADAPT_BOUNCE_DECAY = 60,
    PC_VR_PACE_ADAPT_POSE_LATE_STREAK = 2,
    PC_VR_PACE_ADAPT_POSE_TIGHTEN_STREAK = 4,
    PC_VR_PACE_ADAPT_POSE_COOLDOWN_BASE = 6,
    PC_VR_PACE_ADAPT_POSE_COOLDOWN_MAX = 24,
};

#define PC_VR_PACE_SLEW_RETREAT_NS        INT64_C(100000)
#define PC_VR_PACE_SLEW_ADVANCE_NS        INT64_C(50000)
#define PC_VR_PACE_RETREAT_STEP_NS        INT64_C(1500000)
#define PC_VR_PACE_TIGHT_RETREAT_STEP_NS  INT64_C(500000)
#define PC_VR_PACE_ADVANCE_STEP_NS        INT64_C(500000)
#define PC_VR_PACE_ADVANCE_FAST_STEP_NS   INT64_C(1000000)
#define PC_VR_PACE_SPARE_LOW_NS           UINT64_C(2500000)
#define PC_VR_PACE_SPARE_HIGH_BASE_NS     UINT64_C(5500000)
#define PC_VR_PACE_SPARE_WIDE_EXTRA_NS    UINT64_C(3000000)
#define PC_VR_PACE_SPARE_BOUNCE_STEP_NS   UINT64_C(1000000)
#define PC_VR_PACE_SPARE_EXTRA_MAX_NS     UINT64_C(4000000)
#define PC_VR_PACE_POSE_WAIT_MIN_NS       UINT64_C(5500000)
#define PC_VR_PACE_POSE_WAIT_MAX_NS       UINT64_C(11000000)
#define PC_VR_PACE_POSE_BACKOFF_STEP_NS   UINT64_C(1000000)
#define PC_VR_PACE_POSE_TIGHTEN_STEP_NS   UINT64_C(500000)
#define PC_VR_PACE_CPU_BUSY_HIGH_NS       UINT64_C(2500000)
#define PC_VR_PACE_CPU_BUSY_LOW_NS        UINT64_C(1500000)
#define PC_VR_PACE_PERIOD_CHANGE_NS       UINT64_C(200000)

typedef enum {
    PC_VR_PACE_ACTION_HOLD = 0,
    PC_VR_PACE_ACTION_RETREAT = 1,
    PC_VR_PACE_ACTION_ADVANCE = 2,
    PC_VR_PACE_ACTION_POSE_ONLY = 3,
} PcVrPaceAction;

typedef struct {
    unsigned frames;
    unsigned on_grid_frames;
    unsigned panel_frames;
    unsigned deliveries;
    unsigned repeats;
    unsigned mailbox_rejections;
    bool spare_unavailable;
    unsigned pending;
    unsigned skipped;
    unsigned late_copies;
    unsigned pose_waits;
    uint64_t p10_offer_spare_ns;
    uint64_t p50_cpu_busy_ns;
    uint64_t mean_pose_age_ns;
    uint64_t display_period_ns;
    unsigned display_frames;
} PcVrPaceWindow;

typedef struct {
    PcVrPaceAction action;
    int64_t old_offset_ns;
    int64_t new_offset_ns;
    uint64_t old_pose_wait_ns;
    uint64_t new_pose_wait_ns;
} PcVrPaceDecision;

typedef struct {
    bool initialized;
    int64_t base_offset_ns;
    int64_t active_offset_ns;
    int64_t target_offset_ns;
    uint64_t base_pose_wait_ns;
    uint64_t active_pose_wait_ns;
    uint64_t last_period_ns;
    unsigned last_display_frames;
    unsigned settle_frames;
    unsigned pressure_windows;
    unsigned clean_windows;
    unsigned cooldown_windows;
    int last_advance_age;        // windows since last advance (-1 = none)
    unsigned bounce_level;       // 0..2: doubles cooldown on advance->retreat bounce
    uint64_t extra_spare_ns;     // learned GPU-tail headroom added to SPARE_HIGH_BASE_NS
    unsigned calm_windows;       // post-cooldown calm windows fading bounce_level & extra_spare_ns
    uint64_t retreat_budget_ns;  // cumulative retreat since last clean window (capped at 1 period at 1:1)
    unsigned pose_late_windows;
    unsigned pose_clean_windows;
    unsigned pose_cooldown_windows;
    int last_pose_tighten_age;
    unsigned pose_bounce_level;
} PcVrPaceAdaptive;

// Wraps an offset onto (-period/2, +period/2] for human-readable logging and circular 1:1 phase normalization.
static inline int64_t pc_vr_pace_wrap_offset_ns(int64_t offset_ns, int64_t period_ns) {
    if (period_ns <= 0) return offset_ns;
    int64_t wrapped = offset_ns % period_ns;
    const int64_t half = period_ns / 2;
    if (wrapped > half) wrapped -= period_ns;
    else if (wrapped <= -half) wrapped += period_ns;
    return wrapped;
}

// Insertion-sorts up to PC_VR_PACE_ADAPT_WINDOW samples on stack and returns the (numerator / denominator) quantile.
static inline uint64_t pc_vr_pace_quantile_u64(const uint64_t *samples, unsigned count,
                                               unsigned numerator, unsigned denominator) {
    if (!samples || !count || !denominator) return 0;
    if (count > PC_VR_PACE_ADAPT_WINDOW) count = PC_VR_PACE_ADAPT_WINDOW;
    uint64_t sorted[PC_VR_PACE_ADAPT_WINDOW];
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t value = samples[i];
        unsigned j = i;
        while (j > 0 && sorted[j - 1] > value) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = value;
    }
    unsigned index = (unsigned)(((uint64_t)(count - 1u) * numerator) / denominator);
    if (index >= count) index = count - 1u;
    return sorted[index];
}

static inline void pc_vr_pace_adaptive_reset_hysteresis(PcVrPaceAdaptive *st) {
    st->pressure_windows = 0;
    st->clean_windows = 0;
    st->cooldown_windows = 0;
    st->last_advance_age = -1;
    st->bounce_level = 0;
    st->extra_spare_ns = 0;
    st->calm_windows = 0;
    st->retreat_budget_ns = 0;
    st->pose_late_windows = 0;
    st->pose_clean_windows = 0;
    st->pose_cooldown_windows = 0;
    st->last_pose_tighten_age = -1;
    st->pose_bounce_level = 0;
}

static inline void pc_vr_pace_adaptive_init(PcVrPaceAdaptive *st, int64_t base_offset_ns, uint64_t base_pose_wait_ns) {
    if (!st) return;
    *st = (PcVrPaceAdaptive){
        .initialized = true,
        .base_offset_ns = base_offset_ns,
        .active_offset_ns = base_offset_ns,
        .target_offset_ns = base_offset_ns,
        .base_pose_wait_ns = base_pose_wait_ns,
        .active_pose_wait_ns = base_pose_wait_ns,
        .last_advance_age = -1,
        .last_pose_tighten_age = -1,
    };
}

// Clamps a multi-beat target offset around the alternate-refresh target; 1:1 mode is circular (unclamped here).
static inline int64_t pc_vr_pace_clamp_multibeat_offset(const PcVrPaceAdaptive *st, int64_t candidate_ns,
                                                        uint64_t period_ns) {
    const int64_t p = (int64_t)period_ns;
    int64_t lo = -(p / 2);
    int64_t hi = p / 4;
    if (st->base_offset_ns < lo) lo = st->base_offset_ns;
    if (st->base_offset_ns > hi) hi = st->base_offset_ns;
    if (candidate_ns < lo) return lo;
    if (candidate_ns > hi) return hi;
    return candidate_ns;
}

// Advances active_offset_ns one frame toward target_offset_ns within slew limits; returns true while slewing or
// settling so the outer window only measures steady-state frames.
static inline bool pc_vr_pace_adaptive_step_slew(PcVrPaceAdaptive *st, uint64_t period_ns, unsigned display_frames) {
    if (!st || !st->initialized) return false;
    const int64_t delta = st->target_offset_ns - st->active_offset_ns;
    if (delta != 0) {
        if (delta < 0) {
            const int64_t step = -delta > PC_VR_PACE_SLEW_RETREAT_NS ? PC_VR_PACE_SLEW_RETREAT_NS : -delta;
            st->active_offset_ns -= step;
        } else {
            const int64_t step = delta > PC_VR_PACE_SLEW_ADVANCE_NS ? PC_VR_PACE_SLEW_ADVANCE_NS : delta;
            st->active_offset_ns += step;
        }
        // Shift active and target together modulo period_ns at 1:1 so they stay bounded near (-period/2, +period/2]
        // without changing target - active or introducing any grid discontinuity in pc_vr_pace_frame_start().
        if (display_frames <= 1u && period_ns > 0) {
            const int64_t p = (int64_t)period_ns;
            const int64_t half = p / 2;
            while (st->active_offset_ns > half) {
                st->active_offset_ns -= p;
                st->target_offset_ns -= p;
            }
            while (st->active_offset_ns <= -half) {
                st->active_offset_ns += p;
                st->target_offset_ns += p;
            }
        }
        if (st->active_offset_ns == st->target_offset_ns) st->settle_frames = PC_VR_PACE_ADAPT_SETTLE_FRAMES;
        return true;
    }
    if (st->settle_frames > 0) {
        --st->settle_frames;
        return true;
    }
    return false;
}

// Evaluates one completed steady-state window and updates target_offset_ns and active_pose_wait_ns.
static inline PcVrPaceDecision pc_vr_pace_adaptive_update(PcVrPaceAdaptive *st, const PcVrPaceWindow *w) {
    PcVrPaceDecision out = {0};
    if (!st || !st->initialized || !w || !w->frames || !w->display_period_ns || !w->display_frames) return out;

    out.old_offset_ns = st->target_offset_ns;
    out.new_offset_ns = st->target_offset_ns;
    out.old_pose_wait_ns = st->active_pose_wait_ns;
    out.new_pose_wait_ns = st->active_pose_wait_ns;

    // Reset hysteresis when display cadence or refresh rate changes (e.g. 30 FPS event -> 72 FPS play).
    const uint64_t period_diff = st->last_period_ns > w->display_period_ns
        ? st->last_period_ns - w->display_period_ns : w->display_period_ns - st->last_period_ns;
    if ((st->last_display_frames && st->last_display_frames != w->display_frames) ||
        (st->last_period_ns && period_diff > PC_VR_PACE_PERIOD_CHANGE_NS)) {
        pc_vr_pace_adaptive_reset_hysteresis(st);
        if (w->display_frames >= 2u) {
            st->target_offset_ns = pc_vr_pace_clamp_multibeat_offset(st, st->active_offset_ns, w->display_period_ns);
            out.new_offset_ns = st->target_offset_ns;
        }
    }
    st->last_period_ns = w->display_period_ns;
    st->last_display_frames = w->display_frames;

    // Menu / loading guard: pause adaptation without burning cooldown when panels dominate or deliveries dry up.
    if (w->panel_frames * 2u > w->frames || w->deliveries * 2u < w->frames) {
        st->pressure_windows = 0;
        st->clean_windows = 0;
        st->pose_late_windows = 0;
        st->pose_clean_windows = 0;
        return out;
    }

    // Genuine throughput-bound guard: if the game is not keeping pace and not merely skipping beat-edge collisions,
    // shifting grid phase cannot fix throughput (nor should an external hitch ratchet pose_wait up); hold steady.
    const bool keeping_pace = w->on_grid_frames * 4u >= w->frames * 3u &&
                              (w->deliveries * 4u >= w->frames * 3u || w->skipped >= 2u);
    if (!keeping_pace) {
        st->pressure_windows = 0;
        st->clean_windows = 0;
        st->calm_windows = 0;
        st->pose_late_windows = 0;
        st->pose_clean_windows = 0;
        return out;
    }

    // A refused pair never reaches the pending/skipped counters. Allow one delivery straddling
    // a sample boundary, and only the repeats inherent in the selected cadence.
    const bool clean_window = !w->pending && !w->skipped && !w->late_copies && !w->mailbox_rejections &&
        !w->spare_unavailable && w->deliveries + 1 >= w->frames && w->repeats <= (w->display_frames - 1) * w->frames;

    // ---- 1. Adaptive pose_wait work budget (when configured > 0).
    // Only back off on sustained median presenting-thread blocking while pose_wait actually waited on >= half the
    // window, so 1-window external hitches (save loads, rune opens, screenshot dumps) never ratchet pose_wait up.
    bool pose_changed = false;
    if (st->base_pose_wait_ns > 0) {
        const uint64_t min_wait = st->base_pose_wait_ns < PC_VR_PACE_POSE_WAIT_MIN_NS
            ? st->base_pose_wait_ns : PC_VR_PACE_POSE_WAIT_MIN_NS;
        const uint64_t max_wait = st->base_pose_wait_ns > PC_VR_PACE_POSE_WAIT_MAX_NS
            ? st->base_pose_wait_ns : PC_VR_PACE_POSE_WAIT_MAX_NS;
        if (st->last_pose_tighten_age >= 0 && ++st->last_pose_tighten_age > PC_VR_PACE_ADAPT_POSE_TIGHTEN_STREAK + 4) {
            st->pose_bounce_level = 0;
            st->last_pose_tighten_age = -1;
        }
        const bool pose_cooling = st->pose_cooldown_windows > 0;
        if (pose_cooling) --st->pose_cooldown_windows;

        const bool camera_late = w->pose_waits * 2u >= w->frames && w->p50_cpu_busy_ns > PC_VR_PACE_CPU_BUSY_HIGH_NS;
        if (camera_late) {
            st->pose_clean_windows = 0;
            if (++st->pose_late_windows >= PC_VR_PACE_ADAPT_POSE_LATE_STREAK && st->active_pose_wait_ns < max_wait) {
                if (st->last_pose_tighten_age >= 0 && st->pose_bounce_level < 2u) ++st->pose_bounce_level;
                const uint64_t next = st->active_pose_wait_ns + PC_VR_PACE_POSE_BACKOFF_STEP_NS;
                st->active_pose_wait_ns = next > max_wait ? max_wait : next;
                const unsigned cd = PC_VR_PACE_ADAPT_POSE_COOLDOWN_BASE << st->pose_bounce_level;
                st->pose_cooldown_windows = cd > PC_VR_PACE_ADAPT_POSE_COOLDOWN_MAX
                    ? PC_VR_PACE_ADAPT_POSE_COOLDOWN_MAX : cd;
                st->pose_late_windows = 0;
                st->last_pose_tighten_age = -1;
                pose_changed = true;
            }
        } else {
            st->pose_late_windows = 0;
            if (!pose_cooling && w->on_grid_frames == w->frames &&
                clean_window &&
                w->p50_cpu_busy_ns < PC_VR_PACE_CPU_BUSY_LOW_NS && st->active_pose_wait_ns > min_wait) {
                if (++st->pose_clean_windows >= PC_VR_PACE_ADAPT_POSE_TIGHTEN_STREAK) {
                    const uint64_t next = st->active_pose_wait_ns > min_wait + PC_VR_PACE_POSE_TIGHTEN_STEP_NS
                        ? st->active_pose_wait_ns - PC_VR_PACE_POSE_TIGHTEN_STEP_NS : min_wait;
                    st->active_pose_wait_ns = next;
                    st->pose_clean_windows = 0;
                    st->last_pose_tighten_age = 0;
                    pose_changed = true;
                }
            } else {
                st->pose_clean_windows = 0;
            }
        }
        out.new_pose_wait_ns = st->active_pose_wait_ns;
    }

    // ---- 2. Adaptive grid offset phase.
    if (st->last_advance_age >= 0 && ++st->last_advance_age > PC_VR_PACE_ADAPT_ADVANCE_STREAK + 4) {
        st->last_advance_age = -1;
    }
    const bool cooling = st->cooldown_windows > 0;
    if (cooling) --st->cooldown_windows;

    const bool severe_collision = w->pending >= 4u || w->skipped >= 4u || w->late_copies >= 1u;
    const bool mild_collision = w->pending >= 2u || w->skipped >= 2u;
    const bool tight_spare = !w->spare_unavailable && w->p10_offer_spare_ns < PC_VR_PACE_SPARE_LOW_NS;

    if (severe_collision || mild_collision || tight_spare) {
        st->clean_windows = 0;
        st->calm_windows = 0;
        ++st->pressure_windows;
        // Immediate retreat on severe beat collisions (or bounce right after an advance); require 2 consecutive
        // pressured windows for mild/tight-spare glitches so single menu/shot transitions don't over-retreat.
        const bool bounce_retreat = (mild_collision || tight_spare) && st->last_advance_age >= 0;
        if (severe_collision || bounce_retreat || st->pressure_windows >= PC_VR_PACE_ADAPT_MILD_PRESSURE_STREAK) {
            st->pressure_windows = 0;
            const int64_t step = (severe_collision || mild_collision)
                ? PC_VR_PACE_RETREAT_STEP_NS : PC_VR_PACE_TIGHT_RETREAT_STEP_NS;
            // At 1:1, stop retreating if we already swept a full display period without finding a clean phase.
            const bool retreat_capped = w->display_frames <= 1u && st->retreat_budget_ns >= w->display_period_ns;
            int64_t next = st->target_offset_ns - step;
            if (w->display_frames >= 2u) next = pc_vr_pace_clamp_multibeat_offset(st, next, w->display_period_ns);
            if (!retreat_capped && next != st->target_offset_ns) {
                if (st->last_advance_age >= 0) {
                    if (st->bounce_level < 2u) ++st->bounce_level;
                    const uint64_t extra = st->extra_spare_ns + PC_VR_PACE_SPARE_BOUNCE_STEP_NS;
                    st->extra_spare_ns = extra > PC_VR_PACE_SPARE_EXTRA_MAX_NS ? PC_VR_PACE_SPARE_EXTRA_MAX_NS : extra;
                }
                const unsigned cd = PC_VR_PACE_ADAPT_COOLDOWN_BASE << st->bounce_level;
                st->cooldown_windows = cd > PC_VR_PACE_ADAPT_COOLDOWN_MAX ? PC_VR_PACE_ADAPT_COOLDOWN_MAX : cd;
                st->last_advance_age = -1;
                st->retreat_budget_ns += (uint64_t)(st->target_offset_ns - next);
                st->target_offset_ns = next;
                out.action = PC_VR_PACE_ACTION_RETREAT;
                out.new_offset_ns = next;
                return out;
            }
            if (st->cooldown_windows < PC_VR_PACE_ADAPT_COOLDOWN_BASE)
                st->cooldown_windows = PC_VR_PACE_ADAPT_COOLDOWN_BASE;
        }
        if (pose_changed) out.action = PC_VR_PACE_ACTION_POSE_ONLY;
        return out;
    }
    st->pressure_windows = 0;

    if (clean_window) {
        st->retreat_budget_ns = 0;
        if (!cooling && (st->bounce_level > 0 || st->extra_spare_ns > 0)) {
            if (++st->calm_windows >= PC_VR_PACE_ADAPT_BOUNCE_DECAY) {
                st->calm_windows = 0;
                if (st->bounce_level > 0) --st->bounce_level;
                if (st->extra_spare_ns >= PC_VR_PACE_SPARE_BOUNCE_STEP_NS)
                    st->extra_spare_ns -= PC_VR_PACE_SPARE_BOUNCE_STEP_NS;
                else st->extra_spare_ns = 0;
            }
        }
    }

    // Advance later when consistently clean and offer-to-beat spare exceeds threshold (+ bounce-learned GPU tail).
    // Use coarse +1.0 ms steps while >= 3.0 ms above the threshold so large scene transitions settle in seconds,
    // then switch to fine +0.5 ms steps as we approach the deadband.
    const uint64_t spare_high = PC_VR_PACE_SPARE_HIGH_BASE_NS + st->extra_spare_ns;
    const bool wide_slack = w->p10_offer_spare_ns >= spare_high + PC_VR_PACE_SPARE_WIDE_EXTRA_NS;
    const unsigned need_streak = wide_slack ? PC_VR_PACE_ADAPT_FAST_ADVANCE_STREAK : PC_VR_PACE_ADAPT_ADVANCE_STREAK;
    if (!cooling && clean_window && w->p10_offer_spare_ns > spare_high) {
        if (++st->clean_windows >= need_streak) {
            const int64_t step = wide_slack ? PC_VR_PACE_ADVANCE_FAST_STEP_NS : PC_VR_PACE_ADVANCE_STEP_NS;
            int64_t next = st->target_offset_ns + step;
            if (w->display_frames >= 2u) next = pc_vr_pace_clamp_multibeat_offset(st, next, w->display_period_ns);
            st->clean_windows = 0;
            if (next != st->target_offset_ns) {
                st->target_offset_ns = next;
                st->last_advance_age = 0;
                out.action = PC_VR_PACE_ACTION_ADVANCE;
                out.new_offset_ns = next;
                return out;
            }
        }
    } else {
        st->clean_windows = 0;
    }

    if (pose_changed) out.action = PC_VR_PACE_ACTION_POSE_ONLY;
    return out;
}

#ifdef __cplusplus
}
#endif
