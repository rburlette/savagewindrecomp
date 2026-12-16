// Part of exec.c (D133): PC VR CPU render-thread draw-path fast paths.
// Included right after stage_set_reuse() in exec.c so all hot-path helpers inline into draw_() with zero call overhead.
//
// Components (kept compact at ~380 KB total static footprint so P-core 1.25 MB L2 stays hot for guest memory & command lists):
//  0. Per-slot vertex stream guest_fetch() memo + submission-cached ZERO_BINDING ({0,0,0,1}) vertex span.
//  1. Consecutive-identical-state indexed draw fast path supporting per-object dynamic UBOs, direct VBO switches,
//     ZERO_BINDING, motion vectors, reactive-mask draws, 6-index billboards/light-shafts, and terrain feedback loops.
//  2. Exact memcmp-backed 8-bit interned (pass, vertex-layout, raster/blend) IDs + compact 32 KB cross-material
//     program & pipeline memos so Material A -> B -> A switches across passes, eyes, and frames skip ShaderKey /
//     get_program and 700-byte PipeKey build/hash/pipe_tab L3 probes.
//  3. Dirty-bit dynamic Vulkan state & viewport/scissor skip for unchanged in-pass draws (0 KB static tables).
//  4. 1-slot L1 generation-equality fragment texture_info() front-filter backed by a compact 28.5 KB (32x2, ntex<=8)
//     same-pass multi-material victim cache on material switches.
//  5. Frame-scoped Stage 0 (64x2, 144 KB) and collision-free Stage 1 (64x2, ntex<=16, 196 KB) descriptor-set caches.

#include "vr_vs_dyn.h"
VrDynUboBindings vr_last_dyn_ubo[2];

#ifndef VR_DYN_STATE
#define VR_DYN_STATE   1u
#define VR_DYN_VP_SC   2u
#define VR_KEY_VLAYOUT 4u
#define VR_KEY_RBLEND  8u
#endif

// ------------------------------------------------ 0. Per-slot vertex stream memo & submission-cached ZERO_BINDING span
static struct {
    uint64_t slot_gen, hc_gen, addr, size;
    uint32_t gw_gen;
    int vdyn_marked;
    VkBuffer buf;
    VkDeviceSize off;
} vr_vbuf_res[16];

static uint64_t vr_zero_vbuf_seq;
static VkSpan vr_zero_vbuf_sp;

static inline VkSpan vr_zero_vbuf_span(void) {
    if (vr_zero_vbuf_seq != vr_frame_seq()) {
        static const float zero[4] = {0, 0, 0, 1};
        vr_zero_vbuf_sp = vk_transient_copy(zero, 16, 16);
        vr_zero_vbuf_seq = vr_frame_seq();
    }
    return vr_zero_vbuf_sp;
}

static inline bool vr_vbuf_res_lookup(int slot, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (!pc_vr_enabled() || ps.out || barr.chunk_hold || (unsigned)slot >= 16) return false;
    const __typeof__(vr_vbuf_res[0]) *e = &vr_vbuf_res[slot];
    if (e->buf && e->slot_gen == vbuf_slot_gen[slot] && e->hc_gen == hc_list_gen && e->gw_gen == gw_gen &&
        e->vdyn_marked == vdyn_marked_count() &&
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
        vdyn_may_copy(addr, size)) return;
    vr_vbuf_res[slot] = (__typeof__(vr_vbuf_res[0])){
        .slot_gen = vbuf_slot_gen[slot],
        .hc_gen = hc_list_gen,
        .addr = addr,
        .size = size,
        .gw_gen = gw_gen,
        .vdyn_marked = vdyn_marked_count(),
        .buf = buf,
        .off = off,
    };
}

// ------------------------------------------------------------------------------------ 1. Consecutive-draw fast path
static struct {
    ShaderInfo *vi, *fi;
    const ShaderInfo *mvec_vi;
    VkPipelineLayout layout;
    uint64_t fpool_epoch;
    uint32_t gw_gen;
    uint16_t used_streams, static_vbuf_mask;
    uint16_t static_ubuf_mask[2];
    VrDynUboBindings dyn_bind[2];
    bool has_mdp, mvec_draw, mvec_masked, in_mvec_pass, short_quad, is_terrain_fb;
    uint8_t mvec_flags, mvec_ninst;
    uint8_t fbk_loop_mask, fbk_loop_count, color_write_mask;
    uint16_t mvec_vs_streams, mvec_cb_mask;
    uint64_t mvec_pkey, mvec_skey;
    MvecInst mvec_in[MVEC_INST];
} vr_fast_ext;

// Re-registering a sampler changes resolved descriptors without rebinding the pool.
static inline uint32_t vr_sampler_generation(void) {
    return st.spool ? __atomic_load_n(&st.spool->sampler_gen, __ATOMIC_ACQUIRE) : 0;
}

static inline void vr_emit_feedback_loop_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &mb,
    };
    rec_CmdPipelineBarrier2(cb, &di);
    ps.color_unsynced = pass_color_unsynced_other = 0;
    fb_or_state = 0;
    stat_feedback_barriers++;
}

static uint32_t vr_fast_sampler_gen;
static bool vr_stage1_had_sdw_fix;
static inline void vr_fast_bind_sets(VkCommandBuffer cb, uint8_t rebind_mask, const uint32_t *new_dyn) {
    const uint32_t n_vs_dyn = (uint32_t)__builtin_popcount(vr_fast_ext.dyn_bind[0].mask);
    if (OPT_ON(SET_BIND_ONE) && dc.ndyn0 == n_vs_dyn && dc.ndyn0 <= dc.ndyn && rebind_mask != 3u) {
        if (rebind_mask == 1u)
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dc.layout, 0, 1, &dc.sets[0], dc.ndyn0, new_dyn);
        else
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dc.layout, 1, 1, &dc.sets[1],
                                      dc.ndyn - dc.ndyn0, new_dyn + dc.ndyn0);
    } else {
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dc.layout, 0, 2, dc.sets, dc.ndyn, new_dyn);
    }
}

