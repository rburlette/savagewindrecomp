// Part of vr_exec_fast.inc. Per-object constants usually move within the same Vulkan
// buffer. Resolve just the changed slots through cbuf_info (including patches and
// snapshots), then reuse the set if only the dynamic offsets changed.
typedef struct {
    const ShaderInfo *vi;
    VkDescriptorSetLayout layout;
    VkDescriptorSet descriptor;
    VkBuffer mvec_buf;
    uint64_t epoch, sets, guest, serial, gpu, list_gen, pass;
    uint64_t ugen, sbgen, code;
    uint32_t vgen, const_offset, const_size, mask;
    int ntex, n;
    VrVertexBindings bindings;
    uint32_t offsets[32];
    Range ubuf[14], sbuf[16];
    VkDescriptorImageInfo images[8];
    float scales[8][2];
} VrStage0Ent;
static VrStage0Ent vr_stage0_tab[VR_STAGE_CACHE_SETS][VR_STAGE_CACHE_WAYS];
static uint8_t vr_stage0_rr[VR_STAGE_CACHE_SETS];

static inline bool vr_vertex_images_match(const VrStage0Ent *e, const VkDescriptorImageInfo *images) {
    if (e->list_gen != vr_list_gen) return false;
    for (int i = 0; i < e->ntex; i++) {
        // Ignore padding after imageLayout.
        if (e->images[i].sampler != images[i].sampler || e->images[i].imageView != images[i].imageView ||
            e->images[i].imageLayout != images[i].imageLayout ||
            memcmp(e->scales[i], drw.tex_sc[0][i], sizeof e->scales[i])) return false;
    }
    return true;
}

static inline bool vr_vertex_rebind(VrStage0Ent *e, ShaderInfo *vi, uint32_t changed, uint32_t *offsets) {
    const uint32_t dynamic = e->bindings.mask;
    if (__builtin_popcount(dynamic) != e->n) return false;
    for (uint32_t m = changed; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        const VkDescriptorBufferInfo b = cbuf_info(0, vi, (int)i + 3, 0, 0, 0);
        if (b.buffer != e->bindings.slot[i].buffer || b.range != e->bindings.slot[i].range || b.offset > UINT32_MAX)
            return false;
        // Vulkan takes dynamic offsets in ascending binding order, even for sparse layouts.
        offsets[__builtin_popcount(dynamic & ((1u << i) - 1))] = (uint32_t)b.offset;
    }
    // A copy can recycle a transient chunk. Commit nothing until all offsets and
    // the lifetime of the original set have been checked.
    if (e->sets != setc_gen || e->epoch != fpool_cur()->epoch ||
        e->guest != __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED)) return false;
    for (uint32_t m = changed; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        e->ubuf[i] = st.ubuf[0][i];
    }
    memcpy(e->offsets, offsets, sizeof *offsets * (size_t)e->n);
    return true;
}

