// Part of exec.c (D133): PC VR CPU render-thread draw-path fast paths.
// Included right after stage_set_reuse() in exec.c so all hot-path helpers inline into draw_() with zero call overhead.
//
// Components:
//  1. Consecutive-identical-state indexed draw fast path (BOTW sub-cell grass, flower, shadow, and model splits).
//  2. Frame-scoped 64-entry Stage 0 (vertex) and Stage 1 (fragment) descriptor-set caches with an O(1) generation-equality
//     fast path and cross-draw / cross-eye material reuse (zero atomics).
//  3. Same-pass fragment texture_info() memo avoiding redundant texture/sampler resolution across identical draws.
//  4. Per-slot vertex stream guest_fetch() memo avoiding repeated vdyn/gw/hc_ok page loops on unchanged vertex buffers.

// Stats counters declared near fast_draw in exec.c so vk_prof_stats() can report them.

// ------------------------------------------------------------------------------------ 1. Consecutive-draw fast path
static inline bool vr_fast_draw_try(CmdRec *r, bool indexed) {
    if (!indexed || !fast_draw.valid || (uint32_t)r->x[0] != fast_draw.mode || (uint32_t)r->x[1] != fast_draw.itype ||
        r->x[2] <= 6 || vr_draw_screen || vr_draw_marker || vr_draw_role || vr_draw_rune_test ||
        vr_draw_layer_draw != fast_draw.layer_draw || vr_draw_eye_tag != fast_draw.eye_tag ||
        vr_active_eye_tag != fast_draw.active_eye_tag || !ps.open || st.rt_dirty ||
        (oq_counting && oq_nrun < OQ_RUN && oq_on()) ||
        g_debug_frame || g_gpuprof_frame || profd || prof_enabled() ||
        vr_lens_is_polygon(vr_draw_layer_draw, r->x[3], r->x[2])) {
        fast_draw.valid = false;
        return false;
    }
    const uint32_t count = (uint32_t)r->x[2];
    const uint64_t iaddr = r->x[3];
    VkBuffer ib_buf = VK_NULL_HANDLE;
    VkDeviceSize ib_off = 0;
    if (iaddr % fast_draw.isz != 0 || !guest_fetch(iaddr, (uint64_t)count * fast_draw.isz, &ib_buf, &ib_off)) {
        fast_draw.valid = false;
        return false;
    }
    race_probe_note(iaddr, (uint64_t)count * fast_draw.isz, true);
    uint32_t first_idx = 0;
    VkDeviceSize bind_off = ib_off;
    if (ib_off % fast_draw.isz == 0 && (ib_off / fast_draw.isz) <= UINT32_MAX) {
        first_idx = (uint32_t)(ib_off / fast_draw.isz);
        bind_off = 0;
    }
    VkCommandBuffer cb = vk_cmd();
    if (dc.ibuf != ib_buf || dc.ioff != bind_off || dc.itype != (uint32_t)fast_draw.itype_vk) {
        rec_CmdBindIndexBuffer(cb, ib_buf, bind_off, fast_draw.itype_vk);
        dc.ibuf = ib_buf;
        dc.ioff = bind_off;
        dc.itype = fast_draw.itype_vk;
    }
    const int32_t base_vertex = (int32_t)r->x[4];
    const uint32_t base_inst = (uint32_t)r->x[5];
    const uint32_t inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
    rec_CmdDrawIndexed(cb, count, inst, first_idx, base_vertex, base_inst);
    fb_draws++;
    stat_draws++;
    draws_total++;
    barr.chunk_draws++;
    cum_draws++;
    if (++stat_fast_draws == 100000 || (stat_fast_draws % 1000000) == 0)
        LOG("[pc-vr] consecutive fast-draw hits: %llu / %llu draws (%.1f%%)\n",
            (unsigned long long)stat_fast_draws, (unsigned long long)draws_total,
            draws_total ? 100.0 * (double)stat_fast_draws / (double)draws_total : 0.0);
    return true;
}

