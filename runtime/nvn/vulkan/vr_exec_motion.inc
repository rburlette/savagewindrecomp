// Part of exec.c (D133): PC VR's per-object motion vectors for the eyes' scenes.
// Included where it stands by exec.c, before begin_pass and draw_, which call it, so it compiles in exec.c's
// translation unit.

// Upstream makes per-object motion vectors for the flat scene (mvec.c): it appends its motion target to the passes
// drawing into the flat scene's depth (begin_pass), records each of their draws and matches it to the same draw of the
// previous frame, and a draw that moved runs its vertex shader on the previous frame's inputs too, writing its own
// vector. Here the passes drawing into the eyes' scene depth (the target the game's scene-final draws of the eye layers
// attach, D073; both eyes share it) get the eyes' motion target instead (vr_dlaa.h vr_dlaa_motion_target), cleared at
// each eye scene's first such pass: the eyes draw their scenes one after the other, and each eye's placement, where
// DLSS reads the target, comes before the next eye's scene. The draws since the frame's last eye scene-final draw are
// the next eye's: in the matching each eye's draws are told apart by that segment (vr_eye_motion_key), so that a draw
// is matched to the same eye's draw of the previous frame, whose copied camera block is that eye's previous camera.
#include "vr_dlaa.h"

static struct {
    const TexBackend *eye_depth;  // the eyes' scene depth target, as the last eye scene-final draw attached it
    uint64_t segment_frame;       // renderer_present_count() of segment
    unsigned segment;             // eye scene-final draws seen this frame: the draws now are that eye scene's (0, 1)
    uint64_t cleared_frame;       // the frame and segment the motion target was last cleared for
    unsigned cleared_segment;
    uint64_t written_frame[2];    // the frame whose scene of eye e the motion target holds (UINT64_MAX: none)
    bool eye_pass;                // the pass begun last draws into the eyes' scene depth with the motion target
    uint64_t order_mismatches;    // eye scenes finished in the other eye's segment (logged): no object vectors
} vr_eye_motion = {.cleared_frame = UINT64_MAX, .written_frame = {UINT64_MAX, UINT64_MAX}};

// In-place game reboot (vk_exec_reset): drop the old boot's depth target pointer and per-frame segment state.
static void vr_eye_motion_reset(void) {
    vr_eye_motion.eye_depth = NULL;
    vr_eye_motion.segment_frame = 0;
    vr_eye_motion.segment = 0;
    vr_eye_motion.cleared_frame = UINT64_MAX;
    vr_eye_motion.cleared_segment = 0;
    vr_eye_motion.written_frame[0] = vr_eye_motion.written_frame[1] = UINT64_MAX;
    vr_eye_motion.eye_pass = false;
}

// The segment of the draws now: how many eye scenes this frame has finished.
static unsigned vr_eye_motion_segment(void) {
    const uint64_t frame = renderer_present_count();
    if (vr_eye_motion.segment_frame != frame) vr_eye_motion.segment_frame = frame, vr_eye_motion.segment = 0;
    return vr_eye_motion.segment;
}

// begin_pass, for a pass with a depth target and the pass's size width x height while upstream's motion vectors are
// on: the eyes' motion target when the pass draws into the whole of the eyes' scene depth, with load the attachment's
// load (a clear at the eye scene's first such pass); NULL for other passes (upstream's mvec_pass_target decides then).
static TexBackend *vr_eye_motion_target(const NvnTexture *depth, uint32_t width, uint32_t height,
                                        VkAttachmentLoadOp *load) {
    vr_eye_motion.eye_pass = false;
    const TexBackend *depth_target = depth ? (const TexBackend *)depth->backend : NULL;
    if (!vr_dlaa_object_vectors() || !depth_target || depth_target != vr_eye_motion.eye_depth ||
        width != depth_target->width || height != depth_target->height)
        return NULL;
    TexBackend *target = vr_dlaa_motion_target(width, height);
    const uint64_t frame = renderer_present_count();
    const unsigned segment = vr_eye_motion_segment();
    const bool cleared = vr_eye_motion.cleared_frame == frame && vr_eye_motion.cleared_segment == segment;
    *load = cleared ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    vr_eye_motion.cleared_frame = frame;
    vr_eye_motion.cleared_segment = segment;
    vr_eye_motion.eye_pass = true;
    return target;
}

// draw_, for a draw upstream's motion vectors record (program_key: its shaders' identity, mvec.h MvecHead.pkey): in a
// pass drawing an eye's scene, the eye scene's segment mixed in, so that it is matched only to the same eye's draws.
static inline void vr_eye_motion_key(uint64_t *program_key) {
    if (vr_eye_motion.eye_pass) *program_key = mvec_mix(*program_key, 0x657965u + vr_eye_motion_segment());
}

