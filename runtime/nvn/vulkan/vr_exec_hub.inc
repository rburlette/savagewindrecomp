// Part of exec.c (D133): PC VR's side of the renderer: eye images, the HUD's routes, the world-tied HUD.
// Included where it stands by exec.c, so it compiles in exec.c's translation unit as before.

// =====================================================================================================================
// PC VR (D048 onward): the renderer's side of third-person VR. It finds the two eye images the game draws in its Labo
// VR mode, copies them for the headset, splits the HUD and menus off onto flat panels, draws the pieces the game ties
// to the world at their 3D points, and keeps the desktop window showing the left eye. "Labo" is the game's Nintendo
// Labo VR mode, whose two eye cameras PC VR reuses; the D numbers are decisions in the root repository's
// docs/DECISIONS.md. The vr_ names are PC VR's (its play configuration, runtime/pc_vr_config.h; log lines [pc-vr-...]).
//
// The modules, beside this file in runtime/nvn/vulkan/:
//  - vr_math.h        geometry on plain values: rotations, where an eye sees a point, the aim ray's hit, the letterbox;
//  - vr_scene_depth.h each eye's scene depth target, as its scene-final draw attached it;
//  - vr_frame.h       a frame's findings and its kind at the present (the per-frame result);
//  - vr_draw_route.h  where each 2D draw into the final image goes (the per-draw result);
//  - vr_world_hud.h   the move of a world-tied HUD draw into its eye's half (markers, reticles, the fade);
//  - vr_eyes.c        the eye images: slots, the per-frame copy, the offer to the XR owner, the game reset;
//  - vr_aim.c         the crosshair's depth along the aim ray, sampled from the scene's depth;
//  - vr_mirror.c      the desktop window's copy of the left eye (D085);
//  - vr_shots.c       diagnostic PNG shots of the eye and HUD images.
// The two results: the per-draw route (vr_draw_route.h), asked by draw_ for every HUD draw; and the per-frame kind
// (vr_frame.h), decided by vr_eyes.c at each present from the findings the draws below set.
//
// What stays in exec.c's translation unit (this file, vr_exec_hud_image.inc, vr_exec_motion.inc,
// vr_exec_rune_target.inc and the call sites in exec.c), and why: the hubs that read the executor's private state
// (st, dc, the pass, the program and its
// textures, the guest-to-device mapping) and hand the modules plain values; the code on the per-draw path (the draw
// hooks, the route's hub, the world-tied HUD's hooks, the rune aim), which stays in this translation unit because the
// play build has no link-time optimisation, with the state it reads defined here so that its reads stay direct loads
// (vr_eyes.h says why); the HUD's own image and its pass (begin_pass, texture_info, vr_hud_blend); and the executor's
// PC VR policy (stereo_hold, the split passes).
//
// The Labo frame, in guest (Switch) pixels. The game renders each eye's scene into an 800x900 image (an "eye-shaped"
// image: aspect 0.87 to 0.91), then places both into the two 960x1080 halves of its 1920x1080 "final image", draws the
// HUD and menus over them, and last runs its lens pass, which draws the final image to the window through the Labo
// lens distortion. PC VR copies the two halves just before the lens pass (vr_capture_eyes).
//
// Upstream's short names, used throughout this file: st is the guest's current NVN state (render targets st.rt,
// viewports, uniform buffers st.ubuf); dc is the Vulkan state of the draw being recorded; pr is the draw's program
// (its shaders' interface: pr->fi is the fragment stage's, with its textures); r is the recorded command (CmdRec).
// =====================================================================================================================

// ------------------------------------------------------------------------------------------- diagnostic image shots
// Saving GPU images of the PC VR path as PNGs (SAVAGEWIND_PC_VR_SHOT): vr_shots.c (Commit 5 tooling).
// A shot needs no render pass open: after a draw, vr_shot_after_draw ends the pass first.
#if defined(__has_include) && __has_include("vr_shots.h")
#include "vr_shots.h"
#else
static inline bool vr_shot_image_savable(const TexBackend *src) { (void)src; return false; }
static inline bool vr_shot_due(const char *name) { (void)name; return false; }
static inline void vr_shot(TexBackend *image, const char *name, bool alpha_as_grey) {
    (void)image; (void)name; (void)alpha_as_grey;
}
static inline int vr_shot_scene_side(uint64_t output_serial) { (void)output_serial; return -1; }
static inline void vr_shot_slot_eyes(const VkImage slot_images[3], uint32_t half_width, uint32_t height) {
    (void)slot_images; (void)half_width; (void)height;
}
static inline void vr_shot_slot_hud(const VkImage slot_images[3], uint32_t hud_width, uint32_t hud_height) {
    (void)slot_images; (void)hud_width; (void)hud_height;
}
#endif

// ----------------------------------------------------------------------------------------------- the crosshair's depth
// D073: where the aim ray meets the scene, so the crosshair can be drawn at that depth (vr_world_hud_draw).
//
// An eye's scene depth is the depth target the game's finishing draw of the eye layer (its scene-final draw, known by
// the game's tag) has attached (vr_scene_depth.h). The draw hooks below keep that state, vr_scene_depth, on the
// per-draw path. At the lens pass the aim module samples
// the last tagged stereo eye's scene depth along the aim ray and, a frame or two later, reads where the ray meets the
// scene (vr_aim.c, vr_aim.h). Its result, vr_aim_result, is defined here for the reticle and the rune aim, which read it
// on the draw and constant buffer paths: their reads stay direct (vr_eyes.h says why).
// Each eye's scene depth target and the last eye drawn (VrSceneDepth).
#include "vr_scene_depth.h"
static VrSceneDepth vr_scene_depth = {.last_eye = -1};
#include "vr_aim.h"
VrAimResult vr_aim_result;
static uint64_t vr_aim_last_used_frame;  // last present that drew a reticle or ran a rune test
// DLAA on each eye image at its placement (an experiment, vr_dlaa.h): scene_post's call, with the eye's scene depth.
#include "vr_dlaa.h"
#include "vr_fxaa_bypass.h"
// D073, D088: the world-tied HUD. When the HUD draw being recorded is a marker's, a reticle's or the fade's
// (vr_world_hud_draw, vr_hud_fade), how to move it into its eye's half: the model, the move and its geometry are
// vr_world_hud.h, the hub below (HUD markers in the world). The move is applied to the draw's vertices, in the
// projection matrix of nn::ui2d's vertex constants (vr_world_hud_patch), so the GPU clips the moved draw against the
// eye's half. (Moving the draw's viewport, as before, clipped it at the game's own screen edge, and could not turn it.)
// Its state, who sets and resets what: vr_world_hud.h. Defined here, in the translation unit of the per-draw hooks that
// read it, so those reads stay direct loads (vr_eyes.h says why).
#include "vr_world_hud.h"
static VrWorldHud vr_world_hud;

// The draw's tags, what the game said about the draw when it was recorded (runtime/nvn/nvn.h), set for every executed
// draw by draw() before draw_ runs, and read by the hooks of that draw.
// D088: the game UI screen that recorded the draw being executed (its tag, runtime/pc_vr_hud.c; 0: none). A draw goes
// into the world through its own pane's marker (vr_world_hud_draw), so a popup's text beside a marker stays with
// its box on the panel.
static uint32_t vr_draw_screen;
static uint32_t vr_draw_capture_epoch;  // Rolling 4-bit epoch from visible empty-child CaptureOn/DynamicCaptureOn panes.
// D088: the marker report bound to the draw's pane, or to its nearest parent with a binding (runtime/pc_vr_hud.c
// pc_vr_marker_drawing); PC_VR_MARKER_FLAT: the game gave the piece a fixed HUD place; 0: no world point known.
static uint32_t vr_draw_marker;
// What the UI pane that recorded the draw is (runtime/pc_vr_hud.c pc_vr_pane_role): a reticle, the fade, a backdrop.
static PcVrPaneRole vr_draw_role;
// The draw's packed stereo eye tag (0: none): eye index and 1-based VrStereoFrame serial.
static VrEyeTag vr_draw_eye_tag;
static uint32_t vr_draw_layer_draw;  // The draw's layer-draw tag (nvn_layer_draw: final, placement, display, eye flag).
static bool vr_draw_rune_test;  // This draw is the game's rune target test (its position moved onto the aim ray).
static bool vr_draw_field_cloud;  // Current draw's program has the PC VR field-cloud vertex patch (cbuf_info).
// Active stereo eye tag latched across an eye scene (from its opening draws through eye_final) so secondary-command-buffer
// G-buffer and deferred lighting draws (which carry vr_draw_eye_tag == 0) inherit the active eye's FOV for radial VRS.
static VrEyeTag vr_active_eye_tag;
// [pc-vr-audit] SAVAGEWIND_LOG_PANES: the number of the UI pane that recorded the draw (0: none, or logging off).
static uint32_t vr_draw_pane;

// vr_rotate: the pose maths the aim ray, the world-tied HUD markers and the rune aim share.
#include "vr_math.h"

// ----------------------------------------------------------------- VR eye images: world pieces without a marker link
// A world screen's HUD draw (pc_vr_screen_kind) without a marker link (marker 0: no pane up its parents has a binding,
// or the game moved the piece without a known world point; a fixed HUD place's draws are drawn flat, not counted
// here) is left out of the HUD's image (draw_): its world point is not known, and on the panel it would be a flat copy
// at the wrong depth (the speech balloon flashed flat as a quick menu closed; user, 2026-11-11). Each run of game
// presents with such draws is logged once it ends, the first VR_UNLINKED_WORLD_LINES runs.
#define VR_UNLINKED_WORLD_LINES 16
static struct {
    uint64_t frame_draws;        // this frame's such draws (draw_)
    uint64_t run_draws, run_presents, run_first_present;  // the current run (run_presents 0: none)
    unsigned lines;              // the runs logged
} vr_unlinked_world;

// At each game present (vk_vr_present).
static void vr_unlinked_world_present(uint64_t game_present_id) {
    const uint64_t draws = vr_unlinked_world.frame_draws;
    vr_unlinked_world.frame_draws = 0;
    if (draws) {
        if (!vr_unlinked_world.run_presents) {
            vr_unlinked_world.run_first_present = game_present_id;
            vr_unlinked_world.run_draws = 0;
        }
        ++vr_unlinked_world.run_presents;
        vr_unlinked_world.run_draws += draws;
        return;
    }
    if (!vr_unlinked_world.run_presents) return;
    if (vr_unlinked_world.lines < VR_UNLINKED_WORLD_LINES) {
        ++vr_unlinked_world.lines;
        LOG("[pc-vr-eyes] world pieces without a marker link left out: draws=%llu presents=%llu first_present=%llu "
            "(line %u of %u)\n",
            (unsigned long long)vr_unlinked_world.run_draws, (unsigned long long)vr_unlinked_world.run_presents,
            (unsigned long long)vr_unlinked_world.run_first_present, vr_unlinked_world.lines,
            VR_UNLINKED_WORLD_LINES);
    }
    vr_unlinked_world.run_presents = 0;
}

