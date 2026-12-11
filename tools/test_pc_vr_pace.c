// The headset pace's grid (runtime/pc_vr_pace.h), asset-free: how many display frames a game frame takes for a frame
// limit, and where the next frame starts. A game faster than its pace keeps an exact grid on the headset's display
// frames; one slower than its pace never waits; a hitch, a first frame, a display clock that jitters or lies ahead of
// the time asked about all land on a grid point.
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/pc_vr_pace.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "PC VR pace check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define MILLISECOND 1000000ull
static const uint64_t period_90hz = 11111111, period_72hz = 13888889;

static bool on_grid(const PcVrDisplayClock *clock, int64_t offset_ns, uint64_t time_ns) {
    const int64_t period = (int64_t)clock->period_ns;
    const int64_t from_origin = (int64_t)time_ns - ((int64_t)clock->frame_start_ns + offset_ns % period);
    return from_origin % period == 0;
}

static void display_frames_for_a_limit(void) {
    CHECK(pc_vr_pace_display_frames(2, 16666667, period_90hz) == 2);   // the default 60: two display frames at 90 Hz
    CHECK(pc_vr_pace_display_frames(2, 22222222, period_90hz) == 2);   // 45
    CHECK(pc_vr_pace_display_frames(1, 22222222, period_90hz) == 2);   // 45 with no least: still two
    CHECK(pc_vr_pace_display_frames(2, 33333333, period_90hz) == 3);   // an event held at 30
    CHECK(pc_vr_pace_display_frames(2, 50000000, period_90hz) == 5);   // 20: four and a half, rounded up
    CHECK(pc_vr_pace_display_frames(1, period_90hz, period_90hz) == 1);
    CHECK(pc_vr_pace_display_frames(1, 2777778, period_90hz) == 1);    // no limit (360)
    CHECK(pc_vr_pace_display_frames(2, 0, period_90hz) == 2);          // the limiter off: the least
    CHECK(pc_vr_pace_display_frames(0, 0, period_90hz) == 1);
    CHECK(pc_vr_pace_display_frames(1, 16666667, period_72hz) == 2);   // 60 at 72 Hz: 36
    CHECK(pc_vr_pace_display_frames(3, 16666667, period_72hz) == 3);
    CHECK(pc_vr_pace_display_frames(1, 22222222 + 100000, period_90hz) == 2);  // within 1% of a display period over two
    CHECK(pc_vr_pace_display_frames(1, 22222222 + 200000, period_90hz) == 3);
    CHECK(pc_vr_pace_display_frames(2, 16666667, 0) == 2);             // no display period: the least
    CHECK(pc_vr_pace_display_frames(1, UINT64_MAX / 2, 1) == 1000);    // (bounded)
}

// A game whose frame takes work_ns, from a start the pace gave: the frame after it, as pc_vr_pace.c asks.
typedef struct {
    uint64_t start_ns;   // the frame's start on the grid
    uint64_t begun_ns;   // when the game really began it (after the wait, or at once when late)
} PacedFrame;

static PacedFrame next_frame(const PcVrDisplayClock *clock, int64_t offset_ns, uint64_t game_period_ns,
                             PacedFrame previous, uint64_t work_ns) {
    const uint64_t now_ns = previous.begun_ns + work_ns;
    PacedFrame frame;
    frame.start_ns = pc_vr_pace_frame_start(clock, offset_ns, game_period_ns, previous.start_ns, now_ns);
    frame.begun_ns = frame.start_ns > now_ns ? frame.start_ns : now_ns;
    return frame;
}

