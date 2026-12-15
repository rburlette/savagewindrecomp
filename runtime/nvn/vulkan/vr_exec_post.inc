// Part of exec.c (D133): PC VR's per-eye post-processing path (colour grading, per-eye DLAA/DLSS, CAS sharpening)
// at each eye's placement into its half of the final image, keeping upstream's scene_composite() and scene_post() clean.

// Returns the eye image the placement draw places into its half of the final image, or NULL for any other draw.
// Known by the game's tag on the draw (PC_VR_LAYER_DRAW_PLACEMENT); no size, aspect, format or viewport heuristic.
static NvnTexture *vr_scene_placement(Prog *program, const CmdRec *command) {
    if (!vr_eye_layer_draw(nvn_layer_draw(command), PC_VR_LAYER_DRAW_PLACEMENT) || st.rt.ncolor != 1 ||
        !st.rt.color[0] || program->fi->ntex != 1)
        return NULL;
    NvnTexture *eye = shader_texture_object(1, &program->fi->tex[0]);
    if (!eye || eye->target != 1) return NULL;
    TexBackend *backend = vk_tex(eye, false);
    return backend && backend->image && backend->layers == 1 && backend->samples == 1 && backend->depth == 1 &&
           !(backend->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) ? eye : NULL;
}

// Per-eye post images for HAM-masked colour grading and CAS: each eye owns its own target cleared once per
// (eye, mask.version), so steady frames use LOAD_OP_LOAD (zero full-screen ROP clear write in GENERAL layout)
// while hidden pixels remain permanently opaque black with zero cross-eye bleed into DLSS/SGSR2/CAS.
static struct {
    TexBackend image[2];
    uint32_t ham_ver[2];
} vr_post_grade, vr_post_cas;

static TexBackend *vr_post_eye_image(VkCommandBuffer cb, TexBackend *image, uint32_t *ham_ver, uint32_t width,
                                     uint32_t height, VkFormat format) {
    if (image->image && (image->width != width || image->height != height || image->format != format)) {
        vk_views_forget(image);
        vk_defer_image(image->image, image->mem);
        image->image = VK_NULL_HANDLE;
        image->mem = VK_NULL_HANDLE;
    }
    if (!image->image) {
        VkImageCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
            .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        };
        VmaAllocationCreateInfo alloc = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &info, &alloc, &image->image, &image->mem, NULL) != VK_SUCCESS) {
            alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
            VK_CHECK(vmaCreateImage(g_vk.vma, &info, &alloc, &image->image, &image->mem, NULL));
        }
        image->format = format;
        image->width = width;
        image->height = height;
        image->depth = 1;
        image->layers = 1;
        image->levels = 1;
        image->samples = 1;
        image->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        image->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, image->image, image->aspect);
        if (ham_ver) *ham_ver = 0;
    }
    return image;
}

// Runs a PC VR per-eye post pass (grade_lut, grade, cas) masked to the headset's padded visible-area polygon.
// Clears on the first frame for a given (eye, mask.version) (or on Mali tilers) and uses LOAD_OP_LOAD thereafter;
// falls back to upstream's full-screen post_pass_pc without a mask.
static void vr_post_pass_pc(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst,
                            const float *pc, uint32_t pc_bytes, unsigned eye, const float fov_tangents[4],
                            uint32_t *ham_ver) {
    VrLensDraw mask;
    if (!fov_tangents || !vr_ham_passes_enabled() || !vr_lens_post_draw(eye, fov_tangents, &mask)) {
        if (ham_ver) *ham_ver = 0;
        post_pass_pc(cb, fs, srcs, n, dst, pc, pc_bytes, false);
        return;
    }
    VkPipeline pipe = vr_post_mask_pipeline(fs, vk_builtin_shader(fs), dst->format, VK_FORMAT_UNDEFINED);
    vk_full_barrier(cb);
    gp_mark(cb, "post %s %ux%u", fs, dst->width, dst->height);
    ck_mark(cb, fs, dst->width, dst->height, 0, 0, 0, 0);
    const bool need_clear = g_vk.is_mali || !ham_ver || *ham_ver != mask.version;
    if (ham_ver) *ham_ver = mask.version;
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = post_view(dst),
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = need_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue = {.color = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}}},
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {dst->width, dst->height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ca,
    };
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; ++i) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = (uint32_t)i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &ii[i],
        };
    }
    rec_UpdateDescriptorSets((uint32_t)n, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, pc_bytes, pc);
    vr_post_mask_draw(cb, &mask, fs);
    rec_CmdEndRendering(cb);
}

