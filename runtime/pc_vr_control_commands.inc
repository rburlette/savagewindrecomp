// Part of dispatch.c (D133): PC VR's control endpoint commands and the data-watch audit.
// Included where it stands by dispatch.c, so it compiles in dispatch.c's translation unit as before.

// [pc-vr-audit] A CPU data breakpoint's access (runtime/platform/windows.c plat_data_watch): the first one from each
// slot, host pc and guest call site (lr) is logged with its guest call chain; hits per slot and per site each second.
// (probe) The site table: 4096 sites, started afresh by each `watch` command (data_watch_sites_reset), so one run can
// list the readers of several sets of words; each window line also carries a per-site total at the end of a set.
// Because rt_data_watch_hit() runs inside the Windows vectored exception handler (where the interrupted thread may
// hold CRT heap, stdio, or DbgHelp locks), the VEH records only raw fields into a bounded ring buffer and a worker
// thread resolves symbols and writes stderr outside the exception handler.
#define DATA_WATCH_SITES 4096
#define DATA_WATCH_EVENT_QUEUE 256
#define DATA_WATCH_CHAIN_MAX 10
static atomic_flag data_watch_lock = ATOMIC_FLAG_INIT;
static struct { uint64_t pc, lr, hits, total; unsigned slot; } data_watch_sites[DATA_WATCH_SITES];
static int data_watch_site_count, data_watch_set;

enum { DATA_WATCH_EVENT_SITE = 1, DATA_WATCH_EVENT_WINDOW = 2 };
typedef struct {
    int kind;
    int set, site_index, site_count;
    unsigned slot;
    uint32_t thread_handle;
    uint64_t pc, lr, present;
    uint64_t guest_regs[3], host_regs[4], window_hits[4];
    bool has_cpu;
    unsigned chain_count;
    uint64_t chain[DATA_WATCH_CHAIN_MAX];
} DataWatchEvent;

static DataWatchEvent data_watch_events[DATA_WATCH_EVENT_QUEUE];
static unsigned data_watch_event_head, data_watch_event_tail;

#ifdef _WIN32
static atomic_bool data_watch_logger_started, data_watch_logger_stop;

static void data_watch_emit_event(const DataWatchEvent *event) {
    if (event->kind == DATA_WATCH_EVENT_SITE) {
        uint64_t offset = 0;
        const char *name = rt_host_fn_name(event->pc, &offset);
        if (!name) name = plat_symbol(event->pc, &offset);
        if (!name) name = "savagewind rt_fault_watch", offset = event->pc - (uint64_t)(uintptr_t)&rt_fault_watch;
        fprintf(stderr, "[pc-vr-audit] watch set=%d site=%d slot=%u by %s+%llx present=%llu (thread %x) guest x0-x2 %llx %llx "
                "%llx host rax rcx rdx r8 %llx %llx %llx %llx\n", event->set, event->site_index, event->slot, name,
                (unsigned long long)offset, (unsigned long long)event->present, event->thread_handle,
                (unsigned long long)event->guest_regs[0], (unsigned long long)event->guest_regs[1],
                (unsigned long long)event->guest_regs[2], (unsigned long long)event->host_regs[0],
                (unsigned long long)event->host_regs[1], (unsigned long long)event->host_regs[2],
                (unsigned long long)event->host_regs[3]);
        if (event->has_cpu) {
            fprintf(stderr, "[watch]   guest lr %llx chain", (unsigned long long)event->lr);
            for (unsigned depth = 0; depth < event->chain_count; ++depth)
                fprintf(stderr, " %llx", (unsigned long long)event->chain[depth]);
            fprintf(stderr, "\n");
        }
    } else if (event->kind == DATA_WATCH_EVENT_WINDOW) {
        fprintf(stderr, "[pc-vr-audit] watch window set=%d present=%llu hits=%llu,%llu,%llu,%llu sites=%d\n",
                event->set, (unsigned long long)event->present, (unsigned long long)event->window_hits[0],
                (unsigned long long)event->window_hits[1], (unsigned long long)event->window_hits[2],
                (unsigned long long)event->window_hits[3], event->site_count);
    }
}

static void data_watch_flush_events(void) {
    DataWatchEvent batch[32];
    for (;;) {
        unsigned popped = 0;
        while (atomic_flag_test_and_set_explicit(&data_watch_lock, memory_order_acquire)) {}
        while (popped < 32 && data_watch_event_tail != data_watch_event_head) {
            batch[popped++] = data_watch_events[data_watch_event_tail % DATA_WATCH_EVENT_QUEUE];
            ++data_watch_event_tail;
        }
        atomic_flag_clear_explicit(&data_watch_lock, memory_order_release);
        if (!popped) break;
        for (unsigned index = 0; index < popped; ++index) data_watch_emit_event(&batch[index]);
    }
}

static void data_watch_logger_atexit(void) { atomic_store(&data_watch_logger_stop, true); }

