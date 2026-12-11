// Exercise the renderer's vertex cache with synthetic guest bindings and Vulkan handles.
#include <assert.h>
#include <stdio.h>
#include "../runtime/nvn/vulkan/exec/internal.h"

#define VR_STAGE_CACHE_SETS 64
#define VR_STAGE_CACHE_WAYS 2
#define HANDLE(type, value) ((type)(uintptr_t)(value))

ExecState st;
ExecPass ps;
ExecFeedback fbk;
ExecDraw drw;
uint64_t ubuf_gen[6], gcopy_gen, uub_serial, setc_gen;
uint32_t vk_view_gen, gw_gen;
static uint64_t sbuf_gen[6], vr_list_gen;
static uint64_t stat_vr_stage0_hits, stat_vr_stage0_calls, stat_vr_stage0_rebinds;
static int prof = 1;
static struct { int active, kind; } vr_world_hud, hud_scope;
static bool vr_draw_field_cloud, vr_draw_rune_test, vr_draw_to_hud_image, vr_draw_screen;
static struct Pool { uint64_t epoch; } pool = {1};
static struct Pool *fpool_cur(void) { return &pool; }
static bool pc_vr_enabled(void) { return true; }
static bool rtr_on(void) { return false; }
static VkDescriptorBufferInfo history;
static VkDescriptorBufferInfo mvec_history_info(void) { return history; }

typedef struct {
    bool reuse_stage[2], reuse_mvec[2], has_rscale[2], has_tint[2];
    uint32_t reuse_mask[2];
    VkBindingInfo binds[MAX_BIND];
    uint8_t set_idx[2][MAX_BIND], set_n[2];
} Prog;

static VkDescriptorImageInfo texture;
static float scale = 1;
static int builds, resolves, recycle;
static VkBuffer buffers[14];

void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    assert(!stage && si->ntex == 1 && !i);
    *out = texture;
    sc[0] = sc[1] = scale;
    wh[0] = wh[1] = 32;
}

VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    assert(!stage && si && !gx && !gy && !gz);
    const unsigned i = (unsigned)k - 3;
    assert(i < 14);
    resolves++;
    if (recycle) { setc_gen++; recycle = 0; }
    Range r = st.ubuf[0][i];
    return (VkDescriptorBufferInfo){buffers[i], r.addr, r.size};
}

