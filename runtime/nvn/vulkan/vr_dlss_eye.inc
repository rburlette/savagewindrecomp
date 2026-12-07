// Part of dlss.c (D133): PC VR's two per-eye NGX Super Resolution features (eye 0 left, eye 1 right),
// decoupled from upstream's flat-scene DLSS feature so dlss.h and upstream dlss.c remain untouched.
#include "vr_dlss_eye.h"

#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))

typedef struct {
    NgxParam *params;
    NgxHandle *feature;
    unsigned in_width, in_height, out_width, out_height, quality;
    VkFormat color_format, output_format;
    float mv_scale_x, mv_scale_y;
    bool mv_scale_set;
    _Atomic int failed;
} VrDlssEyeFeature;

static VrDlssEyeFeature vr_dlss_eyes[2];
static _Atomic bool vr_dlss_eye_unavailable;

static void vr_dlss_eye_release(unsigned eye) {
    VrDlssEyeFeature *slot = &vr_dlss_eyes[eye];
    if (slot->feature) N.release(slot->feature);
    if (slot->params) N.destroy_params(slot->params);
    slot->feature = NULL;
    slot->params = NULL;
    slot->in_width = slot->in_height = slot->out_width = slot->out_height = slot->quality = 0;
    slot->color_format = slot->output_format = VK_FORMAT_UNDEFINED;
    slot->mv_scale_x = slot->mv_scale_y = 0.0f;
    slot->mv_scale_set = false;
}

void vr_dlss_eye_shutdown(void) {
    for (unsigned eye = 0; eye < 2; ++eye) vr_dlss_eye_release(eye);
    atomic_store_explicit(&vr_dlss_eye_unavailable, false, memory_order_relaxed);
}

typedef struct {
    VkCommandBuffer cb;
    unsigned eye;
    NgxResourceVK color, depth, motion, bias, out;
    bool has_bias;
    unsigned quality;
    float jitter_x, jitter_y, mv_scale_x, mv_scale_y;
    bool reset;
} VrDlssEyeJob;

static void vr_dlss_eye_run(void *arg) {
    const VrDlssEyeJob *job = arg;
    VrDlssEyeFeature *slot = &vr_dlss_eyes[job->eye];
    const unsigned cw = job->color.r.img.width, ch = job->color.r.img.height;
    const unsigned ow = job->out.r.img.width, oh = job->out.r.img.height;
    const VkFormat cf = job->color.r.img.format, of = job->out.r.img.format;
    if (!g_available || atomic_load_explicit(&vr_dlss_eye_unavailable, memory_order_relaxed)) {
        atomic_store(&slot->failed, 1);
        return;
    }
    if (!slot->feature || slot->in_width != cw || slot->in_height != ch || slot->out_width != ow ||
        slot->out_height != oh || slot->quality != job->quality || slot->color_format != cf ||
        slot->output_format != of) {
        if (slot->feature) vk_wait_idle_for_contexts();
        vr_dlss_eye_release(job->eye);
        static const int quality_modes[] = {NGX_PERF_ULTRAQUALITY, NGX_PERF_MAXQUALITY, NGX_PERF_BALANCED,
                                            NGX_PERF_MAXPERF, NGX_PERF_ULTRAPERF};
        static bool uq_rejected, dlaa_rejected;
        const unsigned requested = job->quality < 5 ? job->quality : 1;
        const unsigned start = (requested == 0 && uq_rejected) ? 1 : requested;
        int modes[6], mode_count = 0;
        if (cw + 1 >= ow && ch + 1 >= oh && !dlaa_rejected) modes[mode_count++] = NGX_PERF_DLAA;
        for (unsigned idx = start; idx < (start < 4 ? 4u : 5u); ++idx) modes[mode_count++] = quality_modes[idx];
        bool created = false;
        for (int idx = 0; idx < mode_count && !created; ++idx) {
            const int mode = modes[idx];
            if (!ok(N.alloc_params(&slot->params), "allocate parameters")) {
                atomic_store(&slot->failed, 1);
                return;
            }
            NgxParam *params = slot->params;
            p_setu(params, "CreationNodeMask", 1);
            p_setu(params, "VisibilityNodeMask", 1);
            p_setu(params, "Width", cw);
            p_setu(params, "Height", ch);
            p_setu(params, "OutWidth", ow);
            p_setu(params, "OutHeight", oh);
            p_seti(params, "PerfQualityValue", mode);
            p_seti(params, "DLSS.Feature.Create.Flags", NGX_DLSS_IS_HDR | NGX_DLSS_MV_LOWRES);
            p_seti(params, "DLSS.Enable.Output.Subrects", 0);
            p_dlss_preset(params);
            const NgxResult result = N.create(job->cb, NGX_FEATURE_SUPERSAMPLING, params, &slot->feature);
            if (NGX_OK(result)) {
                created = true;
                if (idx) LOG("[dlss] eye %u: NGX mode %d rejected; using fallback NGX mode %d\n", job->eye, modes[0], mode);
                static bool dlaa_logged;
                if (mode == NGX_PERF_DLAA && !dlaa_logged) {
                    dlaa_logged = true;
                    LOG("[dlss] eye DLAA (NGX's 1x mode) at %ux%u\n", cw, ch);
                }
            } else {
                if (mode == NGX_PERF_ULTRAQUALITY) uq_rejected = true;
                if (mode == NGX_PERF_DLAA) dlaa_rejected = true;
                LOG("[dlss] eye %u: NGX mode %d rejected: %s (%#x)\n", job->eye, mode, result_name(result), result);
                vr_dlss_eye_release(job->eye);
            }
        }
        if (!created) {
            atomic_store_explicit(&vr_dlss_eye_unavailable, true, memory_order_relaxed);
            atomic_store(&slot->failed, 1);
            return;
        }
        slot->in_width = cw;
        slot->in_height = ch;
        slot->out_width = ow;
        slot->out_height = oh;
        slot->quality = job->quality;
        slot->color_format = cf;
        slot->output_format = of;
        VkMemoryBarrier2 mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        };
        VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &mb,
        };
        vkCmdPipelineBarrier2(job->cb, &di);
        p_setf(slot->params, "Sharpness", 0.0f);
        p_setu(slot->params, "DLSS.Render.Subrect.Dimensions.Width", cw);
        p_setu(slot->params, "DLSS.Render.Subrect.Dimensions.Height", ch);
        p_setf(slot->params, "DLSS.Pre.Exposure", 1.0f);
        p_setf(slot->params, "DLSS.Exposure.Scale", 1.0f);
    }
    NgxResourceVK in_color = job->color, in_depth = job->depth, in_motion = job->motion;
    NgxResourceVK in_bias = job->bias, out = job->out;
    NgxParam *params = slot->params;
    p_setp(params, "Color", &in_color);
    p_setp(params, "Output", &out);
    p_setp(params, "Depth", &in_depth);
    p_setp(params, "MotionVectors", &in_motion);
    p_setp(params, "DLSS.Input.Bias.Current.Color.Mask", job->has_bias ? &in_bias : NULL);
    p_setf(params, "Jitter.Offset.X", job->jitter_x);
    p_setf(params, "Jitter.Offset.Y", job->jitter_y);
    p_seti(params, "Reset", job->reset ? 1 : 0);
    const float sx = job->mv_scale_x == 0.0f ? 1.0f : job->mv_scale_x;
    const float sy = job->mv_scale_y == 0.0f ? 1.0f : job->mv_scale_y;
    if (!slot->mv_scale_set || sx != slot->mv_scale_x || sy != slot->mv_scale_y) {
        p_setf(params, "MV.Scale.X", sx);
        p_setf(params, "MV.Scale.Y", sy);
        slot->mv_scale_x = sx;
        slot->mv_scale_y = sy;
        slot->mv_scale_set = true;
    }
    if (!ok(N.evaluate(job->cb, slot->feature, params, NULL), "evaluate")) {
        if (slot->feature) vk_wait_idle_for_contexts();
        vr_dlss_eye_release(job->eye);
        atomic_store(&slot->failed, 1);
    }
}

