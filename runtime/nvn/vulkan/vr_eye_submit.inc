// Early left-eye GPU submission at the pass boundary immediately after validated left placement
// (closes the ~2.1 ms mid-frame left->right GPU gap; disable with SAVAGEWIND_PC_VR_EYE_SUBMIT=0).
static struct {
    uint64_t pending;
    uint32_t commands;
} vr_left_placement;

static void vr_note_left_placement(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *option = getenv("SAVAGEWIND_PC_VR_EYE_SUBMIT");
        enabled = !option || strcmp(option, "0") != 0;
    }
    if (!enabled) return;
    vr_left_placement.pending = vk_pending_seq();
    // vr_after_draw runs immediately before this draw increments the count.
    vr_left_placement.commands = barr.chunk_draws + 1;
}

static inline int vr_eye_submit_limit(int limit) {
    if (!vr_left_placement.pending) return limit;
    const uint64_t pending = vr_left_placement.pending;
    vr_left_placement.pending = 0;
    // Expire the hint on an intervening submit, draw, dispatch or memory hold.
    if (limit <= 0 || barr.chunk_hold || pending != vk_pending_seq() ||
        barr.chunk_draws != vr_left_placement.commands || barr.chunk_draws >= (uint32_t)limit)
        return limit;
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[pc-vr] early submission after left placement: %u commands, normal limit %d, present %llu\n",
            barr.chunk_draws, limit, (unsigned long long)renderer_present_count());
    }
    return 1;
}