static inline void vr_fast_draw_arm(CmdRec *r, Prog *pr, bool indexed, bool native, bool lens_draw, bool mvec_draw,
                                    bool has_mdp, int rt_cap_kind, int oq, bool ib_direct, bool all_vbuf_direct,
                                    bool diag_active, uint32_t mode, VkIndexType itype_vk, uint32_t count) {
    if (!pc_vr_enabled() || !indexed || !native || lens_draw || mvec_draw || has_mdp || rt_cap_kind ||
        pr->fi->hdr || pr->hdr || vk_hdr_game_enabled() || oq >= 0 || vr_draw_screen || vr_draw_marker ||
        vr_draw_role || vr_draw_rune_test || vr_draw_to_hud_image || vr_draw_to_hud_mask || vr_pass_to_eye >= 0 ||
        pr->vi->writes_gmem || pr->fi->writes_gmem || fbk.n || !ps.open || st.rt_dirty || !ib_direct ||
        !all_vbuf_direct || count <= 6 || g_debug_frame || g_gpuprof_frame || profd || diag_active || rtr_on() ||
        prof_enabled()) {
        fast_draw.valid = false;
        return;
    }
    const uint32_t ld = vr_draw_layer_draw;
    if (ld & (PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_PLACEMENT | PC_VR_LAYER_DRAW_DISPLAY |
              PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_LENS_HIDDEN)) {
        fast_draw.valid = false;
        return;
    }
    if (!vr_active_eye_tag && st.rt.ncolor == 1 && st.rt.color[0]) {
        const TexBackend *tb = (const TexBackend *)st.rt.color[0]->backend;
        if (!tb || tb == vr_eyes.final_backend || tb->vr_screen_capture) {
            fast_draw.valid = false;
            return;
        }
    }
    const uint32_t it = (uint32_t)r->x[1];
    if (it != 1 && it != 2) {
        fast_draw.valid = false;
        return;
    }
    fast_draw.valid = true;
    fast_draw.mode = mode;
    fast_draw.itype = it;
    fast_draw.isz = it == 1 ? 2u : 4u;
    fast_draw.itype_vk = itype_vk;
    fast_draw.layer_draw = ld;
    fast_draw.eye_tag = vr_draw_eye_tag;
    fast_draw.active_eye_tag = vr_active_eye_tag;
}

// ----------------------------------------------------------------------------- 2. Same-pass fragment texture_info memo
static struct {
    const ShaderInfo *fi;
    const void *tpool, *spool;
    uint64_t tgen, sgen, pass_serial, list_gen;
    uint32_t vgen;
    bool has_eye, blended, valid;
    struct { uint32_t gw, gh; float s; } sdw_fix;
} vr_ftex_memo;

static inline bool vr_ftex_memo_try(const ShaderInfo *fi) {
    if (!pc_vr_enabled() || !vr_ftex_memo.valid || fbk.n || ps.out || vr_draw_to_hud_image || vr_draw_to_hud_mask ||
        vr_backdrop_pictures_black || vr_draw_rune_test || g_cur_fs_hash == 0xe91b1fb6e1eb920bULL)
        return false;
    extern uint32_t vk_view_gen;
    if (vr_ftex_memo.fi == fi && vr_ftex_memo.pass_serial == ps.serial && vr_ftex_memo.list_gen == vr_list_gen &&
        vr_ftex_memo.tgen == tex_gen[1] && vr_ftex_memo.sgen == spool_gen && vr_ftex_memo.tpool == st.tpool &&
        vr_ftex_memo.spool == st.spool && vr_ftex_memo.vgen == vk_view_gen &&
        vr_ftex_memo.has_eye == (vr_draw_eye_tag != 0) &&
        vr_ftex_memo.blended == ((st.color_state[0] & 1) != 0)) {
        drw.sdw_fix.gw = vr_ftex_memo.sdw_fix.gw;
        drw.sdw_fix.gh = vr_ftex_memo.sdw_fix.gh;
        drw.sdw_fix.s = vr_ftex_memo.sdw_fix.s;
        stat_vr_ftex_hits++;
        return true;
    }
    return false;
}