static inline bool vr_fast_draw_try(CmdRec *r, bool indexed) {
    if (!indexed || !fast_draw.valid || dc.epoch != dyn_epoch || dc.layout != vr_fast_ext.layout ||
        vr_fast_sampler_gen != vr_sampler_generation() ||
        (uint32_t)r->x[0] != fast_draw.mode || (uint32_t)r->x[1] != fast_draw.itype ||
        r->x[2] == 0 || r->x[2] > UINT32_MAX ||
        (vr_fast_ext.in_mvec_pass && ((r->x[2] <= 6) != vr_fast_ext.short_quad)) ||
        vr_draw_screen || vr_draw_marker || vr_draw_role || vr_draw_rune_test ||
        vr_draw_layer_draw != fast_draw.layer_draw || vr_draw_eye_tag != fast_draw.eye_tag ||
        vr_active_eye_tag != fast_draw.active_eye_tag || !ps.open || st.rt_dirty ||
        (vr_fast_ext.fbk_loop_mask && (ps.feedback & vr_fast_ext.fbk_loop_mask) != vr_fast_ext.fbk_loop_mask) ||
        vr_fast_ext.gw_gen != gw_gen || vr_fast_ext.fpool_epoch != fpool_cur()->epoch ||
        (fast_draw.ubuf0_dirty & vr_fast_ext.static_ubuf_mask[0]) != 0 ||
        ((fast_draw.ubuf1_dirty & vr_fast_ext.static_ubuf_mask[1]) |
         (fast_draw.vbuf_dirty & vr_fast_ext.static_vbuf_mask)) != 0 ||
        (oq_counting && oq_nrun < OQ_RUN && oq_on()) ||
        g_debug_frame || g_gpuprof_frame || profd || prof_enabled() ||
        vr_lens_is_polygon(vr_draw_layer_draw, r->x[3], r->x[2])) {
        fast_draw.valid = false;
        return false;
    }

    const uint16_t udirty0 = fast_draw.ubuf0_dirty & vr_fast_ext.dyn_bind[0].mask;
    const uint16_t udirty1 = fast_draw.ubuf1_dirty & vr_fast_ext.dyn_bind[1].mask;
    uint32_t new_dyn[32];
    uint8_t rebind_sets = 0;
    if (udirty0 || udirty1) {
        const uint32_t cbufs[6] = {(uint32_t)udirty0 << 3, (uint32_t)udirty1 << 3, 0, 0, 0, 0};
        gw_check(cbufs, false, 0, 0);
        const unsigned n_vs_dyn = (unsigned)__builtin_popcount(vr_fast_ext.dyn_bind[0].mask);
        const unsigned n_fs_dyn = (unsigned)__builtin_popcount(vr_fast_ext.dyn_bind[1].mask);
        if (!fast_draw.valid || !ps.open || st.rt_dirty || dc.epoch != dyn_epoch ||
            vr_fast_ext.gw_gen != gw_gen || vr_fast_ext.fpool_epoch != fpool_cur()->epoch ||
            dc.ndyn > 32 || n_vs_dyn + n_fs_dyn > dc.ndyn) {
            fast_draw.valid = false;
            return false;
        }
        memcpy(new_dyn, dc.dyn, (size_t)dc.ndyn * sizeof new_dyn[0]);
        drw.hud_clip = drw.hud_cut = false;
        drw.capture_tex = NULL;
        for (int stage = 0; stage < 2; stage++) {
            const uint16_t udirty = stage == 0 ? udirty0 : udirty1;
            const uint16_t dyn_mask = vr_fast_ext.dyn_bind[stage].mask;
            const unsigned base_idx = stage == 0 ? 0u : n_vs_dyn;
            ShaderInfo *si = stage == 0 ? vr_fast_ext.vi : vr_fast_ext.fi;
            for (uint32_t m = udirty; m; m &= m - 1) {
                const unsigned slot = (unsigned)__builtin_ctz(m);
                const VkDescriptorBufferInfo b = cbuf_info(stage, si, (int)slot + 3, 0, 0, 0);
                if (drw.hud_clip || drw.hud_cut ||
                    b.buffer != vr_fast_ext.dyn_bind[stage].buf[slot] ||
                    b.range != vr_fast_ext.dyn_bind[stage].range[slot] ||
                    b.offset > UINT32_MAX ||
                    vr_fast_ext.fpool_epoch != fpool_cur()->epoch) {
                    drw.hud_clip = drw.hud_cut = false;
                    fast_draw.valid = false;
                    return false;
                }
                const unsigned dyn_idx = base_idx + (unsigned)__builtin_popcount(dyn_mask & ((1u << slot) - 1u));
                if (dyn_idx >= dc.ndyn) {
                    fast_draw.valid = false;
                    return false;
                }
                if (new_dyn[dyn_idx] != (uint32_t)b.offset) {
                    new_dyn[dyn_idx] = (uint32_t)b.offset;
                    rebind_sets |= (uint8_t)(1u << stage);
                }
            }
        }
    }

    const uint16_t vdirty_used = fast_draw.vbuf_dirty & vr_fast_ext.used_streams;
    VkBuffer new_vbuf[16];
    VkDeviceSize new_voff[16];
    uint32_t vfetched = 0;
    if (vdirty_used) {
        for (uint32_t m = vdirty_used; m; m &= m - 1) {
            const int s = __builtin_ctz(m);
            const Range v = st.vbuf[s];
            if (!v.addr || !v.size) {
                fast_draw.valid = false;
                return false;
            }
            if (!vr_vbuf_res_lookup(s, v.addr, v.size, &new_vbuf[s], &new_voff[s])) {
                if (!guest_fetch(v.addr, v.size, &new_vbuf[s], &new_voff[s])) {
                    fast_draw.valid = false;
                    return false;
                }
                vr_vbuf_res_store(s, v.addr, v.size, new_vbuf[s], new_voff[s]);
                vfetched |= 1u << s;
            }
        }
    }

    const uint32_t count = (uint32_t)r->x[2];
    const uint64_t iaddr = r->x[3];
    VkBuffer ib_buf = VK_NULL_HANDLE;
    VkDeviceSize ib_off = 0;
    if (iaddr % fast_draw.isz != 0 || !guest_fetch(iaddr, (uint64_t)count * fast_draw.isz, &ib_buf, &ib_off)) {
        fast_draw.valid = false;
        return false;
    }

    MvecDrawIn *mdp = NULL;
    if (vr_fast_ext.has_mdp) {
        mdp = mvec_draw_begin(renderer_present_count());
        if (!mdp) {
            fast_draw.valid = false;
            return false;
        }
        if (fast_draw.vbuf_dirty & vr_fast_ext.mvec_vs_streams) {
            uint64_t skey = 0;
            uint8_t ninst = 0;
            for (uint32_t m = vr_fast_ext.mvec_vs_streams; m; m &= m - 1) {
                const int s = __builtin_ctz(m);
                if (s >= st.nstream || !st.vbuf[s].addr) continue;
                if (!st.stream[s][1]) skey = mvec_mix(skey, st.vbuf[s].addr);
                else if (ninst < MVEC_INST)
                    vr_fast_ext.mvec_in[ninst++] = (MvecInst){
                        st.vbuf[s].addr, st.vbuf[s].size, st.stream[s][0], st.stream[s][1], (uint32_t)s, 0};
            }
            vr_fast_ext.mvec_skey = skey;
            vr_fast_ext.mvec_ninst = ninst;
        }
    }

    fast_draw.ubuf0_dirty = 0;
    fast_draw.ubuf1_dirty = 0;
    fast_draw.vbuf_dirty = 0;

    for (uint32_t m = vfetched; m; m &= m - 1) {
        const int s = __builtin_ctz(m);
        race_probe_note(st.vbuf[s].addr, st.vbuf[s].size, false);
    }
    race_probe_note(iaddr, (uint64_t)count * fast_draw.isz, true);

    const int32_t base_vertex = (int32_t)r->x[4];
    const uint32_t base_inst = (uint32_t)r->x[5];
    const uint32_t inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;

    VkCommandBuffer cb = vk_cmd();
    uint64_t fb_key = 2;
    if (vr_fast_ext.fbk_loop_mask) {
        if (vr_fast_ext.is_terrain_fb) fb_key = fb_or_key(0);
        const int fb_mode = OPT_VAL(FB_BARRIER);
        const uint8_t unsynced = fb_mode == 1 ? ps.color_unsynced
                               : fb_mode == 2 ? pass_color_unsynced_other
                               : fb_mode == 3 ? (uint8_t)(pass_color_unsynced_other |
                                                          ((fb_or_state & 1) && fb_or_state == fb_key ? 0 : ps.color_unsynced))
                                              : 0;
        if (unsynced & vr_fast_ext.fbk_loop_mask) vr_emit_feedback_loop_barrier(cb);
        stat_feedback_loops += vr_fast_ext.fbk_loop_count;
    }
    if (vr_fast_ext.mvec_masked) mvec_masked();
    if (rebind_sets) {
        vr_fast_bind_sets(cb, rebind_sets, new_dyn);
        memcpy(dc.dyn, new_dyn, (size_t)dc.ndyn * sizeof new_dyn[0]);
    }
    if (mdp) {
        const ShaderInfo *mvi = vr_fast_ext.mvec_vi;
        mdp->h.iaddr = iaddr;
        mdp->h.first = 0;
        mdp->h.base_vertex = base_vertex;
        mdp->h.ncb = 0;
        mdp->h.ninst = vr_fast_ext.mvec_ninst;
        mdp->h.skey = vr_fast_ext.mvec_skey;
        mdp->h.gen = mvec_mix(__atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED), uub_serial);
        mdp->h.pkey = vr_fast_ext.mvec_pkey;
        mdp->h.vi = mvi;
        mdp->h.count = count;
        mdp->h.base_inst = base_inst;
        mdp->h.inst = inst;
        mdp->h.flags = vr_fast_ext.mvec_flags;
        if (vr_fast_ext.mvec_ninst)
            memcpy(mdp->in, vr_fast_ext.mvec_in, sizeof mdp->in[0] * vr_fast_ext.mvec_ninst);
        for (uint32_t m = vr_fast_ext.mvec_cb_mask; m && mdp->h.ncb < MVEC_CB; m &= m - 1) {
            const int slot = __builtin_ctz(m);
            const int k = 3 + slot;
            const Range u = st.ubuf[0][slot];
            if (!u.addr) continue;
            uint64_t size = mvi->cbuf_size[k] ? mvi->cbuf_size[k] : 256;
            if ((mvi->cbuf_dynamic & (1u << k)) && u.size) size = u.size > 0x10000 ? 0x10000 : u.size;
            if (size > u.size && u.size) size = u.size;
            mdp->cb[mdp->h.ncb++] = (MvecCb){u.addr, (uint32_t)size, (uint8_t)k, {0}};
        }
        const uint32_t mvec_seq = mvec_draw_commit();
        if (vr_fast_ext.mvec_draw) rec_CmdPushConstantsMvec(cb, dc.layout, mvec_seq);
    }

    uint32_t first_idx = 0;
    VkDeviceSize bind_off = ib_off;
    if (OPT_ON(IB_FIRST_INDEX) && ib_off % fast_draw.isz == 0 && (ib_off / fast_draw.isz) + count <= 0x7FFFFFFFu) {
        first_idx = (uint32_t)(ib_off / fast_draw.isz);
        bind_off = 0;
    }
    if (dc.ibuf != ib_buf || dc.ioff != bind_off || dc.itype != (uint32_t)fast_draw.itype_vk) {
        rec_CmdBindIndexBuffer(cb, ib_buf, bind_off, fast_draw.itype_vk);
        dc.ibuf = ib_buf;
        dc.ioff = bind_off;
        dc.itype = fast_draw.itype_vk;
    }
    if (vdirty_used) {
        uint32_t vbind = 0;
        for (uint32_t m = vdirty_used; m; m &= m - 1) {
            const int s = __builtin_ctz(m);
            if (dc.vbuf[s] != new_vbuf[s] || dc.voff[s] != new_voff[s]) {
                dc.vbuf[s] = new_vbuf[s];
                dc.voff[s] = new_voff[s];
                vbind |= 1u << s;
            }
        }
        while (vbind) {
            const int first_s = __builtin_ctz(vbind);
            int end_s = first_s;
            while ((vbind >> end_s) & 1u) end_s++;
            const uint32_t run = (uint32_t)(end_s - first_s);
            rec_CmdBindVertexBuffers(cb, (uint32_t)first_s, run, &new_vbuf[first_s], &new_voff[first_s]);
            vbind &= ~(((1u << run) - 1u) << first_s);
        }
    }
    rec_CmdDrawIndexed(cb, count, inst, first_idx, base_vertex, base_inst);
    ps.color_unsynced |= vr_fast_ext.color_write_mask;
    if (vr_fast_ext.fbk_loop_mask) {
        if (ps.color_unsynced) fb_or_state = !fb_or_state || fb_or_state == fb_key ? fb_key : 2;
    } else {
        pass_color_unsynced_other |= vr_fast_ext.color_write_mask;
    }
    fb_draws++;
    stat_draws++;
    draws_total++;
    barr.chunk_draws++;
    cum_draws++;
    if (++stat_fast_draws == 100000 || (stat_fast_draws % 1000000) == 0)
        LOG("[pc-vr] consecutive fast-draw hits: %llu / %llu draws (%.1f%%)\n",
            (unsigned long long)stat_fast_draws, (unsigned long long)draws_total,
            draws_total ? 100.0 * (double)stat_fast_draws / (double)draws_total : 0.0);
    vr_maybe_split_pass();
    return true;
}