bool vr_dlss_eye_apply(VkCommandBuffer cb, unsigned eye, TexBackend *color, TexBackend *depth, TexBackend *motion,
                       TexBackend *bias, TexBackend *output, unsigned quality, float jitter_x, float jitter_y,
                       float mv_scale_x, float mv_scale_y, bool reset) {
    if (!g_available || atomic_load_explicit(&vr_dlss_eye_unavailable, memory_order_relaxed) || eye >= 2u ||
        atomic_exchange(&vr_dlss_eyes[eye].failed, 0) || !cb || !color || !depth ||
        !motion || !output || !color->image || !depth->image || !motion->image || !output->image ||
        color->width == 0 || color->height == 0 || output->width == 0 || output->height == 0)
        return false;
    static VrDlssEyeJob jobs[16];
    static unsigned next_job;
    VrDlssEyeJob *job = &jobs[next_job++ & 15];
    const bool has_bias = bias && bias->image && bias->width == color->width && bias->height == color->height;
    *job = (VrDlssEyeJob){
        .cb = cb,
        .eye = eye,
        .color = image_resource(color, color->format, false),
        .depth = image_resource(depth, depth->format, false),
        .motion = image_resource(motion, motion->format, false),
        .bias = has_bias ? image_resource(bias, bias->format, false) : (NgxResourceVK){0},
        .out = image_resource(output, output->format, true),
        .has_bias = has_bias,
        .quality = quality,
        .jitter_x = jitter_x,
        .jitter_y = jitter_y,
        .mv_scale_x = mv_scale_x,
        .mv_scale_y = mv_scale_y,
        .reset = reset,
    };
    if (rec_on()) rec_custom(vr_dlss_eye_run, job);
    else vr_dlss_eye_run(job);
    return true;
}

#else

void vr_dlss_eye_shutdown(void) {}
bool vr_dlss_eye_apply(VkCommandBuffer cb, unsigned eye, TexBackend *color, TexBackend *depth, TexBackend *motion,
                       TexBackend *bias, TexBackend *output, unsigned quality, float jitter_x, float jitter_y,
                       float mv_scale_x, float mv_scale_y, bool reset) {
    (void)cb; (void)eye; (void)color; (void)depth; (void)motion; (void)bias; (void)output; (void)quality;
    (void)jitter_x; (void)jitter_y; (void)mv_scale_x; (void)mv_scale_y; (void)reset;
    return false;
}

#endif
