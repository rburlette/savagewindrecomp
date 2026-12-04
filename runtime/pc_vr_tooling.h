// Optional boundary between the standalone PC VR core (Commits 1-4) and development tooling (Commit 5).
// When Commit 5's headers are absent from the tree, every tooling hook compiles to a static inline no-op so the VR
// core compiles, links, and runs standalone without pulling in diagnostics or traces.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#if defined(__has_include) && __has_include("pc_vr_frame_trace.h")
#include "pc_vr_frame_trace.h"
#else
static inline bool pc_vr_frame_trace_on(void) { return false; }
static inline void pc_vr_frame_trace_started(uint64_t started_ns, uint64_t slept_ns, bool on_grid,
                                             unsigned display_frames) {
    (void)started_ns; (void)slept_ns; (void)on_grid; (void)display_frames;
}
static inline void pc_vr_frame_trace_sync(bool ended) { (void)ended; }
static inline void pc_vr_frame_trace_submitted(void) {}
static inline void pc_vr_frame_trace_queued(uint64_t present_id) { (void)present_id; }
static inline void pc_vr_frame_trace_executed(uint64_t began_ns) { (void)began_ns; }
static inline void pc_vr_frame_trace_present_begin(uint64_t present_id) { (void)present_id; }
static inline void pc_vr_frame_trace_offered(uint64_t present_id, uint64_t draws, uint64_t submits,
                                             uint64_t compiles, uint64_t gpu_wait_ns, uint64_t upload_bytes,
                                             uint64_t allocate_ns) {
    (void)present_id; (void)draws; (void)submits; (void)compiles;
    (void)gpu_wait_ns; (void)upload_bytes; (void)allocate_ns;
}
static inline void pc_vr_frame_trace_present_end(uint64_t present_id) { (void)present_id; }
static inline void pc_vr_frame_trace_late(uint64_t present_id, unsigned shown, unsigned unfinished,
                                          bool copy_carried, uint64_t spare_ns) {
    (void)present_id; (void)shown; (void)unfinished; (void)copy_carried; (void)spare_ns;
}
static inline void pc_vr_frame_trace_update(void) {}
#endif

#if defined(__has_include) && __has_include("pc_vr_guards.h")
#include "pc_vr_guards.h"
#else
typedef enum {
    PC_VR_GUARD_OFFER_CONTRACT,
    PC_VR_GUARD_OFFER_PANEL,
    PC_VR_GUARD_OFFER_HUD,
    PC_VR_GUARD_OFFER_STOPPED,
    PC_VR_GUARD_OFFER_LOCAL,
    PC_VR_GUARD_OFFER_MAILBOX,
    PC_VR_GUARD_COUNT
} PcVrGuard;
static inline void pc_vr_guard_count(PcVrGuard guard) { (void)guard; }
static inline void pc_vr_guards_log(const char *when) { (void)when; }
static inline const char *pc_vr_guard_name(PcVrGuard guard) { (void)guard; return ""; }
#endif

#if defined(__has_include) && __has_include("pc_vr_control_commands.inc")
void rt_data_watch_control_init(void);
#else
static inline void rt_data_watch_control_init(void) {}
#endif