static inline void vr_fast_draw_arm(CmdRec *r, Prog *pr, const ShaderInfo *base_vi, uint32_t pipe_used_streams,
                                    bool indexed, bool native, bool lens_draw, bool mvec_draw, bool has_mdp,
                                    bool mvec_masked_draw, bool special_disarm,
                                    uint64_t mvec_pkey, uint64_t mvec_skey, uint16_t mvec_vs_streams,
                                    uint8_t mvec_flags, uint8_t mvec_ninst, const MvecInst *mvec_in,
                                    int rt_cap_kind, int oq, bool ib_direct, bool all_vbuf_direct,
                                    bool diag_active, uint32_t mode, VkIndexType itype_vk, uint32_t count) {
    static int no_obj_fast = -1, nofbl = -1;
    if (no_obj_fast < 0) no_obj_fast = getenv("SAVAGEWIND_PC_VR_NO_OBJ_FAST") != NULL;
    if (nofbl < 0) nofbl = getenv("SAVAGEWIND_VK_FEEDBACK_COPY") != NULL;
    const bool sdw_disarm = vr_stage1_had_sdw_fix | (drw.sdw_fix.s > 1);
    vr_stage1_had_sdw_fix = false;
    if (!pc_vr_enabled() || !indexed || !native || lens_draw || (special_disarm | sdw_disarm) || rt_cap_kind ||
        (no_obj_fast && (mvec_draw || has_mdp || mvec_masked_draw || fbk.draw || count <= 6 ||
                         (pipe_used_streams & (1u << ZERO_BINDING)))) ||
        g_cur_fs_hash == UINT64_C(0x90b79e85a3d120e3) ||
        pr->fi->hdr || pr->hdr || pr->vr_field_cloud || vk_hdr_game_enabled() || oq >= 0 ||
        vr_draw_screen || vr_draw_marker || vr_draw_role || vr_draw_rune_test ||
        vr_draw_to_hud_image || vr_draw_to_hud_mask || vr_pass_to_eye >= 0 ||
        vr_world_hud.active || vr_draw_field_cloud || hud_scope.kind || ps.out ||
        pr->vi->writes_gmem || pr->fi->writes_gmem || pr->vi->uses_gmem || base_vi->uses_gmem ||
        fbk.n || fbk.snap_mask || !ps.open || st.rt_dirty ||
        !ib_direct || !all_vbuf_direct || count == 0 ||
        g_debug_frame || g_gpuprof_frame || profd || diag_active || rtr_on() ||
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
    if (st.rt.ncolor == 1 && st.rt.color[0]) {
        const TexBackend *tb = (const TexBackend *)st.rt.color[0]->backend;
        if (!tb || tb->rs_group == RS_OUT || renderer_texture_presented(st.rt.color[0]) ||
            (count <= 6 && !tb->scalable) ||
            (st.rt.color[0]->width == 2250 && st.rt.color[0]->height == 1080) ||
            (!vr_active_eye_tag && (tb == vr_eyes.final_backend || tb->vr_screen_capture))) {
            fast_draw.valid = false;
            return;
        }
    }
    const uint32_t it = (uint32_t)r->x[1];
    if (it != 1 && it != 2) {
        fast_draw.valid = false;
        return;
    }
    uint8_t color_write_mask = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)
        if (st.rt.color[i] && feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, i))
            color_write_mask |= (uint8_t)(1u << i);
    uint8_t fbk_loop_mask = 0, fbk_loop_count = 0;
    if (fbk.draw) {
        if (nofbl || pr->vi->ntex > 0 || nfbrun || g_vk.is_mali) {
            fast_draw.valid = false;
            return;
        }
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (!feedback_is_attachment(t, 0)) continue;
            if (feedback_same_image(t, st.rt.depth)) {
                fast_draw.valid = false;
                return;
            }
            int ci = feedback_color_slot(pr, t);
            if (ci < 0) {
                fast_draw.valid = false;
                return;
            }
            if (!(color_write_mask & (1u << ci))) {
                if (ps.color_written & (1u << ci)) {
                    fast_draw.valid = false;
                    return;
                }
                continue;
            }
            const TexBackend *src = (const TexBackend *)t->backend;
            if (!src || !src->feedback_ok || !src->feedback_seen || src->nview_fmt || !(ps.feedback & (1u << ci))) {
                fast_draw.valid = false;
                return;
            }
            fbk_loop_mask |= (uint8_t)(1u << ci);
            fbk_loop_count++;
        }
        if (!fbk_loop_mask) {
            fast_draw.valid = false;
            return;
        }
    }
    const uint16_t bound_ubufs0 = (uint16_t)((pr->reuse_mask[0] >> 3) & 0x3FFFu);
    const uint16_t bound_ubufs1 = (uint16_t)((pr->reuse_mask[1] >> 3) & 0x3FFFu);
    vr_fast_sampler_gen = vr_sampler_generation();
    fast_draw.valid = true;
    fast_draw.ubuf0_dirty = 0;
    fast_draw.ubuf1_dirty = 0;
    fast_draw.vbuf_dirty = 0;
    fast_draw.mode = mode;
    fast_draw.itype = it;
    fast_draw.isz = it == 1 ? 2u : 4u;
    fast_draw.itype_vk = itype_vk;
    fast_draw.layer_draw = ld;
    fast_draw.eye_tag = vr_draw_eye_tag;
    fast_draw.active_eye_tag = vr_active_eye_tag;
    vr_fast_ext.vi = pr->vi;
    vr_fast_ext.fi = pr->fi;
    vr_fast_ext.mvec_vi = base_vi;
    vr_fast_ext.layout = pr->layout;
    vr_fast_ext.fpool_epoch = fpool_cur()->epoch;
    vr_fast_ext.gw_gen = gw_gen;
    if (no_obj_fast) {
        vr_fast_ext.dyn_bind[0] = (VrDynUboBindings){0};
        vr_fast_ext.dyn_bind[1] = (VrDynUboBindings){0};
        vr_fast_ext.static_ubuf_mask[0] = 0x3FFFu;
        vr_fast_ext.static_ubuf_mask[1] = 0x3FFFu;
        vr_fast_ext.used_streams = 0;
        vr_fast_ext.static_vbuf_mask = (uint16_t)(pipe_used_streams & 0xFFFFu);
    } else {
        vr_fast_ext.dyn_bind[0] = vr_last_dyn_ubo[0];
        vr_fast_ext.dyn_bind[1] = vr_last_dyn_ubo[1];
        vr_fast_ext.static_ubuf_mask[0] = (uint16_t)(bound_ubufs0 & ~vr_last_dyn_ubo[0].mask);
        vr_fast_ext.static_ubuf_mask[1] = (uint16_t)(bound_ubufs1 & ~vr_last_dyn_ubo[1].mask);
        vr_fast_ext.used_streams = (uint16_t)(pipe_used_streams & 0xFFFFu);
        vr_fast_ext.static_vbuf_mask = 0;
    }
    vr_fast_ext.has_mdp = has_mdp;
    vr_fast_ext.mvec_draw = mvec_draw;
    vr_fast_ext.mvec_masked = mvec_masked_draw;
    vr_fast_ext.in_mvec_pass = ps.mvec >= 0;
    vr_fast_ext.short_quad = count <= 6;
    vr_fast_ext.fbk_loop_mask = fbk_loop_mask;
    vr_fast_ext.fbk_loop_count = fbk_loop_count;
    vr_fast_ext.is_terrain_fb = fbk_loop_mask == 1u && g_cur_fs_hash == UINT64_C(0x50fc37edcd79cf02);
    vr_fast_ext.color_write_mask = color_write_mask;
    vr_fast_ext.mvec_flags = mvec_flags;
    vr_fast_ext.mvec_ninst = mvec_ninst;
    vr_fast_ext.mvec_vs_streams = mvec_vs_streams;
    vr_fast_ext.mvec_cb_mask = (uint16_t)((base_vi->cbuf_mask >> 3) & 0x3FFFu);
    vr_fast_ext.mvec_pkey = mvec_pkey;
    vr_fast_ext.mvec_skey = mvec_skey;
    if (mvec_ninst) memcpy(vr_fast_ext.mvec_in, mvec_in, sizeof vr_fast_ext.mvec_in[0] * mvec_ninst);
}

