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
    if (grade) {
        TexBackend *graded = post_image(32, width, height, backend->format);
        VkImageView grade_inputs[3] = {source_view, lut};
        gp_mark(cb, "colour grading%s", lut ? " + LUT" : "");
        post_pass_pc(cb, lut ? "grade_lut.frag" : "grade.frag", grade_inputs, lut ? 2 : 1, graded, grade_constants,
                     sizeof grade_constants, false);
        source_view = post_view(graded);
        output = input = graded;
    }
    if (eye_dlaa) {
        const VrStereoFrame *stereo = pc_vr_stereo_frame_of(vr_draw_eye_tag);
        const unsigned eye = vr_eye_tag_eye(vr_draw_eye_tag);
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
        TexBackend *sharpened = post_image(7, width, height, backend->format);
        const float strength = g_settings.sharpening / 10.0f;
        float cas_constants[8] = {strength, 0, 0, 0, (float)width, (float)height};
        VkImageView cas_inputs[3] = {source_view};
        post_pass(cb, "cas.frag", cas_inputs, 1, sharpened, cas_constants, false);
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