static void *data_watch_logger_thread(void *unused) {
    (void)unused;
    while (!atomic_load(&data_watch_logger_stop)) {
        data_watch_flush_events();
        plat_wait_until_ns(plat_now_ns() + 50000000ull);
    }
    data_watch_flush_events();
    return NULL;
}

static void data_watch_logger_start(void) {
    if (atomic_exchange(&data_watch_logger_started, true)) return;
    // Pre-build the sorted host-function table outside any exception handler so rt_host_fn_name never allocates later.
    (void)rt_host_fn_name(0, NULL);
    atexit(data_watch_logger_atexit);
    pthread_t logger;
    if (pthread_create(&logger, NULL, data_watch_logger_thread, NULL) == 0) pthread_detach(logger);
}

static void data_watch_sites_reset(void) {
    data_watch_flush_events();
    uint64_t totals_snapshot[DATA_WATCH_SITES];
    int count_snapshot = 0, set_snapshot = 0;
    while (atomic_flag_test_and_set_explicit(&data_watch_lock, memory_order_acquire)) {}
    count_snapshot = data_watch_site_count;
    set_snapshot = data_watch_set;
    for (int k = 0; k < count_snapshot; k++) totals_snapshot[k] = data_watch_sites[k].total;
    memset(data_watch_sites, 0, sizeof data_watch_sites);
    data_watch_site_count = 0;
    data_watch_set++;
    atomic_flag_clear_explicit(&data_watch_lock, memory_order_release);
    fprintf(stderr, "[pc-vr-audit] watch set=%d totals", set_snapshot);
    for (int k = 0; k < count_snapshot; k++)
        fprintf(stderr, " %d:%llu", k, (unsigned long long)totals_snapshot[k]);
    fprintf(stderr, "\n");
}
#endif

static void data_watch_enqueue_locked(const DataWatchEvent *event) {
    if (data_watch_event_head - data_watch_event_tail < DATA_WATCH_EVENT_QUEUE) {
        data_watch_events[data_watch_event_head % DATA_WATCH_EVENT_QUEUE] = *event;
        ++data_watch_event_head;
    }
}

void rt_data_watch_hit(unsigned slot, uint64_t pc, const uint64_t regs[4]) {
#define lock data_watch_lock
#define sites data_watch_sites
#define nsites data_watch_site_count
    static uint64_t window_ns, window_hits[4];
    extern uint64_t renderer_present_count(void);
    const Cpu *cpu = kernel_current_cpu();
    const uint64_t lr = cpu ? cpu->x[30] : 0, now = plat_now_ns();
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {}
    window_hits[slot & 3]++;
    int i = 0;
    while (i < nsites && !(sites[i].pc == pc && sites[i].lr == lr && sites[i].slot == slot)) i++;
    if (i == nsites && nsites < DATA_WATCH_SITES) {
        sites[nsites].pc = pc;
        sites[nsites].lr = lr;
        sites[nsites++].slot = slot;
        DataWatchEvent event = {
            .kind = DATA_WATCH_EVENT_SITE,
            .set = data_watch_set,
            .site_index = i,
            .slot = slot,
            .thread_handle = kernel_current_thread_handle(),
            .pc = pc,
            .lr = lr,
            .present = renderer_present_count(),
            .guest_regs = {cpu ? cpu->x[0] : 0, cpu ? cpu->x[1] : 0, cpu ? cpu->x[2] : 0},
            .host_regs = {regs[0], regs[1], regs[2], regs[3]},
            .has_cpu = cpu != NULL,
        };
        if (cpu) {
            uint64_t fp = cpu->x[29];
            const uint64_t sp = cpu->sp;
            for (unsigned depth = 0; depth < DATA_WATCH_CHAIN_MAX && fp && !(fp & 7) &&
                                     fp >= STACK_BASE && fp <= STACK_BASE + STACK_SIZE - 16 &&
                                     fp >= sp && fp - sp < 0x100000; ++depth) {
                uint64_t frame_record[2];
                memcpy(frame_record, (const void *)(uintptr_t)fp, sizeof frame_record);
                if (!frame_record[1]) break;
                event.chain[event.chain_count++] = frame_record[1];
                if (frame_record[0] <= fp) break;
                fp = frame_record[0];
            }
        }
        data_watch_enqueue_locked(&event);
    }
    if (i < nsites) sites[i].hits++, sites[i].total++;
    if (!window_ns) window_ns = now;
    if (now - window_ns >= 1000000000ull) {
        DataWatchEvent event = {
            .kind = DATA_WATCH_EVENT_WINDOW,
            .set = data_watch_set,
            .site_count = nsites,
            .present = renderer_present_count(),
            .window_hits = {window_hits[0], window_hits[1], window_hits[2], window_hits[3]},
        };
        data_watch_enqueue_locked(&event);
        for (int k = 0; k < nsites; k++) sites[k].hits = 0;
        memset(window_hits, 0, sizeof window_hits);
        window_ns = now;
    }
    atomic_flag_clear_explicit(&lock, memory_order_release);
#undef lock
#undef sites
#undef nsites
}