// At an eye's scene-final draw (vr_exec_hub.inc vr_after_draw; eye: its stereo eye index, -1 without one; depth: the
// depth target it attached): the eye scene's segment ends, and the motion target holds that eye's scene when it was
// cleared for this segment and the segment is the eye's.
static void vr_eye_motion_scene_finished(int eye, const TexBackend *depth) {
    const uint64_t frame = renderer_present_count();
    const unsigned segment = vr_eye_motion_segment();
    if (depth) vr_eye_motion.eye_depth = depth;
    if (eye >= 0 && vr_eye_motion.cleared_frame == frame && vr_eye_motion.cleared_segment == segment) {
        if ((unsigned)eye == segment) vr_eye_motion.written_frame[eye] = frame;
        else if (vr_eye_motion.order_mismatches++ < 8)
            LOG("[pc-vr-dlaa] eye %d's scene finished as the frame's eye scene %u: no object vectors for it "
                "present=%llu (line %llu of 8)\n", eye, segment, (unsigned long long)frame,
                (unsigned long long)vr_eye_motion.order_mismatches);
    }
    vr_eye_motion.segment = segment + 1;
}

// At an eye's placement: the motion target when it still holds this frame's scene of that eye, else NULL.
static TexBackend *vr_eye_motion_image(unsigned eye) {
    const uint64_t frame = renderer_present_count();
    if (eye >= 2 || vr_eye_motion.written_frame[eye] != frame ||
        (vr_eye_motion.cleared_frame == frame && vr_eye_motion.cleared_segment != eye))
        return NULL;
    return vr_dlaa_motion_target(vr_eye_motion.eye_depth->width, vr_eye_motion.eye_depth->height);
}

// (vr_dlaa.c) An eye's vectors (and optionally its effects mask in the same MRT pass): the motion target's where a
// draw that moved wrote one, the camera's motion elsewhere by the reprojection, the offsets' difference taken out.
// When effects_mask is non-NULL, location 1 writes clamp(motion.z, 0, 1) directly, eliminating a second fullscreen
// pass and a 23 MB RGBA16F re-read per eye.
static VkPipeline post_pipeline(const char *fs, VkFormat fmt);
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;
static void vr_lens_stage_draw(const VrLensDraw *lens, uint32_t restart, VkSpan *ib_out, VkSpan *vb_out,
                               uint32_t *max_index_out);

static VkShaderModule vr_post_mask_vert_shader(void) {
    static VkShaderModule module;
    if (!module) {
        static const char source[] =
            "#version 450\n"
            "layout(location = 0) in vec2 p;\n"
            "void main() {\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "}\n";
        module = vk_compile_glsl(source, STAGE_VERTEX, "vr_post_mask.vert");
        if (!module) FATAL("PC VR masked post vertex shader failed to compile\n");
    }
    return module;
}

// Cached graphics pipeline for PC VR's HAM-masked full-screen post passes (grade_lut, grade, cas, mvec_fill_mask,
// mvec_fill). Uses VrLensPostVertex (vec2 NDC xy) on binding 0 with CULL_MODE_NONE and supports 1 or 2 color targets.
static VkPipeline vr_post_mask_pipeline(const char *fs_name, VkShaderModule fs_mod, VkFormat format0,
                                        VkFormat format1) {
    static struct { const char *fs; VkFormat format0, format1; VkPipeline pipeline; } cache[16];
    for (int i = 0; i < 16; ++i)
        if (cache[i].pipeline && strcmp(cache[i].fs, fs_name) == 0 &&
            cache[i].format0 == format0 && cache[i].format1 == format1)
            return cache[i].pipeline;
    if (!post_layout) (void)post_pipeline("mvec_fill.frag", format0);  // (initializes post_layout / post_set_layout)
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vr_post_mask_vert_shader(), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fs_mod, .pName = "main"}};
    VkVertexInputBindingDescription vbind = {0, sizeof(VrLensPostVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription vattr = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vbind,
        .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &vattr};
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const uint32_t color_count = format1 != VK_FORMAT_UNDEFINED ? 2u : 1u;
    VkPipelineColorBlendAttachmentState blend_attachments[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = color_count, .pAttachments = blend_attachments};
    VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dynamic_states};
    VkFormat formats[2] = {format0, format1};
    VkPipelineRenderingCreateInfo rendering_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = color_count, .pColorAttachmentFormats = formats};
    VkPipelineDepthStencilStateCreateInfo depth_stencil = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering_info, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &vertex_input, .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state, .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pDepthStencilState = &depth_stencil, .pColorBlendState = &color_blend, .pDynamicState = &dynamic_info,
        .layout = post_layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    VK_CHECK(vk_create_graphics_pipelines(g_vk.pcache, 1, &pipeline_info, &pipeline));
    for (int i = 0; i < 16; ++i)
        if (!cache[i].pipeline) { cache[i] = (__typeof__(cache[0])){fs_name, format0, format1, pipeline}; break; }
    return pipeline;
}