// --------------------- 2. Exact 8-bit interned fixed-state IDs + cross-material program & pipeline memos for draw_()
// BOTW re-binds vertex attributes, streams, polygon cull/fill, and blend states alongside CMD_BIND_PROGRAM on material
// switches, which bumps monotonic key_gen on every material transition. Interning the ~20 distinct vertex layouts, ~8
// fixed raster/blend states, and ~15 render-pass attachment configs into exact memcmp-verified 8-bit IDs lets
// Material A -> Material B -> Material A hit in O(1) across material switches, both eyes, and consecutive frames.
#define VR_VLAYOUT_MAX   128
#define VR_VLAYOUT_HTAB  256
#define VR_RBLEND_MAX    64
#define VR_RBLEND_HTAB   128
#define VR_PASS_FMT_MAX  64
#define VR_PASS_FMT_HTAB 128
#define VR_KEY_MEMO_SETS 128
#define VR_KEY_MEMO_WAYS 4

typedef struct {
    uint16_t nattrib, nstream;
    uint32_t attrib[16];
    uint32_t stream[16][2];
} VrVlayoutKey;

typedef struct {
    uint32_t channel_mask;
    uint8_t color_enable;
    uint8_t flags;
    uint8_t pad[2];
    uint8_t blend[8][6];
} VrRblendKey;

typedef struct {
    VkFormat color[8], depth, stencil;
    uint32_t samples;
    uint8_t ncolor, rt_present_mask, rt_float_mask, flags;
    int8_t mvec;
    uint8_t pad[3];
} VrPassFmtKey;

static uint32_t vr_intern_epoch = 1;
static VrVlayoutKey vr_vlayout_tab[VR_VLAYOUT_MAX];
static uint8_t vr_vlayout_htab[VR_VLAYOUT_HTAB];
static uint8_t vr_vlayout_n, vr_cur_vlayout_id;

static VrRblendKey vr_rblend_tab[VR_RBLEND_MAX];
static uint8_t vr_rblend_htab[VR_RBLEND_HTAB];
static uint8_t vr_rblend_n, vr_cur_rblend_id;

static VrPassFmtKey vr_pass_fmt_tab[VR_PASS_FMT_MAX];
static uint8_t vr_pass_fmt_htab[VR_PASS_FMT_HTAB];
static uint8_t vr_pass_fmt_n, vr_cur_pass_fmt_id;
static uint64_t vr_cur_pass_serial, vr_cur_pass_rt_gen;
static uint32_t vr_cur_pass_vgen;

static uint64_t vr_cur_rt_kinds, vr_cur_rtk_rt_gen;
static uint32_t vr_cur_rtk_vgen;

static inline uint64_t vr_hash_bytes64(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (; n >= 8; n -= 8, b += 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 29;
    }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001B3ULL;
    return h ^ (h >> 32);
}

static inline void vr_intern_overflow_reset(void) {
    if (!++vr_intern_epoch) vr_intern_epoch = 1;
    memset(vr_vlayout_htab, 0, sizeof vr_vlayout_htab);
    memset(vr_rblend_htab, 0, sizeof vr_rblend_htab);
    memset(vr_pass_fmt_htab, 0, sizeof vr_pass_fmt_htab);
    vr_vlayout_n = vr_cur_vlayout_id = 0;
    vr_rblend_n = vr_cur_rblend_id = 0;
    vr_pass_fmt_n = vr_cur_pass_fmt_id = 0;
    vr_cur_pass_serial = 0;
    fast_draw.dyn_dirty |= VR_KEY_VLAYOUT | VR_KEY_RBLEND;
}

static inline uint8_t vr_vlayout_id(void) {
    if (!(fast_draw.dyn_dirty & VR_KEY_VLAYOUT) && vr_cur_vlayout_id) return vr_cur_vlayout_id;
    VrVlayoutKey k;
    memset(&k, 0, sizeof k);
    const unsigned na = st.nattrib < 0 ? 0u : (st.nattrib > 16 ? 16u : (unsigned)st.nattrib);
    const unsigned ns = st.nstream < 0 ? 0u : (st.nstream > 16 ? 16u : (unsigned)st.nstream);
    k.nattrib = (uint16_t)na;
    k.nstream = (uint16_t)ns;
    if (na) memcpy(k.attrib, st.attrib, na * sizeof k.attrib[0]);
    if (ns) memcpy(k.stream, st.stream, ns * sizeof k.stream[0]);
    uint64_t h = ((uint64_t)na << 16) ^ ns;
    for (unsigned i = 0; i < na; i++) h = (h ^ k.attrib[i]) * 0x9E3779B97F4A7C15ULL;
    for (unsigned i = 0; i < ns; i++) {
        uint64_t sw;
        memcpy(&sw, k.stream[i], 8);
        h = (h ^ sw) * 0xBF58476D1CE4E5B9ULL;
    }
    unsigned slot = (unsigned)((h ^ (h >> 29)) & (VR_VLAYOUT_HTAB - 1));
    while (vr_vlayout_htab[slot]) {
        const uint8_t id = vr_vlayout_htab[slot];
        if (!memcmp(&vr_vlayout_tab[id - 1], &k, sizeof k)) {
            vr_cur_vlayout_id = id;
            fast_draw.dyn_dirty &= (uint8_t)~VR_KEY_VLAYOUT;
            return id;
        }
        slot = (slot + 1) & (VR_VLAYOUT_HTAB - 1);
    }
    if (vr_vlayout_n >= VR_VLAYOUT_MAX) {
        vr_intern_overflow_reset();
        slot = (unsigned)((h ^ (h >> 29)) & (VR_VLAYOUT_HTAB - 1));
    }
    const uint8_t id = ++vr_vlayout_n;
    vr_vlayout_tab[id - 1] = k;
    vr_vlayout_htab[slot] = id;
    vr_cur_vlayout_id = id;
    fast_draw.dyn_dirty &= (uint8_t)~VR_KEY_VLAYOUT;
    return id;
}

static inline uint8_t vr_rblend_id(void) {
    if (!(fast_draw.dyn_dirty & VR_KEY_RBLEND) && vr_cur_rblend_id) return vr_cur_rblend_id;
    VrRblendKey k;
    memset(&k, 0, sizeof k);
    k.channel_mask = st.channel_mask;
    k.color_enable = st.color_state[0];
    k.flags = (uint8_t)((st.ms[0xC] != 0 ? 1u : 0u) |
                        (st.poly[2] != 1 ? 2u : 0u) |
                        ((st.depth_clamp && g_vk.depth_clamp) ? 4u : 0u) |
                        (vr_backdrop_erase ? 8u : 0u));
    if (k.color_enable) {
        for (unsigned i = 0; i < 8; i++)
            if ((k.color_enable >> i) & 1u) memcpy(k.blend[i], st.blend[i] + 1, 6);
    }
    const uint64_t h = k.color_enable ? vr_hash_bytes64(&k, sizeof k) : vr_hash_bytes64(&k, 8);
    unsigned slot = (unsigned)((h ^ (h >> 27)) & (VR_RBLEND_HTAB - 1));
    while (vr_rblend_htab[slot]) {
        const uint8_t id = vr_rblend_htab[slot];
        if (!memcmp(&vr_rblend_tab[id - 1], &k, sizeof k)) {
            vr_cur_rblend_id = id;
            fast_draw.dyn_dirty &= (uint8_t)~VR_KEY_RBLEND;
            return id;
        }
        slot = (slot + 1) & (VR_RBLEND_HTAB - 1);
    }
    if (vr_rblend_n >= VR_RBLEND_MAX) {
        vr_intern_overflow_reset();
        slot = (unsigned)((h ^ (h >> 27)) & (VR_RBLEND_HTAB - 1));
    }
    const uint8_t id = ++vr_rblend_n;
    vr_rblend_tab[id - 1] = k;
    vr_rblend_htab[slot] = id;
    vr_cur_rblend_id = id;
    fast_draw.dyn_dirty &= (uint8_t)~VR_KEY_RBLEND;
    return id;
}