static inline void vr_ftex_memo_store(const ShaderInfo *fi) {
    if (!pc_vr_enabled() || fbk.n || ps.out || vr_draw_to_hud_image || vr_draw_to_hud_mask ||
        vr_backdrop_pictures_black || vr_draw_rune_test || g_cur_fs_hash == 0xe91b1fb6e1eb920bULL || fi->ntex > 64) {
        vr_ftex_memo.valid = false;
        return;
    }
    extern uint32_t vk_view_gen;
    vr_ftex_memo.fi = fi;
    vr_ftex_memo.tpool = st.tpool;
    vr_ftex_memo.spool = st.spool;
    vr_ftex_memo.tgen = tex_gen[1];
    vr_ftex_memo.sgen = spool_gen;
    vr_ftex_memo.pass_serial = ps.serial;
    vr_ftex_memo.list_gen = vr_list_gen;
    vr_ftex_memo.vgen = vk_view_gen;
    vr_ftex_memo.has_eye = vr_draw_eye_tag != 0;
    vr_ftex_memo.blended = (st.color_state[0] & 1) != 0;
    vr_ftex_memo.sdw_fix.gw = drw.sdw_fix.gw;
    vr_ftex_memo.sdw_fix.gh = drw.sdw_fix.gh;
    vr_ftex_memo.sdw_fix.s = drw.sdw_fix.s;
    vr_ftex_memo.valid = true;
}

// ---------------------------------------------------------------------- 3. Frame-scoped Stage 0 & Stage 1 set caches
#define VR_STAGE_CACHE_SETS 64
#define VR_STAGE_CACHE_WAYS 2

typedef struct {
    const ShaderInfo *vi;
    VkDescriptorSetLayout layout;
    VkBuffer mvec_buf;
    const void *tpool, *spool;
    uint64_t epoch, sets, guest, serial, gpu, list_gen;
    uint64_t ugen, sbgen, tgen, sgen;
    uint64_t code;
    uint32_t vgen, const_offset, const_size, mask;
    int ntex, n;
    Range ubuf[18], sbuf[16];
    uint64_t tex_h[8];
    VkDescriptorSet descriptor;
    uint32_t offsets[32];
} VrStage0Ent;
static VrStage0Ent vr_stage0_tab[VR_STAGE_CACHE_SETS][VR_STAGE_CACHE_WAYS];
static uint8_t vr_stage0_rr[VR_STAGE_CACHE_SETS];

