// Part of exec.c (D133): coalesces consecutive independent BOTW particle update compute dispatches
// (any 1D grid gx*1*1 of local 32*1*1 threads) into a single flat vkCmdDispatch(sum_gx, 1, 1) using a
// per-workgroup (job_idx, local_wg_x) lookup table in CB0, so independent emitters execute concurrently
// across the GPU's SMs with zero wasted warps even when consecutive dispatches have different group counts.

#define VR_PARTICLE_BATCH_MAX 60u
#define VR_PARTICLE_CB0_VEC4S 64u
#define VR_PARTICLE_CB0_BYTES (VR_PARTICLE_CB0_VEC4S * 16u)
#define VR_PARTICLE_MAP_VEC4S 256u
#define VR_PARTICLE_MAP_ENTRIES (VR_PARTICLE_MAP_VEC4S * 4u)
#define VR_PARTICLE_MAP_BYTES (VR_PARTICLE_MAP_VEC4S * 16u)

// Verifies that the reflected compute descriptor bindings match the exact 8 bindings
// (CB0, CB1, GMem, GSnap, t0..t3) written by vr_particle_batch_flush().
static bool vr_particle_bindings_ok(const VkBindingInfo *binds, int nbinds) {
    if (nbinds != 8) return false;
    uint32_t seen = 0;
    for (int i = 0; i < nbinds; i++) {
        const VkBindingInfo *b = &binds[i];
        if (b->set != 0) return false;
        if (b->binding == 0 && b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) seen |= 1u << 0;
        else if (b->binding == 1 && b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) seen |= 1u << 1;
        else if (b->binding == GMEM_BUFFER_INDEX && b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) seen |= 1u << 2;
        else if (b->binding == GSNAP_BUFFER_INDEX && b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) seen |= 1u << 3;
        else if (b->binding >= 32 && b->binding < 36 && b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            seen |= 1u << (4u + (b->binding - 32u));
        else return false;
    }
    return seen == 0xFFu;
}

// Rewrites a 1D-workgroup compute GLSL so a flat vkCmdDispatch(total_gx, 1, 1) maps each workgroup
// gl_WorkGroupID.x through vr_map_ to its (job_index << 16 | local_wg_x) and reads its own 1 KB CB0 slice.
// Verifies structurally that the shader only indexes gl_WorkGroupID.x (never .y/.z/NumWorkGroups/GlobalInvocationID)
// and declares a single 1 KB CB0 uniform block (either std140 uvec4[64] or scalar uint[256]).
static char *vr_particle_patch_glsl(const char *source, uint32_t batch_cap) {
    if (!source || batch_cap < 2 || batch_cap > VR_PARTICLE_BATCH_MAX) return NULL;
    if (strstr(source, "gl_NumWorkGroups") || strstr(source, "gl_GlobalInvocationID"))
        return NULL;
    for (const char *wg = strstr(source, "gl_WorkGroupID"); wg; wg = strstr(wg + 14, "gl_WorkGroupID")) {
        if (wg[14] != '.' || wg[15] != 'x' ||
            (wg[16] >= 'a' && wg[16] <= 'z') || (wg[16] >= 'A' && wg[16] <= 'Z') ||
            (wg[16] >= '0' && wg[16] <= '9') || wg[16] == '_')
            return NULL;
    }
    static const char target_v4[] = "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 cb0[64]; };\n";
    static const char target_u32[] = "layout(scalar, set = 0, binding = 0) uniform CB0w { uint cb0w[256]; };\n";
    size_t tlen = sizeof(target_v4) - 1;
    bool is_u32 = false;
    const char *pos = strstr(source, target_v4);
    if (!pos) {
        tlen = sizeof(target_u32) - 1;
        is_u32 = true;
        pos = strstr(source, target_u32);
    }
    if (!pos || strstr(pos + tlen, "uniform CB0")) return NULL;
    // Reject any gl_WorkGroupID appearing before the CB0 declaration.
    for (const char *wg = strstr(source, "gl_WorkGroupID"); wg && wg < pos; wg = strstr(wg + 14, "gl_WorkGroupID"))
        return NULL;

    char repl[320];
    const int rlen = is_u32
        ? snprintf(repl, sizeof repl,
                   "layout(scalar, set = 0, binding = 0) uniform CB0w { uint vr_cb0w_[%u][256]; uint vr_map_[%u]; };\n"
                   "uint vr_wg_map_() { return vr_map_[gl_WorkGroupID.x]; }\n"
                   "#define cb0w vr_cb0w_[vr_wg_map_() >> 16]\n"
                   "#define VR_WGX_ (vr_wg_map_() & 0xFFFFu)\n",
                   batch_cap, VR_PARTICLE_MAP_ENTRIES)
        : snprintf(repl, sizeof repl,
                   "layout(std140, set = 0, binding = 0) uniform CB0 { uvec4 vr_cb0_[%u][64]; uvec4 vr_map_[%u]; };\n"
                   "uint vr_wg_map_() { uint g_ = gl_WorkGroupID.x; return vr_map_[g_ >> 2][g_ & 3u]; }\n"
                   "#define cb0 vr_cb0_[vr_wg_map_() >> 16]\n"
                   "#define VR_WGX_ (vr_wg_map_() & 0xFFFFu)\n",
                   batch_cap, VR_PARTICLE_MAP_VEC4S);
    if (rlen <= 0 || (size_t)rlen >= sizeof repl) return NULL;

    const size_t slen = strlen(source);
    const size_t prefix = (size_t)(pos - source);
    const size_t suffix = slen - prefix - tlen;
    // Replacing 16-char "gl_WorkGroupID.x" with 7-char "VR_WGX_" strictly shrinks or keeps suffix length.
    char *out = malloc(prefix + (size_t)rlen + suffix + 1);
    if (!out) return NULL;
    memcpy(out, source, prefix);
    memcpy(out + prefix, repl, (size_t)rlen);
    char *dst = out + prefix + (size_t)rlen;
    const char *src = pos + tlen;
    static const char wg_tok[] = "gl_WorkGroupID.x";
    static const char wg_rep[] = "VR_WGX_";
    const size_t wg_tlen = sizeof(wg_tok) - 1;
    const size_t wg_rlen = sizeof(wg_rep) - 1;
    for (const char *hit; (hit = strstr(src, wg_tok)) != NULL; src = hit + wg_tlen) {
        const size_t chunk = (size_t)(hit - src);
        memcpy(dst, src, chunk);
        dst += chunk;
        memcpy(dst, wg_rep, wg_rlen);
        dst += wg_rlen;
    }
    const size_t tail = strlen(src);
    memcpy(dst, src, tail + 1);
    return out;
}

#ifndef VR_PARTICLE_UNIT_TEST
static void vr_particle_cs_make(CsBuild *c) {
    if (!pc_vr_enabled() || !c || !c->si || !c->si->msl || !c->layout ||
        c->local[0] != 32 || c->local[1] != 1 || c->local[2] != 1 ||
        maxwell_gmem_bda || maxwell_gmem_split || !maxwell_gmem_snap ||
        c->si->cbuf_mask != 0x3 || c->si->ntex != 4 || !c->si->uses_gmem || !c->si->writes_gmem ||
        !vr_particle_bindings_ok(c->binds, c->nbinds))
        return;

    const uint64_t max_ubo = g_vk.props.limits.maxUniformBufferRange;
    uint32_t cap = max_ubo > VR_PARTICLE_MAP_BYTES
        ? (uint32_t)((max_ubo - VR_PARTICLE_MAP_BYTES) / VR_PARTICLE_CB0_BYTES)
        : 0u;
    if (cap > VR_PARTICLE_BATCH_MAX) cap = VR_PARTICLE_BATCH_MAX;
    if (cap < 2) return;

    char *patched = vr_particle_patch_glsl(c->si->msl, cap);
    if (!patched) return;
    size_t spv_n = 0;
    uint32_t *spv = vk_glsl_to_spirv(patched, STAGE_COMPUTE, "cs_vr_particles", &spv_n);
    free(patched);
    if (!spv) return;

    VkBindingInfo bcheck[MAX_BIND];
    const int nb = vk_reflect(spv, spv_n, bcheck, MAX_BIND);
    if (!vr_particle_bindings_ok(bcheck, nb)) {
        free(spv);
        return;
    }
    VkShaderModule bm = vk_module(spv, spv_n);
    free(spv);
    if (!bm) return;

    VkSpecializationMapEntry me[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {GATHER_BIAS_ID, 12, 4}};
    struct { uint32_t local[3]; float bias; } sd = {{32, 1, 1}, vk_gather_bias()};
    VkSpecializationInfo spec = {4, me, sizeof sd, &sd};
    VkPipelineCreationFeedback fb = {0};
    VkPipelineCreationFeedbackCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
        .pPipelineCreationFeedback = &fb,
    };
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .pNext = &fci,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = bm,
            .pName = "main",
            .pSpecializationInfo = &spec,
        },
        .layout = c->layout,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    const uint64_t mlk = mvk_modules_lock(bm, VK_NULL_HANDLE);
    const VkResult r = vk_create_compute_pipelines(g_vk.pcache, 1, &ci, &pipe);
    mvk_modules_unlock(mlk);
    vkDestroyShaderModule(g_vk.dev, bm, NULL);
    if (r == VK_SUCCESS && pipe != VK_NULL_HANDLE) {
        cache_feedback(&fb);
        c->vr_batch_pipe = pipe;
        c->vr_batch_cap = cap;
        LOG("[pc-vr] built batched particle compute pipeline (cap=%u, max_groups=%u)\n",
            cap, VR_PARTICLE_MAP_ENTRIES);
    } else {
        LOG("[pc-vr] batched particle compute pipeline failed: %d\n", r);
    }
}
#endif