static inline uint8_t vr_pass_fmt_id(void) {
    extern uint32_t vk_view_gen;
    if (vr_cur_pass_fmt_id && vr_cur_pass_serial == ps.serial &&
        vr_cur_pass_rt_gen == rt_gen && vr_cur_pass_vgen == vk_view_gen)
        return vr_cur_pass_fmt_id;
    VrPassFmtKey k;
    memset(&k, 0, sizeof k);
    const uint32_t nc = ps.ncolor < 8 ? ps.ncolor : 8;
    k.ncolor = (uint8_t)ps.ncolor;
    if (nc) memcpy(k.color, ps.color, nc * sizeof k.color[0]);
    k.depth = ps.depth;
    k.stencil = ps.stencil;
    k.samples = ps.samples;
    k.mvec = (int8_t)ps.mvec;
    for (uint32_t i = 0; i < nc; i++) {
        if (!st.rt.color[i]) continue;
        k.rt_present_mask |= (uint8_t)(1u << i);
        if (!rt_kind(rt_format((int)i))) k.rt_float_mask |= (uint8_t)(1u << i);
    }
    const bool map_2250 = st.rt.color[0] && st.rt.color[0]->target == 1 &&
                          st.rt.color[0]->width == 2250 && st.rt.color[0]->height == 1080;
    k.flags = (uint8_t)((vr_pass_to_hud_image ? 1u : 0u) |
                        (vr_pass_to_hud_mask ? 2u : 0u) |
                        (vr_pass_to_eye >= 0 ? 4u : 0u) |
                        (vr_pass_vrs_active ? 8u : 0u) |
                        (map_2250 ? 16u : 0u));
    const uint64_t h = vr_hash_bytes64(&k, sizeof k);
    unsigned slot = (unsigned)((h ^ (h >> 27)) & (VR_PASS_FMT_HTAB - 1));
    while (vr_pass_fmt_htab[slot]) {
        const uint8_t id = vr_pass_fmt_htab[slot];
        if (!memcmp(&vr_pass_fmt_tab[id - 1], &k, sizeof k)) {
            vr_cur_pass_fmt_id = id;
            vr_cur_pass_serial = ps.serial;
            vr_cur_pass_rt_gen = rt_gen;
            vr_cur_pass_vgen = vk_view_gen;
            return id;
        }
        slot = (slot + 1) & (VR_PASS_FMT_HTAB - 1);
    }
    if (vr_pass_fmt_n >= VR_PASS_FMT_MAX) {
        vr_intern_overflow_reset();
        slot = (unsigned)((h ^ (h >> 27)) & (VR_PASS_FMT_HTAB - 1));
    }
    const uint8_t id = ++vr_pass_fmt_n;
    vr_pass_fmt_tab[id - 1] = k;
    vr_pass_fmt_htab[slot] = id;
    vr_cur_pass_fmt_id = id;
    vr_cur_pass_serial = ps.serial;
    vr_cur_pass_rt_gen = rt_gen;
    vr_cur_pass_vgen = vk_view_gen;
    return id;
}

static inline uint64_t vr_rt_kinds_now(void) {
    extern uint32_t vk_view_gen;
    if (vr_cur_rtk_rt_gen == rt_gen && vr_cur_rtk_vgen == vk_view_gen) return vr_cur_rt_kinds;
    uint8_t kinds[8] = {0};
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)
        if (st.rt.color[i]) kinds[i] = (uint8_t)rt_kind(rt_format(i));
    uint64_t packed = 0;
    memcpy(&packed, kinds, 8);
    vr_cur_rt_kinds = packed;
    vr_cur_rtk_rt_gen = rt_gen;
    vr_cur_rtk_vgen = vk_view_gen;
    return packed;
}

typedef struct {
    NvnProgram *np;
    uint64_t code0, code1, rt_kinds;
    Prog *pr;
    uint32_t intern_epoch, stage_mask;
    uint8_t vlayout_id, flags, lean;
} VrProgMemoEnt;

static VrProgMemoEnt vr_prog_memo[VR_KEY_MEMO_SETS][VR_KEY_MEMO_WAYS];
static uint8_t vr_prog_memo_rr[VR_KEY_MEMO_SETS];

static inline unsigned vr_prog_memo_set(const NvnProgram *np, uint8_t vlid, uint8_t flags) {
    const uint64_t h = ((np->stages[0].code_addr >> 8) * 0x9E3779B97F4A7C15ULL) ^
                       ((np->stages[1].code_addr >> 7) * 0xBF58476D1CE4E5B9ULL) ^
                       ((uint64_t)vlid * 0x94D049BB133111EBULL) ^ flags;
    return (unsigned)((h ^ (h >> 29)) & (VR_KEY_MEMO_SETS - 1));
}

static inline Prog *vr_prog_memo_lookup(uint32_t origin, uint32_t dmode, bool points) {
    if (!pc_vr_enabled() || !st.program) return NULL;
    const NvnProgram *np = st.program;
    const uint8_t vlid = vr_vlayout_id();
    const uint32_t ep = vr_intern_epoch;
    const uint64_t rtk = vr_rt_kinds_now();
    const uint8_t flags = (uint8_t)((origin == 0 ? 1u : 0u) | (dmode == 0 ? 2u : 0u) | (points ? 4u : 0u));
    const uint8_t lean = (uint8_t)(OPT_VAL(XLATE_LEAN) & MAXWELL_LEAN_ALL);
    const unsigned set = vr_prog_memo_set(np, vlid, flags);
    for (int w = 0; w < VR_KEY_MEMO_WAYS; w++) {
        const VrProgMemoEnt *e = &vr_prog_memo[set][w];
        if (e->pr && e->intern_epoch == ep && e->np == np && e->vlayout_id == vlid &&
            e->flags == flags && e->lean == lean && e->rt_kinds == rtk && e->stage_mask == np->stage_mask &&
            e->code0 == np->stages[0].code_addr && e->code1 == np->stages[1].code_addr)
            return e->pr;
    }
    return NULL;
}

static inline void vr_prog_memo_store(uint32_t origin, uint32_t dmode, bool points, Prog *pr) {
    if (!pc_vr_enabled() || !st.program || !pr) return;
    NvnProgram *np = st.program;
    const uint8_t vlid = vr_vlayout_id();
    const uint32_t ep = vr_intern_epoch;
    const uint64_t rtk = vr_rt_kinds_now();
    const uint8_t flags = (uint8_t)((origin == 0 ? 1u : 0u) | (dmode == 0 ? 2u : 0u) | (points ? 4u : 0u));
    const uint8_t lean = (uint8_t)(OPT_VAL(XLATE_LEAN) & MAXWELL_LEAN_ALL);
    const unsigned set = vr_prog_memo_set(np, vlid, flags);
    int victim = -1;
    for (int w = 0; w < VR_KEY_MEMO_WAYS; w++) {
        const VrProgMemoEnt *e = &vr_prog_memo[set][w];
        if (!e->pr || e->intern_epoch != ep ||
            (e->np == np && e->vlayout_id == vlid && e->flags == flags && e->lean == lean && e->rt_kinds == rtk)) {
            victim = w;
            break;
        }
    }
    if (victim < 0) {
        victim = vr_prog_memo_rr[set];
        vr_prog_memo_rr[set] = (uint8_t)((victim + 1) & (VR_KEY_MEMO_WAYS - 1));
    }
    vr_prog_memo[set][victim] = (VrProgMemoEnt){
        .np = np,
        .code0 = np->stages[0].code_addr,
        .code1 = np->stages[1].code_addr,
        .rt_kinds = rtk,
        .pr = pr,
        .intern_epoch = ep,
        .stage_mask = np->stage_mask,
        .vlayout_id = vlid,
        .flags = flags,
        .lean = lean,
    };
}

typedef struct {
    Prog *pr;
    Pipe *pp;
    uint32_t intern_epoch;
    uint8_t pass_fmt_id, vlayout_id, rblend_id, flags;
} VrPipeMemoEnt;

static VrPipeMemoEnt vr_pipe_memo[VR_KEY_MEMO_SETS][VR_KEY_MEMO_WAYS];
static uint8_t vr_pipe_memo_rr[VR_KEY_MEMO_SETS];

static inline unsigned vr_pipe_memo_set(const Prog *pr, uint8_t pfid, uint8_t vlid, uint8_t rbid) {
    const uint64_t h = (((uintptr_t)pr >> 4) * 0x9E3779B97F4A7C15ULL) ^
                       (((uint64_t)pfid << 16 | (uint64_t)vlid << 8 | rbid) * 0xBF58476D1CE4E5B9ULL);
    return (unsigned)((h ^ (h >> 29)) & (VR_KEY_MEMO_SETS - 1));
}

static inline void vr_pipe_memo_ids(uint32_t *ep, uint8_t *pfid, uint8_t *vlid, uint8_t *rbid) {
    *ep = vr_intern_epoch;
    *pfid = vr_pass_fmt_id();
    *vlid = vr_vlayout_id();
    *rbid = vr_rblend_id();
    if (*ep != vr_intern_epoch) {
        *ep = vr_intern_epoch;
        *pfid = vr_pass_fmt_id();
        *vlid = vr_vlayout_id();
        *rbid = vr_rblend_id();
    }
}