static inline VkDescriptorSet vr_stage0_set(Prog *p, VkDescriptorSetLayout layout, ShaderInfo *vi,
                                            uint32_t *dyn, int *ndyn) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL || getenv("SAVAGEWIND_PC_VR_NO_STAGE_CACHE") != NULL;
    if (!pc_vr_enabled() || off || !p->reuse_stage[0] || vi->uses_gmem || vi->writes_gmem ||
        vi->ntex < 0 || vi->ntex > 8 || !st.program || vr_world_hud.active || vr_draw_field_cloud ||
        vr_draw_rune_test || drw.up_fix.sx > 0 || drw.capture_tex || ps.out || vr_draw_to_hud_image || vr_draw_screen ||
        hud_scope.kind || fbk.n || rtr_on())
        return stage_set(p, layout, 0, 0, vi, NULL, NULL, 0, 0, 0, NULL, dyn, ndyn);
    stat_vr_stage0_calls++;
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
        if (e->vi == vi && e->layout == layout && e->sets == setc_gen && e->vgen == vk_view_gen &&
            e->guest == guest && e->serial == uub_serial && e->gpu == gw_gen && (!vi->ntex || e->list_gen == vr_list_gen) &&
            e->mask == mask && e->ntex == vi->ntex && e->mvec_buf == mv_buf) {
            bool same = true;
            if (e->ugen == ubuf_gen[0] && e->sbgen == sbuf_gen[0] &&
                (!vi->ntex || (e->tgen == tex_gen[0] && e->sgen == spool_gen && e->tpool == st.tpool && e->spool == st.spool)) &&
                (!(mask & 2) || (e->code == ss->code_addr && e->const_offset == ss->const_offset && e->const_size == ss->const_size))) {
                // O(1) generation-equality hit: zero buffer/texture comparisons needed.
            } else {
                if (mask & 1) same = !memcmp(e->sbuf, st.sbuf[0], sizeof e->sbuf);
                if (same && (mask & 2))
                    same = e->code == ss->code_addr && e->const_offset == ss->const_offset && e->const_size == ss->const_size;
                for (uint32_t m = mask >> 3; same && m; m &= m - 1) {
                    const unsigned i = (unsigned)__builtin_ctz(m);
                    same = e->ubuf[i].addr == st.ubuf[0][i].addr && e->ubuf[i].size == st.ubuf[0][i].size;
                }
                if (same && vi->ntex > 0) {
                    same = e->tpool == st.tpool && e->spool == st.spool;
                    for (int i = 0; same && i < vi->ntex; i++) {
                        const int tslot = ((int)vi->tex[i].handle_offset - 0x20) / 8;
                        const uint64_t h = (tslot >= 0 && tslot < 32) ? st.tex[0][tslot] : 0;
                        same = e->tex_h[i] == h;
                    }
                }
                if (same) {
                    e->ugen = ubuf_gen[0];
                    e->sbgen = sbuf_gen[0];
                    if (vi->ntex > 0) { e->tgen = tex_gen[0]; e->sgen = spool_gen; }
                }
            }
            if (same) {
                stat_vr_stage0_hits++;
                if (dyn && ndyn && e->n) {
                    memcpy(dyn + *ndyn, e->offsets, sizeof e->offsets[0] * (size_t)e->n);
                    *ndyn += e->n;
                }
                return e->descriptor;
            }
        }
    }
    if (victim < 0) {
        victim = vr_stage0_rr[set];
        vr_stage0_rr[set] = (uint8_t)((victim + 1) & (VR_STAGE_CACHE_WAYS - 1));
    }
    VrStage0Ent *e = &ways[victim];
    uint32_t offsets[32];
    int n = 0;
    VkDescriptorSet ds = stage_set(p, layout, 0, 0, vi, NULL, NULL, 0, 0, 0, NULL, offsets, &n);
    e->vi = vi;
    e->layout = layout;
    e->mvec_buf = mv_buf;
    e->tpool = st.tpool;
    e->spool = st.spool;
    e->epoch = fpool_cur()->epoch;
    e->sets = setc_gen;
    e->vgen = vk_view_gen;
    e->guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    e->serial = uub_serial;
    e->gpu = gw_gen;
    e->list_gen = vr_list_gen;
    e->ugen = ubuf_gen[0];
    e->sbgen = sbuf_gen[0];
    e->tgen = tex_gen[0];
    e->sgen = spool_gen;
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
    for (int i = 0; i < vi->ntex; i++) {
        const int tslot = ((int)vi->tex[i].handle_offset - 0x20) / 8;
        e->tex_h[i] = (tslot >= 0 && tslot < 32) ? st.tex[0][tslot] : 0;
    }
    e->descriptor = ds;
    e->n = n;
    if (n) {
        memcpy(e->offsets, offsets, sizeof offsets[0] * (size_t)n);
        if (dyn && ndyn) {
            memcpy(dyn + *ndyn, offsets, sizeof offsets[0] * (size_t)n);
            *ndyn += n;
        }
    }
    return ds;
}

typedef struct {
    const ShaderInfo *si;
    VkDescriptorSetLayout layout;
    const void *tpool, *spool;
    uint64_t epoch, sets, guest, serial, gpu, pass_serial, list_gen;
    uint64_t ugen, sbgen, tgen, sgen;
    uint64_t code;
    uint32_t vgen, const_offset, const_size, mask;
    int ntex, n;
    bool has_eye;
    Range ubuf[18], sbuf[16];
    float row[4], tint[8], scales[64][2];
    VkDescriptorImageInfo images[64];
    VkDescriptorSet descriptor;
    uint32_t offsets[32];
} VrStage1Ent;
static VrStage1Ent vr_stage1_tab[VR_STAGE_CACHE_SETS][VR_STAGE_CACHE_WAYS];
static uint8_t vr_stage1_rr[VR_STAGE_CACHE_SETS];