static struct {
    uint32_t n;
    uint32_t total_gx;
    CsProg *cp;
    VkCommandBuffer cb;
    uint64_t seq;
    uint64_t c1_addr, c1_hi;
    uint64_t sbuf_min_lo, sbuf_max_hi;
    uint64_t job_lo[VR_PARTICLE_BATCH_MAX], job_hi[VR_PARTICLE_BATCH_MAX];
    uint32_t gx[VR_PARTICLE_BATCH_MAX];
    VkBuffer gsnap_buf;
    VkDeviceSize gsnap_base, gsnap_end;
    const void *tpool, *spool;
    uint32_t sampler_gen, vgen;
    uint64_t tex_h[4];
    VkDescriptorBufferInfo c1_bi, gmem_bi;
    VkDescriptorImageInfo tex_ii[4];
    uint32_t cb0[VR_PARTICLE_BATCH_MAX][VR_PARTICLE_CB0_BYTES / 4];
} vr_pbatch;

static uint64_t stat_vr_pbatch_jobs, stat_vr_pbatch_launches, stat_vr_pbatch_groups, stat_vr_pbatch_singles;

static void vr_particle_batch_reset(void) {
    memset(&vr_pbatch, 0, sizeof vr_pbatch);
}

static void vr_particle_batch_flush(void) {
    if (!vr_pbatch.n) return;
    const uint32_t n = vr_pbatch.n;
    const uint32_t total_gx = vr_pbatch.total_gx;
    CsProg *cp = vr_pbatch.cp;
    VkCommandBuffer cb = vr_pbatch.cb;
    vr_pbatch.n = 0;
    vr_pbatch.total_gx = 0;

    const bool batched = n >= 2;
    VkDescriptorBufferInfo cb0_bi;
    VkPipeline pipe;
    if (!batched) {
        // Uncoalesced single dispatch: use original pipeline and 1 KB CB0 copy instead of 64 KB batch UBO.
        VkSpan cb0_sp = vk_transient(VR_PARTICLE_CB0_BYTES, 256);
        memcpy(cb0_sp.ptr, vr_pbatch.cb0[0], VR_PARTICLE_CB0_BYTES);
        cb0_bi = (VkDescriptorBufferInfo){cb0_sp.buf, cb0_sp.off, VR_PARTICLE_CB0_BYTES};
        pipe = cp->pipe;
    } else {
        const uint64_t cb0_table = (uint64_t)cp->vr_batch_cap * VR_PARTICLE_CB0_BYTES;
        const uint64_t cb0_range = cb0_table + VR_PARTICLE_MAP_BYTES;
        VkSpan cb0_sp = vk_transient(cb0_range, 256);
        const size_t used_bytes = (size_t)n * VR_PARTICLE_CB0_BYTES;
        memcpy(cb0_sp.ptr, vr_pbatch.cb0, used_bytes);
        if (cb0_table > used_bytes)
            memset((uint8_t *)cb0_sp.ptr + used_bytes, 0, (size_t)(cb0_table - used_bytes));
        uint32_t *map = (uint32_t *)((uint8_t *)cb0_sp.ptr + cb0_table);
        uint32_t g = 0;
        for (uint32_t j = 0; j < n; j++) {
            const uint32_t jhi = j << 16;
            for (uint32_t w = 0; w < vr_pbatch.gx[j]; w++) map[g++] = jhi | w;
        }
        if (g < VR_PARTICLE_MAP_ENTRIES)
            memset(map + g, 0, (size_t)(VR_PARTICLE_MAP_ENTRIES - g) * sizeof(uint32_t));
        cb0_bi = (VkDescriptorBufferInfo){cb0_sp.buf, cb0_sp.off, cb0_range};
        pipe = cp->vr_batch_pipe;
    }

    const VkDescriptorBufferInfo gsnap_bi = {
        vr_pbatch.gsnap_buf,
        vr_pbatch.gsnap_base,
        vr_pbatch.gsnap_end - vr_pbatch.gsnap_base,
    };

    VkDescriptorSet ds = vk_alloc_set(cp->p.set_layout[0]);
    VkWriteDescriptorSet w[8];
    VkDescriptorBufferInfo bi[8];
    int nw = 0;
    const int nb = cp->p.set_n[0];
    for (int k = 0; k < nb && nw < 8; k++) {
        const VkBindingInfo *b = &cp->p.binds[cp->p.set_idx[0][k]];
        w[nw] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = b->binding,
            .descriptorCount = 1,
            .descriptorType = b->type,
        };
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == 0) {
            bi[nw] = cb0_bi;
            w[nw].pBufferInfo = &bi[nw];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == 1) {
            bi[nw] = vr_pbatch.c1_bi;
            w[nw].pBufferInfo = &bi[nw];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && b->binding == GSNAP_BUFFER_INDEX) {
            bi[nw] = gsnap_bi;
            w[nw].pBufferInfo = &bi[nw];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && b->binding == GMEM_BUFFER_INDEX) {
            bi[nw] = vr_pbatch.gmem_bi;
            w[nw].pBufferInfo = &bi[nw];
        } else if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32 && b->binding < 36) {
            w[nw].pImageInfo = &vr_pbatch.tex_ii[b->binding - 32];
        } else {
            continue;
        }
        nw++;
    }
    stat_sets++;
    if (nw) rec_UpdateDescriptorSets((uint32_t)nw, w);

    if (batched) {
        gp_mark(cb, "dispatch %ux1x1 (local 32x1x1, %u particle jobs)", total_gx, n);
        ck_mark(cb, "dispatch", total_gx, n, 1, 0, 0, vr_pbatch.c1_addr);
        dl_note("dispatch %ux1x1 (%u particle jobs)", total_gx, n);
    } else {
        gp_mark(cb, "dispatch %ux1x1 (local 32x1x1)", total_gx);
        ck_mark(cb, "dispatch", total_gx, 1, 1, 0, 0, vr_pbatch.c1_addr);
        dl_note("dispatch %ux1x1", total_gx);
    }
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    rec_CmdDispatch(cb, total_gx, 1, 1);
    barr.after_dispatch = true;
    df_n = -1;

    if (batched) {
        stat_vr_pbatch_jobs += n;
        stat_vr_pbatch_groups += total_gx;
        if (++stat_vr_pbatch_launches == 100 || (stat_vr_pbatch_launches % 5000) == 0)
            LOG("[pc-vr] particle batch: %llu dispatches (%llu groups) coalesced into %llu launches (%.1fx, singles=%llu)\n",
                (unsigned long long)stat_vr_pbatch_jobs, (unsigned long long)stat_vr_pbatch_groups,
                (unsigned long long)stat_vr_pbatch_launches,
                (double)stat_vr_pbatch_jobs / (double)stat_vr_pbatch_launches,
                (unsigned long long)stat_vr_pbatch_singles);
    } else {
        stat_vr_pbatch_singles++;
    }
}

