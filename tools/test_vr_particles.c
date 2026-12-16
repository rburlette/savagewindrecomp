// Asset-free unit check for PC VR's batched particle compute dispatch path (runtime/nvn/vulkan/vr_exec_particles.inc):
// verifies flat 1D GLSL CB0 + vr_map_ rewriting, reflected 8-binding verification, multi-gx coalescing (including
// heterogeneous 3,3,3,7,16,4,2,1,1 -> 40x1x1 and 2 + 57x3 -> 173x1x1), non-monotonic disjoint sbufs, sbuf[3]
// reference tracking, unbatched n==1 fast path, overlap flushes, and UUB hazard flushes.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VR_PARTICLE_UNIT_TEST 1

#include "test_pc_vr_rt_log.h"
#include "../runtime/rt.h"
#include "../runtime/nvn/vulkan/exec/internal.h"
#include "../runtime/nvn/vulkan/record.h"

void rt_fatal_trace(void) { abort(); }

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "VR particle batch check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

ExecState st;
ExecPass ps;
ExecFeedback fbk;
ExecBarrier barr;
ExecGsnapCs gsnap_cs;
VkG g_vk;

uint64_t gmem_size = 0xC0000000ULL;
bool gmem_sparse = false;
bool g_debug_frame = false;
uint32_t vk_view_gen = 1;
uint64_t stat_sets = 0;

bool maxwell_gmem_snap = true, maxwell_gmem_bda = false, maxwell_gmem_split = false;
static uint64_t stat_dispatches = 0, stat_chain_barriers = 0;
static uint64_t mock_seq = 10;

typedef struct {
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    uint8_t set_idx[2][MAX_BIND];
    int set_n[2];
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
} Prog;

typedef struct {
    Prog p;
    ShaderInfo *si;
    VkPipeline pipe, vr_batch_pipe;
    uint32_t local[3], vr_batch_cap;
} CsProg;

bool pc_vr_enabled(void) { return true; }
static uint32_t vr_sampler_generation(void) { return 7; }
uint64_t vk_pending_seq(void) { return mock_seq; }
VkCommandBuffer vk_cmd(void) { return (VkCommandBuffer)(uintptr_t)0xBEEFu; }

static uint8_t transient_mem[4 * 1024 * 1024];
static uint64_t transient_off;
static VkBuffer mock_transient_buf = (VkBuffer)(uintptr_t)0x3333u;
static bool mock_gsnap_variable = false;

VkSpan vk_transient(uint64_t size, uint64_t align) {
    transient_off = (transient_off + align - 1) & ~(align - 1);
    if (transient_off + size > sizeof transient_mem) transient_off = 0;
    VkSpan s = {.buf = mock_transient_buf, .off = transient_off, .ptr = transient_mem + transient_off};
    transient_off += size;
    return s;
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    (void)layout;
    return (VkDescriptorSet)(uintptr_t)0x7777u;
}

void gw_check(const uint32_t cbufs[6], bool vertices, uint64_t iaddr, uint64_t isize) {
    (void)cbufs; (void)vertices; (void)iaddr; (void)isize;
}
static unsigned gw_note_calls;
void gw_note(int stage) {
    if (stage == 5) ++gw_note_calls;
}
static void contact_flush(void) {}
void vk_end_pass(void) {}
static void depth_twin_flush(void) {}
static int df_n = -1;

static unsigned full_barrier_n, chain_barrier_n, bind_pipe_n, bind_sets_n, update_sets_n, dispatch_n;
static uint32_t last_dx, last_dy, last_dz;
static VkPipeline last_pipe;
static VkDescriptorBufferInfo last_cb0_bi, last_gsnap_bi;