static void a_fast_game_keeps_the_grid(void) {
    // (13 ms and -14 ms wrap past one period; the negative ones start before the display frame)
    const int64_t offsets[] = {0, 2500000, 9000000, 13000000, -1500000, -14000000};
    for (unsigned offset_index = 0; offset_index < sizeof offsets / sizeof offsets[0]; ++offset_index) {
        const int64_t offset_ns = offsets[offset_index];
        const PcVrDisplayClock clock = {.frame_start_ns = 5000 * MILLISECOND, .period_ns = period_90hz};
        const uint64_t game_period_ns = 2 * period_90hz;
        // The first frame, with no previous one: a grid point no more than half a period ahead, or the one now is in.
        const uint64_t first_now_ns = 5007 * MILLISECOND;
        PacedFrame frame = {.start_ns = pc_vr_pace_frame_start(&clock, offset_ns, game_period_ns, 0, first_now_ns)};
        CHECK(on_grid(&clock, offset_ns, frame.start_ns));
        CHECK(frame.start_ns + period_90hz > first_now_ns && frame.start_ns <= first_now_ns + period_90hz / 2);
        frame.begun_ns = frame.start_ns > first_now_ns ? frame.start_ns : first_now_ns;
        // 18 ms of work in a 22.2 ms period: every frame starts exactly two display periods after the last, and waits
        // for it once the first frame's late beginning (when its grid point was the one behind it) is made up.
        for (unsigned count = 0; count < 500; ++count) {
            const PacedFrame following = next_frame(&clock, offset_ns, game_period_ns, frame, 18 * MILLISECOND);
            CHECK(following.start_ns == frame.start_ns + game_period_ns);
            CHECK(on_grid(&clock, offset_ns, following.start_ns));
            if (count >= 2) CHECK(following.begun_ns == following.start_ns);
            frame = following;
        }
    }
}

// The display clock as the XR owner republishes it: the latest display frame's start, each seen up to 0.5 ms early or
// late. The frames stay two display periods apart to within that jitter.
static void a_jittering_display_clock(void) {
    const uint64_t first_display_frame_ns = 2000 * MILLISECOND, offset_ns = 2500000, game_period_ns = 2 * period_90hz;
    unsigned random_state = 12345;
    PcVrDisplayClock clock = {.frame_start_ns = first_display_frame_ns, .period_ns = period_90hz};
    PacedFrame frame = {.start_ns = first_display_frame_ns + offset_ns, .begun_ns = first_display_frame_ns + offset_ns};
    for (unsigned count = 0; count < 2000; ++count) {
        const uint64_t now_ns = frame.begun_ns + 17 * MILLISECOND;
        random_state = random_state * 1103515245u + 12345u;
        const int64_t jitter_ns = (int64_t)(random_state >> 8) % 1000001 - 500000;
        const uint64_t display_frames_so_far = (now_ns - first_display_frame_ns) / period_90hz;
        clock.frame_start_ns = (uint64_t)((int64_t)(first_display_frame_ns + display_frames_so_far * period_90hz) + jitter_ns);
        const PacedFrame following = next_frame(&clock, offset_ns, game_period_ns, frame, 17 * MILLISECOND);
        const int64_t step_error_ns = (int64_t)(following.start_ns - frame.start_ns) - (int64_t)game_period_ns;
        CHECK(step_error_ns >= -1000000 && step_error_ns <= 1000000);
        CHECK(on_grid(&clock, offset_ns, following.start_ns));
        frame = following;
    }
}

// 24 ms of work against a 22.2 ms period: the game is slower than its pace, never waits, and its starts follow the
// real time on the grid (always the grid point the moment falls in).
static void a_slow_game_never_waits(void) {
    const PcVrDisplayClock clock = {.frame_start_ns = 900 * MILLISECOND, .period_ns = period_90hz};
    const uint64_t offset_ns = 2500000, game_period_ns = 2 * period_90hz;
    PacedFrame frame = {.start_ns = clock.frame_start_ns + offset_ns, .begun_ns = clock.frame_start_ns + offset_ns};
    unsigned three_period_steps = 0;
    for (unsigned count = 0; count < 1000; ++count) {
        const PacedFrame following = next_frame(&clock, offset_ns, game_period_ns, frame, 24 * MILLISECOND);
        CHECK(following.begun_ns == frame.begun_ns + 24 * MILLISECOND);  // no wait
        CHECK(following.start_ns <= following.begun_ns && following.begun_ns - following.start_ns < period_90hz);
        CHECK(on_grid(&clock, offset_ns, following.start_ns));
        const uint64_t step_ns = following.start_ns - frame.start_ns;
        CHECK(step_ns == 2 * period_90hz || step_ns == 3 * period_90hz);
        three_period_steps += step_ns == 3 * period_90hz;
        frame = following;
    }
    // 24 ms a frame is 2.16 display periods: 16 frames in a hundred take three.
    CHECK(three_period_steps >= 150 && three_period_steps <= 170);
}