// ----------------------------------------------------------------------------------- VR eye images: the per-frame copy
// At the lens pass, which reads the finished final image (combined): copies both halves into a free slot's eye images
// once per frame (reusing vr_eyes.filling if HUD already drew directly into slot->image[2]), then takes any diagnostic
// shots and samples the crosshair's depth. The copies complete at vr_eyes.ready_seq.
static void vr_capture_eyes(TexBackend *combined) {
    VrEyeSlot *slot = vr_eyes_capture_claim(combined);
    if (!slot) return;
    vk_end_pass();
    if (!vr_eyes_capture_fill(slot, combined)) return;
    // Mark the copy complete before any diagnostic shots submit the command buffer and advance vk_pending_seq().
    vr_eyes_capture_done();
    // Shots of what the XR owner will copy (the final image itself, "combined", stops at 4096 wide). (No pass is open:
    // ended above.)
    vr_shot_slot_eyes(slot->image, vr_eyes.width, vr_eyes.height);
    // D073: the crosshair's depth, from the last eye whose scene was drawn, when it has a stereo frame (vr_aim.c).
    // Sample every frame while aiming (reticle or rune test active) and on a 1-in-16 frame heartbeat otherwise,
    // avoiding 56x 1x1 depth copies + 2 pipeline barriers on idle exploration frames.
    const uint64_t aim_present = renderer_present_count();
    const bool aim_due = !vr_aim_result.frame || aim_present <= vr_aim_last_used_frame + 4 || (aim_present & 15u) == 0 ||
                         vr_shot_due("combined");
    const int aim_eye = aim_due ? vr_scene_depth.last_eye : -1;
    const VrStereoFrame *aim_stereo = aim_eye >= 0
        ? pc_vr_stereo_frame(vr_eyes.frame.eye_serial[aim_eye], (unsigned)aim_eye)
        : NULL;
    vr_aim_sample(vk_cmd(), aim_stereo ? aim_eye : -1, aim_stereo, vr_scene_depth.depth);
    if (vr_shot_due("combined"))
        LOG("[pc-vr-world-hud] shot frame: world draws %llu, aim distance %.2f from present %llu (now %llu), aim rays without a hit %llu\n",
            (unsigned long long)vr_world_hud.frame_draws, vr_aim_result.distance, (unsigned long long)vr_aim_result.frame,
            (unsigned long long)renderer_present_count(), (unsigned long long)vr_aim_result.misses);
    vr_shot(combined, "combined", false);
    if (slot->hud) vr_shot_slot_hud(slot->image, vr_eyes.hud_width, vr_eyes.hud_height);
}

// ---------------------------------------------------------------------------------- VR eye images: which draw is which
// Whether a texture is this session's final image: the image the game places its eyes into, which the lens pass
// samples (vr_eyes.final_backend, set by those draws: the eye placement's target, vr_after_draw, and what the game's
// display draw samples, vr_display_draw_source). Per draw (vr_is_hud_draw), and for the diagnostic logs.
static inline bool vr_is_final_image(const NvnTexture *texture) {
    return texture && texture->backend && texture->backend == vr_eyes.final_backend;
}

#include "vr_draw_route.h"

// D057: whether this draw is the gameplay HUD and goes into the HUD's own image (begin_pass) instead of the final
// image: a draw one of the game's UI screens recorded (vr_draw_screen, runtime/pc_vr_hud.c), in a frame whose scene
// was placed into the final image. The scene placement and the game's own composites are no screen's draws and stay
// with the scene. Per draw (draw_): the cheap test that keeps every other draw off the HUD's routing.
static bool vr_is_hud_draw(void) {
    if (vr_eyes.state <= 0 || st.rt.ncolor != 1 || !vr_is_final_image(st.rt.color[0]))
        return false;
    if (!vr_eyes.frame.placement_seen || !pc_vr_panel_depth(PC_VR_PANEL_HUD)) return false;
    return vr_draw_screen != 0;
}

// HUD backdrop mask restore for live 6DoF quick menus (MainShortCut_00) and shops (ShopBtnList20_00): before a new
// capture epoch draws, vr_hud_backdrop snapshots slot->image[2]; edge-mask panes (P_CaptureMask_00/_01) then render
// into R8 vr_hud_mask and apply a 2-draw linear-blended fragment pass so scrolling items fade cleanly back into prior
// dialogs (ShopInfo_00, DoCommand_00, P_Grad_00) instead of punching transparent holes.
static struct {
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    VkPipeline mul_pipe, add_pipe;
    bool failed;
} vr_hud_restore;

static bool vr_hud_mask_apply_pending;
static uint32_t vr_hud_backdrop_epoch;

static void vr_memory_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                              VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = src_stage,
                                .srcAccessMask = src_access,
                                .dstStageMask = dst_stage,
                                .dstAccessMask = dst_access};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                            .memoryBarrierCount = 1,
                            .pMemoryBarriers = &barrier};
    if (rec_on_recorder()) vkCmdPipelineBarrier2(cb, &dep);
    else rec_CmdPipelineBarrier2(cb, &dep);
}

// Draws whose vertex shader samples a GPU-drawn texture (e.g. BOTW grass) always discard their per-object vector
// in mvec.c (MVEC_DRAWN_TEXTURE) and fall back to camera motion. Short-circuit them here to the cached 0x40 still
// variant so they skip mvec_draw_begin/commit, CB copies, matching, mvec_sync waits, and rec_CmdPushConstantsMvec.
static struct {
    const ShaderInfo *vi;
    const void *tpool;
    uint64_t tgen, list_gen;
    bool drawn;
} vr_mvec_drawn_memo;

static bool vr_mvec_skip_drawn_texture(Prog **prp, bool fullscreen, uint32_t origin, uint32_t dmode) {
    Prog *pr = *prp;
    if (ps.mvec < 0 || !st.ds[0] || !st.ds[1] || pr->vi->ntex <= 0 || !mvec_enabled() || !mvec_skip_drawn_textures())
        return false;
    bool drawn = false;
    if (vr_mvec_drawn_memo.vi == pr->vi && vr_mvec_drawn_memo.tpool == st.tpool &&
        vr_mvec_drawn_memo.tgen == tex_gen[0] && vr_mvec_drawn_memo.list_gen == vr_list_gen) {
        drawn = vr_mvec_drawn_memo.drawn;
    } else {
        for (int i = 0; i < pr->vi->ntex && !drawn; i++) {
            NvnTexture *et = shader_texture_object(0, &pr->vi->tex[i]);
            if (et && et->backend && ((TexBackend *)et->backend)->gpu_owned) drawn = true;
        }
        vr_mvec_drawn_memo = (__typeof__(vr_mvec_drawn_memo)){
            .vi = pr->vi, .tpool = st.tpool, .tgen = tex_gen[0], .list_gen = vr_list_gen, .drawn = drawn};
    }
    if (!drawn) return false;
    if (!fullscreen) {
        Prog *mp = pr->mv[2][ps.mvec];
        if (!mp) {
            ShaderKey mvk = {0}, mfk = {0};
            mvk.glsl = mfk.glsl = 1;
            mvk.flip_y = mfk.flip_y = origin == 0;
            mvk.depth_minus_one = dmode == 0;
            for (int i = 0; i < st.nattrib; i++) mvk.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
            for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) mfk.rt_kind[i] = (uint8_t)rt_kind(rt_format(i));
            mfk.mvec_rt = (uint8_t)(0x40 | (ps.mvec + 1));
            mp = get_program(st.program, &mvk, &mfk);
            if (mp && atomic_load(&mp->state) == 1) pr->mv[2][ps.mvec] = mp;
            else mp = NULL;
        }
        if (mp) *prp = mp;
    }
    return true;
}

static void vr_hud_backdrop_snapshot(VrEyeSlot *slot, uint64_t present) {
    if (!slot || !slot->hud || !slot->image[2]) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    if (!vr_hud_backdrop_target(cb)) return;
    vr_memory_barrier(cb,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy copy = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {vr_hud_backdrop.width, vr_hud_backdrop.height, 1},
    };
    rec_CmdCopyImage(cb, slot->image[2], VK_IMAGE_LAYOUT_GENERAL,
                     vr_hud_backdrop.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vr_memory_barrier(cb,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    vr_hud_backdrop.drawn = present;
}

static bool vr_hud_restore_pipelines_ready(void) {
    if (vr_hud_restore.failed) return false;
    if (vr_hud_restore.mul_pipe && vr_hud_restore.add_pipe) return true;
    static const char *const restore_mul_glsl =
        "#version 450\n"
        "layout(binding = 1) uniform sampler2D u_mask;\n"
        "layout(location = 0) out vec4 out_color;\n"
        "void main() {\n"
        "    float keep = texelFetch(u_mask, ivec2(gl_FragCoord.xy), 0).r;\n"
        "    if (keep >= 0.999) discard;\n"
        "    out_color = vec4(0.0, 0.0, 0.0, keep);\n"
        "}\n";
    static const char *const restore_add_glsl =
        "#version 450\n"
        "layout(binding = 0) uniform sampler2D u_backdrop;\n"
        "layout(binding = 1) uniform sampler2D u_mask;\n"
        "layout(location = 0) out vec4 out_color;\n"
        "void main() {\n"
        "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
        "    float keep = texelFetch(u_mask, p, 0).r;\n"
        "    if (keep >= 0.999) discard;\n"
        "    vec4 bg = texelFetch(u_backdrop, p, 0);\n"
        "    out_color = bg * (1.0 - keep);\n"
        "}\n";
    VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings};
    VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &vr_hud_restore.set_layout};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &set_info, NULL, &vr_hud_restore.set_layout) != VK_SUCCESS ||
        vkCreatePipelineLayout(g_vk.dev, &layout_info, NULL, &vr_hud_restore.pipe_layout) != VK_SUCCESS) {
        vr_hud_restore.failed = true;
        return false;
    }
    VkShaderModule vert_mod = vk_builtin_shader("post.vert");
    VkShaderModule mul_mod = vk_compile_glsl(restore_mul_glsl, STAGE_FRAGMENT, "vr_hud_mask_mul.frag");
    VkShaderModule add_mod = vk_compile_glsl(restore_add_glsl, STAGE_FRAGMENT, "vr_hud_mask_add.frag");
    if (!vert_mod || !mul_mod || !add_mod) {
        if (mul_mod) vkDestroyShaderModule(g_vk.dev, mul_mod, NULL);
        if (add_mod) vkDestroyShaderModule(g_vk.dev, add_mod, NULL);
        vr_hud_restore.failed = true;
        return false;
    }
    VkPipelineShaderStageCreateInfo stages[2][2] = {
        {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = vert_mod, .pName = "main"},
         {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = mul_mod, .pName = "main"}},
        {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = vert_mod, .pName = "main"},
         {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = add_mod, .pName = "main"}},
    };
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
    VkPipelineDepthStencilStateCreateInfo depth_stencil = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dynamic_states};
    VkFormat hud_format = VK_FORMAT_R8G8B8A8_SRGB;
    VkPipelineRenderingCreateInfo rendering_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &hud_format};
    VkPipelineColorBlendAttachmentState blends[2] = {
        {.blendEnable = VK_TRUE,
         .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO, .dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
         .colorBlendOp = VK_BLEND_OP_ADD,
         .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
         .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF},
        {.blendEnable = VK_TRUE,
         .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
         .colorBlendOp = VK_BLEND_OP_ADD,
         .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
         .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF},
    };
    VkPipelineColorBlendStateCreateInfo color_blends[2];
    VkGraphicsPipelineCreateInfo pipe_infos[2];
    for (unsigned i = 0; i < 2; ++i) {
        color_blends[i] = (VkPipelineColorBlendStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &blends[i]};
        pipe_infos[i] = (VkGraphicsPipelineCreateInfo){
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering_info,
            .stageCount = 2, .pStages = stages[i], .pVertexInputState = &vertex_input,
            .pInputAssemblyState = &input_assembly, .pViewportState = &viewport_state,
            .pRasterizationState = &raster, .pMultisampleState = &multisample,
            .pDepthStencilState = &depth_stencil, .pColorBlendState = &color_blends[i],
            .pDynamicState = &dynamic_info, .layout = vr_hud_restore.pipe_layout};
    }
    VkPipeline pipes[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    const VkResult res = vk_create_graphics_pipelines(g_vk.pcache, 2, pipe_infos, pipes);
    vkDestroyShaderModule(g_vk.dev, mul_mod, NULL);
    vkDestroyShaderModule(g_vk.dev, add_mod, NULL);
    if (res != VK_SUCCESS) {
        vr_hud_restore.failed = true;
        return false;
    }
    vr_hud_restore.mul_pipe = pipes[0];
    vr_hud_restore.add_pipe = pipes[1];
    return true;
}