void vk_full_barrier(VkCommandBuffer cb) { (void)cb; ++full_barrier_n; }
void gp_mark(VkCommandBuffer cb, const char *fmt, ...) { (void)cb; (void)fmt; }
static void ck_mark(VkCommandBuffer cb, const char *s, uint32_t a, uint32_t b, uint32_t c,
                    uint32_t d, uint32_t e, uint64_t f) {
    (void)cb; (void)s; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
void dl_note(const char *fmt, ...) { (void)fmt; }

void gsnap_cs_prepare(const ShaderInfo *si) {
    memset(&gsnap_cs, 0, sizeof gsnap_cs);
    if (mock_gsnap_variable) {
        const uint32_t read = (si->cbuf_rows_all & 1u) ? 0xffffu
            : (uint32_t)(si->cbuf_rows[0][0] >> 0x21) & 0xffffu;
        uint64_t total = 0;
        for (int i = 0; i < 16; i++) {
            if (!(read & (1u << i)) || !st.ubuf[5][i].addr || !st.ubuf[5][i].size) continue;
            uint64_t sz = st.ubuf[5][i].size > 0x10000u ? 0x10000u : st.ubuf[5][i].size;
            gsnap_cs.addr[i] = HEAP_BASE + gmem_size + total;
            total += (sz + 15u) & ~15ull;
        }
        if (total) {
            VkSpan sp = vk_transient(total, 256);
            gsnap_cs.bi = (VkDescriptorBufferInfo){sp.buf, sp.off, total};
        }
        return;
    }
    VkSpan sp = vk_transient(0x400, 256);
    const int slots[5] = {5, 6, 7, 8, 12};
    for (int k = 0; k < 5; k++) {
        int s = slots[k];
        if (st.ubuf[5][s].addr && st.ubuf[5][s].size)
            gsnap_cs.addr[s] = HEAP_BASE + 0xC0000000ULL + (uint64_t)k * 0x80u;
    }
    gsnap_cs.bi = (VkDescriptorBufferInfo){sp.buf, sp.off, 0x400};
}

VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    (void)stage; (void)si; (void)k; (void)gx; (void)gy; (void)gz;
    return (VkDescriptorBufferInfo){mock_transient_buf, 0x100, 36};
}
VkDescriptorBufferInfo gmem_info(void) {
    return (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)0x9999u, 0, gmem_size};
}
void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    (void)stage; (void)si;
    sc[0] = sc[1] = 1.0f;
    wh[0] = wh[1] = 64;
    *out = (VkDescriptorImageInfo){
        .sampler = (VkSampler)(uintptr_t)(0x10u + (unsigned)i),
        .imageView = (VkImageView)(uintptr_t)(0x20u + (unsigned)i),
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
}

void rec_UpdateDescriptorSets(uint32_t n, const VkWriteDescriptorSet *w) {
    ++update_sets_n;
    for (uint32_t i = 0; i < n; i++) {
        if (w[i].dstBinding == 0 && w[i].pBufferInfo) last_cb0_bi = *w[i].pBufferInfo;
        if (w[i].dstBinding == GSNAP_BUFFER_INDEX && w[i].pBufferInfo) last_gsnap_bi = *w[i].pBufferInfo;
    }
}
void rec_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    (void)cb; (void)di;
    ++chain_barrier_n;
}
void rec_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    (void)cb; (void)bp;
    last_pipe = p;
    ++bind_pipe_n;
}
void rec_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                               uint32_t n, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn) {
    (void)cb; (void)bp; (void)layout; (void)first; (void)n; (void)sets; (void)ndyn; (void)dyn;
    ++bind_sets_n;
}
void rec_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    (void)cb;
    ++dispatch_n;
    last_dx = x;
    last_dy = y;
    last_dz = z;
}

#include "../runtime/nvn/vulkan/vr_exec_particles.inc"

static void set_job_sbufs(uint64_t lo, uint32_t gx) {
    const uint64_t stride = (uint64_t)gx * 32u * 16u;
    memset(st.sbuf[5], 0, sizeof st.sbuf[5]);
    for (int i = 0; i < 8; i++) {
        if (i == 3) {
            st.sbuf[5][i] = (Range){HEAP_BASE + 0x2000000ULL, 0x2b0};
            continue;
        }
        st.sbuf[5][i] = (Range){lo + (uint64_t)(i < 3 ? i : i + 1) * stride, stride};
    }
}

static void reset_counters(void) {
    full_barrier_n = chain_barrier_n = bind_pipe_n = bind_sets_n = update_sets_n = dispatch_n = 0;
    last_pipe = VK_NULL_HANDLE;
    gw_note_calls = 0;
    transient_off = 0;
}