static void a_hitch_and_the_frames_after_it(void) {
    const PcVrDisplayClock clock = {.frame_start_ns = 3000 * MILLISECOND, .period_ns = period_90hz};
    const uint64_t offset_ns = 4 * MILLISECOND, game_period_ns = 2 * period_90hz;
    PacedFrame frame = {.start_ns = clock.frame_start_ns + offset_ns, .begun_ns = clock.frame_start_ns + offset_ns};
    PacedFrame after_hitch = next_frame(&clock, offset_ns, game_period_ns, frame, 1500 * MILLISECOND);
    CHECK(after_hitch.begun_ns == frame.begun_ns + 1500 * MILLISECOND);
    CHECK(after_hitch.start_ns <= after_hitch.begun_ns && after_hitch.begun_ns - after_hitch.start_ns < period_90hz);
    CHECK(on_grid(&clock, offset_ns, after_hitch.start_ns));
    // The next frame, quick again, waits for the grid two periods after the hitch's grid point.
    const PacedFrame recovered = next_frame(&clock, offset_ns, game_period_ns, after_hitch, 5 * MILLISECOND);
    CHECK(recovered.start_ns == after_hitch.start_ns + game_period_ns && recovered.begun_ns == recovered.start_ns);
}

// A frame up to a display period late keeps its grid point and starts at once; the one after it is back on time.
static void a_slightly_late_frame(void) {
    const PcVrDisplayClock clock = {.frame_start_ns = 700 * MILLISECOND, .period_ns = period_90hz};
    const uint64_t offset_ns = 0, game_period_ns = 2 * period_90hz;
    const PacedFrame frame = {.start_ns = clock.frame_start_ns, .begun_ns = clock.frame_start_ns};
    const PacedFrame late = next_frame(&clock, offset_ns, game_period_ns, frame, game_period_ns + 3 * MILLISECOND);
    CHECK(late.start_ns == frame.start_ns + game_period_ns && late.begun_ns == late.start_ns + 3 * MILLISECOND);
    const PacedFrame on_time = next_frame(&clock, offset_ns, game_period_ns, late, 15 * MILLISECOND);
    CHECK(on_time.start_ns == late.start_ns + game_period_ns && on_time.begun_ns == on_time.start_ns);
}

// The display frame the clock names can lie after the time asked about (the XR owner published a newer frame while
// the game read its own clock): grid points run both ways from it.
static void a_display_clock_ahead_of_now(void) {
    const PcVrDisplayClock clock = {.frame_start_ns = 8000 * MILLISECOND, .period_ns = period_72hz};
    const uint64_t offset_ns = 2500000, now_ns = 7950 * MILLISECOND;
    const uint64_t start_ns = pc_vr_pace_frame_start(&clock, offset_ns, 2 * period_72hz, 0, now_ns);
    CHECK(on_grid(&clock, offset_ns, start_ns));
    CHECK(start_ns + period_72hz > now_ns && start_ns <= now_ns + period_72hz / 2);
    CHECK(pc_vr_pace_grid_floor(-5, 0, 10) == -10 && pc_vr_pace_grid_floor(-10, 0, 10) == -10);
    CHECK(pc_vr_pace_grid_floor(5, 0, 10) == 0 && pc_vr_pace_grid_floor(10, 0, 10) == 10);
    // Negative grid start near boot time (grid origin 9 ms, period 11.1 ms, now 1 ms -> floor -2.1 ms) clamps to 0.
    const PcVrDisplayClock early = {.frame_start_ns = 9 * MILLISECOND, .period_ns = period_90hz};
    CHECK(pc_vr_pace_frame_start(&early, 0, 2 * period_90hz, 0, 1 * MILLISECOND) == 0);
}