static VkDescriptorSet vr_hud_restore_descriptor_set(VkImageView backdrop, VkImageView mask) {
    VkDescriptorSet set = vk_alloc_set(vr_hud_restore.set_layout);
    VkDescriptorImageInfo infos[2] = {
        {vk_default_sampler(false), backdrop, VK_IMAGE_LAYOUT_GENERAL},
        {vk_default_sampler(false), mask, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet writes[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &infos[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &infos[1]},
    };
    rec_UpdateDescriptorSets(2, writes);
    return set;
}

static bool vr_hud_mask_apply_due(void) {
    if (!vr_hud_mask_apply_pending) return false;
    vr_hud_mask_apply_pending = false;
    return true;
}

static void vr_hud_mask_apply(void) {
    VrEyeSlot *slot = vr_eyes.filling;
    if (!slot || !slot->hud || !slot->view[2] || vr_hud_backdrop.state <= 0 || vr_hud_mask.state <= 0 ||
        vr_hud_backdrop.width != vr_eyes.hud_width || vr_hud_backdrop.height != vr_eyes.hud_height ||
        vr_hud_mask.width != vr_eyes.hud_width || vr_hud_mask.height != vr_eyes.hud_height ||
        !vr_hud_restore_pipelines_ready())
        return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vr_memory_barrier(cb,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo attachment = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = slot->view[2],
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {vr_eyes.hud_width, vr_eyes.hud_height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    };
    rec_CmdBeginRendering(cb, &rendering);
    VkDescriptorSet set = vr_hud_restore_descriptor_set(vr_hud_backdrop.view, vr_hud_mask.view);
    VkViewport viewport = {0, 0, (float)vr_eyes.hud_width, (float)vr_eyes.hud_height, 0, 1};
    VkRect2D scissor = {{0, 0}, {vr_eyes.hud_width, vr_eyes.hud_height}};
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vr_hud_restore.pipe_layout, 0, 1, &set, 0, NULL);
    rec_CmdSetViewport(cb, 0, 1, &viewport);
    rec_CmdSetScissor(cb, 0, 1, &scissor);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vr_hud_restore.mul_pipe);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vr_hud_restore.add_pipe);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_dyn_forget();
    vr_memory_barrier(cb,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                      VK_ACCESS_2_TRANSFER_READ_BIT |
                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
}

// ---------------------------------------------------------------------------- VR eye images: HUD boxes over the screen
// A HUD draw that shows the screen behind it: a dialog's box shows the world through itself that way, and a menu lays
// the game's picture of the world behind itself. On the HUD's panel that is a flat picture of the eyes' views, out of
// place against the world seen around and through the panel. The pane that draws it says what it is (vr_draw_role,
// runtime/pc_vr_hud.c pc_vr_pane_role), for the draws of that pane that sample such a picture.

// Deterministic provenance for screen-backdrop textures: true for the live final image itself or any offscreen
// target whose pixels were copied or filtered from it (CapturePaneWork with clear_color == 0, blur/CaptureScale
// passes, FrameBufferMultiFilter). Cleared on target clear or full-target non-screen overwrite.
static bool vr_backdrop_source(const NvnTexture *texture) {
    const TexBackend *backend = vk_tex_existing(texture);
    return backend && (backend == vr_eyes.final_backend || backend->vr_screen_capture);
}

static void vr_screen_capture_note_copy(const TexRefRec *src, const TexRefRec *dst) {
    if (!pc_vr_enabled() || !src || !dst) return;
    NvnTexture *src_tex = (NvnTexture *)(uintptr_t)src->tex;
    NvnTexture *dst_tex = (NvnTexture *)(uintptr_t)dst->tex;
    if (!dst_tex || !dst_tex->backend) return;
    ((TexBackend *)dst_tex->backend)->vr_screen_capture = vr_backdrop_source(src_tex);
}

static void vr_screen_capture_note_draw(Prog *program, NvnTexture *target) {
    if (!target || !target->backend || vr_is_final_image(target)) return;
    TexBackend *dst = target->backend;
    bool samples_screen = false;
    for (int i = 0; i < program->fi->ntex; ++i) {
        if (vr_backdrop_source(shader_texture_object(1, &program->fi->tex[i]))) {
            samples_screen = true;
            break;
        }
    }
    if (samples_screen) {
        dst->vr_screen_capture = true;
    } else if (dst->vr_screen_capture && !(st.color_state[0] & 1) && target->width > 0 && target->height > 0 &&
               st.viewport[0][2] >= target->width * 0.9f && st.viewport[0][3] >= target->height * 0.9f) {
        // Unblended full-target overwrite sampling no screen texture (e.g. reused CaptureScale/blur work buffer).
        dst->vr_screen_capture = false;
    }
}

// What becomes of a HUD draw (VrBackdropFate, vr_draw_route.h), asked per HUD draw that goes to the HUD's image:
//   0: no backdrop; drawn as it is.
//   1: a box (PC_VR_PANE_BOX): drawn with opaque black in place of the screen (vr_backdrop_pictures_black, read where
//      its textures are bound). The box keeps its own shading and translucency over the world seen through the panel,
//      without the flat picture of the screen.
//   2: the game's picture of the world behind a menu (PC_VR_PANE_WORLD_PICTURE): not drawn. The world itself shows
//      there.
//   3: a fade into the screen behind (PC_VR_PANE_EDGE_MASK: the ends of the quick menu's item row, which show the
//      screen over the items scrolling out). Its picture of the screen is black too (vr_backdrop_pictures_black), and
//      it erases the HUD under it by its alpha (vr_backdrop_erase, vr_hud_blend), so the items fade into the world
//      seen through the panel instead of into a black box.
// The role asks for the fate (vr_backdrop_fate_of_role); a draw that samples no picture of the screen keeps 0.
// The two flags, set per HUD draw by its route (vr_route_hud_draw; cleared first for every draw): the draw samples its
// pictures of the screen as opaque black (fates 1 and 3), and it erases the HUD under it (fate 3).
static bool vr_backdrop_pictures_black, vr_backdrop_erase, vr_offscreen_capture_clear;
static bool vr_fade_hud_pending, vr_fade_hud_pass;
static VrBackdropFate vr_hud_backdrop_fate(Prog *program) {
    const VrBackdropFate fate = vr_backdrop_fate_of_role(vr_draw_role);
    if (!fate) return VR_BACKDROP_NONE;
    for (int i = 0; i < program->fi->ntex; i++)
        if (vr_backdrop_source(shader_texture_object(1, &program->fi->tex[i]))) return fate;
    return VR_BACKDROP_NONE;
}

// Replacement view for a fragment texture when vr_backdrop_pictures_black is set (texture_info_):
//  - HUD/offscreen PC_VR_PANE_BOX and PC_VR_PANE_EDGE_MASK draws replace any screen capture with opaque
//    black (vk_black_view, A=1);
//  - offscreen CaptureOn/DynamicCaptureOn UI draws (vr_offscreen_capture_clear) replace only combined, matching the
//    game's requested alpha swizzle (1 -> opaque black, otherwise transparent black A=0 so alpha-masked HUD glows
//    like the clock and sound gauge stay clean). texture_info_ pairs any replacement view with vk_default_sampler(false)
//    so 1x1 replacement views never bleed CLAMP_TO_BORDER border colours at off-centre UVs.
static inline VkImageView vr_backdrop_replacement_view(const NvnTexture *texture, const NvnTextureView *view_desc) {
    if (!vr_backdrop_pictures_black) return VK_NULL_HANDLE;
    if (vr_offscreen_capture_clear) {
        if (!vr_is_final_image(texture)) return VK_NULL_HANDLE;
        const uint8_t alpha_swizzle =
            (view_desc && (view_desc->setmask & 8)) ? view_desc->swizzle[3] : texture->swizzle[3];
        return alpha_swizzle == 1 ? vk_black_view() : vk_dummy_view(TEXTYPE_2D);
    }
    return vr_backdrop_source(texture) ? vk_black_view() : VK_NULL_HANDLE;
}

// An offscreen UI draw into its own capture target during a scene frame:
//  - a FrameBufferUse box (PC_VR_PANE_BOX, e.g. MessageGet_00's N_Capture_00 baking Pa_Gear_01/W_Base_00, or a pane's
//    FrameBufferMultiFilter blur pass) replaces any sampled screen/render-target capture with opaque black so the 2D
//    rendered world is never baked into the capture texture and re-painted onto the HUD panel;
//  - a CaptureOn/DynamicCaptureOn pass directly sampling combined (e.g. MainScreen_00's N_CaptureTime_00/N_Capture_00,
//    MainShortCut_00's N_CaptureBG_00, AppMap_00's slide/blur captures) replaces combined with constant black (matching
//    its alpha swizzle) rather than syncing direct eyes back into combined for a 2D world capture the HUD discards.
// 2D menu-panel frames (!placement_seen) keep the game's own frosted-glass captures.
static bool vr_offscreen_box_over_black(Prog *program) {
    if (vr_eyes.state <= 0 || st.rt.ncolor != 1 || !st.rt.color[0] ||
        vr_is_final_image(st.rt.color[0]) || !vr_draw_screen)
        return false;
    if (!vr_eyes.frame.placement_seen || !pc_vr_panel_depth(PC_VR_PANEL_HUD)) return false;
    if (pc_vr_screen_keeps_capture(vr_draw_screen)) return false;
    if (vr_draw_role == PC_VR_PANE_BOX && vr_hud_backdrop_fate(program) == VR_BACKDROP_BLACK) return true;
    if (!vr_eyes.final_backend) return false;
    for (int i = 0; i < program->fi->ntex; ++i) {
        const NvnTexture *sampled = shader_texture_object(1, &program->fi->tex[i]);
        if (vr_is_final_image(sampled)) {
            vr_offscreen_capture_clear = true;
            return true;
        }
    }
    return false;
}

// Second pass of a left-half full-screen fade draw: when earlier HUD draws already wrote into vr_hud_image this frame
// (Layer 1, composited in front of the eye projection layer), attenuate prior vr_hud_image pixels by (1 - fade alpha)
// so hearts/minimap/dialogs fade out in lockstep with the 3D eyes, while empty HUD pixels stay transparent and panes
// drawn after the fade (e.g. "GAME OVER" text/buttons or loading tips) render cleanly on top at full brightness.
static bool vr_fade_hud_pass_due(void) {
    if (!vr_fade_hud_pending) return false;
    vr_fade_hud_pending = false;
    vr_fade_hud_pass = true;
    return true;
}

static void vr_fade_hud_pass_done(void) { vr_fade_hud_pass = false; }

// Invalidates the draw pipeline memo whenever vr_backdrop_erase toggles so consecutive draws sharing a shader in the
// HUD pass never reuse an erase pipeline on a normal HUD draw (or vice versa).
static bool vr_last_backdrop_erase;
static void vr_hud_erase_key_sync(void) {
    if (vr_backdrop_erase != vr_last_backdrop_erase) {
        vr_last_backdrop_erase = vr_backdrop_erase;
        key_gen++;
        fast_draw.dyn_dirty |= VR_KEY_RBLEND;
    }
}

// D057: the HUD image keeps premultiplied colour with coverage in alpha, so the XR owner can lay it over the scene.
// This adjusts the alpha blend of each draw into it (s->blend[0], NVN's codes: [1] colour source factor, [2] colour
// destination factor, [3] alpha source, [4] alpha destination, [5] colour op, [6] alpha op; factors 1 ZERO, 2 ONE,
// 6 ONE_MINUS_SRC_ALPHA, 9 DST_COLOR; op 1 ADD):
//  - over-blending accumulates coverage: alpha ONE / ONE_MINUS_SRC_ALPHA;
//  - additive blending (colour destination factor ONE) leaves coverage alone: alpha ZERO / ONE;
//  - a multiplying draw (colour source factor DST_COLOR: a box that darkens what is under it) leaves coverage alone
//    too. It scales the HUD drawn before it as on the screen, and over the image's empty parts, where the world shows
//    through, it adds nothing. Over-blended, it was black there at its own alpha: the black rectangle over the button
//    prompt during magnesis (D073). BetterVR's hook_FixUIBlending keeps the destination's alpha for this blend too;
//  - a fade into the screen behind (vr_hud_backdrop_fate's 3) scales colour and coverage under it by one minus
//    its alpha (ZERO / ONE_MINUS_SRC_ALPHA for both): where it is opaque the world shows through the panel;
//  - unblended draws write the shader's alpha. Alpha is written wherever colour is.
// Per draw in a pass into the HUD image, on its pipeline key (draw_).
static void vr_hud_blend(PipeState *state) {
    if (state->write_mask[0] & 7) state->write_mask[0] |= 8;
    uint8_t *blend = state->blend[0];
    if (vr_backdrop_erase && (state->write_mask[0] & 8)) {
        state->blend_on |= 1;
        blend[1] = blend[3] = 1;
        blend[2] = blend[4] = 6;
        blend[5] = blend[6] = 1;
        return;
    }
    if (!(state->blend_on & 1)) return;
    const bool additive = blend[2] == 2, multiply = blend[1] == 9;
    blend[3] = additive || multiply ? 1 : 2;
    blend[4] = additive || multiply ? 2 : 6;
    blend[6] = 1;
}

// Adjusts pipeline state for PC VR direct-target passes: HUD/mask passes get premultiplied alpha coverage (vr_hud_blend)
// and clear combined-image feedback; direct eye passes only clear feedback (keeping the game's normal blend state).
static void vr_pass_pipeline_adjust(PipeState *state) {
    if (vr_pass_to_hud_image || vr_pass_to_hud_mask) {
        vr_hud_blend(state);
        state->feedback = 0;
    } else if (vr_pass_to_eye >= 0) {
        state->feedback = 0;
    }
    state->vrs = vr_pass_vrs_active ? 1 : 0;
}

// -------------------------------------------------------------------------------------- VR eye images: the layer draws
// The eye's scene-final draw and its placement are known by the game code that issues them (nvn_layer_draw).
// Whether a draw's tag (nvn_layer_draw) says it is this kind of draw of an eye's layer. Per draw (vr_after_draw).
static bool vr_eye_layer_draw(uint32_t layer_draw, PcVrLayerDraw kind) {
    return (layer_draw & PC_VR_LAYER_DRAW_KIND) == (uint32_t)kind &&
        (layer_draw & PC_VR_LAYER_DRAW_EYE) != 0;
}

// ----------------------------------------------------------------------------------- VR eye images: the display draw
// The game's draw of its final image to the display, into the image it presents: Labo's lens pass, or its plain copy
// before VR mode is on. Known by the game code that issues it (PC_VR_LAYER_DRAW_DISPLAY). Returns the final image:
// matches vr_eyes.final_backend once known, or the GPU-rendered texture the draw samples (excluding the CPU-uploaded
// Labo lens lookup LUT). NULL: the draw is not that one. Per draw into one colour target:
// before it is recorded (vr_window_mirror) and after (vr_after_draw's job 3).
static NvnTexture *vr_display_draw_source(Prog *program, uint32_t layer_draw) {
    NvnTexture *target = st.rt.ncolor == 1 ? st.rt.color[0] : NULL;
    if ((layer_draw & PC_VR_LAYER_DRAW_KIND) != PC_VR_LAYER_DRAW_DISPLAY || !target ||
        !renderer_texture_presented(target))
        return NULL;
    NvnTexture *source = NULL;
    for (int i = 0; i < program->fi->ntex; ++i) {
        const NvnTexEntry *entry = shader_texture_entry(1, &program->fi->tex[i]);
        NvnTexture *texture = entry ? entry->tex : NULL;
        const TexBackend *backend = texture && texture != target ? vk_tex_existing(texture) : NULL;
        if (!backend) continue;
        if (backend == vr_eyes.final_backend) {
            source = texture;
            break;
        }
        if (!source && backend->gpu_owned) source = texture;
    }
    static uint64_t draws;  // (the total, logged now and then)
    if (source && ++draws % 4000 == 1)
        LOG("[pc-vr-eyes] display draws by their game code: %llu\n", (unsigned long long)draws);
    return source;
}

// -------------------------------------------------------------------------------------- VR eye images: after each draw
// A shot taken after a draw (an eye's scene-final draw: vr_after_draw's job 1), while the draw's render pass is still
// open. A shot needs no pass open (vr_shots.h), so the pass ends here, counted at this line in the pass-end
// statistics, exactly when the shot will save an image: one is due for name and the image can be saved.
static void vr_shot_after_draw(TexBackend *image, const char *name) {
    if (vr_shot_due(name) && vr_shot_image_savable(image)) vk_end_pass();
    vr_shot(image, name, false);
}

// Per draw, after it is recorded (draw_, unless an empty draw was omitted): the eye-image producer's three jobs, in
// this order:
//  1. an eye's scene-final draw records its stereo frame (which eye, which pose), its finished image and its scene
//     depth target (D073: the depth target that draw has attached, vr_scene_depth.h);
//  2. the placement of an eye's image into the final image: the frame's later 2D draws are its HUD, its target is
//     the final image, and it is checked to show that eye's image in that eye's half;
//  3. the game's first draw of its final image to the display (the lens pass, when it is drawn) starts the copy.
// Only for a draw into one colour target with the eye images on, by what the game says the draw is (nvn_layer_draw,
// with its VrEyeTag).
static void vr_after_draw(Prog *program, const CmdRec *command) {
    // ---- jobs 1 to 3: what the game says the draw is
    if (vr_eyes.state < 0 || !xr_runtime_eye_images_enabled() || st.rt.ncolor != 1 || !st.rt.color[0]) return;
    NvnTexture *target = st.rt.color[0];
    // What the game says this draw is (nvn_layer_draw): the finishing draw of an eye's layer, or the placement of an
    // eye's finished image. Its eye and pose come from its VrStereoFrame.
    const uint32_t layer_draw = nvn_layer_draw(command);
    if (!vr_active_eye_tag && !(layer_draw & PC_VR_LAYER_DRAW_EYE)) vr_screen_capture_note_draw(program, target);
    const bool eye_final = vr_eye_layer_draw(layer_draw, PC_VR_LAYER_DRAW_FINAL);
    const bool eye_placement = vr_eye_layer_draw(layer_draw, PC_VR_LAYER_DRAW_PLACEMENT);
    static uint64_t eye_finals, eye_placements;  // (the totals, logged now and then)
    eye_finals += eye_final;
    eye_placements += eye_placement;
    if ((eye_final || eye_placement) && (eye_finals + eye_placements) % 2000 == 1)
        LOG("[pc-vr-eyes] layer draws by their game code: %llu eye finals, %llu eye placements\n",
            (unsigned long long)eye_finals, (unsigned long long)eye_placements);
    const VrStereoFrame *stereo = (eye_final || eye_placement) ? pc_vr_stereo_frame_of(vr_draw_eye_tag) : NULL;
    const unsigned tag_eye = vr_eye_tag_eye(vr_draw_eye_tag);
    // ---- job 1: an eye's scene-final draw
    if (eye_final) {
        vr_eyes.frame.scene_seen = true;
        if (!(layer_draw & PC_VR_LAYER_DRAW_UNBOUND)) vr_eyes.frame.scene_bound_seen = true;
        // (for the shots: the image it writes, and the HDR scene it reads, the texture of the same size)
        TexBackend *output = target->backend, *input = NULL;
        for (int i = 0; i < program->fi->ntex && !input; ++i) {
            const NvnTexEntry *entry = shader_texture_entry(1, &program->fi->tex[i]);
            if (entry && entry->tex && entry->tex != target && entry->tex->width == target->width &&
                entry->tex->height == target->height)
                input = entry->tex->backend;
        }
        if (stereo) {
            const unsigned eye = tag_eye;
            vr_eyes.frame.eye_serial[eye] = vr_eye_tag_serial(vr_draw_eye_tag);
            // (D073) The eye's scene depth: the depth target the game's finishing draw of the eye layer has attached.
            vr_scene_depth.depth[eye] = st.rt.depth ? st.rt.depth->backend : NULL;
            {  // (the target named whenever an eye's changes, the first 16 times: what the game's draw attached)
                static const TexBackend *named_depth[2];
                static unsigned depth_changes;
                const TexBackend *depth_target = vr_scene_depth.depth[eye];
                if (depth_target && depth_target != named_depth[eye]) {
                    named_depth[eye] = depth_target;
                    if (depth_changes < 16) {
                        ++depth_changes;
                        LOG("[pc-vr-eyes] eye %u scene depth target: %ux%u format %d present=%llu (change %u of at most 16 "
                            "logged)\n", eye, depth_target->width, depth_target->height, (int)depth_target->format,
                            (unsigned long long)renderer_present_count(), depth_changes);
                    }
                }
            }
            if (!vr_scene_depth.depth[eye]) {  // (the first 8 times)
                static unsigned logged;
                if (logged < 8) {
                    ++logged;
                    LOG("[pc-vr-eyes] eye %u scene-final draw has no depth target present=%llu (line %u of 8)\n", eye,
                        (unsigned long long)renderer_present_count(), logged);
                }
            }
            vr_scene_depth.last_eye = (int)eye;
            if (input) vr_shot_after_draw(input, eye ? "hdr-eye1" : "hdr-eye0");
            if (output) vr_shot_after_draw(output, eye ? "eye1" : "eye0");
        } else if (output) {
            // No stereo frame (the headset asleep or unavailable): the shots still work, naming the eyes only by
            // the order of their outputs (vr_shot_scene_side). Nothing here counts as an eye's identity or admits an
            // image.
            const int side = vr_shot_scene_side(output->serial);
            if (side >= 0) {
                if (input) vr_shot_after_draw(input, side ? "hdr-scene1" : "hdr-scene0");
                vr_shot_after_draw(output, side ? "scene1" : "scene0");
            }
        }
        // (the eye scene's motion vectors: vr_exec_motion.inc)
        vr_eye_motion_scene_finished(stereo ? (int)tag_eye : -1,
                                     stereo ? vr_scene_depth.depth[tag_eye] : NULL);
        return;
    }
    // ---- job 2: the placement of an eye's image into the final image
    if (eye_placement) {
        vr_eyes.frame.placement_seen = true;  // (later 2D draws: D057's HUD)
        // The image the game places its eyes into is its final image.
        if (target->backend && target->backend != vr_eyes.final_backend) {
            static unsigned logged;
            if (logged < 8) {
                ++logged;
                LOG("[pc-vr-eyes] the final image is the eye placement's target (%ux%u, texture %llu), %s present=%llu\n",
                    target->width, target->height, (unsigned long long)target->debug_id,
                    vr_eyes.final_backend ? "not the image the lens pass showed" : "before any lens pass",
                    (unsigned long long)renderer_present_count());
            }
            vr_eyes.final_backend = target->backend;
        }
        // For an eye whose scene-final ran this frame, verify placement landed in that eye's half (tripwire).
        if (stereo && vr_eyes.frame.eye_serial[tag_eye] == vr_eye_tag_serial(vr_draw_eye_tag)) {
            const unsigned half = st.viewport[0][0] * 2 >= target->width ? 1u : 0u;
            if (!tag_eye && !half && !vr_eyes.frame.placed_eyes && !vr_eyes.frame.misplaced)
                vr_note_left_placement();
            if (tag_eye == half) vr_eyes.frame.placed_eyes |= 1u << tag_eye;
            else vr_eyes.frame.misplaced = true;
        }
        return;
    }
    // ---- job 3: the display draw
    // The lens pass (when it is drawn: vr_window_mirror): the game's first draw of its final image to the display.
    if (vr_eyes.filling_eyes) return;
    const NvnTexture *final_image = vr_display_draw_source(program, layer_draw);
    if (final_image) {
        vr_eyes.final_backend = final_image->backend;
        vr_capture_eyes(final_image->backend);
    }
}

// ----------------------------------------------------------------------------------- VR eye images: the desktop window
// D085: the window shows the left eye, letterboxed, instead of the game's Labo lens pass (vr_mirror.c, vr_mirror.h).
#include "vr_mirror.h"
#include "vr_lens_mask.h"  // (D114: the lens polygon as the headset's visible area, in draw)

// Per draw, before it is recorded (draw_). The tests that find the display draw stay here, inline and in their order;
// the mirror module is called only for that draw, which also starts the frame's copy of the eyes when the lens pass
// is not drawn. True: the draw was the lens pass, and must not be recorded.
static bool vr_window_mirror(Prog *program, uint32_t layer_draw) {
    if (vr_eyes.state < 0 || !xr_runtime_eye_images_enabled() || st.rt.ncolor != 1 || !st.rt.color[0] ||
        !program->fi->ntex)
        return false;
    NvnTexture *presented_texture = st.rt.color[0];
    const NvnTexture *display_source = vr_display_draw_source(program, layer_draw);
    TexBackend *presented = presented_texture->backend, *final_image = display_source ? display_source->backend : NULL;
    if (!final_image || !presented || !presented->image || presented->samples != 1 ||
        (presented->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return false;
    if (!vr_mirror_takes(presented, final_image)) return false;
    if (!vr_eyes.filling_eyes) {
        vr_eyes.final_backend = final_image;
        vr_capture_eyes(final_image);
    }
    const bool direct_mirror = vr_eyes.filling && (vr_eyes.filling->eyes_drawn & 1u);
    const uint32_t mirror_src_w = direct_mirror ? vr_eyes.width * 2u : final_image->width;
    const uint32_t mirror_src_h = direct_mirror ? vr_eyes.height : final_image->height;
    VrLetterbox box;  // (where the left half goes in the presented image)
    if (!vr_mirror_due(presented, mirror_src_w, mirror_src_h, &box)) return true;  // (copied this frame already, or nothing to copy)
    vk_end_pass();
    const VkImage mirror_source = direct_mirror ? vr_eyes.filling->image[0] : final_image->image;
    vr_mirror_copy(presented, mirror_source, &box);
    return true;
}

// ----------------------------------------------------------------------------- VR eye images: HUD markers in the world
// D073, D088: HUD content over the world, drawn into each eye where its marker's point is, instead of on the HUD's
// panel. The model, the spaces and units, the move and its geometry: vr_world_hud.h. Here, the hub: what only the
// executor knows (the draw's tags and constants blocks, the viewport, the scissor, the target, the stereo frame,
// the marker reports, the aim result, the focus distance, the switches) goes in as values, the move comes back into
// vr_world_hud, and the per-draw hooks below apply it (the constants c3, the scissor, the fragment position's scale).
// SAVAGEWIND_PC_VR_WORLD_HUD=0: off.

// For the vertex stage's constants c3 of a draw vr_world_hud moves (nn::ui2d's block: its first matrix gives the clip
// position; rows 0 and 1 are x and y, row 3 is w): binds a copy with the move in that matrix (vr_hud_move_patch).
// Per vertex constant buffer c3 bound (cbuf_info); the moved flag is tested first. False: not patched.
static inline bool vr_guest_range_valid(uint64_t address, uint64_t size) {
    return address >= GUEST_LO && address <= GUEST_HI && size <= GUEST_HI - address;
}

static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size);
static bool vr_world_hud_patch(uint64_t address, uint64_t size, VkDescriptorBufferInfo *out) {
    if (!vr_world_hud.active || size < 64) return false;
    static float block[0x10000 / 4];
    const uint64_t copied = size > sizeof block ? sizeof block : size;
    if (!vr_guest_range_valid(address, copied)) return false;
    memcpy(block, (const void *)(uintptr_t)address, copied);
    vr_hud_move_patch(&vr_world_hud.move, block);
    *out = ubo_span(vk_transient_copy(block, copied, 256), copied);
    return true;
}

// Before begin_pass, for a draw vr_is_hud_draw sent to the HUD's image: whether it is a marker's. If it is,
// sets up vr_world_hud's move so the draw goes into its eye's half instead (vr_hud_marker_move: _patch, _scissor,
// _rscale), and returns true.
static bool vr_world_hud_draw(void) {
    if (!st.rt.color[0]) return false;
    // D088: where the draw goes. Exactly: the game stored a reported point into its pane, or one of its parents
    // (vr_draw_marker, the binding: the helper's markers, the speech balloons), or its pane belongs to an aiming
    // reticle (vr_draw_role). A piece at the game's own fixed HUD place (PC_VR_MARKER_FLAT) and everything else stay
    // on the panel.
    if (vr_draw_marker == PC_VR_MARKER_FLAT) return false;
    if (!vr_draw_marker && vr_draw_role != PC_VR_PANE_RETICLE) return false;
    const Range pane_constants = st.ubuf[0][0], offset_constants = st.ubuf[0][10];
    if (pane_constants.size < 64 || !vr_guest_range_valid(pane_constants.addr, pane_constants.size) ||
        offset_constants.size < 4 || !vr_guest_range_valid(offset_constants.addr, 4) || st.ds[0])
        return false;  // (no depth test: ui2d's)
    // Only nn::ui2d's blocks, as hud_patch tells them, of a pane or a text.
    float origin[2];  // where the pane's (or the text's) origin is, in the layer's NDC before the Labo offset (the log)
    float pane_size;  // the pane's larger side in layout units (0: a text; the log)
    if (!vr_hud_marker_block((const float *)(uintptr_t)pane_constants.addr, pane_constants.size, origin, &pane_size))
        return false;
    const float *viewport = st.viewport[0], half_width = st.rt.color[0]->width * 0.5f;
    if (!vr_hud_one_half(viewport, half_width)) return false;  // (a draw over one half only)
    const unsigned eye = vr_hud_eye_of_half(viewport, half_width);
    const VrStereoFrame *stereo = pc_vr_stereo_frame(vr_eyes.frame.eye_serial[eye], eye);
    if (!stereo || !(stereo->units_per_meter > 0) || !stereo->pose.calibration.epoch) return false;

    // Which point the draw belongs to (marker).
    PcVrHudPoint linked;
    const PcVrHudPoint *marker = NULL;
    if (vr_draw_marker && pc_vr_hud_point_by_seq(vr_draw_marker, &linked)) {
        // Linked by pane: the report bound to it, however old (the binding keeps a copy when the ring has moved on),
        // scaled to where the panes are drawn.
        vr_hud_marker_on_layer(&linked);
        marker = &linked;
        ++vr_world_hud.exact;
    } else if (vr_draw_role == PC_VR_PANE_RETICLE) {
        vr_aim_last_used_frame = renderer_present_count();
        if (vr_aim_result.distance > 0) {
            // A reticle's pane (the bow's, a rune's, a thrown weapon's): on the aim ray, at the depth the scene has there
            // (vr_aim.c), about the layout's centre. The last distance is held however old (D101; there is none only
            // before the first since the game reset), as the rune aim holds it: no window of presents (backlog 9).
            linked = vr_hud_reticle_point(vr_aim_result.distance);
            marker = &linked;
        }
    }
    if (!marker) {
        ++vr_world_hud.unmatched;
        return false;
    }

    // The marker's point in the eye's view, and where in its image.
    VrHudMarkerView seen;
    const VrHudSight sight = vr_hud_marker_view(marker, stereo, eye, &seen);
    if (sight == VR_HUD_BEHIND) {
        ++vr_world_hud.behind;
        return false;
    }
    if (sight != VR_HUD_SEEN) return false;  // (a FOV with no width or height)
    const double labo_offset = ((const float *)(uintptr_t)offset_constants.addr)[0];  // (this half's Labo offset, NDC)
    const double tan_per_pixel = VR_SCREEN_TAN_PER_PIXEL;  // (on the HUD panel)
    // Fixed world-space reference distance (6.0 game units at the active world scale): keeps natural perspective for
    // nearby markers without resizing unrelated markers when Magnesis, bow aim or camera zoom shifts the camera target.
    const double reference_distance = vr_hud_reference_distance(stereo->units_per_meter);
    // Project the marker's panes, or the reticle and its count on the aim ray, as one card for both eyes.
    VrHudMarkerPlacement placed;
    vr_hud_marker_move(&seen, marker, viewport, labo_offset, tan_per_pixel, reference_distance, &vr_world_hud.move,
                       &placed);
    ++vr_world_hud.draws;
    ++vr_world_hud.frame_draws;
    return true;
}

// Full-screen fade panes (Fade, FadeDemo_00, GameOver_00), known by their role (pc_vr_pane_role), are drawn into each
// eye's half of the final image, which is that eye's whole view, instead of only into the HUD's image, whose panel
// covers a small rectangle. Enlarged about the half's centre so the Labo offset leaves no strip; solid, so nothing
// else changes. Per HUD draw outside a held scene (vr_route_hud_draw), before the marker's placement; sets
// vr_world_hud's move when it takes the draw.
static bool vr_hud_fade(Prog *program) {
    (void)program;
    if (!st.rt.color[0] || vr_draw_role != PC_VR_PANE_FADE || st.ds[0]) return false;
    const float *viewport = st.viewport[0], half_width = st.rt.color[0]->width * 0.5f;
    if (!vr_hud_one_half(viewport, half_width)) return false;
    const Range offset_constants = st.ubuf[0][10];  // (this half's Labo offset, as vr_world_hud_draw reads it)
    const double labo_offset = offset_constants.size >= 4 && vr_guest_range_valid(offset_constants.addr, 4) ?
        ((const float *)(uintptr_t)offset_constants.addr)[0] : 0;
    vr_hud_fade_move(&vr_world_hud.move, viewport, labo_offset);
    return true;
}

// After apply_scissor, for a draw vr_world_hud moves: the eye's half. The draw's viewport stays the game's, the half's,
// and its vertices are moved inside it. A scissor of the game's own smaller than that viewport (a clip of the pane's
// contents) moves with the draw (vr_hud_move_scissor). Set only when it differs from the one set. Per draw (draw_);
// the moved flag is tested first.
static void vr_world_hud_scissor(void) {
    if (!vr_world_hud.active || !dc.sc.extent.width || !dc.sc.extent.height) return;
    int pixels[4];  // left, top, right, bottom, in the pass's device pixels
    vr_hud_move_scissor(&vr_world_hud.move, st.viewport[0], st.scissor[0], st.rt.color[0]->height, drw.vp_sx,
                        drw.vp_sy, drw.vp_ox, drw.vp_oy, ps.w, ps.h, pixels);
    VkRect2D rect = {{pixels[0], pixels[1]}, {(uint32_t)(pixels[2] - pixels[0]), (uint32_t)(pixels[3] - pixels[1])}};
    if (!memcmp(&dc.sc, &rect, sizeof rect)) return;
    rec_CmdSetScissor(vk_cmd(), 0, 1, &rect);
    dc.sc = rect;
}

// For shaders that read the fragment's position (rscale: {s_x, s_y, o_x, o_y}, the guest-to-device mapping): the move
// without its turn folded in (vr_hud_move_rscale). Per draw (draw_, after the scissor); the moved flag is tested first.
static void vr_world_hud_rscale(float rscale[4]) {
    if (!vr_world_hud.active) return;
    vr_hud_move_rscale(&vr_world_hud.move, rscale);
}

// --------------------------------------------------------------------------- VR eye images: where a HUD draw goes
// D057, D072, D073, D088, D097: the route of a draw vr_is_hud_draw sent to the HUD's image (vr_draw_route.h: the
// routes, what the player sees, the precedence). Per HUD draw, from draw_ before its pass begins. The hub: gathers the
// draw's tags (its marker value, its pane's role, its screen's kind only when the route reads it) and the frame's
// finding, asks the route, tries the placements and asks the backdrop's fate when the route so far needs them, in that
// order, and applies the answer: vr_draw_to_hud_image, vr_world_hud.active, the backdrop flags, the counts of
// left-out draws, the pane log. Returns the route; draw_ counts a left-out draw as skipped and returns.
static VrDrawRoute vr_route_hud_draw(Prog *program) {
    vr_fade_hud_pending = false;
    if (vr_fade_hud_pass) {
        if (!vr_hud_fade(program)) {
            vr_draw_to_hud_image = false;
            return VR_DRAW_LEFT_OUT_BACKDROP;
        }
        vr_world_hud.active = true;
        vr_backdrop_erase = true;
        return VR_DRAW_HUD_ERASE;
    }
    const VrDrawLink link = vr_draw_link(vr_draw_marker);
    const PcVrScreenKind screen_kind = vr_draw_route_reads_screen(link) ?
        pc_vr_screen_kind(vr_draw_screen) : PC_VR_SCREEN_NONE;
    VrDrawRoute route = vr_draw_route_ask(&(VrDrawTags){link, vr_draw_role, screen_kind});
    if (route == VR_DRAW_LEFT_OUT_UNLINKED_WORLD) {
        vr_draw_to_hud_image = false;
        ++vr_unlinked_world.frame_draws;  // (the guard's log: vr_unlinked_world_present)
        if (vr_draw_pane)  // [pc-vr-audit]
            pc_vr_pane_log_kind(vr_draw_pane, vr_draw_route_log_kind(route), vr_draw_route_log_name(route));
        return route;
    }
    // Into its eye's half when a placement takes it, the fade's first, then the marker's (each counts and logs its
    // own, and sets the move).
    const bool fade_placed = route == VR_DRAW_EYE_HALF && vr_hud_fade(program);
    const bool marker_placed = !fade_placed && route == VR_DRAW_EYE_HALF && vr_world_hud_draw();
    route = vr_draw_route_placed(route, fade_placed, marker_placed);
    vr_world_hud.active = vr_draw_route_moved(route);
    if (vr_world_hud.active) {
        if (vr_draw_pane)  // [pc-vr-audit] SAVAGEWIND_LOG_PANES
            pc_vr_pane_log_kind(vr_draw_pane, vr_draw_route_log_kind(route), vr_draw_route_log_name(route));
        if (route == VR_DRAW_EYE_HALF_FADE && st.viewport[0][0] == 0 &&
            vr_eyes.filling && vr_eyes.filling->hud)
            vr_fade_hud_pending = true;
        vr_draw_to_hud_image = false;  // (D073: into its eye's half, at its marker's point; or a fade)
        return route;
    }
    // Flat HUD draws go to the cropped left-half slot->image[2]; drop right-half Labo duplicates before backdrop/pass setup.
    if (st.rt.color[0] && st.viewport[0][0] >= st.rt.color[0]->width * 0.5f) {
        vr_draw_to_hud_image = false;
        return VR_DRAW_LEFT_OUT_RIGHT_HUD;
    }
    if (vr_draw_pane)  // [pc-vr-audit] SAVAGEWIND_LOG_PANES
        pc_vr_pane_log_kind(vr_draw_pane, vr_draw_route_log_kind(route), vr_draw_route_log_name(route));
    // The HUD's image, by the backdrop's fate.
    route = vr_draw_route_backdrop(route, vr_hud_backdrop_fate(program));
    if (vr_draw_pane && route != VR_DRAW_HUD)  // [pc-vr-audit] SAVAGEWIND_LOG_PANES
        pc_vr_pane_log_kind(vr_draw_pane, vr_draw_route_log_kind(route), vr_draw_route_log_name(route));
    if (route == VR_DRAW_LEFT_OUT_BACKDROP) {  // (the game's picture of the world: left out)
        vr_draw_to_hud_image = false;
        return route;
    }
    vr_backdrop_pictures_black = vr_draw_route_over_black(route);  // (a fade's alpha, its ramp's, over opaque black)
    vr_backdrop_erase = vr_draw_route_erases(route);
    const uint64_t present = renderer_present_count() + 1;
    if (vr_backdrop_erase) {
        if (vr_hud_backdrop.drawn == present && vr_eyes.filling && vr_eyes.filling->hud) {
            vr_draw_to_hud_image = false;
            vr_draw_to_hud_mask = true;
            vr_hud_mask_apply_pending = true;
        }
    } else if (vr_draw_to_hud_image && st.viewport[0][0] == 0 && vr_draw_capture_epoch &&
               vr_draw_capture_epoch != vr_hud_backdrop_epoch) {
        vr_hud_backdrop_epoch = vr_draw_capture_epoch;
        if (vr_eyes.filling && vr_eyes.filling->hud)
            vr_hud_backdrop_snapshot(vr_eyes.filling, present);
    }
    return route;
}

// ----------------------------------------------------------------------------- VR eye images: offering the frame to XR
// Called from backend_present, under gpu_lock, after the present's submission (so this frame's draws come before
// it in queue order). Takes this frame's findings, resets them for the next frame, classifies the frame
// (vr_frame_classify, vr_frame.h) and offers the filled slot to the XR owner thread as one of:
//   scene             both eyes rendered by one stereo frame and each placed in its own half: the eye images,
//                     with the pose they were rendered for;
//   scene-hud         the same, with the HUD's image on its panel over them (D057);
//   menu-panel        no scene: the left half on the menu panel, anchored at the calibration (D056).
// Anything else (an incomplete, unbound, or misplaced scene, or no pose for a menu) is not offered, and the slot is released.
// The producer's part is vr_eyes.c's (vr_eyes_present); around it this file resets its own per-frame VR state. None
// of this file's resets touches the producer's state or submits, so they may come before the producer's call.
#include "vr_drs.h"
void vk_vr_present(uint64_t game_present_id) {
    vr_left_placement.pending = 0;
    pc_vr_screens_log();
    vr_dlaa_present();
    {
        const uint64_t drs_gpu_ns = vr_drs_gpu_ns;
        vr_drs_gpu_ns = 0;
        vr_drs_on_present(drs_gpu_ns, cum_draws);
    }
    vr_fade_hud_pending = vr_fade_hud_pass = false;
    vr_hud_mask_apply_pending = false;
    vr_hud_backdrop_epoch = 0;
    if (game_present_id) vr_unlinked_world_present(game_present_id);
    vr_scene_depth_reset(&vr_scene_depth);
    vr_active_eye_tag = 0;
    vr_world_hud.frame_draws = 0;
    vr_eyes_present(game_present_id, submit_seq);
    // (the late-frame trace: the pair is offered; this thread's counts so far, of which the frame's part is kept)
    pc_vr_frame_trace_offered(game_present_id, cum_draws, cum_submits, (uint64_t)atomic_load(&stat_compiles), cum_wait,
                              stat_upload_bytes, atomic_load(&g_vram_alloc_ns));
}

// ----------------------------------------------------------------------------- Per-draw, lens-cache, split & reset hooks

// Unpacks the PC VR command tags at the start of draw().
static inline void vr_draw_begin(const CmdRec *command) {
    vr_draw_screen = nvn_screen_tag(command);
    vr_draw_capture_epoch = nvn_capture_epoch(command);
    vr_draw_role = (PcVrPaneRole)nvn_pane_role(command);
    vr_draw_eye_tag = nvn_eye_tag(command);
    vr_draw_layer_draw = nvn_layer_draw(command);
    vr_draw_rune_test = (vr_draw_layer_draw & PC_VR_LAYER_DRAW_RUNE_TEST) != 0;
    vr_draw_field_cloud = false;
    vr_draw_marker = nvn_marker_tag(command);
    vr_draw_pane = 0;
    if (vr_draw_marker & PC_VR_PANE_LOG_TAG) {
        vr_draw_pane = vr_draw_marker & ~PC_VR_PANE_LOG_TAG;
        vr_draw_marker = 0;
    }
}

// Holds a program or pipeline skipped while building for the rest of the stereo frame so it never appears in one eye only.
static bool vr_stereo_hold(uint64_t *skipped_at, int state, bool must_happen) {
    if (state == 1 && !*skipped_at) return false;
    if (!pc_vr_enabled()) return false;
    const uint64_t mark = renderer_present_count() + 1;
    if (state == 0) {
        *skipped_at = mark;
        return false;
    }
    if (state != 1) return false;
    if (*skipped_at != mark) {
        *skipped_at = 0;
        return false;
    }
    if (must_happen) return false;
    stat_stereo_holds++;
    return true;
}

// [pc-vr-audit] Logs UI panes reaching past 0.93 NDC in the HUD layer or drawing into their own texture (SAVAGEWIND_LOG_PANES).
static void vr_audit_ui_pane_reach(void) {
    if (!vr_draw_screen || !pc_vr_pane_log_on() || st.ubuf[0][10].addr < GUEST_LO || st.ubuf[0][10].addr >= GUEST_HI ||
        GUEST_HI - st.ubuf[0][10].addr < 4 || st.ubuf[0][10].size < 4 || st.rt.ncolor < 1 || !st.rt.color[0])
        return;
    const float lens_shift = ((const float *)(uintptr_t)st.ubuf[0][10].addr)[0];
    static struct { uint32_t screen, pane, width; bool own; } seen[96];
    static unsigned seen_count;
    const bool own_texture = !vr_draw_to_hud_image && !vr_world_hud.active && !vr_is_final_image(st.rt.color[0]);
    float min_x = 0, max_x = 0;
    bool reaches = false;
    if (vr_draw_to_hud_image && st.ubuf[0][0].addr >= GUEST_LO && st.ubuf[0][0].addr < GUEST_HI &&
        GUEST_HI - st.ubuf[0][0].addr >= 34 * 16 && st.ubuf[0][0].size >= 34 * 16) {
        const float *block = (const float *)(uintptr_t)st.ubuf[0][0].addr;
        const float *model_view = block + 16, *rect = block + 33 * 4;
        if (block[0] > 0 && block[14] == -1 && block[15] == 0 && rect[0] > 0 && rect[1] > 0) {
            min_x = 1e9f;
            max_x = -1e9f;
            bool ahead = true;
            for (int corner = 0; corner < 4 && ahead; ++corner) {
                const float corner_x = (corner & 1) * rect[0] + rect[2];
                const float corner_y = rect[3] - (corner >> 1) * rect[1];
                const float corner_depth = -(model_view[8] * corner_x + model_view[9] * corner_y + model_view[11]);
                ahead = corner_depth > 0;
                if (!ahead) break;
                const float ndc_x =
                    block[0] * (model_view[0] * corner_x + model_view[1] * corner_y + model_view[3]) / corner_depth;
                min_x = fminf(min_x, ndc_x);
                max_x = fmaxf(max_x, ndc_x);
            }
            reaches = ahead && (max_x + lens_shift > 0.93f || min_x + lens_shift < -0.93f) && max_x - min_x < 1.8f;
        }
    }
    if (!reaches && !own_texture) return;
    unsigned idx = 0;
    while (idx < seen_count && !(seen[idx].screen == vr_draw_screen && seen[idx].pane == vr_draw_pane &&
                                 seen[idx].width == st.rt.color[0]->width && seen[idx].own == own_texture))
        ++idx;
    if (idx == seen_count && seen_count < 96) {
        seen[seen_count++] = (__typeof__(seen[0])){vr_draw_screen, vr_draw_pane, st.rt.color[0]->width, own_texture};
        const char *screen = pc_vr_screen_name(vr_draw_screen);
        if (own_texture)
            LOG("[pc-vr-ui] screen=%s pane=%s draws into its own %ux%u texture with a lens shift of %.4f\n",
                screen ? screen : "-", pc_vr_pane_log_name(vr_draw_pane), st.rt.color[0]->width,
                st.rt.color[0]->height, lens_shift);
        else
            LOG("[pc-vr-ui] screen=%s pane=%s reaches from %.3f to %.3f of the HUD's layer with its lens shift of "
                "%.4f (the screen's edge is 0.92, the layer's 1)\n", screen ? screen : "-",
                pc_vr_pane_log_name(vr_draw_pane), min_x + lens_shift, max_x + lens_shift, lens_shift);
    }
}

// On-demand fallback when a non-eye, non-HUD, non-display draw reads or writes combined after direct eye draws:
// materializes combined from slot->image[0..1] (and on unexpected writes, clears eyes_drawn so the lens pass captures
// the modified combined back into the slot). Logged up to 16 times so gameplay readers/writers stay visible.
static void vr_combined_direct_guard(Prog *program) {
    static unsigned write_logs, read_logs;
    if (st.rt.ncolor == 1 && vr_is_final_image(st.rt.color[0])) {
        TexBackend *combined_backend = st.rt.color[0]->backend;
        if (!vr_eyes.combined_synced) {
            vk_end_pass();
            vr_eyes_blit_to_combined(vr_eyes.filling, combined_backend);
            vr_eyes.combined_synced = true;
        }
        vr_eyes.filling->eyes_drawn = 0;
        if (write_logs < 16) {
            ++write_logs;
            LOG("[pc-vr-eyes] fallback write to combined after direct eyes: fs=%016llx screen=%u layer=%#x vp=%.0f,%.0f,%.0f,%.0f present=%llu\n",
                (unsigned long long)g_cur_fs_hash, vr_draw_screen, vr_draw_layer_draw,
                st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3],
                (unsigned long long)renderer_present_count());
        }
        return;
    }
    if (vr_eyes.combined_synced || vr_backdrop_pictures_black || !vr_eyes.final_backend) return;
    for (int i = 0; i < program->fi->ntex; ++i) {
        NvnTexture *sampled = shader_texture_object(1, &program->fi->tex[i]);
        if (!sampled || sampled->backend != vr_eyes.final_backend) continue;
        vk_end_pass();
        vr_eyes_blit_to_combined(vr_eyes.filling, sampled->backend);
        vr_eyes.combined_synced = true;
        if (read_logs < 16) {
            ++read_logs;
            const char *screen_name = vr_draw_screen ? pc_vr_screen_name(vr_draw_screen) : NULL;
            LOG("[pc-vr-eyes] synced combined on demand for reader fs=%016llx screen=%s(%u) pane=%s role=%u epoch=%u rt=%ux%u present=%llu\n",
                (unsigned long long)g_cur_fs_hash, screen_name ? screen_name : "-", vr_draw_screen,
                vr_draw_pane ? pc_vr_pane_log_name(vr_draw_pane) : "-", (unsigned)vr_draw_role,
                vr_draw_capture_epoch, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0u,
                st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0u,
                (unsigned long long)renderer_present_count());
        }
        return;
    }
}

// Returns the stereo eye index (0 or 1) and fills fov_out when the current draw targets a full-resolution eye scene
// colour pass eligible for radial VRS (G-buffer, deferred lighting, forward/transparencies); -1 otherwise.
// Returns the stereo eye index (0 or 1) and fills fov_out when the current draw targets a full-resolution eye scene
// colour pass eligible for radial VRS (G-buffer, deferred lighting, forward/transparencies); -1 otherwise.
static struct {
    VrEyeTag tag;
    uint64_t rt_gen;
    uint32_t layer_draw;
    int vrs_mode, to_eye, eye;
    bool to_hud, to_mask, valid;
    float fov[4];
} vr_vrs_eye_memo;

static int vr_vrs_select_eye(float fov_out[4]) {
    if (!g_vk.vrs) return -1;
    const int vrs_mode = (int)pc_vr_config()->settings.vrs;
    if (vrs_mode == PC_VR_VRS_OFF) return -1;
    const VrEyeTag tag = vr_draw_eye_tag ? vr_draw_eye_tag : vr_active_eye_tag;
    if (!tag || vr_draw_to_hud_image || vr_draw_to_hud_mask || vr_draw_to_eye >= 0) return -1;
    if ((vr_draw_layer_draw & (PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_UNBOUND)) != 0 ||
        (vr_draw_layer_draw & PC_VR_LAYER_DRAW_KIND) != PC_VR_LAYER_DRAW_NONE)
        return -1;
    if (vr_vrs_eye_memo.valid && vr_vrs_eye_memo.tag == tag && vr_vrs_eye_memo.rt_gen == rt_gen &&
        vr_vrs_eye_memo.layer_draw == vr_draw_layer_draw && vr_vrs_eye_memo.vrs_mode == vrs_mode &&
        vr_vrs_eye_memo.to_hud == vr_draw_to_hud_image && vr_vrs_eye_memo.to_mask == vr_draw_to_hud_mask &&
        vr_vrs_eye_memo.to_eye == vr_draw_to_eye) {
        if (vr_vrs_eye_memo.eye >= 0) memcpy(fov_out, vr_vrs_eye_memo.fov, sizeof vr_vrs_eye_memo.fov);
        return vr_vrs_eye_memo.eye;
    }
    int eye_out = -1;
    if (st.rt.ncolor > 0 && st.rt.color[0]) {
        NvnTexture *t0 = st.rt.color[0];
        if (t0->width >= 700 && t0->height >= 700 && t0->samples <= 1 && !(t0->flags & 0x40) &&
            !(st.rt.has_cview[0] && (st.rt.cview[0].setmask & 1) && st.rt.cview[0].base_level != 0) &&
            !(st.rt.ncolor == 1 && t0->format <= 0x0C) && vk_texture_scale_group(t0) == 0x80) {  // RS_EYE
            const VrStereoFrame *stereo = pc_vr_stereo_frame_of(tag);
            const unsigned eye = vr_eye_tag_eye(tag);
            if (stereo && eye < 2) {
                memcpy(fov_out, stereo->eyes[eye].fov_tangents, 4 * sizeof(float));
                memcpy(vr_vrs_eye_memo.fov, fov_out, sizeof vr_vrs_eye_memo.fov);
                eye_out = (int)eye;
            }
        }
    }
    vr_vrs_eye_memo.tag = tag;
    vr_vrs_eye_memo.rt_gen = rt_gen;
    vr_vrs_eye_memo.layer_draw = vr_draw_layer_draw;
    vr_vrs_eye_memo.vrs_mode = vrs_mode;
    vr_vrs_eye_memo.to_hud = vr_draw_to_hud_image;
    vr_vrs_eye_memo.to_mask = vr_draw_to_hud_mask;
    vr_vrs_eye_memo.to_eye = vr_draw_to_eye;
    vr_vrs_eye_memo.eye = eye_out;
    vr_vrs_eye_memo.valid = true;
    return eye_out;
}

static __attribute__((noinline)) void vr_fxaa_bypass_build(Prog *pr) {
    pr->vr_fxaa_tried = true;
    if (!vr_fxaa_bypass_matches(g_cur_fs_hash, pr->fi, &pr->fkey)) return;
    char *src = vr_fxaa_bypass_source();
    ShaderInfo *fi = calloc(1, sizeof *fi);
    Prog *b = calloc(1, sizeof *b);
    if (!src || !fi || !b || !vr_fxaa_bypass_init_info(fi, pr->fi, src)) {
        free(src);
        free(fi);
        free(b);
        return;
    }
    b->vi = pr->vi;
    b->fi = fi;
    memcpy(b->code, pr->code, sizeof b->code);
    memcpy(b->cmax, pr->cmax, sizeof b->cmax);
    b->vkey = pr->vkey;
    b->fkey = pr->fkey;
    b->vs_uses_vid = pr->vs_uses_vid;
    b->vr_field_cloud = pr->vr_field_cloud;
    b->vr_lens_about_axis = pr->vr_lens_about_axis;
    b->lean = pr->lean;
    atomic_store(&b->state, 0);
    compile_program(b);
    if (atomic_load(&b->state) != 1) {
        LOG("[pc-vr] FXAA bypass failed to compile; keeping game FXAA shader\n");
        free(src);
        free(fi);
        free(b);
        return;
    }
    pr->vr_fxaa_bypass = b;
    LOG("[pc-vr] FXAA off: replaced 5-tap console FXAA (fs %016llx) with 1-tap passthrough\n",
        (unsigned long long)g_cur_fs_hash);
}

// Replaces BOTW's 5-tap Console FXAA fragment shader with a 1-tap texture(t0, v0.xy) passthrough
// whenever FXAA is dynamically off in PC VR (same condition as exec.c drw.fxaa_off).
static inline void vr_fxaa_bypass_apply(Prog **program_ptr) {
    if (__builtin_expect(g_cur_fs_hash != VR_FXAA_CONSOLE_FS_HASH || !pc_vr_enabled(), 1)) return;
    if (g_settings.game_fxaa && !rt_temporal_upscaler() && !vr_dlaa_enabled()) return;
    Prog *pr = *program_ptr;
    if (!pr) return;
    if (__builtin_expect(!pr->vr_fxaa_bypass && !pr->vr_fxaa_tried, 0)) vr_fxaa_bypass_build(pr);
    if (pr->vr_fxaa_bypass) *program_ptr = pr->vr_fxaa_bypass;
}

static inline void vr_ham_draw_prepare(const Prog *pr, const CmdRec *r, bool indexed);
static inline void vr_ham_after_begin_pass(void);

// Routes a draw before begin_pass(); returns false if the draw should be skipped (handled/left out).
static bool vr_draw_route_begin(Prog **program_ptr, const CmdRec *r, bool indexed) {
    Prog *program = *program_ptr;
    vr_draw_field_cloud = program->vr_field_cloud;
    vr_backdrop_pictures_black = vr_backdrop_erase = vr_offscreen_capture_clear = false;
    vr_draw_to_hud_mask = false;
    vr_draw_to_eye = -1;
    vr_draw_vrs_eye = -1;
    vr_draw_ham.pending = vr_draw_ham.ready = false;
    // Track the active stereo eye from its first tagged draw (lens_hidden) until eye_final closes the eye.
    if (vr_eye_layer_draw(vr_draw_layer_draw, PC_VR_LAYER_DRAW_FINAL)) {
        vr_active_eye_tag = 0;
    } else if (vr_draw_eye_tag && (vr_draw_layer_draw & PC_VR_LAYER_DRAW_KIND) == PC_VR_LAYER_DRAW_NONE &&
               !(vr_draw_layer_draw & PC_VR_LAYER_DRAW_UNBOUND)) {
        vr_active_eye_tag = vr_draw_eye_tag;
    }
    // Skip non-eye 3D overlay placements (PauseMenu 3D Link layer 0xa) on live-world frames (e.g. the 1-frame
    // closing transition when layer 1 resumes before layer 0xa hides) so they never stamp flat into combined.
    if (vr_eyes.state > 0 && vr_eyes.frame.placement_seen && !vr_draw_screen && st.rt.ncolor == 1 &&
        vr_is_final_image(st.rt.color[0]) &&
        (vr_draw_layer_draw & PC_VR_LAYER_DRAW_KIND) == PC_VR_LAYER_DRAW_PLACEMENT &&
        !(vr_draw_layer_draw & PC_VR_LAYER_DRAW_EYE))
        return false;
    vr_fxaa_bypass_apply(program_ptr);
    program = *program_ptr;
    const bool depth_or_stencil_tested = st.rt.depth && (st.ds[0] || st.ds[3]);
    const uint64_t present = renderer_present_count() + 1;
    // Direct-to-slot eye placement: render each eye straight into VrEyeSlot::image[eye] (R8G8B8A8_SRGB) instead of the
    // shared side-by-side combined target, eliminating the lens-pass eye blit on scene frames.
    if (xr_runtime_eye_images_enabled() && vr_eyes.state >= 0 && !vr_eyes.flip &&
        vr_eyes.eye_skipped_frame != present && st.rt.ncolor == 1 && st.rt.color[0] &&
        !depth_or_stencil_tested && vr_eye_layer_draw(vr_draw_layer_draw, PC_VR_LAYER_DRAW_PLACEMENT)) {
        vr_draw_to_hud_image = false;
        vr_world_hud.active = false;
        vr_draw_to_eye = st.viewport[0][0] * 2 >= st.rt.color[0]->width ? 1 : 0;
        vr_hud_erase_key_sync();
        return true;
    }
    vr_draw_to_hud_image = vr_is_hud_draw();
    if (!vr_draw_to_hud_image) {
        vr_world_hud.active = false;
        vr_backdrop_pictures_black = vr_offscreen_box_over_black(program);
    } else if (vr_draw_route_left_out(vr_route_hud_draw(program))) {
        return false;
    } else if (!vr_draw_to_hud_image && !vr_draw_to_hud_mask && vr_world_hud.active &&
               vr_eyes.filling && !vr_eyes.flip && st.rt.color[0] && !depth_or_stencil_tested) {
        // Route world-tied markers, reticles, and fades directly onto the eye slot image when that eye rendered direct.
        const unsigned eye = vr_hud_eye_of_half(st.viewport[0], st.rt.color[0]->width * 0.5f);
        if (vr_eyes.filling->eyes_drawn & (1u << eye)) vr_draw_to_eye = (int)eye;
    }
    if (vr_eyes.filling && vr_eyes.filling->eyes_drawn && !vr_draw_eye_tag &&
        !vr_draw_to_hud_image && !vr_draw_to_hud_mask && vr_draw_to_eye < 0 &&
        (vr_draw_layer_draw & PC_VR_LAYER_DRAW_KIND) != PC_VR_LAYER_DRAW_DISPLAY) {
        vr_combined_direct_guard(program);
    }
    vr_hud_erase_key_sync();
    vr_audit_ui_pane_reach();
    vr_draw_vrs_eye = vr_vrs_select_eye(vr_draw_vrs_fov);
    vr_ham_draw_prepare(*program_ptr, r, indexed);
    return true;
}

static inline void vr_draw_route_end_pass_begin(void) {
    vr_draw_to_hud_image = false;
    vr_draw_to_hud_mask = false;
    vr_draw_to_eye = -1;
    vr_draw_vrs_eye = -1;
    vr_ham_after_begin_pass();
}

// Submission-local GPU staging cache for PC VR's static headset visibility-mask meshes (~370-400 draws/frame).
static struct {
    uint64_t seq;
    const uint16_t *indices;
    uint32_t index_count, version, max_index;
    uint64_t vertex_address, vertex_size;
    VkSpan ib, vb;
} vr_lens_gpu_cache[16];
static unsigned vr_lens_gpu_next;

static void vr_lens_gpu_reset(void) {
    memset(vr_lens_gpu_cache, 0, sizeof vr_lens_gpu_cache);
    vr_lens_gpu_next = 0;
}

static void vr_lens_stage_draw(const VrLensDraw *lens, uint32_t restart, VkSpan *ib_out, VkSpan *vb_out,
                               uint32_t *max_index_out) {
    const uint64_t seq = vr_frame_seq();
    for (unsigned idx = 0; idx < 16; ++idx) {
        if (vr_lens_gpu_cache[idx].seq == seq && vr_lens_gpu_cache[idx].indices == lens->indices &&
            vr_lens_gpu_cache[idx].index_count == lens->index_count &&
            vr_lens_gpu_cache[idx].vertex_address == lens->vertex_address &&
            vr_lens_gpu_cache[idx].vertex_size == lens->vertex_size &&
            vr_lens_gpu_cache[idx].version == lens->version) {
            *ib_out = vr_lens_gpu_cache[idx].ib;
            *vb_out = vr_lens_gpu_cache[idx].vb;
            *max_index_out = vr_lens_gpu_cache[idx].max_index;
            return;
        }
    }
    if (profd) prof_index_copy++;
    const size_t ib_bytes = (size_t)lens->index_count * sizeof(uint16_t);
    const VkSpan ib = vk_transient(ib_bytes + 4, 4);
    if (ib_bytes) memcpy(ib.ptr, lens->indices, ib_bytes);
    memset((uint8_t *)ib.ptr + ib_bytes, 0, 4);
    uint32_t max_index = *max_index_out;
    for (uint32_t i = 0; i < lens->index_count; ++i) {
        const uint16_t v = lens->indices[i];
        if ((!st.prim_restart || v != (uint16_t)restart) && v > max_index) max_index = v;
    }
    const VkSpan vb = vk_transient_copy((const void *)(uintptr_t)lens->vertex_address, lens->vertex_size, 16);
    const unsigned slot = vr_lens_gpu_next++ & 15u;
    vr_lens_gpu_cache[slot] = (__typeof__(vr_lens_gpu_cache[0])){
        .seq = seq, .indices = lens->indices, .index_count = lens->index_count,
        .version = lens->version, .max_index = max_index,
        .vertex_address = lens->vertex_address, .vertex_size = lens->vertex_size,
        .ib = ib, .vb = vb};
    *ib_out = ib;
    *vb_out = vb;
    *max_index_out = max_index;
}

// Prepares Hidden-Area Masking for BOTW's unmasked 3-vertex full-screen depth/material passes (vr_fs_ham.h).
// Cold path stays out-of-line so draw_()'s hot stack frame and I-cache stay untouched on the 99.9% non-candidate draws.
static __attribute__((noinline)) void vr_ham_draw_prepare_slow(const Prog *pr, const CmdRec *r) {
    if (!vr_ham_passes_enabled() || fbk.draw || vr_draw_to_hud_image || vr_draw_to_hud_mask ||
        vr_draw_to_eye >= 0)
        return;
    if ((vr_draw_layer_draw & (PC_VR_LAYER_DRAW_LENS | PC_VR_LAYER_DRAW_LENS_HIDDEN | PC_VR_LAYER_DRAW_UNBOUND)) != 0 ||
        (vr_draw_layer_draw & PC_VR_LAYER_DRAW_KIND) != PC_VR_LAYER_DRAW_NONE)
        return;
    const VrEyeTag tag = vr_draw_eye_tag ? vr_draw_eye_tag : vr_active_eye_tag;
    if (!tag || tag != vr_lens_hidden_masked_tag()) return;

    NvnTexture *c0 = st.rt.ncolor > 0 ? st.rt.color[0] : NULL;
    NvnTexture *dt = st.rt.depth;
    const bool c0_ok = c0 && c0->target == 1 && c0->samples <= 1 && !(c0->flags & 0x40) &&
        !(st.rt.has_cview[0] && (st.rt.cview[0].setmask & 1) && st.rt.cview[0].base_level != 0) &&
        !(st.rt.has_cview[0] && (st.rt.cview[0].setmask & 2) && st.rt.cview[0].min_layer != 0);
    const bool dt_ok = dt && dt->target == 1 && dt->samples <= 1 &&
        !(st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level != 0) &&
        !(st.rt.has_dview && (st.rt.dview.setmask & 2) && st.rt.dview.min_layer != 0);
    const bool attrs_stream0 = st.nattrib >= 2 && st.nstream > 0 &&
        (st.attrib[0] & 0xFFu) != 0u && ((st.attrib[0] >> 8) & 0x1Fu) == 0u &&
        (st.attrib[1] & 0xFFu) != 0u && ((st.attrib[1] >> 8) & 0x1Fu) == 0u;

    const VrFsHamQuery q = {
        .fs_hash = g_cur_fs_hash,
        .indexed = true,
        .mode = (uint32_t)r->x[0],
        .count = (uint32_t)r->x[2],
        .vs_attr_mask = pr->vi->attr_mask,
        .stream0_stride = st.nstream > 0 ? st.stream[0][0] : 0u,
        .stream0_div = st.nstream > 0 ? st.stream[0][1] : 0u,
        .attrs_stream0 = attrs_stream0,
        .fs_ntex = pr->fi->ntex,
        .fs_out_mask = pr->fi->out_mask,
        .fs_writes_depth = pr->fi->writes_depth,
        .fs_uses_discard = pr->fi->uses_discard,
        .ncolor = st.rt.ncolor,
        .has_color0 = c0 != NULL,
        .color0_format = c0 ? c0->format : 0u,
        .color0_rs_group = c0 ? vk_texture_scale_group(c0) : 0u,
        .color0_ok = c0_ok,
        .color0_w = c0 ? c0->width : 0u,
        .color0_h = c0 ? c0->height : 0u,
        .has_depth = dt != NULL,
        .depth_format = dt ? dt->format : 0u,
        .depth_rs_group = dt ? vk_texture_scale_group(dt) : 0u,
        .depth_ok = dt_ok,
        .depth_w = dt ? dt->width : 0u,
        .depth_h = dt ? dt->height : 0u,
        .color_state0 = st.color_state[0],
        .channel_mask = st.channel_mask,
        .ds_test = st.ds[0],
        .ds_write = st.ds[1],
        .ds_func = st.ds[2],
        .ds_stencil = st.ds[3],
        .vp = {st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3]},
        .scissor = {st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]},
    };
    VrFsHamAction action;
    if (!vr_fs_ham_classify(&q, &action)) return;
    VrLensDraw mesh;
    if (!vr_lens_visible_draw(tag, action.padded, &mesh)) return;
    vr_draw_ham.pending = true;
    vr_draw_ham.ready = false;
    vr_draw_ham.action = action;
    vr_draw_ham.lens = mesh;
    vr_draw_ham.rt_w = action.kind == VR_FS_HAM_MAT_DEPTH ? q.depth_w : q.color0_w;
    vr_draw_ham.rt_h = action.kind == VR_FS_HAM_MAT_DEPTH ? q.depth_h : q.color0_h;
}