static inline VkDescriptorSet vr_stage1_set(Prog *p, VkDescriptorSetLayout layout, ShaderInfo *si,
                                            const float *rscale_row0, const float tint[8],
                                            const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL || getenv("SAVAGEWIND_PC_VR_NO_STAGE_CACHE") != NULL;
    if (!pc_vr_enabled() || off || !p->reuse_stage[1] || si->uses_gmem || si->writes_gmem ||
        si->ntex < 0 || si->ntex > 64 || !pre_ii || !rscale_row0 || !tint || !st.program ||
        drw.sdw_fix.s > 1 || drw.up_fix.sx > 0 || drw.fxaa_off || vr_draw_rune_test || fbk.n)
        return stage_set_reuse(p, layout, 1, 1, si, rscale_row0, tint, 0, 0, 0, pre_ii, dyn, ndyn);
    stat_vr_stage1_calls++;
    extern uint32_t vk_view_gen;
    const uint64_t epoch = fpool_cur()->epoch;
    const uint64_t guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    const uint32_t mask = p->reuse_mask[1];
    const NvnShaderStage *ss = &st.program->stages[1];
    const bool has_eye = vr_draw_eye_tag != 0;
    const unsigned set = (unsigned)(((uintptr_t)si >> 4) ^ ((uintptr_t)si >> 12)) & (VR_STAGE_CACHE_SETS - 1);
    VrStage1Ent *ways = vr_stage1_tab[set];
    int victim = -1;
    for (int w = 0; w < VR_STAGE_CACHE_WAYS; w++) {
        VrStage1Ent *e = &ways[w];
        if (e->epoch != epoch) {
            if (victim < 0) victim = w;
            continue;
        }
        if (e->si == si && e->layout == layout && e->sets == setc_gen && e->vgen == vk_view_gen &&
            e->guest == guest && e->serial == uub_serial && e->gpu == gw_gen && e->mask == mask && e->ntex == si->ntex &&
            !memcmp(e->row, rscale_row0, sizeof e->row) && !memcmp(e->tint, tint, sizeof e->tint)) {
            bool same = true;
            if (e->pass_serial == ps.serial && e->list_gen == vr_list_gen && e->has_eye == has_eye &&
                e->ugen == ubuf_gen[1] && e->sbgen == sbuf_gen[1] && e->tgen == tex_gen[1] && e->sgen == spool_gen &&
                e->tpool == st.tpool && e->spool == st.spool &&
                (!(mask & 2) || (e->code == ss->code_addr && e->const_offset == ss->const_offset && e->const_size == ss->const_size))) {
                // O(1) same-pass generation-equality hit: zero image/scale/UBO memcmp needed.
            } else {
                if (mask & 1) same = !memcmp(e->sbuf, st.sbuf[1], sizeof e->sbuf);
                if (same && (mask & 2))
                    same = e->code == ss->code_addr && e->const_offset == ss->const_offset && e->const_size == ss->const_size;
                for (uint32_t m = mask >> 3; same && m; m &= m - 1) {
                    const unsigned i = (unsigned)__builtin_ctz(m);
                    same = e->ubuf[i].addr == st.ubuf[1][i].addr && e->ubuf[i].size == st.ubuf[1][i].size;
                }
                if (same && si->ntex > 0) {
                    same = !memcmp(e->images, pre_ii, sizeof *pre_ii * (size_t)si->ntex) &&
                           !memcmp(e->scales, drw.tex_sc[1], sizeof e->scales[0] * (size_t)si->ntex);
                }
                if (same) {
                    e->pass_serial = ps.serial;
                    e->list_gen = vr_list_gen;
                    e->has_eye = has_eye;
                    e->ugen = ubuf_gen[1];
                    e->sbgen = sbuf_gen[1];
                    e->tgen = tex_gen[1];
                    e->sgen = spool_gen;
                    e->tpool = st.tpool;
                    e->spool = st.spool;
                }
            }
            if (same) {
                stat_vr_stage1_hits++;
                if (dyn && ndyn && e->n) {
                    memcpy(dyn + *ndyn, e->offsets, sizeof e->offsets[0] * (size_t)e->n);
                    *ndyn += e->n;
                }
                return e->descriptor;
            }
        }
    }
    if (victim < 0) {
        victim = vr_stage1_rr[set];
        vr_stage1_rr[set] = (uint8_t)((victim + 1) & (VR_STAGE_CACHE_WAYS - 1));
    }
    VrStage1Ent *e = &ways[victim];
    uint32_t offsets[32];
    int n = 0;
    VkDescriptorSet ds = stage_set(p, layout, 1, 1, si, rscale_row0, tint, 0, 0, 0, pre_ii, offsets, &n);
    e->si = si;
    e->layout = layout;
    e->tpool = st.tpool;
    e->spool = st.spool;
    e->epoch = fpool_cur()->epoch;
    e->sets = setc_gen;
    e->vgen = vk_view_gen;
    e->guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    e->serial = uub_serial;
    e->gpu = gw_gen;
    e->pass_serial = ps.serial;
    e->list_gen = vr_list_gen;
    e->has_eye = has_eye;
    e->ugen = ubuf_gen[1];
    e->sbgen = sbuf_gen[1];
    e->tgen = tex_gen[1];
    e->sgen = spool_gen;
    e->mask = mask;
    e->ntex = si->ntex;
    e->code = ss->code_addr;
    e->const_offset = ss->const_offset;
    e->const_size = ss->const_size;
    if (mask & 1) memcpy(e->sbuf, st.sbuf[1], sizeof e->sbuf);
    for (uint32_t m = mask >> 3; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        e->ubuf[i] = st.ubuf[1][i];
    }
    memcpy(e->row, rscale_row0, sizeof e->row);
    memcpy(e->tint, tint, sizeof e->tint);
    if (si->ntex > 0) {
        memcpy(e->images, pre_ii, sizeof *pre_ii * (size_t)si->ntex);
        memcpy(e->scales, drw.tex_sc[1], sizeof e->scales[0] * (size_t)si->ntex);
    }
    e->descriptor = ds;
    e->n = n;
    if (n) {
        memcpy(e->offsets, offsets, sizeof offsets[0] * (size_t)n);
        if (dyn && ndyn) {
            memcpy(dyn + *ndyn, offsets, sizeof offsets[0] * (size_t)n);
            *ndyn += n;
        }
    }
    return ds;
}