// The pose wait: the latest display frame start that leaves the work budget before the next present.
static void the_pose_wait(void) {
    // Display frames start at 100 ms + n periods; the pace starts frames 1.5 ms before every second one.
    const PcVrDisplayClock clock = {.frame_start_ns = 100 * MILLISECOND, .period_ns = period_90hz};
    const uint64_t first_display = clock.frame_start_ns, second_display = first_display + period_90hz;
    const uint64_t next_present = first_display + 2 * period_90hz - 1500000;
    // The pose is read 2.8 ms into the first display frame; 8.5 ms of work fit after the second one's start.
    const uint64_t read_ns = first_display + 2800000;
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present, 8500000, read_ns) == second_display);
    // The whole of the room after the second display frame, to the nanosecond; one more leaves only the first.
    const uint64_t room_ns = next_present - second_display;
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present, room_ns, read_ns) == second_display);
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present, room_ns + 1, read_ns) == 0);
    // Read once the second display frame has started: its pose is there already, nothing to wait for.
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present, 8500000, second_display) == 0);
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present, 8500000, second_display + 3 * MILLISECOND) == 0);
    // A frame running late (its present already due): never a wait.
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present, 8500000, next_present + MILLISECOND) == 0);
    // A game frame of three display frames (the menus' 30): the wait reaches the third one.
    CHECK(pc_vr_pace_pose_wait_until(&clock, next_present + period_90hz, 8500000, read_ns) == second_display + period_90hz);
    // A display clock last seen several frames ago, and one ahead of now, name the same grid.
    const PcVrDisplayClock stale = {.frame_start_ns = first_display - 5 * period_90hz, .period_ns = period_90hz};
    const PcVrDisplayClock ahead = {.frame_start_ns = first_display + 3 * period_90hz, .period_ns = period_90hz};
    CHECK(pc_vr_pace_pose_wait_until(&stale, next_present, 8500000, read_ns) == second_display);
    CHECK(pc_vr_pace_pose_wait_until(&ahead, next_present, 8500000, read_ns) == second_display);
    // A budget larger than the time itself: nothing.
    CHECK(pc_vr_pace_pose_wait_until(&clock, 5 * MILLISECOND, 8500000, 0) == 0);
}

// Adaptive pace controller (runtime/pc_vr_pace.h): helpers, slew continuity across circular 1:1 wrap, collision
// retreat, bounce anti-seesaw + calm decay, multi-beat fast advance, genuine throughput-bound hold, menu pause,
// 90 Hz / 45 FPS bounded mode, and coupled pose-wait budget backoff/tightening.
static PcVrPaceWindow make_window(uint64_t period_ns, unsigned display_frames, uint64_t p10_spare_ns) {
    return (PcVrPaceWindow){
        .frames = PC_VR_PACE_ADAPT_WINDOW,
        .on_grid_frames = PC_VR_PACE_ADAPT_WINDOW,
        .panel_frames = 0,
        .deliveries = PC_VR_PACE_ADAPT_WINDOW,
        .pending = 0,
        .skipped = 0,
        .late_copies = 0,
        .pose_waits = 0,
        .p10_offer_spare_ns = p10_spare_ns,
        .p50_cpu_busy_ns = 500000,
        .mean_pose_age_ns = 2 * period_ns,
        .display_period_ns = period_ns,
        .display_frames = display_frames,
    };
}

static void adaptive_helpers_and_slew_continuity(void) {
    // Wrap onto (-period/2, +period/2].
    const int64_t p72 = (int64_t)period_72hz;
    CHECK(pc_vr_pace_wrap_offset_ns(-2500000, p72) == -2500000);
    CHECK(pc_vr_pace_wrap_offset_ns(-8000000, p72) == p72 - 8000000);
    CHECK(pc_vr_pace_wrap_offset_ns(8000000, p72) == 8000000 - p72);
    // Quantile helper on unsorted input.
    const uint64_t samples[10] = {90, 10, 50, 20, 80, 30, 70, 40, 60, 100};
    CHECK(pc_vr_pace_quantile_u64(samples, 10, 0, 10) == 10);
    CHECK(pc_vr_pace_quantile_u64(samples, 10, 1, 10) == 10);  // index floor(9/10) = 0
    CHECK(pc_vr_pace_quantile_u64(samples, 10, 9, 10) == 90);  // index floor(81/10) = 8

    // Slew across the -period/2 circular boundary at 72 Hz 1:1: grid steps must stay smooth (period - 0.10 ms)
    // with zero whole-period jumps!
    PcVrPaceAdaptive st;
    pc_vr_pace_adaptive_init(&st, -6500000, 7500000);
    st.target_offset_ns = -8000000;  // crosses -6.944 ms into +5.889 ms
    const PcVrDisplayClock clock = {.frame_start_ns = 2000 * MILLISECOND, .period_ns = period_72hz};
    PacedFrame frame = {.start_ns = clock.frame_start_ns - 6500000, .begun_ns = clock.frame_start_ns - 6500000};
    unsigned slewing_steps = 0;
    while (pc_vr_pace_adaptive_step_slew(&st, period_72hz, 1)) {
        const PacedFrame next = next_frame(&clock, st.active_offset_ns, period_72hz, frame, 5 * MILLISECOND);
        const int64_t delta = (int64_t)(next.start_ns - frame.start_ns) - (int64_t)period_72hz;
        CHECK(delta >= -PC_VR_PACE_SLEW_RETREAT_NS - 1 && delta <= 1);
        CHECK(next.begun_ns == next.start_ns);
        frame = next;
        ++slewing_steps;
    }
    CHECK(slewing_steps == 15 + PC_VR_PACE_ADAPT_SETTLE_FRAMES);
    CHECK(st.active_offset_ns == st.target_offset_ns);
    CHECK(st.active_offset_ns == p72 - 8000000);  // normalized seamlessly into (+half, -half]
}