static inline Pipe *vr_pipe_memo_lookup(Prog *pr, uint8_t cls, bool fb, bool zoom_blur) {
    if (!pc_vr_enabled() || !pr) return NULL;
    uint32_t ep;
    uint8_t pfid, vlid, rbid;
    vr_pipe_memo_ids(&ep, &pfid, &vlid, &rbid);
    const uint8_t flags = (uint8_t)((cls & 3u) | (fb ? 4u : 0u) | (zoom_blur ? 8u : 0u));
    const unsigned set = vr_pipe_memo_set(pr, pfid, vlid, rbid);
    for (int w = 0; w < VR_KEY_MEMO_WAYS; w++) {
        const VrPipeMemoEnt *e = &vr_pipe_memo[set][w];
        if (e->pp && e->intern_epoch == ep && e->pr == pr && e->pass_fmt_id == pfid &&
            e->vlayout_id == vlid && e->rblend_id == rbid && e->flags == flags) {
            stat_vr_pipe_hits++;
            return e->pp;
        }
    }
    return NULL;
}

static inline void vr_pipe_memo_store(Prog *pr, uint8_t cls, bool fb, bool zoom_blur, Pipe *pp) {
    if (!pc_vr_enabled() || !pr || !pp) return;
    uint32_t ep;
    uint8_t pfid, vlid, rbid;
    vr_pipe_memo_ids(&ep, &pfid, &vlid, &rbid);
    const uint8_t flags = (uint8_t)((cls & 3u) | (fb ? 4u : 0u) | (zoom_blur ? 8u : 0u));
    const unsigned set = vr_pipe_memo_set(pr, pfid, vlid, rbid);
    int victim = -1;
    for (int w = 0; w < VR_KEY_MEMO_WAYS; w++) {
        const VrPipeMemoEnt *e = &vr_pipe_memo[set][w];
        if (!e->pp || e->intern_epoch != ep ||
            (e->pr == pr && e->pass_fmt_id == pfid && e->vlayout_id == vlid &&
             e->rblend_id == rbid && e->flags == flags)) {
            victim = w;
            break;
        }
    }
    if (victim < 0) {
        victim = vr_pipe_memo_rr[set];
        vr_pipe_memo_rr[set] = (uint8_t)((victim + 1) & (VR_KEY_MEMO_WAYS - 1));
    }
    vr_pipe_memo[set][victim] = (VrPipeMemoEnt){
        .pr = pr,
        .pp = pp,
        .intern_epoch = ep,
        .pass_fmt_id = pfid,
        .vlayout_id = vlid,
        .rblend_id = rbid,
        .flags = flags,
    };
}

// ------------------------------------------- 3. Dirty-bit dynamic state & viewport/scissor skip for in-pass draw_()
static struct {
    uint64_t state_epoch, state_pass_serial;
    uint32_t state_origin, state_mode;
    uint64_t vp_epoch, vp_pass_serial;
} vr_dyn_track;

static inline bool vr_dyn_state_try_skip(bool no_dyn_cache, uint32_t origin, uint32_t mode) {
    return pc_vr_enabled() && !no_dyn_cache && !(fast_draw.dyn_dirty & VR_DYN_STATE) &&
           vr_dyn_track.state_epoch == dc.epoch && vr_dyn_track.state_pass_serial == ps.serial &&
           vr_dyn_track.state_origin == origin && vr_dyn_track.state_mode == mode;
}

static inline void vr_dyn_state_mark_clean(bool no_dyn_cache, uint32_t origin, uint32_t mode) {
    if (!pc_vr_enabled() || no_dyn_cache) {
        fast_draw.dyn_dirty |= VR_DYN_STATE;
        return;
    }
    vr_dyn_track.state_epoch = dc.epoch;
    vr_dyn_track.state_pass_serial = ps.serial;
    vr_dyn_track.state_origin = origin;
    vr_dyn_track.state_mode = mode;
    fast_draw.dyn_dirty &= (uint8_t)~VR_DYN_STATE;
}

static inline bool vr_dyn_vp_sc_try_skip(bool std_vp_sc) {
    return std_vp_sc && !(fast_draw.dyn_dirty & VR_DYN_VP_SC) &&
           vr_dyn_track.vp_epoch == dc.epoch && vr_dyn_track.vp_pass_serial == ps.serial;
}

static inline void vr_dyn_vp_sc_note(bool std_vp_sc) {
    if (!std_vp_sc) {
        fast_draw.dyn_dirty |= VR_DYN_VP_SC;
        return;
    }
    vr_dyn_track.vp_epoch = dc.epoch;
    vr_dyn_track.vp_pass_serial = ps.serial;
    fast_draw.dyn_dirty &= (uint8_t)~VR_DYN_VP_SC;
}

// -------------------- 4. 1-slot L1 generation-equality fragment texture_info memo + 28.5 KB multi-material cache
#define VR_FTEX_CACHE_SETS 32
#define VR_FTEX_CACHE_WAYS 2
#define VR_FTEX_MAX_SMALL  8

typedef struct { uint32_t gw, gh; float s; } VrSdwFix;

static struct {
    const ShaderInfo *fi;
    const void *tpool, *spool;
    uint64_t tgen, sgen, pass_serial, list_gen;
    uint32_t vgen, sampler_gen;
    bool has_eye, blended, valid;
    VrSdwFix sdw_fix;
} vr_ftex_memo;

typedef struct {
    const ShaderInfo *fi;
    const void *tpool, *spool;
    uint64_t sgen, pass_serial, list_gen;
    uint32_t vgen, sampler_gen;
    uint8_t ntex;
    bool has_eye, blended;
    VrSdwFix sdw_fix;
    uint64_t handles[VR_FTEX_MAX_SMALL];
    VkDescriptorImageInfo ii[VR_FTEX_MAX_SMALL];
    float sc[VR_FTEX_MAX_SMALL][2];
    uint32_t wh[VR_FTEX_MAX_SMALL][2];
} VrFtexSmallEnt;

static VrFtexSmallEnt vr_ftex_cache[VR_FTEX_CACHE_SETS][VR_FTEX_CACHE_WAYS];
static uint8_t vr_ftex_cache_rr[VR_FTEX_CACHE_SETS];

static inline unsigned vr_ftex_gather_small(const ShaderInfo *fi, uint64_t handles[VR_FTEX_MAX_SMALL]) {
    uint64_t h = ((uintptr_t)fi >> 4) * 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < fi->ntex; i++) {
        const int slot = ((int)fi->tex[i].handle_offset - 0x20) / 8;
        const uint64_t th = (slot >= 0 && slot < 32) ? st.tex[1][slot] : 0;
        handles[i] = th;
        h ^= th * 0x9E3779B97F4A7C15ULL;
        h = (h << 23) | (h >> 41);
    }
    return (unsigned)((h ^ (h >> 32)) & (VR_FTEX_CACHE_SETS - 1));
}

static inline bool vr_ftex_memo_try(const ShaderInfo *fi, VkDescriptorImageInfo *out_ii) {
    if (!pc_vr_enabled() || fbk.n || ps.out || vr_draw_to_hud_image || vr_draw_to_hud_mask ||
        vr_backdrop_pictures_black || vr_draw_rune_test || g_cur_fs_hash == 0xe91b1fb6e1eb920bULL)
        return false;
    extern uint32_t vk_view_gen;
    const uint32_t sgen_now = vr_sampler_generation();
    const bool has_eye = vr_draw_eye_tag != 0;
    const bool blended = (st.color_state[0] & 1) != 0;
    // Fast O(1) L1 front-filter (~75% of draw_() calls): fii[], drw.tex_sc[1], and drw.tex_wh[1] are already in place!
    if (vr_ftex_memo.valid && vr_ftex_memo.fi == fi && vr_ftex_memo.pass_serial == ps.serial &&
        vr_ftex_memo.list_gen == vr_list_gen && vr_ftex_memo.tgen == tex_gen[1] &&
        vr_ftex_memo.sgen == spool_gen && vr_ftex_memo.tpool == st.tpool &&
        vr_ftex_memo.spool == st.spool && vr_ftex_memo.sampler_gen == sgen_now &&
        vr_ftex_memo.vgen == vk_view_gen && vr_ftex_memo.has_eye == has_eye &&
        vr_ftex_memo.blended == blended) {
        drw.sdw_fix.gw = vr_ftex_memo.sdw_fix.gw;
        drw.sdw_fix.gh = vr_ftex_memo.sdw_fix.gh;
        drw.sdw_fix.s = vr_ftex_memo.sdw_fix.s;
        stat_vr_ftex_hits++;
        return true;
    }
    // Material-switch victim cache for compact 1..8 texture materials in the same pass.
    if (!out_ii || fi->ntex <= 0 || fi->ntex > VR_FTEX_MAX_SMALL) return false;
    uint64_t handles[VR_FTEX_MAX_SMALL];
    const unsigned set = vr_ftex_gather_small(fi, handles);
    const size_t n = (size_t)fi->ntex;
    for (int w = 0; w < VR_FTEX_CACHE_WAYS; w++) {
        const VrFtexSmallEnt *e = &vr_ftex_cache[set][w];
        if (e->fi == fi && e->pass_serial == ps.serial && e->list_gen == vr_list_gen &&
            e->sgen == spool_gen && e->tpool == st.tpool && e->spool == st.spool &&
            e->sampler_gen == sgen_now && e->vgen == vk_view_gen &&
            e->ntex == (uint8_t)n && e->has_eye == has_eye && e->blended == blended &&
            !memcmp(e->handles, handles, n * sizeof handles[0])) {
            memcpy(out_ii, e->ii, n * sizeof out_ii[0]);
            memcpy(drw.tex_sc[1], e->sc, n * sizeof e->sc[0]);
            memcpy(drw.tex_wh[1], e->wh, n * sizeof e->wh[0]);
            drw.sdw_fix.gw = e->sdw_fix.gw;
            drw.sdw_fix.gh = e->sdw_fix.gh;
            drw.sdw_fix.s = e->sdw_fix.s;
            vr_ftex_memo.fi = fi;
            vr_ftex_memo.tpool = st.tpool;
            vr_ftex_memo.spool = st.spool;
            vr_ftex_memo.sampler_gen = sgen_now;
            vr_ftex_memo.tgen = tex_gen[1];
            vr_ftex_memo.sgen = spool_gen;
            vr_ftex_memo.pass_serial = ps.serial;
            vr_ftex_memo.list_gen = vr_list_gen;
            vr_ftex_memo.vgen = vk_view_gen;
            vr_ftex_memo.has_eye = has_eye;
            vr_ftex_memo.blended = blended;
            vr_ftex_memo.sdw_fix = e->sdw_fix;
            vr_ftex_memo.valid = true;
            stat_vr_ftex_hits++;
            return true;
        }
    }
    return false;
}