static inline void vr_ham_draw_prepare(const Prog *pr, const CmdRec *r, bool indexed) {
    if (__builtin_expect(!indexed || r->x[2] != 3u || !vr_fs_ham_is_candidate_hash(g_cur_fs_hash) || !pc_vr_enabled(), 1))
        return;
    vr_ham_draw_prepare_slow(pr, r);
}

// Handles the already-open render pass case (e.g. c93c917911a2356d preceded by a folded clear()): emits an in-pass
// vkCmdClearAttachments(0) without splitting the render pass, and guarantees vr_draw_ham.pending never leaks.
static __attribute__((noinline)) void vr_ham_after_begin_pass_slow(void) {
    vr_draw_ham.pending = false;
    if (ps.void_ || !ps.open || !ps.w || !ps.h) return;
    const VrFsHamAction *a = &vr_draw_ham.action;
    if (a->clear_color0 && (!ps.ncolor || ps.color[0] == VK_FORMAT_UNDEFINED || ps.mvec == 0)) return;
    if (a->clear_depth && ps.depth == VK_FORMAT_UNDEFINED) return;
    VkClearAttachment atts[2];
    uint32_t n = 0;
    if (a->clear_color0) {
        atts[n++] = (VkClearAttachment){
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .colorAttachment = 0,
            .clearValue = {.color = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}}},
        };
        ps.color_unsynced |= 1u;
        pass_color_unsynced_other |= 1u;
        fbk.det_written |= 1u;
    }
    if (a->clear_depth) {
        atts[n++] = (VkClearAttachment){
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
            .clearValue = {.depthStencil = {0.0f, 0}},
        };
    }
    if (n) {
        const VkClearRect rect = {{{0, 0}, {ps.w, ps.h}}, 0, 1};
        rec_CmdClearAttachments(vk_cmd(), n, atts, 1, &rect);
    }
    vr_draw_ham.ready = true;
    vr_ham_note_hit(n > 0);
}