static inline void vr_particle_batch_before_op(const CmdRec *r) {
    if (__builtin_expect(!vr_pbatch.n, 1)) return;
    switch (r->op) {
    case CMD_END:
    case CMD_JUMP:
    case CMD_CALL:
    case CMD_BIND_PROGRAM:
    case CMD_BIND_STORAGE_BUFFERS:
    case CMD_BIND_UNIFORM_BUFFERS:
    case CMD_BIND_TEXTURES:
    case CMD_BIND_TEXTURES_DEFERRED:
    case CMD_DISPATCH:
        return;
    case CMD_UPDATE_UNIFORM_BUFFER: {
        const uint64_t w_lo = r->x[0] + r->x[2];
        if (w_lo >= r->x[0] && r->x[3] <= UINT64_MAX - w_lo) {
            const uint64_t w_hi = w_lo + r->x[3];
            const bool hits_c1 = w_lo < vr_pbatch.c1_hi && w_hi > vr_pbatch.c1_addr;
            const bool hits_sbuf = w_lo < vr_pbatch.sbuf_max_hi && w_hi > vr_pbatch.sbuf_min_lo;
            if (!hits_c1 && !hits_sbuf) return;
        }
        break;
    }
    default:
        break;
    }
    vr_particle_batch_flush();
}

