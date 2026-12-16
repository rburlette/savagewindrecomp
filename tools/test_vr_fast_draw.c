// Asset-free unit check for PC VR's compact render-thread draw fast paths (runtime/nvn/vulkan/vr_exec_fast.inc):
// verifies dynamic UBO offset updates, direct VBO updates, ZERO_BINDING caching & fast draws, per-object motion-vector
// ring emission, reactive-mask fast draws, 6-index quad fast draws, terrain feedback-loop barriers, L1 cross-program &
// cross-pipeline memos (key_gen - vr_prog_binds), dirty-bit dynamic state skipping, 1-slot + multi-material fragment
// texture memos, and collision-free uber-shader Stage 1 set caching.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_pc_vr_rt_log.h"
#include "../runtime/benchopt.h"
#include "../runtime/nvn/maxwell/shader.h"
#include "../runtime/nvn/vulkan/exec/internal.h"
#include "../runtime/nvn/vulkan/vr_vs_dyn.h"
#include "../runtime/nvn/vulkan/mvec.h"
#include "../runtime/nvn/vulkan/record.h"
#include "../runtime/pc_vr.h"
#include "../runtime/pc_vr_hud.h"
#include "../runtime/hle/pc_vr_stereo.h"

void rt_fatal_trace(void) { abort(); }

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "VR fast-draw check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// ----------------------------------------------------------------------------- Minimal executor state for vr_exec_fast.inc
#define ZERO_BINDING 16
#define OQ_RUN 64

ExecState st;
ExecDrawCache dc;
ExecPass ps;
ExecFeedback fbk;
ExecBarrier barr;
ExecDraw drw;
VkG g_vk;

uint64_t dyn_epoch = 1, key_gen = 1, setc_gen = 1;
uint64_t vbuf_gen = 1, ubuf_gen[6], sbuf_gen[6];
uint64_t gcopy_gen = 7, uub_serial = 3;
uint32_t gw_gen = 11, vk_view_gen = 1;
bool g_debug_frame = false;
int profd = 0;

static bool g_gpuprof_frame = false;
static int nfbrun = 0;
static uint64_t rt_gen = 1, tex_gen[6], spool_gen, hc_list_gen = 1, vr_list_gen = 1;
static uint64_t vbuf_slot_gen[16];
static uint64_t fb_draws, stat_draws, draws_total, cum_draws, stat_fast_draws, stat_vr_pipe_hits;
static uint64_t stat_vr_vbuf_hits, stat_vr_ftex_hits;
static uint64_t stat_vr_stage0_calls, stat_vr_stage0_hits, stat_vr_stage1_calls, stat_vr_stage1_hits;
static uint64_t stat_feedback_barriers, stat_feedback_loops;
static uint64_t g_cur_fs_hash;
static uint8_t pass_color_unsynced_other;
static uint64_t fb_or_state;
int g_opt[OPT_COUNT] = {
    [OPT_IB_FIRST_INDEX] = 1,
    [OPT_FB_BARRIER] = 3,
    [OPT_SET_BIND_ONE] = 1,
    [OPT_XLATE_LEAN] = MAXWELL_LEAN_ALL,
};
static uint64_t fb_or_key(int ci) {
    if (ci != 0 || g_cur_fs_hash != UINT64_C(0x50fc37edcd79cf02)) return 2;
    const Range u = st.ubuf[1][3];
    if (!u.addr || u.size < 0x20c) return 2;
    uint32_t k;
    memcpy(&k, (const uint8_t *)(uintptr_t)u.addr + 0x208, 4);
    return 1 | (uint64_t)k << 8;
}

static struct {
    bool valid;
    uint8_t dyn_dirty;
    uint16_t ubuf0_dirty, ubuf1_dirty, vbuf_dirty;
    uint32_t mode, itype, isz, layer_draw;
    VkIndexType itype_vk;
    uint64_t eye_tag, active_eye_tag;
} fast_draw = {.dyn_dirty = 0xFF};

typedef struct {
    ShaderInfo *vi, *fi;
    VkPipelineLayout layout;
    bool hdr, vr_field_cloud;
    bool reuse_stage[2], reuse_mvec[2];
    uint32_t reuse_mask[2];
} Prog;

typedef struct {
    VkPipeline pipe;
} Pipe;

typedef struct { uint64_t epoch; } FrameDescPool;
static FrameDescPool cur_fpool = {.epoch = 5};
static FrameDescPool *fpool_cur(void) { return &cur_fpool; }

static uint32_t vr_draw_screen, vr_draw_marker, vr_draw_layer_draw;
static PcVrPaneRole vr_draw_role;
static bool vr_draw_rune_test, vr_draw_to_hud_image, vr_draw_to_hud_mask, vr_draw_field_cloud;
static bool vr_pass_to_hud_image, vr_pass_to_hud_mask, vr_pass_vrs_active;
static bool vr_backdrop_pictures_black, vr_backdrop_erase;
static int vr_pass_to_eye = -1;
static uint32_t rt_format(int i) { return st.rt.color[i] ? st.rt.color[i]->format : 0; }
int rt_kind(uint32_t f) { return f == 0x27 ? 2 : 0; }
static uint64_t vr_draw_eye_tag, vr_active_eye_tag;
static struct { bool active; } vr_world_hud;
static struct { unsigned kind; } hud_scope;
static struct { const TexBackend *final_backend; } vr_eyes;