static inline void vr_ftex_memo_store(const ShaderInfo *fi, const VkDescriptorImageInfo *in_ii) {
    if (!pc_vr_enabled() || fbk.n || ps.out || vr_draw_to_hud_image || vr_draw_to_hud_mask ||
        vr_backdrop_pictures_black || vr_draw_rune_test || g_cur_fs_hash == 0xe91b1fb6e1eb920bULL || fi->ntex > 64) {
        vr_ftex_memo.valid = false;
        return;
    }
    extern uint32_t vk_view_gen;
    const uint32_t sgen_now = vr_sampler_generation();
    const bool has_eye = vr_draw_eye_tag != 0;
    const bool blended = (st.color_state[0] & 1) != 0;
    vr_ftex_memo.fi = fi;
    vr_ftex_memo.tpool = st.tpool;
    vr_ftex_memo.spool = st.spool;
    vr_ftex_memo.sampler_gen = sgen_now;
    vr_ftex_memo.tgen = tex_gen[1];
    vr_ftex_memo.sgen = spool_gen;
    vr_ftex_memo.pass_serial = ps.serial;
    vr_ftex_memo.list_gen = vr_list_gen;
    vr_ftex_memo.vgen = vk_view_gen;
    vr_ftex_memo.has_eye = has_eye;
    vr_ftex_memo.blended = blended;
    vr_ftex_memo.sdw_fix.gw = drw.sdw_fix.gw;
    vr_ftex_memo.sdw_fix.gh = drw.sdw_fix.gh;
    vr_ftex_memo.sdw_fix.s = drw.sdw_fix.s;
    vr_ftex_memo.valid = true;

    if (!in_ii || fi->ntex <= 0 || fi->ntex > VR_FTEX_MAX_SMALL) return;
    uint64_t handles[VR_FTEX_MAX_SMALL];
    const unsigned set = vr_ftex_gather_small(fi, handles);
    const size_t n = (size_t)fi->ntex;
    int victim = -1;
    for (int w = 0; w < VR_FTEX_CACHE_WAYS; w++) {
        if (vr_ftex_cache[set][w].pass_serial != ps.serial || vr_ftex_cache[set][w].list_gen != vr_list_gen) {
            victim = w;
            break;
        }
    }
    if (victim < 0) {
        victim = vr_ftex_cache_rr[set];
        vr_ftex_cache_rr[set] = (uint8_t)((victim + 1) & (VR_FTEX_CACHE_WAYS - 1));
    }
    VrFtexSmallEnt *e = &vr_ftex_cache[set][victim];
    e->fi = fi;
    e->tpool = st.tpool;
    e->spool = st.spool;
    e->sgen = spool_gen;
    e->pass_serial = ps.serial;
    e->list_gen = vr_list_gen;
    e->vgen = vk_view_gen;
    e->sampler_gen = sgen_now;
    e->ntex = (uint8_t)n;
    e->has_eye = has_eye;
    e->blended = blended;
    e->sdw_fix.gw = drw.sdw_fix.gw;
    e->sdw_fix.gh = drw.sdw_fix.gh;
    e->sdw_fix.s = drw.sdw_fix.s;
    memcpy(e->handles, handles, n * sizeof handles[0]);
    memcpy(e->ii, in_ii, n * sizeof in_ii[0]);
    memcpy(e->sc, drw.tex_sc[1], n * sizeof e->sc[0]);
    memcpy(e->wh, drw.tex_wh[1], n * sizeof e->wh[0]);
}

// ---------------------------------------------------------------------- 5. Frame-scoped Stage 0 & Stage 1 set caches
#define VR_STAGE_CACHE_SETS 64
#define VR_STAGE_CACHE_WAYS 2
#define VR_STAGE1_MAX_TEX   16

static inline bool vr_stage_resolve_dyn(int stage, ShaderInfo *si, const VrDynUboBindings *db, uint64_t epoch,
                                        Range cached_ubuf[18], uint32_t cached_off[32], int n_cached) {
    const uint16_t dyn_mask = db->mask;
    if (n_cached != __builtin_popcount(dyn_mask)) return false;
    Range new_ubuf[14];
    uint32_t new_off[14];
    unsigned idx = 0;
    for (uint32_t m = dyn_mask; m; m &= m - 1, idx++) {
        const unsigned slot = (unsigned)__builtin_ctz(m);
        const Range cur = st.ubuf[stage][slot];
        if (cached_ubuf[slot].addr == cur.addr && cached_ubuf[slot].size == cur.size) {
            new_ubuf[idx] = cur;
            new_off[idx] = cached_off[idx];
            continue;
        }
        const VkDescriptorBufferInfo b = cbuf_info(stage, si, (int)slot + 3, 0, 0, 0);
        if ((stage == 0 && (drw.hud_clip || drw.hud_cut)) ||
            b.buffer != db->buf[slot] || b.range != db->range[slot] ||
            b.offset > UINT32_MAX || fpool_cur()->epoch != epoch) {
            if (stage == 0) drw.hud_clip = drw.hud_cut = false;
            return false;
        }
        new_ubuf[idx] = cur;
        new_off[idx] = (uint32_t)b.offset;
    }
    idx = 0;
    for (uint32_t m = dyn_mask; m; m &= m - 1, idx++) {
        const unsigned slot = (unsigned)__builtin_ctz(m);
        cached_ubuf[slot] = new_ubuf[idx];
        cached_off[idx] = new_off[idx];
    }
    return true;
}

typedef struct {
    const ShaderInfo *vi;
    VkDescriptorSetLayout layout;
    VkBuffer mvec_buf;
    uint32_t sampler_gen;
    bool blended;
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
    VrDynUboBindings dyn_bind;
} VrStage0Ent;
static VrStage0Ent vr_stage0_tab[VR_STAGE_CACHE_SETS][VR_STAGE_CACHE_WAYS];
static uint8_t vr_stage0_rr[VR_STAGE_CACHE_SETS];