// ------------------------------------------------------------------------- 4. Per-slot vertex stream resolution memo
static struct {
    uint64_t slot_gen, hc_gen, addr, size;
    uint32_t gw_gen;
    int vdyn_marked;
    VkBuffer buf;
    VkDeviceSize off;
} vr_vbuf_res[16];

static inline bool vr_vbuf_res_lookup(int slot, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (!pc_vr_enabled() || ps.out || barr.chunk_hold || (unsigned)slot >= 16) return false;
    const __typeof__(vr_vbuf_res[0]) *e = &vr_vbuf_res[slot];
    if (e->buf && e->slot_gen == vbuf_slot_gen[slot] && e->hc_gen == hc_list_gen && e->gw_gen == gw_gen &&
        e->vdyn_marked == atomic_load_explicit(&vdyn_marked, memory_order_relaxed) &&
        e->addr == addr && e->size == size) {
        *buf = e->buf;
        *off = e->off;
        stat_vr_vbuf_hits++;
        return true;
    }
    return false;
}

static inline void vr_vbuf_res_store(int slot, uint64_t addr, uint64_t size, VkBuffer buf, VkDeviceSize off) {
    if (!pc_vr_enabled() || ps.out || barr.chunk_hold || (unsigned)slot >= 16 ||
        (size <= VDYN_COPY_MAX && vdyn_hit(addr, size))) return;
    vr_vbuf_res[slot] = (__typeof__(vr_vbuf_res[0])){
        .slot_gen = vbuf_slot_gen[slot],
        .hc_gen = hc_list_gen,
        .addr = addr,
        .size = size,
        .gw_gen = gw_gen,
        .vdyn_marked = atomic_load_explicit(&vdyn_marked, memory_order_relaxed),
        .buf = buf,
        .off = off,
    };
}

static inline void vr_exec_fast_reset(void) {
    fast_draw.valid = false;
    vr_ftex_memo.valid = false;
    memset(vr_stage0_tab, 0, sizeof vr_stage0_tab);
    memset(vr_stage1_tab, 0, sizeof vr_stage1_tab);
    memset(vr_vbuf_res, 0, sizeof vr_vbuf_res);
}