static bool oq_counting = false;
static int oq_nrun = 0;
static bool oq_on(void) { return false; }
static bool prof_enabled(void) { return false; }
bool vk_hdr_game_enabled(void) { return false; }
static bool rtr_on(void) { return false; }
bool pc_vr_enabled(void) { return true; }
bool renderer_texture_presented(const NvnTexture *t) { (void)t; return false; }
static bool vr_lens_is_polygon(uint32_t ld, uint64_t iaddr, uint64_t count) {
    (void)ld; (void)iaddr; (void)count;
    return false;
}
VkCommandBuffer vk_cmd(void) { return (VkCommandBuffer)(uintptr_t)0xCAFEu; }
uint64_t renderer_present_count(void) { return 42; }
int vdyn_marked_count(void) { return 0; }
bool vdyn_may_copy(uint64_t addr, uint64_t size) { (void)addr; (void)size; return false; }

static uint64_t mock_frame_seq = 1;
static unsigned transient_copy_calls;
uint64_t vr_frame_seq(void) { return mock_frame_seq; }
VkSpan vk_transient_copy(const void *p, uint64_t size, uint64_t align) {
    (void)p; (void)size; (void)align;
    ++transient_copy_calls;
    return (VkSpan){
        .buf = (VkBuffer)(uintptr_t)0x9000u,
        .off = (VkDeviceSize)(transient_copy_calls * 16u),
    };
}

static NvnTexture *mock_stage1_tex[16];
static NvnTexture *shader_texture_object(int sg, const ShaderTexture *ref) {
    (void)sg;
    int slot = ((int)ref->handle_offset - 0x20) / 8;
    return (slot >= 0 && slot < 16) ? mock_stage1_tex[slot] : NULL;
}
static bool feedback_same_image(const NvnTexture *a, const NvnTexture *b) {
    return a && b && (a == b || (a->backend && a->backend == b->backend));
}
static bool feedback_draw_writes_color(uint32_t out_mask, uint32_t channel_mask, int slot) {
    const uint32_t m = ((out_mask >> (slot * 4)) & 0xFu) & ((channel_mask >> (slot * 4)) & 0xFu);
    return m != 0;
}
static bool feedback_is_attachment(const NvnTexture *t, uint8_t det_draw) {
    (void)det_draw;
    if (!t) return false;
    if (feedback_same_image(t, st.rt.depth)) return true;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)
        if (feedback_same_image(t, st.rt.color[i])) return true;
    return false;
}
static int feedback_color_slot(Prog *pr, NvnTexture *t) {
    int last = -1, writable = -1;
    for (int k = 0; k < st.rt.ncolor && k < 8; k++) {
        if (!feedback_same_image(st.rt.color[k], t)) continue;
        last = k;
        if (feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, k)) writable = k;
    }
    return writable >= 0 ? writable : last;
}

// Controlled hooks & recorded events
static VkBuffer mock_ubo_buf = (VkBuffer)(uintptr_t)0x1111u;
static VkBuffer alt_ubo_buf = (VkBuffer)(uintptr_t)0x2222u;
static bool mock_set_hud_cut = false;
static bool mock_bump_gw_on_check = false;
static unsigned cbuf_calls;
static int last_cbuf_k;
static uint32_t last_gw_cbuf0;

VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    (void)si; (void)gx; (void)gy; (void)gz;
    ++cbuf_calls;
    last_cbuf_k = k;
    if (stage == 0 && mock_set_hud_cut) drw.hud_cut = true;
    Range u = st.ubuf[stage][k - 3];
    VkBuffer buf = (u.addr & 1ull) ? alt_ubo_buf : mock_ubo_buf;
    return (VkDescriptorBufferInfo){.buffer = buf, .offset = u.addr & 0xFFFFull, .range = 256};
}

void gw_check(const uint32_t cbufs[6], bool vertices, uint64_t iaddr, uint64_t isize) {
    (void)vertices; (void)iaddr; (void)isize;
    last_gw_cbuf0 = cbufs[0];
    if (mock_bump_gw_on_check) ++gw_gen;
}

bool guest_fetch(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (!addr || !size || addr == 0xBAD0ULL) return false;
    *buf = (VkBuffer)(uintptr_t)(0x8000u + ((addr >> 20) & 0xFFu));
    *off = addr & 0xFFFFFull;
    return true;
}

void race_probe_note(uint64_t addr, uint64_t size, bool index) {
    (void)addr; (void)size; (void)index;
}

static MvecDrawIn mock_mdp;
static bool mock_mvec_avail = true;
static uint32_t mock_mvec_seq = 100;
static unsigned mock_masked_calls;
MvecDrawIn *mvec_draw_begin(uint64_t frame) {
    (void)frame;
    if (!mock_mvec_avail) return NULL;
    memset(&mock_mdp, 0, sizeof mock_mdp);
    return &mock_mdp;
}
uint32_t mvec_draw_commit(void) { return ++mock_mvec_seq; }
void mvec_masked(void) { ++mock_masked_calls; }
VkDescriptorBufferInfo mvec_history_info(void) { return (VkDescriptorBufferInfo){0}; }

static unsigned stage_set_calls[2];
static uint16_t mock_stage_dyn_mask[2];