static inline void vr_ham_after_begin_pass(void) {
    if (__builtin_expect(!vr_draw_ham.pending, 1)) return;
    vr_ham_after_begin_pass_slow();
}

static inline bool vr_lens_draw_or_ham(uint32_t layer_draw, uint64_t index_address, uint64_t index_count,
                                       uint64_t eye_tag, uint32_t stride0, bool about_axis, VrLensDraw *out) {
    if (vr_lens_draw(layer_draw, index_address, index_count, eye_tag, stride0, about_axis, out)) {
        vr_draw_ham.ready = false;
        return true;
    }
    if (__builtin_expect(!vr_draw_ham.ready, 1)) return false;
    vr_draw_ham.ready = false;
    if (stride0 != sizeof(VrLensVertex) || !out) return false;
    *out = vr_draw_ham.lens;
    return true;
}

// Split passes (D063; PC VR default; SAVAGEWIND_VK_SPLIT_PASSES=0/1): flush long G-buffer passes while GPU is idle.
static void vr_maybe_split_pass(void) {
    if (pc_vr_split_passes_on() && ps.open && pc_vr_submit_draw_count() > 0 &&
        barr.chunk_draws >= (uint32_t)pc_vr_submit_draw_count() &&
        !barr.chunk_hold && !vr_pass_to_hud_image && !vr_pass_to_hud_mask && vr_pass_to_eye < 0 &&
        ps.samples == 1 && !ps.nlinear &&
        !g_debug_frame && !(barr.chunk_draws & 63) && vk_completed_seq() >= submit_seq) {
        vk_end_pass();
        st.rt_dirty = true;
    }
}