// Computes the exact [lo, hi) heap span of all storage buffers (cb0 rows 49..63) referenced by this compute shader.
// Unreferenced slots (such as shared sbuf[3] on the 49 shaders that never read cb0[52]) are skipped.
static bool vr_particle_sbuf_bounds_ok(const ShaderInfo *si, const Range s[16], uint64_t *out_lo, uint64_t *out_hi) {
    if (!si) return false;
    const uint32_t mask = (si->cbuf_rows_all & 1u) ? 0x7fffu
        : (uint32_t)(si->cbuf_rows[0][0] >> 0x31) & 0x7fffu;
    if (!mask) return false;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < 15; i++) {
        if (!(mask & (1u << i))) continue;
        const uint64_t addr = s[i].addr, sz = s[i].size;
        if (addr < HEAP_BASE || (addr & 15u) || !sz ||
            addr - HEAP_BASE > gmem_size || sz > gmem_size - (addr - HEAP_BASE))
            return false;
        if (addr < lo) lo = addr;
        if (addr + sz > hi) hi = addr + sz;
    }
    if (lo >= hi) return false;
    *out_lo = lo;
    *out_hi = hi;
    return true;
}

// Verifies every uniform buffer referenced by the shader (cb0 rows 33..48) was snapshotted into read-only GSnap
// so no batched job can read live GPU-written memory aliased by another job's storage buffers.
static bool vr_particle_ubufs_snapped_ok(const ShaderInfo *si) {
    if (!si || !gsnap_cs.bi.buffer || !gsnap_cs.bi.range) return false;
    const uint32_t read = (si->cbuf_rows_all & 1u) ? 0xffffu
        : (uint32_t)(si->cbuf_rows[0][0] >> 0x21) & 0xffffu;
    if (!read) return false;
    bool any = false;
    for (int i = 0; i < 16; i++) {
        if (!(read & (1u << i))) continue;
        if (!st.ubuf[5][i].addr) continue;
        if (!st.ubuf[5][i].size) return false;
        if (!gsnap_cs.addr[i]) return false;
        any = true;
    }
    return any;
}