static inline VkDescriptorSet vr_stage0_set(Prog *p, VkDescriptorSetLayout layout, ShaderInfo *vi,
                                            uint32_t *dyn, int *ndyn) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL || getenv("SAVAGEWIND_PC_VR_NO_STAGE_CACHE") != NULL;
    if (!pc_vr_enabled() || off || !p->reuse_stage[0] || vi->uses_gmem || vi->writes_gmem ||
        vi->ntex < 0 || vi->ntex > 8 || !st.program || vr_world_hud.active || vr_draw_field_cloud ||
        vr_draw_rune_test || drw.up_fix.sx > 0 || drw.capture_tex || ps.out || vr_draw_to_hud_image || vr_draw_screen ||
        hud_scope.kind || fbk.n || rtr_on())
        return stage_set(p, layout, 0, 0, vi, NULL, NULL, 0, 0, 0, NULL, dyn, ndyn);
    if (prof) stat_vr_stage0_calls++;
    // Check the actual views, samplers and scales. A handle alone cannot tell us
    // whether a pool entry, feedback layout or shadow view changed.
    VkDescriptorImageInfo images[8];
    for (int i = 0; i < vi->ntex; i++)
        texture_info(0, vi, i, &images[i], drw.tex_sc[0][i], drw.tex_wh[0][i]);
    extern uint32_t vk_view_gen;
    const uint64_t epoch = fpool_cur()->epoch;
    const uint64_t guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    const uint32_t mask = p->reuse_mask[0];
    const VkBuffer mv_buf = p->reuse_mvec[0] ? mvec_history_info().buffer : VK_NULL_HANDLE;
    const NvnShaderStage *ss = &st.program->stages[0];
    const unsigned set = (unsigned)(((uintptr_t)vi >> 4) ^ ((uintptr_t)vi >> 12)) & (VR_STAGE_CACHE_SETS - 1);
    VrStage0Ent *ways = vr_stage0_tab[set];
    int victim = -1;
    for (int w = 0; w < VR_STAGE_CACHE_WAYS; w++) {
        VrStage0Ent *e = &ways[w];
        if (e->epoch != epoch) {
            if (victim < 0) victim = w;
            continue;
        }
        if (e->vi != vi || e->layout != layout || e->sets != setc_gen || e->vgen != vk_view_gen ||
            e->guest != guest || e->serial != uub_serial || e->gpu != gw_gen ||
            e->mask != mask || e->ntex != vi->ntex || e->mvec_buf != mv_buf ||
            ((mask & 8) && e->pass != ps.serial) ||
            ((mask & 2) && (e->code != ss->code_addr || e->const_offset != ss->const_offset || e->const_size != ss->const_size)) ||
            ((mask & 1) && e->sbgen != sbuf_gen[0] && memcmp(e->sbuf, st.sbuf[0], sizeof e->sbuf)))
            continue;
        if (vi->ntex && !vr_vertex_images_match(e, images)) continue;
        uint32_t changed = 0;
        if (e->ugen != ubuf_gen[0]) {
            for (uint32_t m = mask >> 3; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                if (e->ubuf[i].addr != st.ubuf[0][i].addr || e->ubuf[i].size != st.ubuf[0][i].size)
                    changed |= 1u << i;
            }
        }
        if (changed & ~e->bindings.mask) continue;
        memcpy(dyn + *ndyn, e->offsets, sizeof *dyn * (size_t)e->n);
        if (changed && !vr_vertex_rebind(e, vi, changed, dyn + *ndyn)) {
            if (epoch != fpool_cur()->epoch || guest != __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED)) break;
            continue;
        }
        e->ugen = ubuf_gen[0];
        e->sbgen = sbuf_gen[0];
        *ndyn += e->n;
        if (prof) {
            stat_vr_stage0_hits++;
            if (changed) stat_vr_stage0_rebinds++;
        }
        return e->descriptor;
    }
    if (victim < 0) {
        victim = vr_stage0_rr[set];
        vr_stage0_rr[set] = (uint8_t)((victim + 1) & (VR_STAGE_CACHE_WAYS - 1));
    }
    VrStage0Ent *e = &ways[victim];
    e->bindings.mask = 0;
    e->n = 0;
    e->descriptor = vk_exec_stage_set(p->binds, p->set_idx[0], p->set_n[0], p->has_rscale[0], p->has_tint[0],
                                      layout, 0, vi, NULL, NULL, 0, 0, 0, images, e->offsets, &e->n, &e->bindings);
    e->vi = vi;
    e->layout = layout;
    e->mvec_buf = mv_buf;
    e->epoch = fpool_cur()->epoch;
    e->sets = setc_gen;
    e->vgen = vk_view_gen;
    e->guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    e->serial = uub_serial;
    e->gpu = gw_gen;
    e->list_gen = vr_list_gen;
    e->pass = ps.serial;
    e->ugen = ubuf_gen[0];
    e->sbgen = sbuf_gen[0];
    e->mask = mask;
    e->ntex = vi->ntex;
    e->code = ss->code_addr;
    e->const_offset = ss->const_offset;
    e->const_size = ss->const_size;
    if (mask & 1) memcpy(e->sbuf, st.sbuf[0], sizeof e->sbuf);
    for (uint32_t m = mask >> 3; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        e->ubuf[i] = st.ubuf[0][i];
    }
    if (vi->ntex) {
        memcpy(e->images, images, sizeof *images * (size_t)vi->ntex);
        memcpy(e->scales, drw.tex_sc[0], sizeof e->scales[0] * (size_t)vi->ntex);
    }
    memcpy(dyn + *ndyn, e->offsets, sizeof *dyn * (size_t)e->n);
    *ndyn += e->n;
    return e->descriptor;
}
