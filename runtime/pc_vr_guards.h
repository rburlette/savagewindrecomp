// PC VR: how often each guard on the eye path refuses, counted by reason (step 0 of the validation review, 2026-11-13;
// runtime/pc_vr_guards.c).
//
// What it is for: a guard is replaced only with evidence of what it catches (AGENTS.md). Before these counters the
// camera trace logged only its first few refusals and the XR owner counted refused offers only with a trace
// switched on, so a run could not say which guard turned a frame away. Every refusal is now
// counted, always, and the totals are logged now and then and at exit as one "[pc-vr-guards]" line
// (scripts/check-pc-vr.ps1 prints the last one). Counting changes no decision.
//
// Thread safety: the counters are relaxed atomics; any thread may count, and the log reads them without a lock (a
// line can be one count behind another).
#ifndef SAVAGEWIND_PC_VR_GUARDS_H
#define SAVAGEWIND_PC_VR_GUARDS_H
#include <stdatomic.h>
#include <stdint.h>

typedef enum {
    // The XR owner's admission of an offered pair (runtime/xr/xr_images_internal.h, EyeOfferReject in its order).
    PC_VR_GUARD_OFFER_CONTRACT,
    PC_VR_GUARD_OFFER_PANEL,
    PC_VR_GUARD_OFFER_HUD,
    PC_VR_GUARD_OFFER_STOPPED,
    PC_VR_GUARD_OFFER_LOCAL,
    PC_VR_GUARD_OFFER_MAILBOX,
    PC_VR_GUARD_COUNT
} PcVrGuard;

extern _Atomic uint64_t pc_vr_guard_counts[PC_VR_GUARD_COUNT];

static inline void pc_vr_guard_count(PcVrGuard guard) {
    atomic_fetch_add_explicit(&pc_vr_guard_counts[guard], 1, memory_order_relaxed);
}

// Logs one "[pc-vr-guards] at=<when> total=<n> <name>=<count> ..." line with every reason counted so far (those at 0
// left out).
void pc_vr_guards_log(const char *when);
// A reason's name, as the log line spells it.
const char *pc_vr_guard_name(PcVrGuard guard);

#endif