static void vr_post_mask_draw(VkCommandBuffer cb, const VrLensDraw *lens, const char *pass_label) {
    VkSpan ib = {0}, vb = {0};
    uint32_t max_index = 0;
    vr_lens_stage_draw(lens, 0xFFFFFFFFu, &ib, &vb, &max_index);
    rec_CmdBindIndexBuffer(cb, ib.buf, ib.off, VK_INDEX_TYPE_UINT16);
    rec_CmdBindVertexBuffers(cb, 0, 1, &vb.buf, &vb.off);
    rec_CmdDrawIndexed(cb, lens->index_count, 1, 0, 0, 0);
    static uint64_t post_ham_draws;
    if (++post_ham_draws <= 2 || (post_ham_draws >= 4096 && !(post_ham_draws & (post_ham_draws - 1))))
        LOG("[pc-vr-ham] post pass masked (%s, %u tris, total=%llu)\n",
            pass_label ? pass_label : "post", lens->index_count / 3, (unsigned long long)post_ham_draws);
}

// PC VR fused motion vectors + DLSS effects mask (MRT: location 0 = vectors, location 1 = clamp(v.z, 0, 1)).
// Compiled locally via vk_compile_glsl() so upstream shaders.c builtin_src() stays untouched.
static VkShaderModule vr_mvec_fill_mask_shader(void) {
    static VkShaderModule module;
    if (!module) {
        static const char source[] =
            "#version 450\n"
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(push_constant) uniform P { layout(row_major) mat4 m; vec4 a; vec4 b; } pc;\n"
            "layout(location = 0) out vec4 o;\n"
            "layout(location = 1) out vec4 m;\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
            "  vec4 v = texelFetch(t0, p, 0);\n"
            "  m = vec4(clamp(v.z, 0.0, 1.0));\n"
            "  vec2 jit = vec2(pc.b.x, pc.b.y * pc.a.x);\n"
            "  if (v.a > 0.5 && pc.a.z == 0.0) { o = vec4(v.xy - jit, v.zw); return; }\n"
            "  if (v.a < 0.5 && pc.a.z == 2.0) { o = vec4(0.0); return; }\n"
            "  vec2 fb = gl_FragCoord.xy / vec2(textureSize(t0, 0)) * 2.0 - 1.0;\n"
            "  vec2 clip = vec2(fb.x, -fb.y);\n"
            "  float d = texelFetch(t1, p, 0).r;\n"
            "  vec4 q = pc.m * vec4(clip.x, clip.y * pc.a.x, pc.a.y != 0.0 ? d * 2.0 - 1.0 : d, 1.0);\n"
            "  vec2 prev = vec2(q.x, q.y * pc.a.x) / q.w;\n"
            "  o = pc.a.z == 2.0 ? vec4(clip - prev - v.xy, 0.0, 1.0) : vec4(clip - prev - jit, v.z, 0.5);\n"
            "}\n";
        module = vk_compile_glsl(source, STAGE_FRAGMENT, "mvec_fill_mask.frag");
        if (!module) FATAL("PC VR fused motion-vector/effects-mask shader failed to compile\n");
    }
    return module;
}

static VkPipeline vr_post_pipeline_mrt2(VkFormat format0, VkFormat format1) {
    static struct { VkFormat format0, format1; VkPipeline pipeline; } cache[4];
    for (int i = 0; i < 4; ++i)
        if (cache[i].pipeline && cache[i].format0 == format0 && cache[i].format1 == format1)
            return cache[i].pipeline;
    if (!post_layout) (void)post_pipeline("mvec_fill.frag", format0);  // (initializes post_layout / post_set_layout)
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vr_mvec_fill_mask_shader(), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend_attachments[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
    VkPipelineColorBlendStateCreateInfo color_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 2, .pAttachments = blend_attachments};
    VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dynamic_states};
    VkFormat formats[2] = {format0, format1};
    VkPipelineRenderingCreateInfo rendering_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 2, .pColorAttachmentFormats = formats};
    VkPipelineDepthStencilStateCreateInfo depth_stencil = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering_info, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &vertex_input, .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state, .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pDepthStencilState = &depth_stencil, .pColorBlendState = &color_blend, .pDynamicState = &dynamic_info,
        .layout = post_layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    VK_CHECK(vk_create_graphics_pipelines(g_vk.pcache, 1, &pipeline_info, &pipeline));
    for (int i = 0; i < 4; ++i)
        if (!cache[i].pipeline) { cache[i] = (__typeof__(cache[0])){format0, format1, pipeline}; break; }
    return pipeline;
}

