// Asset-free unit check for PC VR's per-object consecutive draw fast path (runtime/nvn/vulkan/vr_exec_fast.inc):
// verifies dynamic vertex uniform buffer offset updates, direct vertex buffer stream updates, per-object motion-vector
// ring emission + push constants, and clean fallback invalidation before any state or recorder mutation.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_pc_vr_rt_log.h"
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
static uint64_t tex_gen[6], spool_gen, hc_list_gen = 1, vr_list_gen = 1;
static uint64_t vbuf_slot_gen[16];
static uint64_t fb_draws, stat_draws, draws_total, cum_draws, stat_fast_draws;
static uint64_t stat_vr_vbuf_hits, stat_vr_ftex_hits;
static uint64_t stat_vr_stage0_calls, stat_vr_stage0_hits, stat_vr_stage1_calls, stat_vr_stage1_hits;
static uint64_t g_cur_fs_hash;

static struct {
    bool valid;
    uint16_t ubuf0_dirty, ubuf1_dirty, vbuf_dirty;
    uint32_t mode, itype, isz, layer_draw;
    VkIndexType itype_vk;
    uint64_t eye_tag, active_eye_tag;
} fast_draw;

typedef struct {
    ShaderInfo *vi, *fi;
    VkPipelineLayout layout;
    bool hdr, vr_field_cloud;
    bool reuse_stage[2], reuse_mvec[2];
    uint32_t reuse_mask[2];
} Prog;

static struct {
    struct {
        struct {
            struct { uint32_t used_streams; } s;
        } k;
    } pipe;
} dmemo;

typedef struct { uint64_t epoch; } FrameDescPool;
static FrameDescPool cur_fpool = {.epoch = 5};
static FrameDescPool *fpool_cur(void) { return &cur_fpool; }

static uint32_t vr_draw_screen, vr_draw_marker, vr_draw_layer_draw;
static PcVrPaneRole vr_draw_role;
static bool vr_draw_rune_test, vr_draw_to_hud_image, vr_draw_to_hud_mask, vr_draw_field_cloud;
static bool vr_backdrop_pictures_black;
static int vr_pass_to_eye = -1;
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
static bool vr_lens_is_polygon(uint32_t ld, uint64_t iaddr, uint64_t count) {
    (void)ld; (void)iaddr; (void)count;
    return false;
}
VkCommandBuffer vk_cmd(void) { return (VkCommandBuffer)(uintptr_t)0xCAFEu; }
uint64_t renderer_present_count(void) { return 42; }
int vdyn_marked_count(void) { return 0; }
bool vdyn_may_copy(uint64_t addr, uint64_t size) { (void)addr; (void)size; return false; }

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
MvecDrawIn *mvec_draw_begin(uint64_t frame) {
    (void)frame;
    if (!mock_mvec_avail) return NULL;
    memset(&mock_mdp, 0, sizeof mock_mdp);
    return &mock_mdp;
}
uint32_t mvec_draw_commit(void) { return ++mock_mvec_seq; }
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
static unsigned rec_bind_sets_n, rec_push_mvec_n, rec_bind_ib_n, rec_bind_vb_n, rec_draw_n;
static uint32_t rec_last_dyn[32], rec_last_ndyn, rec_last_mvec_seq;
static uint32_t rec_last_vb_first, rec_last_vb_count;
static VkBuffer rec_last_vb_buf;
static VkDeviceSize rec_last_vb_off;
static uint32_t rec_last_draw_count, rec_last_draw_first;
static int32_t rec_last_draw_base;

void rec_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                               uint32_t n, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn) {
    (void)cb; (void)bp; (void)layout; (void)first; (void)n; (void)sets;
    ++rec_bind_sets_n;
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
    rec_bind_sets_n = rec_push_mvec_n = rec_bind_ib_n = rec_bind_vb_n = rec_draw_n = 0;
    cbuf_calls = 0;
    last_cbuf_k = -1;
    last_gw_cbuf0 = 0;
}