int main(void) {
    g_vk.props.limits.maxUniformBufferRange = 65536;
    g_vk.props.limits.maxStorageBufferRange = 0x80000000u;

    // 1. Binding table check: exact 8 bindings accepted; extra or wrong binding rejected.
    VkBindingInfo binds[8] = {
        {.set = 0, .binding = 0, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.set = 0, .binding = 1, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.set = 0, .binding = GMEM_BUFFER_INDEX, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
        {.set = 0, .binding = GSNAP_BUFFER_INDEX, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
        {.set = 0, .binding = 32, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
        {.set = 0, .binding = 33, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
        {.set = 0, .binding = 34, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
        {.set = 0, .binding = 35, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
    };
    CHECK(vr_particle_bindings_ok(binds, 8));
    binds[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    CHECK(!vr_particle_bindings_ok(binds, 8));
    binds[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;

    // 2. Flat 1D GLSL patcher: rewrites std140 CB0 + scalar CB0w with vr_map_ and replaces gl_WorkGroupID.x in main().
    static const char src_v4[] =
        "#version 460\n"
        "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n"
        "void main() { uint r41 = gl_WorkGroupID.x; uint r0 = cb0[38][0]; }\n";
    char *patched = vr_particle_patch_glsl(src_v4, 60);
    CHECK(patched != NULL);
    CHECK(strstr(patched, "uniform CB0 { uvec4 vr_cb0_[60][64]; uvec4 vr_map_[256]; };") != NULL);
    CHECK(strstr(patched, "#define cb0 vr_cb0_[vr_wg_map_() >> 16]\n") != NULL);
    CHECK(strstr(patched, "void main() { uint r41 = VR_WGX_; uint r0 = cb0[38][0]; }") != NULL);
    free(patched);

    static const char src_u32[] =
        "#version 460\n"
        "layout(scalar, set = 0, binding = 0) uniform CB0w { uint cb0w[256]; };\n"
        "void main() { uint r41 = gl_WorkGroupID.x; }\n";
    patched = vr_particle_patch_glsl(src_u32, 60);
    CHECK(patched != NULL);
    CHECK(strstr(patched, "uniform CB0w { uint vr_cb0w_[60][256]; uint vr_map_[1024]; };") != NULL);
    CHECK(strstr(patched, "void main() { uint r41 = VR_WGX_; }") != NULL);
    free(patched);

    CHECK(vr_particle_patch_glsl(src_v4, 61) == NULL);  // > VR_PARTICLE_BATCH_MAX
    static const char bad_wgy[] =
        "#version 460\n"
        "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n"
        "void main() { uint r41 = gl_WorkGroupID.y; }\n";
    CHECK(vr_particle_patch_glsl(bad_wgy, 60) == NULL);
    static const char bad_swiz[] =
        "#version 460\n"
        "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n"
        "void main() { uvec2 r41 = gl_WorkGroupID.xy; }\n";
    CHECK(vr_particle_patch_glsl(bad_swiz, 60) == NULL);

    // Common shader setup: reads ubufs {5,6,7,8,12} (cb0[38..41,45]) and sbufs {0,1,2,4,5,6,7} (cb0[49..51,53..56]).
    const uint64_t rows_std =
        (1ull << 38) | (1ull << 39) | (1ull << 40) | (1ull << 41) | (1ull << 45) |
        (1ull << 49) | (1ull << 50) | (1ull << 51) | (1ull << 53) | (1ull << 54) | (1ull << 55) | (1ull << 56);
    ShaderInfo si = {
        .cbuf_mask = 0x3,
        .cbuf_size = {[0] = 1024, [1] = 36},
        .cbuf_rows = {[0] = {rows_std}},
        .ntex = 4,
        .tex = {{.handle_offset = 0x20}, {.handle_offset = 0x28}, {.handle_offset = 0x30}, {.handle_offset = 0x38}},
        .uses_gmem = true,
        .writes_gmem = true,
    };
    CsProg cp = {
        .si = &si,
        .pipe = (VkPipeline)(uintptr_t)0x111u,
        .vr_batch_pipe = (VkPipeline)(uintptr_t)0x222u,
        .local = {32, 1, 1},
        .vr_batch_cap = 60,
    };
    cp.p.nbinds = 8;
    memcpy(cp.p.binds, binds, sizeof binds);
    cp.p.set_n[0] = 8;
    for (int i = 0; i < 8; i++) cp.p.set_idx[0][i] = (uint8_t)i;
    cp.p.set_layout[0] = (VkDescriptorSetLayout)(uintptr_t)0x44u;
    cp.p.layout = (VkPipelineLayout)(uintptr_t)0x55u;

    NvnProgram np = {0};
    np.stages[5].code_addr = HEAP_BASE + 0x10000ULL;
    np.stages[5].const_offset = 0x2700u;
    np.stages[5].const_size = 36u;
    st.program = &np;
    for (int t = 0; t < 4; t++) st.tex[5][t] = 0x100001ULL + (uint64_t)t;
    const int uslots[5] = {5, 6, 7, 8, 12};
    for (int k = 0; k < 5; k++) st.ubuf[5][uslots[k]] = (Range){HEAP_BASE + 0x80000ULL + (uint64_t)k * 0x200ULL, 0x100};

    // 3. Coalesce Cluster 4: 2x1x1 + 57x 3x1x1 -> ONE vkCmdDispatch(173, 1, 1)!
    vr_particle_batch_reset();
    reset_counters();
    uint64_t cursor = HEAP_BASE + 0x100000ULL;
    barr.after_dispatch = false;
    df_n = 3;
    for (unsigned j = 0; j < 58; j++) {
        const uint32_t gx = (j == 0) ? 2u : 3u;
        set_job_sbufs(cursor, gx);
        cursor += 9u * (uint64_t)gx * 32u * 16u;
        st.ubuf[5][7].addr = HEAP_BASE + 0x90000ULL + (uint64_t)j * 0x200ULL;
        CmdRec uub_ok = {.op = CMD_UPDATE_UNIFORM_BUFFER, .x = {HEAP_BASE + 0x90000ULL, 0x200, 0, 0xc0}};
        vr_particle_batch_before_op(&uub_ok);
        CHECK(vr_particle_batch_try(&cp, gx, 1, 1));
    }
    CHECK(vr_pbatch.n == 58 && vr_pbatch.total_gx == 173 && dispatch_n == 0 && full_barrier_n == 1 && gw_note_calls == 58);

    df_n = 4;
    CmdRec draw_op = {.op = CMD_DRAW_ELEMENTS};
    vr_particle_batch_before_op(&draw_op);
    CHECK(vr_pbatch.n == 0 && df_n == -1);
    CHECK(dispatch_n == 1 && last_dx == 173 && last_dy == 1 && last_dz == 1 && last_pipe == cp.vr_batch_pipe);
    CHECK(last_cb0_bi.range == 60u * 1024u + 4096u);
    CHECK(last_gsnap_bi.range == 58u * 0x400u);
    const uint32_t *uploaded = (const uint32_t *)(transient_mem + last_cb0_bi.offset);
    // Check job 0 gridDim=2, job 1 gridDim=3, and vr_map entries!
    CHECK(uploaded[0 * 256 + 0x200 / 4] == 2u);
    CHECK(uploaded[1 * 256 + 0x200 / 4] == 3u);
    const uint32_t *vmap = uploaded + 60u * 256u;
    CHECK(vmap[0] == ((0u << 16) | 0u));
    CHECK(vmap[1] == ((0u << 16) | 1u));
    CHECK(vmap[2] == ((1u << 16) | 0u));
    CHECK(vmap[4] == ((1u << 16) | 2u));
    CHECK(vmap[172] == ((57u << 16) | 2u));
    const uint64_t u5_job0 = (uint64_t)uploaded[0 * 256 + 152] | ((uint64_t)uploaded[0 * 256 + 153] << 32);
    const uint64_t u5_job57 = (uint64_t)uploaded[57 * 256 + 152] | ((uint64_t)uploaded[57 * 256 + 153] << 32);
    CHECK(u5_job57 - u5_job0 == 57u * 0x400u);

    // 4. Coalesce Cluster 3: heterogeneous gx {3,3,3,7,16,4,2,1,1} in descending/mixed sbuf order -> ONE vkCmdDispatch(40, 1, 1)!
    reset_counters();
    barr.after_dispatch = true;
    static const uint32_t cluster3[9] = {3, 3, 3, 7, 16, 4, 2, 1, 1};
    uint64_t hi_cursor = HEAP_BASE + 0x1000000ULL;
    for (unsigned j = 0; j < 9; j++) {
        const uint64_t block = 9u * (uint64_t)cluster3[j] * 32u * 16u;
        hi_cursor -= block;  // strictly descending disjoint addresses!
        set_job_sbufs(hi_cursor, cluster3[j]);
        CHECK(vr_particle_batch_try(&cp, cluster3[j], 1, 1));
    }
    CHECK(vr_pbatch.n == 9 && vr_pbatch.total_gx == 40 && dispatch_n == 0);
    vr_particle_batch_flush();
    CHECK(dispatch_n == 1 && last_dx == 40 && last_dy == 1 && last_dz == 1 && last_pipe == cp.vr_batch_pipe);
    uploaded = (const uint32_t *)(transient_mem + last_cb0_bi.offset);
    vmap = uploaded + 60u * 256u;
    // Job 4 is 16x1x1 starting at global workgroup 3+3+3+7 = 16 .. 31.
    CHECK(vmap[16] == ((4u << 16) | 0u));
    CHECK(vmap[31] == ((4u << 16) | 15u));
    CHECK(vmap[39] == ((8u << 16) | 0u));

    // 5. Uncoalesced single dispatch uses original cp.pipe and 1 KB CB0 copy (not 64 KB batch UBO).
    reset_counters();
    set_job_sbufs(HEAP_BASE + 0x300000ULL, 5);
    CHECK(vr_particle_batch_try(&cp, 5, 1, 1));
    vr_particle_batch_before_op(&draw_op);
    CHECK(dispatch_n == 1 && last_dx == 5 && last_pipe == cp.pipe && last_cb0_bi.range == 1024u);

    // 6. Overlapping sbuf flushes previous batch; shared sbuf[3] causes flush when cb0[52] is referenced.
    reset_counters();
    barr.after_dispatch = true;
    set_job_sbufs(HEAP_BASE + 0x400000ULL, 3);
    CHECK(vr_particle_batch_try(&cp, 3, 1, 1));
    CHECK(vr_particle_batch_try(&cp, 3, 1, 1));  // exact overlap -> flushes job 0 as single, queues job 1!
    CHECK(dispatch_n == 1 && last_pipe == cp.pipe && vr_pbatch.n == 1 && chain_barrier_n == 2);
    // UUB overlapping queued sbuf range flushes immediately before CPU write.
    CmdRec uub_hit = {.op = CMD_UPDATE_UNIFORM_BUFFER, .x = {HEAP_BASE + 0x400000ULL, 0x100, 0, 64}};
    vr_particle_batch_before_op(&uub_hit);
    CHECK(vr_pbatch.n == 0 && dispatch_n == 2);

    // Referencing cb0[52] (sbuf[3]) makes shared sbuf[3] overlap across consecutive dispatches and flush safely.
    si.cbuf_rows[0][0] = rows_std | (1ull << 52);
    reset_counters();
    set_job_sbufs(HEAP_BASE + 0x500000ULL, 3);
    CHECK(vr_particle_batch_try(&cp, 3, 1, 1));
    set_job_sbufs(HEAP_BASE + 0x600000ULL, 3);  // different s[0..2,4..7], but shared s[3] at 0x2000000!
    CHECK(vr_particle_batch_try(&cp, 3, 1, 1));
    CHECK(dispatch_n == 1 && vr_pbatch.n == 1);
    vr_particle_batch_flush();
    CHECK(dispatch_n == 2);
    CHECK(stat_dispatches == 58 + 9 + 1 + 2 + 2 && stat_chain_barriers >= 3);

    // 7. GSnap span must never exceed GSNAP_CS_SPAN (1 MiB), including alignment gaps.
    //    16 x 64 KiB == GSNAP_CS_SPAN coalesces into 1 dispatch; job 17 flushes first and starts a new batch.
    mock_gsnap_variable = true;
    vr_particle_batch_reset();
    reset_counters();
    memset(st.ubuf[5], 0, sizeof st.ubuf[5]);
    si.cbuf_rows[0][0] = (1ull << 38) | (1ull << 49);  // ubuf[5] + sbuf[0]
    st.ubuf[5][5] = (Range){HEAP_BASE + 0x80000ULL, 65536};
    for (unsigned j = 0; j < 16; j++) {
        set_job_sbufs(HEAP_BASE + 0x700000ULL + (uint64_t)j * 0x10000ULL, 1);
        CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    }
    CHECK(vr_pbatch.n == 16 && dispatch_n == 0);
    CHECK(vr_pbatch.gsnap_end - vr_pbatch.gsnap_base == GSNAP_CS_SPAN);
    // Job 17 pushes span to 1 MiB + 64 KiB -> must flush jobs 1..16 before queueing job 17!
    set_job_sbufs(HEAP_BASE + 0x700000ULL + 16u * 0x10000ULL, 1);
    CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    CHECK(dispatch_n == 1 && last_dx == 16 && last_gsnap_bi.range == GSNAP_CS_SPAN && vr_pbatch.n == 1);
    vr_particle_batch_flush();
    CHECK(dispatch_n == 2 && last_dx == 1 && last_gsnap_bi.range == 65536u);

    // One 256-byte aligned gap pushing proposed end past GSNAP_CS_SPAN must also flush before accepting.
    vr_particle_batch_reset();
    reset_counters();
    st.ubuf[5][5] = (Range){HEAP_BASE + 0x80000ULL, 65536};
    for (unsigned j = 0; j < 15; j++) {
        set_job_sbufs(HEAP_BASE + 0x900000ULL + (uint64_t)j * 0x10000ULL, 1);
        CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    }
    st.ubuf[5][5].size = 65280u;  // 64 KiB - 256 B -> span == GSNAP_CS_SPAN - 256
    set_job_sbufs(HEAP_BASE + 0x900000ULL + 15u * 0x10000ULL, 1);
    CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    CHECK(vr_pbatch.n == 16 && dispatch_n == 0 && vr_pbatch.gsnap_end - vr_pbatch.gsnap_base == GSNAP_CS_SPAN - 256u);
    (void)vk_transient(256u, 256u);  // 256 B intervening gap brings next offset to GSNAP_CS_SPAN
    st.ubuf[5][5].size = 256u;       // span including gap == GSNAP_CS_SPAN + 256 -> must flush!
    set_job_sbufs(HEAP_BASE + 0x900000ULL + 16u * 0x10000ULL, 1);
    CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    CHECK(dispatch_n == 1 && last_gsnap_bi.range == GSNAP_CS_SPAN - 256u && vr_pbatch.n == 1);
    vr_particle_batch_flush();
    CHECK(dispatch_n == 2 && last_gsnap_bi.range == 256u);

    // 8. Uniform slot 15 (CB0 row 48) must be validated and packed; addressed zero-size uniform must be rejected.
    vr_particle_batch_reset();
    reset_counters();
    si.cbuf_rows[0][0] = (1ull << 38) | (1ull << 48) | (1ull << 49);
    st.ubuf[5][5] = (Range){HEAP_BASE + 0x80000ULL, 512};
    st.ubuf[5][15] = (Range){HEAP_BASE + 0x1a0000ULL, 256};
    set_job_sbufs(HEAP_BASE + 0xB00000ULL, 1);
    CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    const uint64_t expected_u15_0 = gsnap_cs.addr[15];
    vr_particle_batch_flush();
    CHECK(dispatch_n == 1);
    const uint32_t *row48 = ((const uint32_t *)(transient_mem + last_cb0_bi.offset)) + 4 * 48;
    CHECK((((uint64_t)row48[1] << 32) | row48[0]) == expected_u15_0 && row48[2] == 256u);

    // Batched (2 jobs): both jobs' row 48 carry snapped addresses shifted by their GSnap delta.
    reset_counters();
    set_job_sbufs(HEAP_BASE + 0xB10000ULL, 1);
    CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    const uint64_t base_off = vr_pbatch.gsnap_base;
    const uint64_t j0_u15 = gsnap_cs.addr[15];
    set_job_sbufs(HEAP_BASE + 0xB20000ULL, 1);
    CHECK(vr_particle_batch_try(&cp, 1, 1, 1));
    const uint64_t j1_u15 = gsnap_cs.addr[15] + (gsnap_cs.bi.offset - base_off);
    vr_particle_batch_flush();
    CHECK(dispatch_n == 1 && last_pipe == cp.vr_batch_pipe);
    const uint32_t *b_cb0 = (const uint32_t *)(transient_mem + last_cb0_bi.offset);
    CHECK((((uint64_t)b_cb0[0 * 256 + 48 * 4 + 1] << 32) | b_cb0[0 * 256 + 48 * 4 + 0]) == j0_u15);
    CHECK(b_cb0[0 * 256 + 48 * 4 + 2] == 256u);
    CHECK((((uint64_t)b_cb0[1 * 256 + 48 * 4 + 1] << 32) | b_cb0[1 * 256 + 48 * 4 + 0]) == j1_u15);
    CHECK(b_cb0[1 * 256 + 48 * 4 + 2] == 256u);

    // Addressed uniform with zero/unknown size is unbounded and must be rejected.
    st.ubuf[5][15] = (Range){HEAP_BASE + 0x1a0000ULL, 0};
    set_job_sbufs(HEAP_BASE + 0xB30000ULL, 1);
    CHECK(!vr_particle_batch_try(&cp, 1, 1, 1));
    mock_gsnap_variable = false;

    printf("test_vr_particles: %u checks OK\n", checks);
    return 0;
}