static void adaptive_retreat_advance_and_bounce(void) {
    PcVrPaceAdaptive st;
    pc_vr_pace_adaptive_init(&st, -2500000, 0);

    // Deadband (4.0 ms offer spare, clean): holds steady indefinitely.
    const PcVrPaceWindow steady = make_window(period_72hz, 1, 4000000);
    for (unsigned i = 0; i < 20; ++i) CHECK(pc_vr_pace_adaptive_update(&st, &steady).action == PC_VR_PACE_ACTION_HOLD);
    CHECK(st.target_offset_ns == -2500000);

    // Light scene (7.5 ms offer spare, within 3 ms of 5.5 ms threshold): fine +0.5 ms advance after 3 windows.
    const PcVrPaceWindow light = make_window(period_72hz, 1, 7500000);
    for (unsigned i = 0; i + 1 < PC_VR_PACE_ADAPT_ADVANCE_STREAK; ++i)
        CHECK(pc_vr_pace_adaptive_update(&st, &light).action == PC_VR_PACE_ACTION_HOLD);
    const PcVrPaceDecision adv = pc_vr_pace_adaptive_update(&st, &light);
    CHECK(adv.action == PC_VR_PACE_ACTION_ADVANCE && adv.new_offset_ns == -2000000);
    CHECK(st.last_advance_age == 0);

    // Immediate beat collision after advance: retreats -1.5 ms, records bounce (raises cooldown & extra spare margin).
    PcVrPaceWindow collide = make_window(period_72hz, 1, 4000000);
    collide.pending = 3;
    collide.skipped = 3;
    const PcVrPaceDecision ret = pc_vr_pace_adaptive_update(&st, &collide);
    CHECK(ret.action == PC_VR_PACE_ACTION_RETREAT && ret.new_offset_ns == -3500000);
    CHECK(st.bounce_level == 1 && st.extra_spare_ns == PC_VR_PACE_SPARE_BOUNCE_STEP_NS);
    CHECK(st.cooldown_windows == (PC_VR_PACE_ADAPT_COOLDOWN_BASE << 1));

    // During doubled cooldown, even wide spare holds; afterward, 6.0 ms spare is below learned 6.5 ms threshold!
    const PcVrPaceWindow marginal = make_window(period_72hz, 1, 6000000);
    for (unsigned i = 0; i < (PC_VR_PACE_ADAPT_COOLDOWN_BASE << 1) + 10; ++i)
        CHECK(pc_vr_pace_adaptive_update(&st, &marginal).action == PC_VR_PACE_ACTION_HOLD);
    CHECK(st.target_offset_ns == -3500000);

    // After PC_VR_PACE_ADAPT_BOUNCE_DECAY calm windows, bounce & extra_spare decay and 6.0 ms can advance again.
    bool advanced = false;
    for (unsigned i = 0; i < PC_VR_PACE_ADAPT_BOUNCE_DECAY + PC_VR_PACE_ADAPT_ADVANCE_STREAK; ++i) {
        if (pc_vr_pace_adaptive_update(&st, &marginal).action == PC_VR_PACE_ACTION_ADVANCE) {
            advanced = true;
            break;
        }
    }
    CHECK(advanced && st.bounce_level == 0 && st.extra_spare_ns == 0 && st.target_offset_ns == -3000000);
}