// In-place game reboot reset for all PC VR executor state (called once from vk_exec_reset).
static void vr_exec_reset(void) {
    vr_left_placement.pending = 0;
    vr_draw_to_hud_image = vr_pass_to_hud_image = false;
    vr_draw_to_hud_mask = vr_pass_to_hud_mask = false;
    vr_draw_to_eye = vr_pass_to_eye = -1;
    vr_draw_vrs_eye = vr_pass_vrs_eye = -1;
    vr_pass_vrs_active = false;
    vr_draw_ham.pending = vr_draw_ham.ready = false;
    vr_active_eye_tag = 0;
    vr_hud_backdrop.drawn = 0;
    vr_hud_mask.drawn = 0;
    vr_hud_mask_apply_pending = false;
    vr_hud_backdrop_epoch = 0;
    vr_backdrop_pictures_black = vr_backdrop_erase = vr_offscreen_capture_clear = false;
    vr_last_backdrop_erase = false;
    vr_fade_hud_pending = vr_fade_hud_pass = false;
    memset(&vr_unlinked_world, 0, sizeof vr_unlinked_world);
    memset(&vr_world_hud, 0, sizeof vr_world_hud);
    memset(&vr_mvec_drawn_memo, 0, sizeof vr_mvec_drawn_memo);
    memset(&vr_vrs_eye_memo, 0, sizeof vr_vrs_eye_memo);
    vr_lens_gpu_reset();
    vr_eyes_game_reset();
    vr_scene_depth_reset(&vr_scene_depth);
    vr_aim_game_reset();
    vr_aim_last_used_frame = 0;
    vr_dlaa_reset();
    vr_drs_gpu_ns = 0;
    vr_eye_motion_reset();
    vr_lens_mask_reset();
    vr_vrs_reset();
}
