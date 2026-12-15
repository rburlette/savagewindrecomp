// Asset-free unit check for PC VR's batched particle compute dispatch path (runtime/nvn/vulkan/vr_exec_particles.inc):
// verifies GLSL CB0 2D-slice rewriting, reflected 8-binding verification, coalescing 57 consecutive independent
// 3x1x1 dispatches into one vkCmdDispatch(3, 57, 1) with combined GSnap offsets, UUB hazard flushes, and fallback splits.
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

static bool g_gpuprof_frame = false;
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

static uint8_t transient_mem[256 * 1024];
static uint64_t transient_off;
static VkBuffer mock_transient_buf = (VkBuffer)(uintptr_t)0x3333u;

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
static VkDescriptorBufferInfo last_cb0_bi, last_gsnap_bi;

void vk_full_barrier(VkCommandBuffer cb) { (void)cb; ++full_barrier_n; }
void gp_mark(VkCommandBuffer cb, const char *fmt, ...) { (void)cb; (void)fmt; }
static void ck_mark(VkCommandBuffer cb, const char *s, uint32_t a, uint32_t b, uint32_t c,
                    uint32_t d, uint32_t e, uint64_t f) {
    (void)cb; (void)s; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
void dl_note(const char *fmt, ...) { (void)fmt; }

void gsnap_cs_prepare(const ShaderInfo *si) {
    (void)si;
    memset(&gsnap_cs, 0, sizeof gsnap_cs);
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
    (void)cb; (void)bp; (void)p;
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

static void set_job_sbufs(uint64_t lo) {
    const uint64_t stride = 3u * 32u * 16u;
    memset(st.sbuf[5], 0, sizeof st.sbuf[5]);
    for (int i = 0; i < 8; i++) {
        if (i == 3) {
            st.sbuf[5][i] = (Range){HEAP_BASE + 0x2000000ULL, 0x2b0};
            continue;
        }
        st.sbuf[5][i] = (Range){lo + (uint64_t)(i < 3 ? i : i + 1) * stride, 0x520};
    }
}

static void reset_counters(void) {
    full_barrier_n = chain_barrier_n = bind_pipe_n = bind_sets_n = update_sets_n = dispatch_n = 0;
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

    // 2. GLSL CB0 patcher: rewrites std140 CB0 and scalar CB0w sources; rejects gl_WorkGroupID.y/.xy/NumWorkGroups.
    static const char src_v4[] =
        "#version 460\n"
        "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n"
        "void main() { uint r41 = gl_WorkGroupID.x; }\n";
    char *patched = vr_particle_patch_glsl(src_v4, 64);
    CHECK(patched != NULL);
    CHECK(strstr(patched, "uniform CB0 { uvec4 vr_cb0_[64][64]; };\n#define cb0 vr_cb0_[gl_WorkGroupID.y]\n") != NULL);
    free(patched);

    static const char src_u32[] =
        "#version 460\n"
        "layout(scalar, set = 0, binding = 0) uniform CB0w { uint cb0w[256]; };\n"
        "void main() { uint r41 = gl_WorkGroupID.x; }\n";
    patched = vr_particle_patch_glsl(src_u32, 64);
    CHECK(patched != NULL);
    CHECK(strstr(patched, "uniform CB0w { uint vr_cb0w_[64][256]; };\n#define cb0w vr_cb0w_[gl_WorkGroupID.y]\n") != NULL);
    free(patched);

    static const char bad_wgy[] =
        "#version 460\n"
        "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n"
        "void main() { uint r41 = gl_WorkGroupID.y; }\n";
    CHECK(vr_particle_patch_glsl(bad_wgy, 64) == NULL);
    static const char bad_swiz[] =
        "#version 460\n"
        "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n"
        "void main() { uvec2 r41 = gl_WorkGroupID.xy; }\n";
    CHECK(vr_particle_patch_glsl(bad_swiz, 64) == NULL);

    // 3. Coalesce 57 ascending 3x1x1 dispatches into a single vkCmdDispatch(3, 57, 1).
    vr_particle_batch_reset();
    reset_counters();
    ShaderInfo si = {
        .cbuf_mask = 0x3,
        .cbuf_size = {[0] = 1024, [1] = 36},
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
        .vr_batch_cap = 64,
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

    const uint64_t stride = 3u * 32u * 16u;
    const uint64_t base_s0 = HEAP_BASE + 0x100000ULL;
    barr.after_dispatch = false;
    df_n = 3;
    for (unsigned j = 0; j < 57; j++) {
        set_job_sbufs(base_s0 + (uint64_t)j * 9u * stride);
        st.ubuf[5][7].addr = HEAP_BASE + 0x90000ULL + (uint64_t)j * 0x200ULL;
        // Non-overlapping UUB between dispatches must NOT break the batch.
        CmdRec uub_ok = {.op = CMD_UPDATE_UNIFORM_BUFFER, .x = {HEAP_BASE + 0x90000ULL, 0x200, 0, 0xc0}};
        vr_particle_batch_before_op(&uub_ok);
        CHECK(vr_particle_batch_try(&cp, 3, 1, 1));
    }
    CHECK(vr_pbatch.n == 57 && dispatch_n == 0 && full_barrier_n == 1 && gw_note_calls == 57 && df_n == -1);

    // First draw flushes all 57 particle updates as ONE vkCmdDispatch(3, 57, 1)!
    df_n = 4;
    CmdRec draw_op = {.op = CMD_DRAW_ELEMENTS};
    vr_particle_batch_before_op(&draw_op);
    CHECK(vr_pbatch.n == 0 && df_n == -1);
    CHECK(dispatch_n == 1 && last_dx == 3 && last_dy == 57 && last_dz == 1);
    CHECK(update_sets_n == 1 && bind_pipe_n == 1 && bind_sets_n == 1);
    CHECK(last_cb0_bi.range == 64u * 1024u);
    CHECK(last_gsnap_bi.range == 57u * 0x400u);
    // Verify job 0 vs job 56 shifted gsnap addresses in CB0[38] (u5 = offset 0x210 + 16*5 = 0x260 = word 152).
    const uint32_t *uploaded = (const uint32_t *)(transient_mem + last_cb0_bi.offset);
    const uint64_t u5_job0 = (uint64_t)uploaded[0 * 256 + 152] | ((uint64_t)uploaded[0 * 256 + 153] << 32);
    const uint64_t u5_job56 = (uint64_t)uploaded[56 * 256 + 152] | ((uint64_t)uploaded[56 * 256 + 153] << 32);
    CHECK(u5_job56 - u5_job0 == 56u * 0x400u);

    // 4. Descending/overlapping sbuf address flushes previous batch and starts a new batch behind a chain barrier.
    reset_counters();
    barr.after_dispatch = true;
    set_job_sbufs(base_s0 + 10u * 9u * stride);
    CHECK(vr_particle_batch_try(&cp, 3, 1, 1));
    CHECK(vr_pbatch.n == 1 && chain_barrier_n == 1);
    set_job_sbufs(base_s0 + 10u * 9u * stride);  // overlap with job 0!
    CHECK(vr_particle_batch_try(&cp, 3, 1, 1));
    CHECK(dispatch_n == 1 && last_dy == 1 && vr_pbatch.n == 1 && chain_barrier_n == 2);

    // 5. UUB overlapping queued sbuf range flushes immediately before CPU write.
    CmdRec uub_hit = {.op = CMD_UPDATE_UNIFORM_BUFFER, .x = {base_s0 + 10u * 9u * stride, 0x100, 0, 64}};
    vr_particle_batch_before_op(&uub_hit);
    CHECK(vr_pbatch.n == 0 && dispatch_n == 2);
    CHECK(stat_dispatches == 59 && stat_chain_barriers == 2);

    printf("test_vr_particles: %u checks OK\n", checks);
    return 0;
}