static void adaptive_multibeat_slack_and_guards(void) {
    // 1:1 stuck in 3-beat mailbox phase (offer_spare = 16.5 ms > period_72hz, clean): fast +1.0 ms advance after 2 windows.
    PcVrPaceAdaptive st;
    pc_vr_pace_adaptive_init(&st, -2500000, 0);
    const PcVrPaceWindow three_beat = make_window(period_72hz, 1, 16500000);
    CHECK(pc_vr_pace_adaptive_update(&st, &three_beat).action == PC_VR_PACE_ACTION_HOLD);
    const PcVrPaceDecision fast_adv = pc_vr_pace_adaptive_update(&st, &three_beat);
    CHECK(fast_adv.action == PC_VR_PACE_ACTION_ADVANCE && fast_adv.new_offset_ns == -1500000);

    // Menu panel guard: >50% panel frames pauses adaptation without moving offset.
    PcVrPaceWindow menu = make_window(period_72hz, 1, 12000000);
    menu.panel_frames = 18;
    for (unsigned i = 0; i < 10; ++i) CHECK(pc_vr_pace_adaptive_update(&st, &menu).action == PC_VR_PACE_ACTION_HOLD);
    CHECK(st.target_offset_ns == -1500000);

    // Genuine throughput-bound guard (slow GPU, <75% deliveries with 0 skips): holds offset steady.
    PcVrPaceWindow slow = make_window(period_72hz, 1, 3000000);
    slow.deliveries = 15;
    slow.pending = 9;
    slow.skipped = 0;
    for (unsigned i = 0; i < 10; ++i) CHECK(pc_vr_pace_adaptive_update(&st, &slow).action == PC_VR_PACE_ACTION_HOLD);
    CHECK(st.target_offset_ns == -1500000);

    // 1:1 continuous retreat cap: if persistent beat collisions never clear across 1 full period, stop retreating!
    PcVrPaceWindow endless = make_window(period_72hz, 1, 1000000);
    endless.pending = 4;
    endless.skipped = 4;
    unsigned retreats = 0;
    for (unsigned i = 0; i < 20; ++i) {
        if (pc_vr_pace_adaptive_update(&st, &endless).action == PC_VR_PACE_ACTION_RETREAT) ++retreats;
    }
    CHECK(retreats >= 9 && retreats <= 10);  // 10 * 1.5 ms = 15 ms >= 13.889 ms -> capped
    const int64_t capped_offset = st.target_offset_ns;
    CHECK(pc_vr_pace_adaptive_update(&st, &endless).action == PC_VR_PACE_ACTION_HOLD);
    CHECK(st.target_offset_ns == capped_offset);

    // 90 Hz / 45 FPS (display_frames = 2): offset stays clamped inside [-period/2, +period/4].
    PcVrPaceAdaptive st90;
    pc_vr_pace_adaptive_init(&st90, -2500000, 7500000);
    PcVrPaceWindow collide90 = make_window(period_90hz, 2, 1000000);
    collide90.pending = 4;
    collide90.skipped = 4;
    for (unsigned i = 0; i < 10; ++i) pc_vr_pace_adaptive_update(&st90, &collide90);
    CHECK(st90.target_offset_ns == -(int64_t)(period_90hz / 2));
    const PcVrPaceWindow light90 = make_window(period_90hz, 2, 10000000);
    for (unsigned i = 0; i < 60; ++i) pc_vr_pace_adaptive_update(&st90, &light90);
    CHECK(st90.target_offset_ns == (int64_t)(period_90hz / 4));
}