static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                 const float *rs0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                 const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    (void)p; (void)layout; (void)set; (void)rs0; (void)tint;
    (void)gx; (void)gy; (void)gz; (void)pre_ii;
    stage_set_calls[stage]++;
    vr_vs_dyn_clear(stage);
    for (uint32_t m = mock_stage_dyn_mask[stage]; m; m &= m - 1) {
        const unsigned slot = (unsigned)__builtin_ctz(m);
        VkDescriptorBufferInfo b = cbuf_info(stage, si, (int)slot + 3, 0, 0, 0);
        vr_vs_dyn_note(stage, slot + 3, b.buffer, b.range);
        if (dyn && ndyn) dyn[(*ndyn)++] = (uint32_t)b.offset;
    }
    return (VkDescriptorSet)(uintptr_t)(0xD000u + (unsigned)stage * 0x100u + stage_set_calls[stage]);
}
static VkDescriptorSet stage_set_reuse(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                       const float *rs0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                       const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    return stage_set(p, layout, set, stage, si, rs0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
}
static void vr_maybe_split_pass(void) {}

// Recorded packet counters
static unsigned rec_bind_sets_n, rec_push_mvec_n, rec_bind_ib_n, rec_bind_vb_n, rec_draw_n, rec_barrier_n;
static VkDependencyFlags rec_last_barrier_flags;
static uint32_t rec_last_dyn[32], rec_last_ndyn, rec_last_bind_first, rec_last_bind_n, rec_last_mvec_seq;
static VkDescriptorSet rec_last_bind_set0;
static uint32_t rec_last_vb_first, rec_last_vb_count;
static VkBuffer rec_last_vb_buf;
static VkDeviceSize rec_last_vb_off;
static uint32_t rec_last_draw_count, rec_last_draw_first;
static int32_t rec_last_draw_base;

void rec_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    (void)cb;
    ++rec_barrier_n;
    rec_last_barrier_flags = di ? di->dependencyFlags : 0;
}
void rec_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                               uint32_t n, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn) {
    (void)cb; (void)bp; (void)layout;
    ++rec_bind_sets_n;
    rec_last_bind_first = first;
    rec_last_bind_n = n;
    rec_last_bind_set0 = (sets && n) ? sets[0] : VK_NULL_HANDLE;
    rec_last_ndyn = ndyn;
    if (ndyn) memcpy(rec_last_dyn, dyn, ndyn * sizeof dyn[0]);
}
void rec_CmdPushConstantsMvec(VkCommandBuffer cb, VkPipelineLayout layout, uint32_t seq) {
    (void)cb; (void)layout;
    ++rec_push_mvec_n;
    rec_last_mvec_seq = seq;
}
void rec_CmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkIndexType type) {
    (void)cb; (void)buf; (void)off; (void)type;
    ++rec_bind_ib_n;
}
void rec_CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *bufs,
                              const VkDeviceSize *offs) {
    (void)cb;
    ++rec_bind_vb_n;
    rec_last_vb_first = first;
    rec_last_vb_count = n;
    rec_last_vb_buf = bufs[0];
    rec_last_vb_off = offs[0];
}
void rec_CmdDrawIndexed(VkCommandBuffer cb, uint32_t count, uint32_t inst, uint32_t first, int32_t base,
                        uint32_t first_inst) {
    (void)cb; (void)inst; (void)first_inst;
    ++rec_draw_n;
    rec_last_draw_count = count;
    rec_last_draw_first = first;
    rec_last_draw_base = base;
}

#include "../runtime/nvn/vulkan/vr_exec_fast.inc"

static void clear_packet_counts(void) {
    rec_bind_sets_n = rec_push_mvec_n = rec_bind_ib_n = rec_bind_vb_n = rec_draw_n = rec_barrier_n = 0;
    rec_last_barrier_flags = 0;
    cbuf_calls = 0;
    last_cbuf_k = -1;
    last_gw_cbuf0 = 0;
    mock_masked_calls = 0;
}