static void vr_scene_post(Prog *program, CmdRec *command) {
    scene_up.t = NULL;
    static int cas_on = -1;
    if (cas_on < 0) cas_on = getenv("SAVAGEWIND_SCENE_CAS") ? atoi(getenv("SAVAGEWIND_SCENE_CAS")) : 1;
    const bool cas = cas_on && g_settings.sharpening > 0;
    const bool eye_dlaa = vr_dlaa_enabled();
    static uint64_t grade_frame = ~0ull;
    static VkImageView lut;
    static float grade_constants[16];
    static bool grade;
    if (grade_frame != renderer_present_count()) {
        grade_frame = renderer_present_count();
        grade = grade_wanted(&lut, grade_constants);
    }
    if (!cas && !grade && !eye_dlaa) return;
    NvnTexture *eye_texture = vr_scene_placement(program, command);
    NvnTexture *target = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!eye_texture || !target) return;
    uint32_t out_width = 0, out_height = 0;
    unsigned vr_w = 0, vr_h = 0;
    if (pc_vr_eye_size(&vr_w, &vr_h) && vr_w && vr_h) {
        out_width = (uint32_t)vr_w;
        out_height = (uint32_t)vr_h;
    } else {
        const float *viewport = st.viewport[0];
        float out_sx, out_sy;
        renderer_texture_scale(target, &out_sx, &out_sy);
        out_width = (uint32_t)lroundf(viewport[2] * out_sx);
        out_height = (uint32_t)lroundf(viewport[3] * out_sy);
    }
    if (out_width > 16384) out_width = 16384;
    if (out_height > 16384) out_height = 16384;
    TexBackend *backend = vk_tex(eye_texture, false);
    static VkFormat cached_fmt = VK_FORMAT_UNDEFINED;
    static bool cached_attachable;
    if (cached_fmt != backend->format) {
        VkFormatProperties format_props;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, backend->format, &format_props);
        cached_fmt = backend->format;
        cached_attachable = (format_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    }
    if (!cached_attachable) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    static const VkComponentMapping identity = {0};
    VkImageView source_view =
        vk_image_view(backend, VK_IMAGE_VIEW_TYPE_2D, backend->format, 0, 1, 0, 1, identity, VK_IMAGE_ASPECT_COLOR_BIT);
    uint32_t width = backend->width, height = backend->height;
    TexBackend *output = NULL, *input = backend;
    const VrStereoFrame *stereo = pc_vr_stereo_frame_of(vr_draw_eye_tag);
    const unsigned eye = vr_eye_tag_eye(vr_draw_eye_tag);
    const float *fov = stereo && eye < 2u ? stereo->eyes[eye].fov_tangents : NULL;
    if (grade) {
        const bool per_eye = fov != NULL && eye < 2u;
        TexBackend *graded = per_eye
            ? vr_post_eye_image(cb, &vr_post_grade.image[eye], &vr_post_grade.ham_ver[eye], width, height,
                                backend->format)
            : post_image(32, width, height, backend->format);
        VkImageView grade_inputs[3] = {source_view, lut};
        gp_mark(cb, "colour grading%s", lut ? " + LUT" : "");
        vr_post_pass_pc(cb, lut ? "grade_lut.frag" : "grade.frag", grade_inputs, lut ? 2 : 1, graded, grade_constants,
                        sizeof grade_constants, eye, fov, per_eye ? &vr_post_grade.ham_ver[eye] : NULL);
        source_view = post_view(graded);
        output = input = graded;
    }
    if (eye_dlaa) {
        TexBackend *depth =
            stereo && vr_scene_depth.last_eye == (int)eye ? (TexBackend *)vr_scene_depth.depth[eye] : NULL;
        TexBackend *anti_aliased =
            stereo ? vr_dlaa_eye(cb, input, depth, vr_eye_motion_image(eye), stereo, eye, out_width, out_height) : NULL;
        if (anti_aliased) {
            source_view = post_view(anti_aliased);
            output = anti_aliased;
            width = anti_aliased->width;
            height = anti_aliased->height;
        } else if (!output && !cas) {
            return;
        }
    }
    if (cas) {
        const bool per_eye = fov != NULL && eye < 2u;
        TexBackend *sharpened = per_eye
            ? vr_post_eye_image(cb, &vr_post_cas.image[eye], &vr_post_cas.ham_ver[eye], width, height, backend->format)
            : post_image(7, width, height, backend->format);
        const float strength = g_settings.sharpening / 10.0f;
        float cas_constants[8] = {strength, 0, 0, 0, (float)width, (float)height};
        VkImageView cas_inputs[3] = {source_view};
        vr_post_pass_pc(cb, "cas.frag", cas_inputs, 1, sharpened, cas_constants, sizeof cas_constants, eye, fov,
                        per_eye ? &vr_post_cas.ham_ver[eye] : NULL);
        output = sharpened;
    }
    vr_memory_barrier(cb,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                      VK_ACCESS_2_SHADER_WRITE_BIT |
                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    scene_up.t = eye_texture;
    scene_up.img = output;
    scene_up.sx = (float)width / (float)eye_texture->width;
    scene_up.sy = (float)height / (float)eye_texture->height;
}