// [pc-vr-audit] The control endpoint's `watch <address> [<address> ...]` (developer mode, Windows): CPU data breakpoints
// on up to four 8-byte guest words; every read or write of one is reported by rt_data_watch_hit above. `watch` with new
// addresses replaces the earlier ones. Threads started after the command are not covered.
#include "control.h"
static void cmd_watch(int argc, char **argv, ControlReply *reply) {
#ifdef _WIN32
    extern bool plat_data_watch(const uint64_t addr[4]);
    uint64_t addresses[4] = {0};
    if (argc < 2 || argc > 5) {
        control_fail(reply, "Usage: watch <address> [<address> ...] (at most four)");
        return;
    }
    for (int i = 1; i < argc; i++) {
        char *end = NULL;
        addresses[i - 1] = strtoull(argv[i], &end, 0);
        if (!end || *end || addresses[i - 1] < GUEST_LO || addresses[i - 1] >= GUEST_HI) {
            control_fail(reply, "watch: %s is not a guest address", argv[i]);
            return;
        }
    }
    data_watch_logger_start();
    data_watch_sites_reset();
    control_field_bool(reply, "armed", plat_data_watch(addresses));
#else
    (void)argc, (void)argv;
    control_fail(reply, "watch: Windows only");
#endif
}

// (probe) `head <yaw degrees> <pitch degrees>` holds the head turned by that much from the tracked pose, `head off`
// lets it go: on the simulator, the head-turned view without a headset (runtime/xr/xr_runtime.c xr_probe_head_hold).
// Only a build with the XR runtime has a head to turn.
static void cmd_head(int argc, char **argv, ControlReply *reply) {
#ifndef SAVAGEWIND_WITH_OPENXR
    (void)argc, (void)argv;
    control_fail(reply, "head: a PC VR build only");
#else
    extern void xr_probe_head_hold(bool on, double yaw_degrees, double pitch_degrees, const double shift_metres[3]);
    double shift_metres[3] = {0, 0, 0};
    if (argc == 2 && !strcmp(argv[1], "off")) {
        xr_probe_head_hold(false, 0, 0, shift_metres);
        control_field_bool(reply, "held", false);
        return;
    }
    if (argc != 3 && argc != 6) {
        control_fail(reply, "Usage: head <yaw degrees> <pitch degrees> [<right m> <up m> <back m>] | head off");
        return;
    }
    char *yaw_end = NULL, *pitch_end = NULL;
    const double yaw = strtod(argv[1], &yaw_end), pitch = strtod(argv[2], &pitch_end);
    if (!yaw_end || yaw_end == argv[1] || *yaw_end || !isfinite(yaw) ||
        !pitch_end || pitch_end == argv[2] || *pitch_end || !isfinite(pitch)) {
        control_fail(reply, "head: yaw and pitch must be finite numbers");
        return;
    }
    for (int axis = 0; axis < 3 && argc == 6; axis++) {
        char *axis_end = NULL;
        shift_metres[axis] = strtod(argv[3 + axis], &axis_end);
        if (!axis_end || axis_end == argv[3 + axis] || *axis_end || !isfinite(shift_metres[axis])) {
            control_fail(reply, "head: shift '%s' must be a finite number", argv[3 + axis]);
            return;
        }
    }
    xr_probe_head_hold(true, yaw, pitch, shift_metres);
    control_field_bool(reply, "held", true);
    control_field_num(reply, "yaw", yaw);
    control_field_num(reply, "pitch", pitch);
#endif
}

// (probe) `eyeshot` saves the next frame's two eye images at full size, as the controller's capture button does
// (runtime/pc_vr.h pc_vr_eye_shot_request): build/vr-shot-mark<request>-submit0/1-<present>.png in the profile folder.
static void cmd_eyeshot(int argc, char **argv, ControlReply *reply) {
#ifndef SAVAGEWIND_WITH_OPENXR
    (void)argc, (void)argv;
    control_fail(reply, "eyeshot: a PC VR build only");
#else
    extern void pc_vr_eye_shot_request(void);
    extern unsigned pc_vr_eye_shot_requests(void);
    extern uint64_t renderer_present_count(void);
    (void)argv;
    if (argc != 1) {
        control_fail(reply, "Usage: eyeshot");
        return;
    }
    pc_vr_eye_shot_request();
    control_field_int(reply, "request", (int64_t)pc_vr_eye_shot_requests());
    control_field_int(reply, "frame", (int64_t)renderer_present_count());
#endif
}

void rt_data_watch_control_init(void) {
    static const ControlCmd commands[] = {
        {"watch", "<address> [<address> ...]", "Log the code that reads or writes up to four guest words", cmd_watch},
        {"head", "<yaw degrees> <pitch degrees> [<right m> <up m> <back m>] | off",
         "Hold the head turned, and moved, from the tracked pose (probe)", cmd_head},
        {"eyeshot", "", "Save the next frame's two eye images at full size (probe)", cmd_eyeshot}};
    control_register(commands, 3);
}