static bool vr_particle_batch_try(CsProg *cp, uint32_t gx, uint32_t gy, uint32_t gz) {
    static int no_batch = -1;
    if (no_batch < 0) no_batch = getenv("SAVAGEWIND_PC_VR_NO_PARTICLE_BATCH") != NULL;
    if (no_batch || !pc_vr_enabled() || !cp->vr_batch_pipe || cp->vr_batch_cap < 2 ||
        !gx || gx > VR_PARTICLE_MAP_ENTRIES || gy != 1 || gz != 1 || gmem_sparse || !maxwell_gmem_snap ||
        maxwell_gmem_bda || maxwell_gmem_split || g_debug_frame) {
        vr_particle_batch_flush();
        return false;
    }

    uint64_t lo = 0, hi = 0;
    if (!vr_particle_sbuf_bounds_ok(cp->si, st.sbuf[5], &lo, &hi)) {
        vr_particle_batch_flush();
        return false;
    }

    const NvnShaderStage *ss = &st.program->stages[5];
    const uint64_t c1 = ss->code_addr + ss->const_offset;
    const uint64_t c1_need = cp->si->cbuf_size[1] > 36 ? cp->si->cbuf_size[1] : 36;
    if (c1 < ss->code_addr || c1 < HEAP_BASE || ss->const_size != 36 ||
        c1 > UINT64_MAX - c1_need || (c1 < hi && c1 + c1_need > lo)) {
        vr_particle_batch_flush();
        return false;
    }

    gw_check((const uint32_t[6]){0, 0, 0, 0, 0, cp->si->cbuf_mask}, false, 0, 0);
    contact_flush();
    vk_end_pass();
    depth_twin_flush();
    VkCommandBuffer cb = vk_cmd();

    extern uint32_t vk_view_gen;
    uint64_t tex_h[4];
    for (int i = 0; i < 4; i++) {
        const int tslot = ((int)cp->si->tex[i].handle_offset - 0x20) / 8;
        tex_h[i] = (tslot >= 0 && tslot < 32) ? st.tex[5][tslot] : 0;
    }
    const uint32_t sgen = vr_sampler_generation();

    if (vr_pbatch.n > 0) {
        bool clash = vr_pbatch.n >= cp->vr_batch_cap ||
                     vr_pbatch.total_gx + gx > VR_PARTICLE_MAP_ENTRIES ||
                     vr_pbatch.cp != cp || vr_pbatch.cb != cb ||
                     vr_pbatch.seq != vk_pending_seq() || vr_pbatch.c1_addr != c1 ||
                     vr_pbatch.tpool != st.tpool || vr_pbatch.spool != st.spool ||
                     vr_pbatch.sampler_gen != sgen || vr_pbatch.vgen != vk_view_gen ||
                     memcmp(vr_pbatch.tex_h, tex_h, sizeof tex_h) != 0;
        if (!clash && lo < vr_pbatch.sbuf_max_hi && hi > vr_pbatch.sbuf_min_lo) {
            for (uint32_t k = 0; k < vr_pbatch.n; k++) {
                if (lo < vr_pbatch.job_hi[k] && hi > vr_pbatch.job_lo[k]) {
                    clash = true;
                    break;
                }
            }
        }
        if (clash) {
            vr_particle_batch_flush();
            cb = vk_cmd();
        }
    }

    fbk.n = 0;
    gsnap_cs_prepare(cp->si);
    if (!vr_particle_ubufs_snapped_ok(cp->si)) {
        vr_particle_batch_flush();
        return false;
    }

    const uint64_t max_gsnap = g_vk.props.limits.maxStorageBufferRange < GSNAP_CS_SPAN
        ? g_vk.props.limits.maxStorageBufferRange : (uint64_t)GSNAP_CS_SPAN;

    if (vr_pbatch.n > 0) {
        bool addr_ok = gsnap_cs.bi.buffer == vr_pbatch.gsnap_buf &&
                       gsnap_cs.bi.offset >= vr_pbatch.gsnap_base &&
                       ((gsnap_cs.bi.offset - vr_pbatch.gsnap_base) & 15u) == 0;
        if (addr_ok) {
            const uint64_t delta = gsnap_cs.bi.offset - vr_pbatch.gsnap_base;
            const uint64_t cur_span = vr_pbatch.gsnap_end - vr_pbatch.gsnap_base;
            const uint64_t new_span = (delta <= max_gsnap && gsnap_cs.bi.range <= max_gsnap - delta)
                ? (delta + gsnap_cs.bi.range) : UINT64_MAX;
            const uint64_t batch_span = new_span > cur_span ? new_span : cur_span;
            addr_ok = batch_span <= max_gsnap;
            for (int i = 0; i < 16 && addr_ok; i++)
                if (gsnap_cs.addr[i])
                    addr_ok = gsnap_cs.addr[i] <= UINT64_MAX - delta &&
                              (gsnap_cs.addr[i] + delta) >= HEAP_BASE &&
                              ((gsnap_cs.addr[i] + delta) - HEAP_BASE) < (1ull << 34);
        }
        if (!addr_ok) {
            vr_particle_batch_flush();
            cb = vk_cmd();
        }
    }

    if (vr_pbatch.n == 0) {
        if (gsnap_cs.bi.range > max_gsnap) return false;
        for (int i = 0; i < 16; i++)
            if (gsnap_cs.addr[i] &&
                (gsnap_cs.addr[i] < HEAP_BASE || (gsnap_cs.addr[i] - HEAP_BASE) >= (1ull << 34)))
                return false;

        const uint64_t seq0 = vk_pending_seq();
        const VkDescriptorBufferInfo c1_bi = cbuf_info(5, cp->si, 1, gx, 1, 1);
        const VkDescriptorBufferInfo gmem_bi = gmem_info();
        VkDescriptorImageInfo tex_ii[4];
        for (int i = 0; i < 4; i++) {
            float sc[2];
            uint32_t wh[2];
            texture_info(5, cp->si, i, &tex_ii[i], sc, wh);
        }
        cb = vk_cmd();
        if (vk_pending_seq() != seq0) return false;

        static int chain = -1;
        if (chain < 0) chain = !getenv("SAVAGEWIND_VK_DISPATCH_CHAIN") || atoi(getenv("SAVAGEWIND_VK_DISPATCH_CHAIN"));
        if (chain && barr.after_dispatch) {
            VkMemoryBarrier2 mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT,
            };
            rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .memoryBarrierCount = 1,
                .pMemoryBarriers = &mb,
            });
            stat_chain_barriers++;
        } else {
            vk_full_barrier(cb);
        }
        barr.after_dispatch = true;
        df_n = -1;

        vr_pbatch.cp = cp;
        vr_pbatch.cb = cb;
        vr_pbatch.seq = seq0;
        vr_pbatch.c1_addr = c1;
        vr_pbatch.c1_hi = c1 + c1_need;
        vr_pbatch.sbuf_min_lo = lo;
        vr_pbatch.sbuf_max_hi = hi;
        vr_pbatch.gsnap_buf = gsnap_cs.bi.buffer;
        vr_pbatch.gsnap_base = gsnap_cs.bi.offset;
        vr_pbatch.gsnap_end = gsnap_cs.bi.offset + gsnap_cs.bi.range;
        vr_pbatch.tpool = st.tpool;
        vr_pbatch.spool = st.spool;
        vr_pbatch.sampler_gen = vr_sampler_generation();
        vr_pbatch.vgen = vk_view_gen;
        memcpy(vr_pbatch.tex_h, tex_h, sizeof tex_h);
        vr_pbatch.c1_bi = c1_bi;
        vr_pbatch.gmem_bi = gmem_bi;
        memcpy(vr_pbatch.tex_ii, tex_ii, sizeof tex_ii);
    }

    const uint32_t idx = vr_pbatch.n;
    uint32_t *drv = vr_pbatch.cb0[idx];
    memset(drv, 0, VR_PARTICLE_CB0_BYTES);
    drv[0x200 / 4] = gx;
    drv[0x204 / 4] = 1;
    drv[0x208 / 4] = 1;
    const uint64_t delta = gsnap_cs.bi.offset - vr_pbatch.gsnap_base;
    for (int i = 0; i < 16; i++) {
        uint32_t *u = &drv[(0x210 + 16 * i) / 4];
        const uint64_t ua = gsnap_cs.addr[i] ? (gsnap_cs.addr[i] + delta) : st.ubuf[5][i].addr;
        u[0] = (uint32_t)ua;
        u[1] = (uint32_t)(ua >> 32);
        u[2] = (uint32_t)st.ubuf[5][i].size;
    }
    for (int i = 0; i < 15; i++) {
        uint32_t *e = &drv[(0x310 + 16 * i) / 4];
        e[0] = (uint32_t)st.sbuf[5][i].addr;
        e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32);
        e[2] = (uint32_t)st.sbuf[5][i].size;
    }

    vr_pbatch.job_lo[idx] = lo;
    vr_pbatch.job_hi[idx] = hi;
    vr_pbatch.gx[idx] = gx;
    if (lo < vr_pbatch.sbuf_min_lo) vr_pbatch.sbuf_min_lo = lo;
    if (hi > vr_pbatch.sbuf_max_hi) vr_pbatch.sbuf_max_hi = hi;
    vr_pbatch.total_gx += gx;
    const VkDeviceSize job_end = gsnap_cs.bi.offset + gsnap_cs.bi.range;
    if (job_end > vr_pbatch.gsnap_end) vr_pbatch.gsnap_end = job_end;
    vr_pbatch.n = idx + 1;
    stat_dispatches++;
    barr.chunk_draws++;
    gw_note(5);
    return true;
}