// Resolve in reflection order and append the offsets in binding order as exec_desc.c does.
VkDescriptorSet vk_exec_stage_set(const VkBindingInfo *binds, const uint8_t *idxs, int nb, bool rs, bool tint,
                                  VkDescriptorSetLayout layout, int stage, ShaderInfo *si, const float *row,
                                  const float colors[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                  const VkDescriptorImageInfo *images, uint32_t *dyn, int *ndyn, VrVertexBindings *vertex) {
    assert(!rs && !tint && layout && !stage && !row && !colors && !gx && !gy && !gz);
    if (si->ntex) assert(images[0].imageView == texture.imageView && drw.tex_sc[0][0][0] == scale);
    assert(vertex && !vertex->mask);
    for (int k = 0; k < nb; k++) {
        const VkBindingInfo *b = &binds[idxs[k]];
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            vr_vertex_binding_store(vertex, b->binding, cbuf_info(0, si, (int)b->binding, 0, 0, 0));
    }
    for (uint32_t m = vertex->mask; m; m &= m - 1)
        dyn[(*ndyn)++] = (uint32_t)st.ubuf[0][__builtin_ctz(m)].addr;
    return HANDLE(VkDescriptorSet, ++builds);
}

#define stage_set(...) HANDLE(VkDescriptorSet, 9000)
#include "../runtime/nvn/vulkan/vr_vertex_set.inc"
#undef stage_set

static ShaderInfo vi;
static Prog p;
static VkDescriptorSet draw(void) {
    uint32_t offsets[8] = {42};
    int n = 1;
    VkDescriptorSet ds = vr_stage0_set(&p, HANDLE(VkDescriptorSetLayout, 1), &vi, offsets, &n);
    assert(n == 4 && offsets[0] == 42);
    assert(offsets[1] == st.ubuf[0][0].addr);
    assert(offsets[2] == st.ubuf[0][4].addr);
    assert(offsets[3] == st.ubuf[0][13].addr);
    return ds;
}

static void move_slot(unsigned i, uint64_t addr) {
    st.ubuf[0][i].addr = addr;
    ++ubuf_gen[0];
}

int main(void) {
    NvnProgram program = {0};
    st.program = &program;
    p.reuse_stage[0] = p.reuse_mvec[0] = true;
    p.reuse_mask[0] = 3;
    vi.ntex = 1;
    const unsigned slots[] = {13, 4, 0, 1};
    for (unsigned k = 0; k < 4; k++) {
        unsigned i = slots[k];
        p.reuse_mask[0] |= 1u << (i + 3);
        p.binds[k] = (VkBindingInfo){0, i + 3, k == 3 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC};
        p.set_idx[0][p.set_n[0]++] = (uint8_t)k;
        st.ubuf[0][i] = (Range){256 * (i + 1), 64};
        buffers[i] = HANDLE(VkBuffer, i + 1);
    }
    VkDescriptorSet first = draw();
    assert(draw() == first && builds == 1 && resolves == 3);
    move_slot(2, 4096);
    assert(draw() == first && resolves == 3);
    move_slot(4, 8192);
    assert(draw() == first && resolves == 4);
    move_slot(0, 512);
    move_slot(13, 1024);
    assert(draw() == first && resolves == 6 && stat_vr_stage0_rebinds == 2);
    assert(draw() == first && resolves == 6);

    // A failed second change must leave the first set and all of its offsets intact.
    move_slot(0, 256);
    move_slot(13, 2048);
    buffers[13] = HANDLE(VkBuffer, 100);
    assert(draw() != first);
    buffers[13] = HANDLE(VkBuffer, 14);
    move_slot(0, 512);
    move_slot(13, 1024);
    assert(draw() == first);
    int before = builds;
    st.ubuf[0][4].size = 128;
    ubuf_gen[0]++;
    draw();
    assert(builds == ++before);
    move_slot(1, 256);
    draw();
    assert(builds == ++before);
    move_slot(4, 512);
    recycle = 1;
    draw();
    assert(builds == ++before);
#define MISS(change) do { change; draw(); assert(builds == ++before); } while (0)
    MISS(pool.epoch++);
    MISS(gcopy_gen++);
    MISS(gw_gen++);
    MISS(uub_serial++);
    MISS(vk_view_gen++);
    MISS(vr_list_gen++);
    MISS(ps.serial++);
    MISS(program.stages[0].code_addr++);
    MISS(history.buffer = HANDLE(VkBuffer, 99));
    MISS(texture.sampler = HANDLE(VkSampler, 12));
    MISS(texture.imageView = HANDLE(VkImageView, 13));
    MISS(texture.imageLayout = VK_IMAGE_LAYOUT_GENERAL);
    MISS(scale = 2);
    st.sbuf[0][0].size = 16;
    MISS(sbuf_gen[0]++);
    MISS(vi.ntex = 0);
#undef MISS
    prof = 0;
    const uint64_t calls = stat_vr_stage0_calls, hits = stat_vr_stage0_hits, rebinds = stat_vr_stage0_rebinds;
    move_slot(0, 1024);
    draw();
    assert(builds == before && calls == stat_vr_stage0_calls && hits == stat_vr_stage0_hits && rebinds == stat_vr_stage0_rebinds);

    // Repeated draws with the same descriptor and 0..3 independently moving uniforms.
    // draw() checks all offsets against the guest ranges, including the unchanged ones.
    uint32_t seed = 19;
    for (int n = 0; n < 4096; n++) {
        for (unsigned k = 0; k < 3; k++) {
            seed = seed * 1664525u + 1013904223u;
            if (seed >> 31) move_slot(slots[k], (seed >> 16) * 256u);
        }
        draw();
    }
    assert(builds == before);
    uint32_t offsets[32];
    int count = 0;
    hud_scope.kind = 1;
    assert(vr_stage0_set(&p, HANDLE(VkDescriptorSetLayout, 1), &vi, offsets, &count) == HANDLE(VkDescriptorSet, 9000));
    puts("PASS: vertex descriptor reuse, sparse offsets, transactional fallback and invalidation");
    return 0;
}