int main(void) {
    vr_exec_fast_reset();
    TexBackend scene_tb = {.rs_group = 1};
    NvnTexture scene_rt = {.width = 1600, .height = 900, .backend = &scene_tb};
    NvnDescPool spool = {.count = 16};

    ShaderInfo base_vi = {
        .cbuf_mask = (1u << 3) | (1u << 4) | (1u << 5),  // slots 0, 1, 2
        .cbuf_size = {[3] = 256, [4] = 256, [5] = 256},
    };
    ShaderInfo mvec_prog_vi = base_vi;
    ShaderInfo fi = {.ntex = 2};
    Prog pr = {
        .vi = &mvec_prog_vi,
        .fi = &fi,
        .layout = (VkPipelineLayout)(uintptr_t)0x5555u,
        .reuse_mask = {((1u << 0) | (1u << 1) | (1u << 2)) << 3, 0},
    };

    memset(&st, 0, sizeof st);
    st.rt.ncolor = 2;
    st.rt.color[0] = &scene_rt;
    st.spool = &spool;
    st.nstream = 2;
    st.stream[0][0] = 32;
    st.stream[0][1] = 0;
    st.vbuf[0] = (Range){0x100000ULL, 4096};
    st.ubuf[0][0] = (Range){0x200100ULL, 256};  // dynamic slot 0 (camera)
    st.ubuf[0][1] = (Range){0x200400ULL, 256};  // dynamic slot 1 (per-object transform)
    st.ubuf[0][2] = (Range){0x200800ULL, 256};  // non-dynamic slot 2

    ps.open = true;
    dmemo.pipe.k.s.used_streams = 0x1u;
    dc.epoch = dyn_epoch;
    dc.layout = pr.layout;
    dc.sets[0] = (VkDescriptorSet)(uintptr_t)0xA0u;
    dc.sets[1] = (VkDescriptorSet)(uintptr_t)0xA1u;
    dc.ndyn = 2;
    dc.dyn[0] = 0x0100u;
    dc.dyn[1] = 0x0400u;

    // Slots 0 and 1 are dynamic; slot 2 is static in the descriptor set.
    vr_vs_dyn_clear(0);
    vr_vs_dyn_note(0, 3, mock_ubo_buf, 256);
    vr_vs_dyn_note(0, 4, mock_ubo_buf, 256);

    CmdRec arm_rec = {.x = {4, 1, 360, 0x300000ULL, 0, 0, 1}};
    const uint64_t init_skey = mvec_mix(0, st.vbuf[0].addr);
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, true, true, false, true, true, false,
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
    CHECK(rec_bind_sets_n == 1 && rec_last_ndyn == 2);
    CHECK(rec_last_dyn[0] == 0x0100u && rec_last_dyn[1] == 0x1800u);
    CHECK(dc.dyn[0] == 0x0100u && dc.dyn[1] == 0x1800u);
    CHECK(rec_push_mvec_n == 1 && rec_last_mvec_seq == 101);
    CHECK(mock_mdp.h.count == 480 && mock_mdp.h.base_vertex == 12 && mock_mdp.h.skey == init_skey);
    CHECK(mock_mdp.h.ncb == 3 && mock_mdp.cb[1].addr == 0x201800ULL && mock_mdp.cb[1].slot == 4);
    CHECK(rec_draw_n == 1 && rec_last_draw_count == 480 && rec_last_draw_base == 12 && rec_last_draw_first == 0x200u);
    CHECK(fb_draws == 1 && stat_draws == 1 && cum_draws == 1 && stat_fast_draws == 1);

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

    // Re-arm for backing-buffer mismatch and hud_cut fallback checks.
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, true, true, false, true, true, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    CHECK(fast_draw.valid);

    // 4. Backing buffer change on dynamic slot (odd address triggers alt_ubo_buf): clean fallback.
    clear_packet_counts();
    st.ubuf[0][1] = (Range){0x202001ULL, 256};
    fast_draw.ubuf0_dirty = 1u << 1;
    CHECK(!vr_fast_draw_try(&draw2, true));
    CHECK(!fast_draw.valid && rec_bind_sets_n == 0 && rec_draw_n == 0);

    // 5. hud_cut side effect during cbuf_info: clean fallback and drw.hud_cut cleared.
    st.ubuf[0][1] = (Range){0x202400ULL, 256};
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, true, true, false, true, true, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    clear_packet_counts();
    mock_set_hud_cut = true;
    fast_draw.ubuf0_dirty = 1u << 1;
    CHECK(!vr_fast_draw_try(&draw2, true));
    mock_set_hud_cut = false;
    CHECK(!fast_draw.valid && !drw.hud_cut && rec_bind_sets_n == 0 && rec_draw_n == 0);

    // 6. gw_check bumping gw_gen (GPU write hazard flush): clean fallback.
    vr_fast_draw_arm(&arm_rec, &pr, &base_vi, true, true, false, true, true, false,
                     0x99887766ULL, init_skey, 0x1u, 0, 0, NULL,
                     0, -1, true, true, false, 4, VK_INDEX_TYPE_UINT16, 360);
    clear_packet_counts();
    mock_bump_gw_on_check = true;
    fast_draw.ubuf0_dirty = 1u << 1;
    CHECK(!vr_fast_draw_try(&draw2, true));
    mock_bump_gw_on_check = false;
    CHECK(!fast_draw.valid && rec_bind_sets_n == 0 && rec_draw_n == 0);

    // 7. vr_stage0_set & vr_stage1_set reuse descriptor sets across per-object dynamic UBO changes.
    NvnProgram nvn_prog = {0};
    st.program = &nvn_prog;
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
    VkDescriptorImageInfo fii[2] = {{0}, {0}};
    uint32_t dyn[32];
    int ndyn = 0;

    VkDescriptorSet vs0 = vr_stage0_set(&pr, sl0, &mvec_prog_vi, dyn, &ndyn);
    VkDescriptorSet fs0 = vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii, dyn, &ndyn);
    CHECK(stage_set_calls[0] == 1 && stage_set_calls[1] == 1);
    CHECK(ndyn == 3 && dyn[0] == 0x0100u && dyn[1] == 0x1000u && dyn[2] == 0x0200u);

    // Change per-object dynamic VS slot 1 and dynamic FS slot 0: must HIT cache without calling stage_set!
    clear_packet_counts();
    st.ubuf[0][1] = (Range){0x203400ULL, 256};
    ubuf_gen[0]++;
    st.ubuf[1][0] = (Range){0x405600ULL, 256};
    ubuf_gen[1]++;
    ndyn = 0;
    VkDescriptorSet vs1 = vr_stage0_set(&pr, sl0, &mvec_prog_vi, dyn, &ndyn);
    VkDescriptorSet fs1 = vr_stage1_set(&pr, sl1, &fi, rs0, tint, fii, dyn, &ndyn);
    CHECK(vs1 == vs0 && fs1 == fs0);
    CHECK(stage_set_calls[0] == 1 && stage_set_calls[1] == 1);
    // Unchanged VS slot 0 reused its cached offset with 0 cbuf_info calls; only VS slot 1 + FS slot 0 ran cbuf_info!
    CHECK(cbuf_calls == 2);
    CHECK(ndyn == 3 && dyn[0] == 0x0100u && dyn[1] == 0x3400u && dyn[2] == 0x5600u);
    CHECK(stat_vr_stage0_hits == 1 && stat_vr_stage1_hits == 1);

    // Change static VS slot 2: must MISS cache and allocate a fresh descriptor set!
    st.ubuf[0][2] = (Range){0x209000ULL, 256};
    ubuf_gen[0]++;
    ndyn = 0;
    VkDescriptorSet vs2 = vr_stage0_set(&pr, sl0, &mvec_prog_vi, dyn, &ndyn);
    CHECK(vs2 != vs0 && stage_set_calls[0] == 2);

    (void)stat_vr_vbuf_hits; (void)stat_vr_ftex_hits;
    (void)stat_vr_stage0_calls; (void)stat_vr_stage1_calls;

    printf("test_vr_fast_draw: %u checks OK\n", checks);
    return 0;
}