static void adaptive_pose_wait_budget(void) {
    PcVrPaceAdaptive st;
    pc_vr_pace_adaptive_init(&st, -2500000, 7500000);

    // Clean low-busy windows tighten pose_wait budget by -0.50 ms after PC_VR_PACE_ADAPT_POSE_TIGHTEN_STREAK windows.
    PcVrPaceWindow clean = make_window(period_72hz, 1, 4000000);
    clean.pose_waits = 24;
    clean.p50_cpu_busy_ns = 500000;
    for (unsigned i = 0; i + 1 < PC_VR_PACE_ADAPT_POSE_TIGHTEN_STREAK; ++i)
        CHECK(pc_vr_pace_adaptive_update(&st, &clean).action == PC_VR_PACE_ACTION_HOLD);
    const PcVrPaceDecision tight = pc_vr_pace_adaptive_update(&st, &clean);
    CHECK(tight.action == PC_VR_PACE_ACTION_POSE_ONLY && tight.new_pose_wait_ns == 7000000);

    // Single transient hitch window does not falsely ratchet pose_wait up; 2 consecutive sustained high-median-busy
    // windows while pose_wait waited on >= half the window back off +1.0 ms promptly.
    PcVrPaceWindow cam_late = clean;
    cam_late.p50_cpu_busy_ns = 3500000;
    CHECK(pc_vr_pace_adaptive_update(&st, &cam_late).action == PC_VR_PACE_ACTION_HOLD);
    const PcVrPaceDecision backoff = pc_vr_pace_adaptive_update(&st, &cam_late);
    CHECK(backoff.action == PC_VR_PACE_ACTION_POSE_ONLY && backoff.new_pose_wait_ns == 8000000);
    CHECK(st.pose_bounce_level == 1);

    // Floor and ceiling clamps.
    for (unsigned i = 0; i < 20; ++i) pc_vr_pace_adaptive_update(&st, &cam_late);
    CHECK(st.active_pose_wait_ns == PC_VR_PACE_POSE_WAIT_MAX_NS);

    PcVrPaceAdaptive st_min;
    pc_vr_pace_adaptive_init(&st_min, -2500000, 7500000);
    for (unsigned i = 0; i < 100; ++i) pc_vr_pace_adaptive_update(&st_min, &clean);
    CHECK(st_min.active_pose_wait_ns == PC_VR_PACE_POSE_WAIT_MIN_NS);

    // Explicitly disabled pose_wait (0) stays 0 even when adaptive is active.
    PcVrPaceAdaptive st_off;
    pc_vr_pace_adaptive_init(&st_off, -2500000, 0);
    for (unsigned i = 0; i < 20; ++i) pc_vr_pace_adaptive_update(&st_off, &cam_late);
    CHECK(st_off.active_pose_wait_ns == 0);
}

static void adaptive_delivery_guards(void) {
    PcVrPaceAdaptive st;
    for (unsigned i = 0; i < 4; ++i) {
        pc_vr_pace_adaptive_init(&st, -2500000, 7500000);
        PcVrPaceWindow w = make_window(period_72hz, 1, 11000000);
        if (i == 0) w.deliveries = 18;
        if (i == 1) w.repeats = 1;
        if (i == 2) w.mailbox_rejections = 1;
        if (i == 3) { w.spare_unavailable = true; w.p10_offer_spare_ns = 0; }
        for (unsigned j = 0; j < 6; ++j)
            CHECK(pc_vr_pace_adaptive_update(&st, &w).action == PC_VR_PACE_ACTION_HOLD);
        CHECK(st.clean_windows == 0 && st.pose_clean_windows == 0);
    }
    pc_vr_pace_adaptive_init(&st, -2500000, 0);
    PcVrPaceWindow w = make_window(period_72hz, 2, 11000000);
    w.repeats = w.frames;
    CHECK(pc_vr_pace_adaptive_update(&st, &w).action == PC_VR_PACE_ACTION_HOLD);
    CHECK(pc_vr_pace_adaptive_update(&st, &w).action == PC_VR_PACE_ACTION_ADVANCE);
}

int main(void) {
    adaptive_delivery_guards();
    the_pose_wait();
    display_frames_for_a_limit();
    a_fast_game_keeps_the_grid();
    a_jittering_display_clock();
    a_slow_game_never_waits();
    a_hitch_and_the_frames_after_it();
    a_slightly_late_frame();
    a_display_clock_ahead_of_now();
    adaptive_helpers_and_slew_continuity();
    adaptive_retreat_advance_and_bounce();
    adaptive_multibeat_slack_and_guards();
    adaptive_pose_wait_budget();
    printf("PC VR pace fixture passed (%u checks)\n", checks);
    return 0;
}