static void run_no_obj_fast_checks(void) {
#ifdef _WIN32
    _putenv("SAVAGEWIND_PC_VR_NO_OBJ_FAST=1");
#else
    setenv("SAVAGEWIND_PC_VR_NO_OBJ_FAST", "1", 1);
#endif
    vr_exec_fast_reset();
    NvnDescPool spool = {.count = 16}, tpool = {.count = 64};
    ShaderInfo base_vi = {.cbuf_mask = (1u << 3), .cbuf_size = {[3] = 256}};
    ShaderInfo fi = {.ntex = 0, .out_mask = 0xFu};
    Prog pr = {.vi = &base_vi, .fi = &fi, .layout = (VkPipelineLayout)(uintptr_t)0x5555u, .reuse_mask = {1u << 3, 0}};
    memset(&st, 0, sizeof st);
    st.spool = &spool;
    st.tpool = &tpool;
    st.nstream = 2;
    st.stream[0][0] = 32;
    st.vbuf[0] = (Range){0x100000ULL, 4096};
    ps.open = true;
    ps.mvec = -1;
    dc.epoch = dyn_epoch;
    dc.layout = pr.layout;
    dc.sets[0] = (VkDescriptorSet)(uintptr_t)0xA0u;
    dc.sets[1] = (VkDescriptorSet)(uintptr_t)0xA1u;
    CmdRec arm_rec = {.x = {4, 1, 360, 0x300000ULL, 0, 0, 1}};
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, false, false, false, false,
                     0, 0, 0, 0, 0, NULL, 0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(fast_draw.valid);

    // Changing an unused stream (stream 2) stays on fast path cleanly.
    clear_packet_counts();
    fast_draw.vbuf_dirty = 1u << 2;
    CmdRec draw_ok = {.x = {4, 1, 360, 0x300400ULL, 0, 0, 1}};
    CHECK(vr_fast_draw_try(&draw_ok, true));
    CHECK(fast_draw.valid && rec_bind_vb_n == 0 && rec_draw_n == 1);

    // Changing a used stream (stream 0) in NO_OBJ_FAST=1 mode MUST disarm instead of drawing stale geometry!
    clear_packet_counts();
    st.vbuf[0] = (Range){0x502000ULL, 8192};
    vbuf_slot_gen[0]++;
    fast_draw.vbuf_dirty = 1u << 0;
    CHECK(!vr_fast_draw_try(&draw_ok, true));
    CHECK(!fast_draw.valid && rec_bind_vb_n == 0 && rec_draw_n == 0);
    printf("test_vr_fast_draw (--no-obj-fast): %u checks OK\n", checks);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--no-obj-fast")) {
        run_no_obj_fast_checks();
        return 0;
    }
    vr_exec_fast_reset();
    TexBackend scene_tb = {.rs_group = 1, .scalable = true, .feedback_ok = true, .feedback_seen = true};
    NvnTexture scene_rt = {.width = 1600, .height = 900, .backend = &scene_tb};
    NvnDescPool spool = {.count = 16};
    NvnDescPool tpool = {.count = 64};

    ShaderInfo base_vi = {
        .cbuf_mask = (1u << 3) | (1u << 4) | (1u << 5),  // slots 0, 1, 2
        .cbuf_size = {[3] = 256, [4] = 256, [5] = 256},
    };
    ShaderInfo mvec_prog_vi = base_vi;
    ShaderInfo fi = {.ntex = 2, .out_mask = 0xFu, .tex = {{.handle_offset = 0x20}, {.handle_offset = 0x28}}};
    Prog pr = {
        .vi = &mvec_prog_vi,
        .fi = &fi,
        .layout = (VkPipelineLayout)(uintptr_t)0x5555u,
        .reuse_mask = {((1u << 0) | (1u << 1) | (1u << 2)) << 3, 0},
    };

    memset(&st, 0, sizeof st);
    st.rt.ncolor = 2;
    st.rt.color[0] = &scene_rt;
    st.channel_mask = 0xFFu;
    st.spool = &spool;
    st.tpool = &tpool;
    st.nstream = 2;
    st.stream[0][0] = 32;
    st.stream[0][1] = 0;
    st.vbuf[0] = (Range){0x100000ULL, 4096};
    st.ubuf[0][0] = (Range){0x200100ULL, 256};  // dynamic slot 0 (camera)
    st.ubuf[0][1] = (Range){0x200400ULL, 256};  // dynamic slot 1 (per-object transform)
    st.ubuf[0][2] = (Range){0x200800ULL, 256};  // non-dynamic slot 2

    ps.open = true;
    ps.mvec = 1;
    ps.serial = 10;
    dc.epoch = dyn_epoch;
    dc.layout = pr.layout;
    dc.sets[0] = (VkDescriptorSet)(uintptr_t)0xA0u;
    dc.sets[1] = (VkDescriptorSet)(uintptr_t)0xA1u;
    dc.ndyn = 2;
    dc.ndyn0 = 2;
    dc.dyn[0] = 0x0100u;
    dc.dyn[1] = 0x0400u;

    // Slots 0 and 1 are dynamic; slot 2 is static in the descriptor set.
    vr_vs_dyn_clear(0);
    vr_vs_dyn_note(0, 3, mock_ubo_buf, 256);
    vr_vs_dyn_note(0, 4, mock_ubo_buf, 256);

    CmdRec arm_rec = {.x = {4, 1, 360, 0x300000ULL, 0, 0, 1}};
    const uint64_t init_skey = mvec_mix(0, st.vbuf[0].addr);
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, true, true, false, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(fast_draw.valid);

    // 1. Per-object dynamic UBO update (slot 1 changes offset in same backing buffer) + mvec push.
    clear_packet_counts();
    st.ubuf[0][1] = (Range){0x201800ULL, 256};
    fast_draw.ubuf0_dirty = 1u << 1;
    CmdRec draw1 = {.x = {4, 1, 480, 0x300400ULL, 12, 0, 1}};
    CHECK(vr_fast_draw_try(&draw1, true));
    CHECK(fast_draw.valid);
    CHECK(fast_draw.ubuf0_dirty == 0);
    CHECK(cbuf_calls == 1 && last_cbuf_k == 4);
    CHECK(last_gw_cbuf0 == (1u << 4));
    CHECK(rec_bind_sets_n == 1 && rec_last_bind_first == 0 && rec_last_bind_n == 1 && rec_last_bind_set0 == dc.sets[0]);
    CHECK(rec_last_ndyn == 2);
    CHECK(rec_last_dyn[0] == 0x0100u && rec_last_dyn[1] == 0x1800u);
    CHECK(dc.dyn[0] == 0x0100u && dc.dyn[1] == 0x1800u);
    CHECK(rec_push_mvec_n == 1 && rec_last_mvec_seq == 101);
    CHECK(mock_mdp.h.count == 480 && mock_mdp.h.base_vertex == 12 && mock_mdp.h.skey == init_skey);
    CHECK(mock_mdp.h.ncb == 3 && mock_mdp.cb[1].addr == 0x201800ULL && mock_mdp.cb[1].slot == 4);
    CHECK(rec_draw_n == 1 && rec_last_draw_count == 480 && rec_last_draw_base == 12 && rec_last_draw_first == 0x200u);
    CHECK(fb_draws == 1 && stat_draws == 1 && cum_draws == 1 && stat_fast_draws == 1);

    // 1b. OPT_SET_BIND_ONE with both stage 0 and stage 1 dynamic UBOs: single-stage and dual-stage rebinds.
    st.ubuf[1][0] = (Range){0x400200ULL, 256};
    pr.reuse_mask[1] = (1u << 0) << 3;
    dc.ndyn = 3;
    dc.ndyn0 = 2;
    dc.dyn[2] = 0x0200u;
    vr_vs_dyn_clear(1);
    vr_vs_dyn_note(1, 3, mock_ubo_buf, 256);
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, true, true, false, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    // Stage 1 only changes -> rebinds only set 1 with its single dynamic offset.
    clear_packet_counts();
    st.ubuf[1][0] = (Range){0x400900ULL, 256};
    fast_draw.ubuf1_dirty = 1u << 0;
    CHECK(vr_fast_draw_try(&draw1, true));
    CHECK(rec_bind_sets_n == 1 && rec_last_bind_first == 1 && rec_last_bind_n == 1 && rec_last_bind_set0 == dc.sets[1]);
    CHECK(rec_last_ndyn == 1 && rec_last_dyn[0] == 0x0900u);
    CHECK(dc.dyn[0] == 0x0100u && dc.dyn[1] == 0x1800u && dc.dyn[2] == 0x0900u);
    // Both stage 0 and stage 1 change -> rebinds sets 0..1 together.
    clear_packet_counts();
    st.ubuf[0][1] = (Range){0x201C00ULL, 256};
    st.ubuf[1][0] = (Range){0x400A00ULL, 256};
    fast_draw.ubuf0_dirty = 1u << 1;
    fast_draw.ubuf1_dirty = 1u << 0;
    CHECK(vr_fast_draw_try(&draw1, true));
    CHECK(rec_bind_sets_n == 1 && rec_last_bind_first == 0 && rec_last_bind_n == 2 && rec_last_bind_set0 == dc.sets[0]);
    CHECK(rec_last_ndyn == 3 && rec_last_dyn[1] == 0x1C00u && rec_last_dyn[2] == 0x0A00u);
    // With OPT_SET_BIND_ONE off, single-stage change binds both sets.
    g_opt[OPT_SET_BIND_ONE] = 0;
    clear_packet_counts();
    st.ubuf[1][0] = (Range){0x400B00ULL, 256};
    fast_draw.ubuf1_dirty = 1u << 0;
    CHECK(vr_fast_draw_try(&draw1, true));
    CHECK(rec_bind_sets_n == 1 && rec_last_bind_first == 0 && rec_last_bind_n == 2 && rec_last_ndyn == 3);
    g_opt[OPT_SET_BIND_ONE] = 1;
    // Restore original stage-0-only state for subsequent checks.
    pr.reuse_mask[1] = 0;
    dc.ndyn = 2;
    dc.ndyn0 = 2;
    vr_vs_dyn_clear(1);
    st.ubuf[0][1] = (Range){0x201800ULL, 256};
    dc.dyn[1] = 0x1800u;
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, true, true, false, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    fb_draws = stat_draws = draws_total = cum_draws = stat_fast_draws = 1;

    // 2. Direct vertex buffer stream update (stream 0 changes address) + mvec skey refresh.
    clear_packet_counts();
    st.vbuf[0] = (Range){0x502000ULL, 8192};
    vbuf_slot_gen[0]++;
    fast_draw.vbuf_dirty = 1u << 0;
    CmdRec draw2 = {.x = {4, 1, 240, 0x300800ULL, 0, 0, 1}};
    CHECK(vr_fast_draw_try(&draw2, true));
    CHECK(fast_draw.valid && fast_draw.vbuf_dirty == 0);
    CHECK(cbuf_calls == 0 && rec_bind_sets_n == 0);
    CHECK(rec_bind_vb_n == 1 && rec_last_vb_first == 0 && rec_last_vb_count == 1 && rec_last_vb_buf != VK_NULL_HANDLE);
    CHECK(rec_last_vb_off == 0x2000ULL);
    CHECK(mock_mdp.h.skey == mvec_mix(0, st.vbuf[0].addr));
    CHECK(rec_push_mvec_n == 1 && rec_draw_n == 1);

    // 3. Static bound vertex UBO dirty (slot 2 is not dynamic): must reject without mutating state or packets.
    clear_packet_counts();
    fast_draw.ubuf0_dirty = 1u << 2;
    CHECK(!vr_fast_draw_try(&draw2, true));
    CHECK(!fast_draw.valid);
    CHECK(cbuf_calls == 0 && rec_bind_sets_n == 0 && rec_push_mvec_n == 0 && rec_draw_n == 0);

    // 4. Backing buffer change on dynamic slot (odd address triggers alt_ubo_buf): clean fallback.
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, true, true, false, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(fast_draw.valid);
    clear_packet_counts();
    st.ubuf[0][1] = (Range){0x202001ULL, 256};
    fast_draw.ubuf0_dirty = 1u << 1;
    CHECK(!vr_fast_draw_try(&draw2, true));
    CHECK(!fast_draw.valid && rec_bind_sets_n == 0 && rec_draw_n == 0);

    // 5. hud_cut side effect during cbuf_info: clean fallback and drw.hud_cut cleared.
    st.ubuf[0][1] = (Range){0x202400ULL, 256};
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, true, true, false, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    clear_packet_counts();
    mock_set_hud_cut = true;
    fast_draw.ubuf0_dirty = 1u << 1;
    CHECK(!vr_fast_draw_try(&draw2, true));
    mock_set_hud_cut = false;
    CHECK(!fast_draw.valid && !drw.hud_cut && rec_bind_sets_n == 0 && rec_draw_n == 0);

    // 6. gw_check bumping gw_gen (GPU write hazard flush): clean fallback.
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, true, true, false, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    clear_packet_counts();
    mock_bump_gw_on_check = true;
    fast_draw.ubuf0_dirty = 1u << 1;
    CHECK(!vr_fast_draw_try(&draw2, true));
    mock_bump_gw_on_check = false;
    CHECK(!fast_draw.valid && rec_bind_sets_n == 0 && rec_draw_n == 0);

    // 7. Submission-cached ZERO_BINDING span + ZERO_BINDING + mvec_masked_draw + 6-index quad fast draws.
    transient_copy_calls = 0;
    VkSpan z0 = vr_zero_vbuf_span();
    VkSpan z1 = vr_zero_vbuf_span();
    CHECK(transient_copy_calls == 1 && z0.buf == z1.buf && z0.off == z1.off);
    ++mock_frame_seq;
    VkSpan z2 = vr_zero_vbuf_span();
    CHECK(transient_copy_calls == 2 && z2.off != z0.off);

    CmdRec quad_rec = {.x = {4, 1, 6, 0x301000ULL, 0, 0, 1}};
    vr_fast_draw_arm(&quad_rec, &pr, &base_vi, (1u << 0) | (1u << ZERO_BINDING),
                     true, true, false, false, false, true, false,
                     0, 0, 0, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 6);
    CHECK(fast_draw.valid);
    clear_packet_counts();
    CHECK(vr_fast_draw_try(&quad_rec, true));
    CHECK(rec_draw_n == 1 && rec_last_draw_count == 6 && mock_masked_calls == 1);
    // In an mvec pass (ps.mvec >= 0), switching from count <= 6 to count > 6 changes fullscreen status and must reject.
    CHECK(!vr_fast_draw_try(&draw2, true));

    // Outside mvec passes (ps.mvec < 0), count == 6 and count == 240 share the same fast path freely.
    ps.mvec = -1;
    vr_fast_draw_arm(&quad_rec, &pr, &base_vi, (1u << 0) | (1u << ZERO_BINDING),
                     true, true, false, false, false, false, false,
                     0, 0, 0, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 6);
    CHECK(fast_draw.valid && vr_fast_draw_try(&draw2, true));

    // 8. Terrain feedback-loop fast draw: emits VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT barrier and re-marks color_unsynced.
    fbk.draw = true;
    ps.feedback = 0x1u;
    ps.color_unsynced = 0x1u;
    mock_stage1_tex[0] = &scene_rt;
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, false, false, false, false,
                     0, 0, 0, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(fast_draw.valid && vr_fast_ext.fbk_loop_mask == 0x1u);
    clear_packet_counts();
    CHECK(vr_fast_draw_try(&draw2, true));
    CHECK(rec_barrier_n == 1 && (rec_last_barrier_flags & VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT) != 0);
    CHECK(ps.color_unsynced == 0x1u && rec_draw_n == 1);
    // Consecutive terrain draw sees color_unsynced == 1 from previous fast draw and emits barrier again!
    CHECK(vr_fast_draw_try(&draw2, true));
    CHECK(rec_barrier_n == 2 && rec_draw_n == 2);
    fbk.draw = false;
    mock_stage1_tex[0] = NULL;

    // 9. Exact 8-bit interned cross-material memos: Material A (layout 1, opaque) -> Material B (layout 2, blended)
    //    -> Material A (layout 1, opaque) hits BOTH vr_prog_memo and vr_pipe_memo even after key_gen increments!
    NvnProgram np_a = {.stage_mask = 3, .stages = {[0] = {.code_addr = 0x11000ULL}, [1] = {.code_addr = 0x22000ULL}}};
    NvnProgram np_b = {.stage_mask = 3, .stages = {[0] = {.code_addr = 0x33000ULL}, [1] = {.code_addr = 0x44000ULL}}};
    Prog pr_b = pr;
    Pipe pipe_a = {.pipe = (VkPipeline)(uintptr_t)0xAA01u};
    Pipe pipe_b = {.pipe = (VkPipeline)(uintptr_t)0xBB02u};
    ps.ncolor = 2;
    ps.color[0] = VK_FORMAT_R16G16B16A16_SFLOAT;
    ps.color[1] = VK_FORMAT_R8G8B8A8_UNORM;
    st.program = &np_a;
    st.nattrib = 2;
    st.attrib[0] = 0x0112u;
    st.attrib[1] = 0x2015u;
    st.color_state[0] = 0;
    fast_draw.dyn_dirty |= VR_KEY_VLAYOUT | VR_KEY_RBLEND;
    vr_prog_memo_store(0, 1, false, &pr);
    vr_pipe_memo_store(&pr, 2, false, false, &pipe_a);

    // Switch to Material B with a DIFFERENT vertex layout AND alpha blend enabled (bumping key_gen 3x!)
    st.program = &np_b;
    st.nattrib = 3;
    st.attrib[2] = 0x4018u;
    st.color_state[0] = 1;
    st.blend[0][1] = 4;
    st.blend[0][2] = 6;
    key_gen += 3;
    fast_draw.dyn_dirty |= VR_KEY_VLAYOUT | VR_KEY_RBLEND;
    CHECK(vr_prog_memo_lookup(0, 1, false) == NULL);
    CHECK(vr_pipe_memo_lookup(&pr, 2, false, false) == NULL);  // even with pr, layout & blend differ so must miss!
    vr_prog_memo_store(0, 1, false, &pr_b);
    vr_pipe_memo_store(&pr_b, 2, false, false, &pipe_b);

    // Switch back to Material A's program, vertex layout, and opaque blend state (bumping key_gen 3x more!): MUST HIT!
    st.program = &np_a;
    st.nattrib = 2;
    st.attrib[2] = 0;
    st.color_state[0] = 0;
    key_gen += 3;
    fast_draw.dyn_dirty |= VR_KEY_VLAYOUT | VR_KEY_RBLEND;
    CHECK(vr_prog_memo_lookup(0, 1, false) == &pr);
    CHECK(vr_pipe_memo_lookup(&pr, 2, false, false) == &pipe_a);
    CHECK(stat_vr_pipe_hits == 1);

    // Genuinely distinct blend or pass format state on Material A must MISS!
    st.color_state[0] = 1;
    fast_draw.dyn_dirty |= VR_KEY_RBLEND;
    CHECK(vr_pipe_memo_lookup(&pr, 2, false, false) == NULL);
    st.color_state[0] = 0;
    fast_draw.dyn_dirty |= VR_KEY_RBLEND;
    ps.serial++;
    ps.depth = VK_FORMAT_D32_SFLOAT;
    CHECK(vr_pipe_memo_lookup(&pr, 2, false, false) == NULL);

    // 10. Dirty-bit dynamic state & viewport/scissor skip tracking.
    fast_draw.dyn_dirty = 0xFF;
    CHECK(!vr_dyn_state_try_skip(false, 0, 4));
    vr_dyn_state_mark_clean(false, 0, 4);
    CHECK(vr_dyn_state_try_skip(false, 0, 4));
    CHECK(!vr_dyn_state_try_skip(false, 0, 5));  // topology mode changed
    fast_draw.dyn_dirty |= VR_DYN_STATE;
    CHECK(!vr_dyn_state_try_skip(false, 0, 4));
    CHECK(!vr_dyn_vp_sc_try_skip(true));
    vr_dyn_vp_sc_note(true);
    CHECK(vr_dyn_vp_sc_try_skip(true));
    vr_dyn_vp_sc_note(false);  // non-standard draw (e.g. world HUD) marks dirty so next standard draw restores vp/scissor
    CHECK(!vr_dyn_vp_sc_try_skip(true));

    // 11. 1-slot L1 vr_ftex_memo front-filter + multi-material vr_ftex_cache across material switches.
    st.tex[1][0] = 0xAAA1ULL;
    st.tex[1][1] = 0xAAA2ULL;
    tex_gen[1] = 50;
    VkDescriptorImageInfo fii_a[2] = {
        {.imageView = (VkImageView)(uintptr_t)0x101u},
        {.imageView = (VkImageView)(uintptr_t)0x102u},
    };
    VkDescriptorImageInfo fii_b[2] = {
        {.imageView = (VkImageView)(uintptr_t)0x201u},
        {.imageView = (VkImageView)(uintptr_t)0x202u},
    };
    VkDescriptorImageInfo fii_out[2] = {{0}, {0}};
    drw.tex_sc[1][0][0] = drw.tex_sc[1][0][1] = 1.5f;
    drw.tex_sc[1][1][0] = drw.tex_sc[1][1][1] = 1.0f;
    vr_ftex_memo_store(&fi, fii_a);
    // Same tex_gen[1]: hits 1-slot L1 front-filter without copying into fii_out!
    CHECK(vr_ftex_memo_try(&fi, fii_out) && fii_out[0].imageView == VK_NULL_HANDLE);
    // Switch material B on same ShaderInfo fi
    st.tex[1][0] = 0xBBB1ULL;
    st.tex[1][1] = 0xBBB2ULL;
    tex_gen[1]++;
    CHECK(!vr_ftex_memo_try(&fi, fii_out));
    drw.tex_sc[1][0][0] = drw.tex_sc[1][0][1] = 2.0f;
    vr_ftex_memo_store(&fi, fii_b);
    // Switch back to material A (bumping tex_gen[1]): hits vr_ftex_cache and restores fii_a + tex_sc!
    st.tex[1][0] = 0xAAA1ULL;
    st.tex[1][1] = 0xAAA2ULL;
    tex_gen[1]++;
    CHECK(vr_ftex_memo_try(&fi, fii_out));
    CHECK(fii_out[0].imageView == fii_a[0].imageView && drw.tex_sc[1][0][0] == 1.5f);

    // 12. vr_stage0_set & collision-free uber-shader vr_stage1_set reuse across dynamic UBOs & multiple materials.
    st.program = &np_a;
    pr.reuse_stage[0] = pr.reuse_stage[1] = true;
    pr.reuse_mask[0] = ((1u << 0) | (1u << 1) | (1u << 2)) << 3;  // VS: slots 0,1 dynamic; slot 2 static
    pr.reuse_mask[1] = ((1u << 0) | (1u << 1)) << 3;              // FS: slot 0 dynamic; slot 1 static
    mock_stage_dyn_mask[0] = (1u << 0) | (1u << 1);
    mock_stage_dyn_mask[1] = (1u << 0);
    st.ubuf[0][0] = (Range){0x200100ULL, 256};
    st.ubuf[0][1] = (Range){0x201000ULL, 256};
    st.ubuf[0][2] = (Range){0x200800ULL, 256};
    st.ubuf[1][0] = (Range){0x400200ULL, 256};
    st.ubuf[1][1] = (Range){0x400900ULL, 256};

    VkDescriptorSetLayout sl0 = (VkDescriptorSetLayout)(uintptr_t)0x70u;
    VkDescriptorSetLayout sl1 = (VkDescriptorSetLayout)(uintptr_t)0x71u;
    const float rs0[4] = {1, 1, 0, 0}, tint[8] = {0};
    uint32_t dyn[32];
    int ndyn = 0;

    drw.tex_sc[1][0][0] = drw.tex_sc[1][0][1] = 1.0f;
    drw.tex_sc[1][1][0] = drw.tex_sc[1][1][1] = 1.0f;
    VkDescriptorSet vs0 = vr_stage0_set(&pr, sl0, &mvec_prog_vi, dyn, &ndyn);
    VkDescriptorSet fs_a = vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii_a, dyn, &ndyn);
    // Populate 3 distinct materials on the SAME uber-shader fi (previously thrashed a single 2-way set!)
    VkDescriptorImageInfo fii_c[2] = {
        {.imageView = (VkImageView)(uintptr_t)0x301u},
        {.imageView = (VkImageView)(uintptr_t)0x302u},
    };
    ndyn = 0;
    VkDescriptorSet fs_b = vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii_b, dyn, &ndyn);
    ndyn = 0;
    VkDescriptorSet fs_c = vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii_c, dyn, &ndyn);
    CHECK(stage_set_calls[0] == 1 && stage_set_calls[1] == 3);

    // Change per-object dynamic VS slot 1 and dynamic FS slot 0, and revisit material A: ALL THREE materials hit!
    clear_packet_counts();
    st.ubuf[0][1] = (Range){0x203400ULL, 256};
    ubuf_gen[0]++;
    st.ubuf[1][0] = (Range){0x405600ULL, 256};
    ubuf_gen[1]++;
    ndyn = 0;
    VkDescriptorSet vs1 = vr_stage0_set(&pr, sl0, &mvec_prog_vi, dyn, &ndyn);
    VkDescriptorSet fs_a2 = vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii_a, dyn, &ndyn);
    CHECK(vs1 == vs0 && fs_a2 == fs_a && fs_b != fs_a && fs_c != fs_b);
    CHECK(stage_set_calls[0] == 1 && stage_set_calls[1] == 3);
    CHECK(cbuf_calls == 2);
    CHECK(ndyn == 3 && dyn[0] == 0x0100u && dyn[1] == 0x3400u && dyn[2] == 0x5600u);
    CHECK(stat_vr_stage0_hits == 1 && stat_vr_stage1_hits == 1);

    // Change static VS slot 2: must MISS cache and allocate a fresh descriptor set!
    st.ubuf[0][2] = (Range){0x209000ULL, 256};
    ubuf_gen[0]++;
    ndyn = 0;
    VkDescriptorSet vs2 = vr_stage0_set(&pr, sl0, &mvec_prog_vi, dyn, &ndyn);
    CHECK(vs2 != vs0 && stage_set_calls[0] == 2);

    // 13. Upscaled shadows (drw.sdw_fix.s > 1): vr_stage1_set records sdw_fix so vr_fast_draw_arm disarms even
    //     after exec.c clears drw.sdw_fix.s = 0 before arming.
    drw.sdw_fix.s = 2.0f;
    ndyn = 0;
    (void)vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii_a, dyn, &ndyn);
    drw.sdw_fix.s = 0.0f;  // simulates exec.c resetting drw.sdw_fix.s right after vr_stage1_set
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, false, false, false, false,
                     0, 0, 0, 0, 0, NULL, 0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(!fast_draw.valid);
    // Next draw with drw.sdw_fix.s == 0 arms cleanly again.
    ndyn = 0;
    (void)vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii_a, dyn, &ndyn);
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, 0x1u, true, true, false, false, false, false, false,
                     0, 0, 0, 0, 0, NULL, 0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(fast_draw.valid);

    // 14. Program memo mixes vlid into the set index (no 1-set collapse) and keeps distinct rt_kinds resident.
    vr_exec_fast_reset();
    NvnProgram np_mix = {.stage_mask = 3, .stages = {[0] = {.code_addr = 0x11110000ULL}, [1] = {.code_addr = 0x22220000ULL}}};
    st.program = &np_mix;
    int seen_sets[VR_KEY_MEMO_SETS] = {0}, used_sets = 0;
    for (int i = 1; i <= VR_VLAYOUT_MAX; i++) {
        const unsigned s = vr_prog_memo_set(&np_mix, (uint8_t)i, 1);
        if (!seen_sets[s]++) used_sets++;
    }
    CHECK(used_sets > 64);
    Prog pr_rot[5] = {0};
    st.nstream = 1;
    st.nattrib = 0;
    int rot_hits = 0;
    for (int pass = 0; pass < 10; pass++) {
        for (int i = 0; i < 5; i++) {
            st.stream[0][0] = (uint32_t)(16 + i * 4);
            fast_draw.dyn_dirty |= VR_KEY_VLAYOUT;
            Prog *hit = vr_prog_memo_lookup(0, 1, false);
            if (hit) { CHECK(hit == &pr_rot[i]); rot_hits++; }
            else vr_prog_memo_store(0, 1, false, &pr_rot[i]);
        }
    }
    CHECK(rot_hits == 45);
    // Same (np, vlid, flags, lean) with two different rt_kinds must coexist in the 4-way set without self-evicting.
    NvnTexture rt_float = {.format = 0x0}, rt_uint = {.format = 0x27};
    Prog pr_rt_f = {0}, pr_rt_u = {0};
    st.rt.ncolor = 1;
    st.rt.color[0] = &rt_float; rt_gen++;
    vr_prog_memo_store(0, 1, false, &pr_rt_f);
    st.rt.color[0] = &rt_uint; rt_gen++;
    vr_prog_memo_store(0, 1, false, &pr_rt_u);
    st.rt.color[0] = &rt_float; rt_gen++;
    CHECK(vr_prog_memo_lookup(0, 1, false) == &pr_rt_f);
    st.rt.color[0] = &rt_uint; rt_gen++;
    CHECK(vr_prog_memo_lookup(0, 1, false) == &pr_rt_u);

    (void)stat_vr_vbuf_hits; (void)stat_vr_ftex_hits;
    (void)stat_vr_stage0_calls; (void)stat_vr_stage1_calls;
    (void)stat_feedback_barriers; (void)stat_feedback_loops;

    printf("test_vr_fast_draw: %u checks OK\n", checks);
    return 0;
}