void vk_object_motion_vectors(VkCommandBuffer cb, TexBackend *motion, TexBackend *depth, const float reprojection[16],
                              const float jitter[2], TexBackend *vectors, TexBackend *effects_mask, unsigned eye,
                              const float fov_tangents[4], uint32_t *vectors_ham_ver, uint32_t *effects_ham_ver) {
    static const VkComponentMapping identity = {0};
    VkImageView depth_view = vk_image_view(depth, VK_IMAGE_VIEW_TYPE_2D, depth->format, 0, 1, 0, 1, identity,
                                           VK_IMAGE_ASPECT_DEPTH_BIT);
    float constants[24] = {0};
    memcpy(constants, reprojection, 16 * sizeof constants[0]);
    constants[16] = nvn_window_origin() == 0 ? -1.0f : 1.0f;
    constants[17] = nvn_depth_mode() == 0 ? 1.0f : 0.0f;
    constants[18] = (float)mvec_camera_only();
    constants[20] = jitter[0], constants[21] = jitter[1];
    VkImageView inputs[2] = {post_view(motion), depth_view};
    const char *shader_name = effects_mask ? "mvec_fill_mask.frag" : "mvec_fill.frag";
    VrLensDraw mask;
    const bool masked = fov_tangents && vr_ham_passes_enabled() && vr_lens_post_draw(eye, fov_tangents, &mask);
    VkPipeline pipeline = masked
        ? vr_post_mask_pipeline(shader_name,
                                effects_mask ? vr_mvec_fill_mask_shader() : vk_builtin_shader("mvec_fill.frag"),
                                vectors->format, effects_mask ? effects_mask->format : VK_FORMAT_UNDEFINED)
        : (effects_mask ? vr_post_pipeline_mrt2(vectors->format, effects_mask->format)
                        : post_pipeline("mvec_fill.frag", vectors->format));
    // Sync scene color/depth/motion writes and the previous eye's DLSS compute reads of vectors/effects_mask.
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                   .pMemoryBarriers = &barrier};
    rec_CmdPipelineBarrier2(cb, &dependency);
    gp_mark(cb, effects_mask ? "PC VR: eye object motion vectors + effects mask" : "PC VR: eye object motion vectors");
    ck_mark(cb, shader_name, vectors->width, vectors->height, 0, 0, 0, 0);
    // Per-eye vectors/effects_mask are cleared once per (eye, mask.version) so hidden pixels stay zero forever
    // while steady desktop frames use LOAD_OP_LOAD (zero full-screen ROP clear write on VK_IMAGE_LAYOUT_GENERAL).
    VkAttachmentLoadOp vec_load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkAttachmentLoadOp mask_load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    if (masked) {
        const bool clear_vec = g_vk.is_mali || !vectors_ham_ver || *vectors_ham_ver != mask.version;
        const bool clear_mask = effects_mask && (g_vk.is_mali || !effects_ham_ver || *effects_ham_ver != mask.version);
        vec_load = clear_vec ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        mask_load = clear_mask ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        if (vectors_ham_ver) *vectors_ham_ver = mask.version;
        if (effects_mask && effects_ham_ver) *effects_ham_ver = mask.version;
    } else {
        if (vectors_ham_ver) *vectors_ham_ver = 0;
        if (effects_ham_ver) *effects_ham_ver = 0;
    }
    VkRenderingAttachmentInfo color_attachments[2] = {
        {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(vectors),
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = vec_load,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE},
        {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = effects_mask ? post_view(effects_mask) : VK_NULL_HANDLE,
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = mask_load,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE}};
    VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                 .renderArea = {{0, 0}, {vectors->width, vectors->height}}, .layerCount = 1,
                                 .colorAttachmentCount = effects_mask ? 2u : 1u, .pColorAttachments = color_attachments};
    rec_CmdBeginRendering(cb, &rendering);
    VkDescriptorSet descriptors = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo image_infos[2];
    VkWriteDescriptorSet writes[2];
    for (int i = 0; i < 2; ++i) {
        image_infos[i] = (VkDescriptorImageInfo){vk_default_sampler(true), inputs[i], VK_IMAGE_LAYOUT_GENERAL};
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptors,
                                           .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                           .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                           .pImageInfo = &image_infos[i]};
    }
    rec_UpdateDescriptorSets(2, writes);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &descriptors, 0, NULL);
    VkViewport viewport = {0, 0, (float)vectors->width, (float)vectors->height, 0, 1};
    VkRect2D scissor = {{0, 0}, {vectors->width, vectors->height}};
    rec_CmdSetViewport(cb, 0, 1, &viewport);
    rec_CmdSetScissor(cb, 0, 1, &scissor);
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof constants, constants);
    if (masked) vr_post_mask_draw(cb, &mask, shader_name);
    else rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}