static inline VkDescriptorSet vr_stage0_set(Prog *p, VkDescriptorSetLayout layout, ShaderInfo *vi,
                                            uint32_t *dyn, int *ndyn) {
    static int off = -1, no_obj = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL || getenv("SAVAGEWIND_PC_VR_NO_STAGE_CACHE") != NULL;
    if (no_obj < 0) no_obj = getenv("SAVAGEWIND_PC_VR_NO_OBJ_FAST") != NULL;
    const bool hud_rt = st.rt.ncolor == 1 && st.rt.color[0] &&
                        (!st.rt.color[0]->backend ||
                         ((const TexBackend *)st.rt.color[0]->backend)->rs_group == RS_OUT ||
                         (st.rt.color[0]->width == 2250 && st.rt.color[0]->height == 1080));
    if (!pc_vr_enabled() || off || !p->reuse_stage[0] || vi->uses_gmem || vi->writes_gmem ||
        vi->ntex < 0 || vi->ntex > 8 || !st.program || vr_world_hud.active || vr_draw_field_cloud ||
        vr_draw_rune_test || drw.up_fix.sx > 0 || drw.capture_tex || ps.out || hud_rt ||
        g_cur_fs_hash == UINT64_C(0x90b79e85a3d120e3) ||
        vr_draw_to_hud_image || vr_draw_screen || hud_scope.kind || fbk.n || rtr_on()) {
        vr_vs_dyn_clear(0);
        return stage_set(p, layout, 0, 0, vi, NULL, NULL, 0, 0, 0, NULL, dyn, ndyn);
    }
    stat_vr_stage0_calls++;
    extern uint32_t vk_view_gen;
    const uint64_t epoch = fpool_cur()->epoch;
    const uint64_t guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    const uint32_t mask = p->reuse_mask[0];
    const uint32_t sampler_gen = vi->ntex ? vr_sampler_generation() : 0;
    const bool blended = (st.color_state[0] & 1) != 0;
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
            e->guest == guest && e->serial == uub_serial && e->gpu == gw_gen &&
            (!vi->ntex || (e->list_gen == vr_list_gen && e->sampler_gen == sampler_gen && e->blended == blended)) &&
            e->mask == mask && e->ntex == vi->ntex && e->mvec_buf == mv_buf) {
            bool same = true;
            if (e->ugen == ubuf_gen[0] && e->sbgen == sbuf_gen[0] &&
                (!vi->ntex || (e->tgen == tex_gen[0] && e->sgen == spool_gen && e->tpool == st.tpool && e->spool == st.spool)) &&
                (!(mask & 2) || (e->code == ss->code_addr && e->const_offset == ss->const_offset && e->const_size == ss->const_size))) {
                // O(1) generation-equality hit: zero buffer/texture comparisons needed.
            } else {
                const uint16_t dyn_mask = no_obj ? 0 : e->dyn_bind.mask;
                const uint32_t static_ubufs = (mask >> 3) & ~(uint32_t)dyn_mask;
                if (mask & 1) same = !memcmp(e->sbuf, st.sbuf[0], sizeof e->sbuf);
                if (same && (mask & 2))
                    same = e->code == ss->code_addr && e->const_offset == ss->const_offset && e->const_size == ss->const_size;
                for (uint32_t m = static_ubufs; same && m; m &= m - 1) {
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
                if (same && !no_obj && (dyn_mask || e->n))
                    same = vr_stage_resolve_dyn(0, vi, &e->dyn_bind, epoch, e->ubuf, e->offsets, e->n);
                if (same) {
                    e->ugen = ubuf_gen[0];
                    e->sbgen = sbuf_gen[0];
                    if (vi->ntex > 0) { e->tgen = tex_gen[0]; e->sgen = spool_gen; }
                }
            }
            if (same) {
                stat_vr_stage0_hits++;
                vr_last_dyn_ubo[0] = e->dyn_bind;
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
    e->dyn_bind = vr_last_dyn_ubo[0];
    e->vi = vi;
    e->sampler_gen = sampler_gen;
    e->blended = blended;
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
    uint64_t epoch, sets, guest, serial, gpu;
    uint64_t ugen, sbgen;
    uint64_t code;
    uint32_t vgen, const_offset, const_size, mask;
    int ntex, n;
    Range ubuf[18], sbuf[16];
    float row[4], tint[8], scales[VR_STAGE1_MAX_TEX][2];
    VkDescriptorImageInfo images[VR_STAGE1_MAX_TEX];
    VkDescriptorSet descriptor;
    uint32_t offsets[32];
    VrDynUboBindings dyn_bind;
} VrStage1Ent;
static VrStage1Ent vr_stage1_tab[VR_STAGE_CACHE_SETS][VR_STAGE_CACHE_WAYS];
static uint8_t vr_stage1_rr[VR_STAGE_CACHE_SETS];

static inline unsigned vr_stage1_set_index(const ShaderInfo *si, const VkDescriptorImageInfo *pre_ii) {
    uint64_t h = (((uintptr_t)si >> 4) ^ ((uintptr_t)si >> 12)) * 0x9E3779B97F4A7C15ULL;
    if (si->ntex > 0) h ^= ((uintptr_t)pre_ii[0].imageView >> 4) * 0xBF58476D1CE4E5B9ULL;
    if (si->ntex > 1) h ^= ((uintptr_t)pre_ii[1].imageView >> 4) * 0x94D049BB133111EBULL;
    return (unsigned)((h ^ (h >> 32)) & (VR_STAGE_CACHE_SETS - 1));
}

static inline VkDescriptorSet vr_stage1_set(Prog *p, VkDescriptorSetLayout layout, ShaderInfo *si,
                                            const float *rscale_row0, const float tint[8],
                                            const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    static int off = -1, no_obj = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL || getenv("SAVAGEWIND_PC_VR_NO_STAGE_CACHE") != NULL;
    if (no_obj < 0) no_obj = getenv("SAVAGEWIND_PC_VR_NO_OBJ_FAST") != NULL;
    vr_stage1_had_sdw_fix = drw.sdw_fix.s > 1;
    if (!pc_vr_enabled() || off || !p->reuse_stage[1] || si->uses_gmem || si->writes_gmem ||
        si->ntex < 0 || si->ntex > VR_STAGE1_MAX_TEX || !pre_ii || !rscale_row0 || !tint || !st.program ||
        drw.sdw_fix.s > 1 || drw.up_fix.sx > 0 || drw.fxaa_off || vr_draw_rune_test || fbk.n) {
        vr_vs_dyn_clear(1);
        return stage_set_reuse(p, layout, 1, 1, si, rscale_row0, tint, 0, 0, 0, pre_ii, dyn, ndyn);
    }
    stat_vr_stage1_calls++;
    extern uint32_t vk_view_gen;
    const uint64_t epoch = fpool_cur()->epoch;
    const uint64_t guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    const uint32_t mask = p->reuse_mask[1];
    const NvnShaderStage *ss = &st.program->stages[1];
    const unsigned set = vr_stage1_set_index(si, pre_ii);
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
            // Blend state and sampler registration can change the resolved image even with identical handles.
            if (si->ntex && (memcmp(e->images, pre_ii, sizeof *pre_ii * (size_t)si->ntex) ||
                             memcmp(e->scales, drw.tex_sc[1], sizeof e->scales[0] * (size_t)si->ntex)))
                continue;
            bool same = !(mask & 2) || (e->code == ss->code_addr && e->const_offset == ss->const_offset &&
                                        e->const_size == ss->const_size);
            if (same && (e->ugen != ubuf_gen[1] || e->sbgen != sbuf_gen[1])) {
                const uint16_t dyn_mask = no_obj ? 0 : e->dyn_bind.mask;
                const uint32_t static_ubufs = (mask >> 3) & ~(uint32_t)dyn_mask;
                if (mask & 1) same = !memcmp(e->sbuf, st.sbuf[1], sizeof e->sbuf);
                for (uint32_t m = static_ubufs; same && m; m &= m - 1) {
                    const unsigned i = (unsigned)__builtin_ctz(m);
                    same = e->ubuf[i].addr == st.ubuf[1][i].addr && e->ubuf[i].size == st.ubuf[1][i].size;
                }
                if (same && !no_obj && (dyn_mask || e->n))
                    same = vr_stage_resolve_dyn(1, si, &e->dyn_bind, epoch, e->ubuf, e->offsets, e->n);
                if (same) {
                    e->ugen = ubuf_gen[1];
                    e->sbgen = sbuf_gen[1];
                }
            }
            if (same) {
                stat_vr_stage1_hits++;
                vr_last_dyn_ubo[1] = e->dyn_bind;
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
    e->dyn_bind = vr_last_dyn_ubo[1];
    e->si = si;
    e->layout = layout;
    e->epoch = fpool_cur()->epoch;
    e->sets = setc_gen;
    e->vgen = vk_view_gen;
    e->guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    e->serial = uub_serial;
    e->gpu = gw_gen;
    e->ugen = ubuf_gen[1];
    e->sbgen = sbuf_gen[1];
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

static inline void vr_exec_fast_reset(void) {
    fast_draw.valid = false;
    fast_draw.dyn_dirty = 0xFF;
    fast_draw.ubuf0_dirty = 0;
    fast_draw.ubuf1_dirty = 0;
    fast_draw.vbuf_dirty = 0;
    vr_stage1_had_sdw_fix = false;
    memset(&vr_fast_ext, 0, sizeof vr_fast_ext);
    memset(vr_last_dyn_ubo, 0, sizeof vr_last_dyn_ubo);
    memset(&vr_dyn_track, 0, sizeof vr_dyn_track);
    vr_zero_vbuf_seq = 0;
    vr_zero_vbuf_sp = (VkSpan){0};
    vr_ftex_memo.valid = false;
    memset(vr_ftex_cache, 0, sizeof vr_ftex_cache);
    memset(vr_ftex_cache_rr, 0, sizeof vr_ftex_cache_rr);
    vr_intern_overflow_reset();
    vr_cur_rt_kinds = vr_cur_rtk_rt_gen = 0;
    vr_cur_rtk_vgen = 0;
    memset(vr_prog_memo, 0, sizeof vr_prog_memo);
    memset(vr_prog_memo_rr, 0, sizeof vr_prog_memo_rr);
    memset(vr_pipe_memo, 0, sizeof vr_pipe_memo);
    memset(vr_pipe_memo_rr, 0, sizeof vr_pipe_memo_rr);
    memset(vr_stage0_tab, 0, sizeof vr_stage0_tab);
    memset(vr_stage0_rr, 0, sizeof vr_stage0_rr);
    memset(vr_stage1_tab, 0, sizeof vr_stage1_tab);
    memset(vr_stage1_rr, 0, sizeof vr_stage1_rr);
    memset(vr_vbuf_res, 0, sizeof vr_vbuf_res);
}
