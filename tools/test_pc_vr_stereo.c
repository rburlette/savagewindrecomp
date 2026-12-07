// Asset-free fixture for the unified PC VR stereo module (runtime/hle/pc_vr_stereo.c).
// Covers camera binding, pre-binding display_pair UNBOUND tagging, root/sibling stereo pairing,
// idempotent intra-frame & worker-thread FOV rebuilds, pause-menu isolation, stale layer recovery,
// D101 pose hold & recenter, self-healing TLS render scopes, 16-slot VrStereoFrame ring wrap-around,
// midpoint lookup, and RT_ON_RESET cleanup.
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_game_sites_182.h"
#include "test_pc_vr_rt_log.h"
#include "test_pc_vr_settings.h"
#include "../runtime/hle/labo_guest_memory.h"

static bool fixture_guest_copy(uint64_t address, void *host_buffer, size_t size, bool write_to_guest);
#define labo_guest_copy fixture_guest_copy

#include "../runtime/hle/pc_vr_stereo.c"
#include "../runtime/pc_vr_main.h"

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    fprintf(stderr, "pc_vr_stereo check failed at line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

// ----------------------------------------------------------------------------- Mocked guest memory & runtime
static uint8_t guest_mem[0x40000];
static uint64_t guest_base_addr;

static uint64_t guest_addr(size_t offset) { return guest_base_addr + offset; }

static bool fixture_guest_copy(uint64_t address, void *host_buffer, size_t size, bool write_to_guest) {
    if (address < guest_base_addr || address + size > guest_base_addr + sizeof guest_mem) return false;
    uint8_t *guest_ptr = guest_mem + (address - guest_base_addr);
    if (write_to_guest) memcpy(guest_ptr, host_buffer, size);
    else memcpy(host_buffer, guest_ptr, size);
    return true;
}

static uint32_t mock_nmodules = 1;
static GameLibModule mock_module = {
    .name = "main", .base = MAIN_BASE, .size = TEST_MAIN_SIZE_182,
    .build_id = "de0b6ac4efc1dda7f80f6d7598ec7a7d00000000000000000000000000000000",
};
static GameLibTables mock_tables = {.modules = &mock_module, .nmodules = &mock_nmodules};
static Module mock_loaded_main = {.name = "main", .base = MAIN_BASE, .size = TEST_MAIN_SIZE_182};

const GameLibTables *gamelib_tables(void) { return &mock_tables; }
Module *loader_module(const char *name) { return !strcmp(name, "main") ? &mock_loaded_main : NULL; }
bool pc_vr_main_compatible(void) { return pc_vr_main_layout(gamelib_tables(), loader_module("main")); }
bool pc_vr_enabled(void) { return pc_vr_config()->enabled; }
void rt_fatal_trace(void) { abort(); }

static unsigned cull_publishes, cull_clears, listener_publishes, listener_clears, listener_inits, hrtf_inits, camera_update_inits;
static uint64_t last_cull_base, last_listener_base;
void pc_vr_cull_view_publish(uint64_t base_camera, const PcVrCamera eyes[2], const float fov[2][4]) {
    (void)eyes; (void)fov;
    last_cull_base = base_camera;
    ++cull_publishes;
}
void pc_vr_cull_view_clear(void) { ++cull_clears; }
void pc_vr_camera_update_init(void) { ++camera_update_inits; }
void pc_vr_listener_init(void) { ++listener_inits; }
void pc_vr_listener_publish(uint64_t base_camera, const PcVrCamera *base, const PcVrCamera eyes[2]) {
    (void)base; (void)eyes;
    last_listener_base = base_camera;
    ++listener_publishes;
}
void pc_vr_listener_clear(void) { ++listener_clears; }
void pc_vr_sound_hrtf_init(void) { ++hrtf_inits; }
bool pc_vr_pace_pose_wait_on(void) { return false; }
void pc_vr_pace_pose_wait(void) {}

static XrPoseSnapshot mock_pose;
static XrPoseReadResult mock_pose_result = XR_POSE_VALID;
XrPoseReadResult xr_runtime_get_pose(XrPoseSnapshot *out) {
    *out = mock_pose;
    return mock_pose_result;
}

// Simulated guest functions whose behaviors mirror BOTW 1.9.0's camera/projection/render routines.
static unsigned camera_builder_calls, proj_builder_calls, proj_device_calls;
static unsigned render_begin_calls, render_end_calls;
static float mock_device_proj_tag = 1.0f;

static void fake_camera_builder(Cpu *cpu) {
    ++camera_builder_calls;
    PcVrCamera camera;
    if (!labo_guest_copy(cpu->x[0] + CAMERA_LOOK_AT, &camera, sizeof camera, false)) return;
    double right[3], up[3], back[3];
    if (!pc_vr_camera_basis(&camera, right, up, back)) return;
    const double *rows[3] = {right, up, back};
    float view[12];
    for (unsigned row = 0; row < 3; ++row) {
        double trans = 0.0;
        for (unsigned col = 0; col < 3; ++col) {
            view[row * 4 + col] = (float)rows[row][col];
            trans -= rows[row][col] * camera.position[col];
        }
        view[row * 4 + 3] = (float)trans;
    }
    labo_guest_copy(cpu->x[1], view, sizeof view, true);
}

static void fake_proj_builder(Cpu *cpu) {
    ++proj_builder_calls;
    float params[7];
    if (!labo_guest_copy(cpu->x[0] + 0xa0, params, sizeof params, false)) return;
    float logical[16] = {0};
    logical[0] = 1.0f / (params[3] * params[4]);
    logical[2] = 2.0f * params[5];
    logical[5] = 1.0f / params[3];
    logical[6] = 2.0f * params[6];
    logical[10] = -1.0002f;
    logical[11] = -0.20002f;
    logical[14] = -1.0f;
    labo_guest_copy(cpu->x[1], logical, sizeof logical, true);
}

static void fake_proj_device(Cpu *cpu) {
    ++proj_device_calls;
    float logical[16];
    if (!labo_guest_copy(cpu->x[2], logical, sizeof logical, false)) return;
    logical[10] *= mock_device_proj_tag;
    labo_guest_copy(cpu->x[1], logical, sizeof logical, true);
}

static void fake_render_begin(Cpu *cpu) { (void)cpu; ++render_begin_calls; }
static void fake_render_end(Cpu *cpu) { (void)cpu; ++render_end_calls; }

static HostFn hook_camera_builder, hook_proj_builder, hook_proj_device, hook_render_begin, hook_render_end;

GuestFn dispatch_lookup(uint64_t address) {
    if (address == BUILDER) return fake_camera_builder;
    if (address == PROJ_BUILDER) return fake_proj_builder;
    if (address == PROJ_DEVICE) return fake_proj_device;
    if (address == RENDER_BEGIN) return fake_render_begin;
    if (address == RENDER_END) return fake_render_end;
    return NULL;
}

void hle_override(uint64_t address, HostFn fn, const char *name) {
    (void)name;
    if (address == BUILDER) hook_camera_builder = fn;
    else if (address == PROJ_BUILDER) hook_proj_builder = fn;
    else if (address == PROJ_DEVICE) hook_proj_device = fn;
    else if (address == RENDER_BEGIN) hook_render_begin = fn;
    else if (address == RENDER_END) hook_render_end = fn;
}

// ----------------------------------------------------------------------------- Guest layout helpers
enum {
    OFF_STACK_OUTER  = 0x0200,
    OFF_STACK_ROOT   = 0x0180,
    OFF_STACK_SIB    = 0x0100,
    OFF_CONTROLLER   = 0x1000,
    OFF_WEAK_REF     = 0x1100,
    OFF_ACTOR        = 0x2000,
    OFF_BASE_CAMERA  = 0x4000,
    OFF_MENU_CAMERA  = 0x4200,
    OFF_CONFIG       = 0x5000,
    OFF_MENU_CONFIG  = 0x5100,
    OFF_LAYER_LEFT   = 0x6000,
    OFF_LAYER_RIGHT  = 0x7000,
    OFF_MENU_LEFT    = 0x8000,
    OFF_MENU_RIGHT   = 0x9000,
    OFF_OTHER_LAYER  = 0xa000,
    OFF_RINFO_LEFT   = 0xb000,
    OFF_RINFO_RIGHT  = 0xb100,
    OFF_RINFO_MENU   = 0xb200,
    OFF_RINFO_OTHER  = 0xb300,
    OFF_CTX_LEFT     = 0xc000,
    OFF_CTX_RIGHT    = 0xc200,
    OFF_CTX_MENU     = 0xc400,
    OFF_CTX_OTHER    = 0xc600,
    OFF_PLAYER_PTR   = 0xd000,
    OFF_PLAYER_OBJ   = 0xd100,
};

static void write_u64(size_t offset, uint64_t value) { memcpy(guest_mem + offset, &value, sizeof value); }
static void write_u16(size_t offset, uint16_t value) { memcpy(guest_mem + offset, &value, sizeof value); }

static void setup_layer(size_t layer_off, uint64_t sibling_addr, uint64_t config_addr,
                        uint64_t source_cam_addr, uint16_t side_flags, const PcVrCamera *eye_cam) {
    const uint64_t layer = guest_addr(layer_off);
    write_u64(layer_off + LAYER_SOURCE_CAMERA, source_cam_addr);
    write_u16(layer_off + LAYER_SIDE_FLAGS, side_flags);
    write_u64(layer_off + LAYER_SIBLING, sibling_addr);
    write_u64(layer_off + LAYER_CONFIG, config_addr);
    write_u64(layer_off + LAYER_SELECTED_PROJ, layer + LAYER_PROJECTION);
    write_u64(layer_off + LAYER_EYE_CAMERA, EYE_VTABLE);
    write_u64(layer_off + LAYER_PROJECTION, PROJ_VTABLE);
    memcpy(guest_mem + layer_off + LAYER_EYE_LOOK_AT, eye_cam, sizeof *eye_cam);
}

static void setup_rinfo(size_t rinfo_off, uint64_t layer, size_t ctx_off, uint64_t cmdbuf) {
    uint64_t words[10] = {0};
    words[3] = layer;
    words[5] = layer + LAYER_EYE_CAMERA;
    words[6] = layer + LAYER_PROJECTION;
    words[9] = guest_addr(ctx_off);
    memcpy(guest_mem + rinfo_off, words, sizeof words);
    write_u64(ctx_off + 0xb8, cmdbuf);
}

static void setup_guest_scene(void) {
    memset(guest_mem, 0, sizeof guest_mem);
    // Stack chain: sib -> root -> outer
    write_u64(OFF_STACK_ROOT + 0, guest_addr(OFF_STACK_OUTER));
    write_u64(OFF_STACK_ROOT + 8, PROJ_ROOT_RETURN);
    write_u64(OFF_STACK_SIB + 0, guest_addr(OFF_STACK_ROOT));
    write_u64(OFF_STACK_SIB + 8, PROJ_SIBLING_RETURN);

    // Controller -> weak -> actor -> base camera
    write_u64(OFF_CONTROLLER + CONTROLLER_ACTOR_REF, guest_addr(OFF_WEAK_REF));
    write_u64(OFF_WEAK_REF + ACTOR_REF_ACTOR, guest_addr(OFF_ACTOR));
    write_u64(OFF_ACTOR + 0, ACTOR_VTABLE);
    write_u64(OFF_ACTOR + ACTOR_BASE_CAMERA, guest_addr(OFF_BASE_CAMERA));
    write_u64(OFF_BASE_CAMERA + 0, BASE_VTABLE);

    const PcVrCamera base_cam = {.position = {0, 5, 10}, .target = {0, 5, 4}, .up = {0, 1, 0}};
    const PcVrCamera left_cam = {.position = {-0.3f, 5, 10}, .target = {-0.3f, 5, 4}, .up = {0, 1, 0}};
    const PcVrCamera right_cam = {.position = {0.3f, 5, 10}, .target = {0.3f, 5, 4}, .up = {0, 1, 0}};
    memcpy(guest_mem + OFF_BASE_CAMERA + CAMERA_LOOK_AT, &base_cam, sizeof base_cam);

    setup_layer(OFF_LAYER_LEFT, guest_addr(OFF_LAYER_RIGHT), guest_addr(OFF_CONFIG),
                guest_addr(OFF_BASE_CAMERA), 0, &left_cam);
    setup_layer(OFF_LAYER_RIGHT, 0, guest_addr(OFF_CONFIG),
                guest_addr(OFF_BASE_CAMERA), LAYER_SIDE_SECOND_BIT, &right_cam);

    // Pause-menu pair copying a different camera.
    setup_layer(OFF_MENU_LEFT, guest_addr(OFF_MENU_RIGHT), guest_addr(OFF_MENU_CONFIG),
                guest_addr(OFF_MENU_CAMERA), 0, &left_cam);
    setup_layer(OFF_MENU_RIGHT, 0, guest_addr(OFF_MENU_CONFIG),
                guest_addr(OFF_MENU_CAMERA), LAYER_SIDE_SECOND_BIT, &right_cam);

    setup_rinfo(OFF_RINFO_LEFT, guest_addr(OFF_LAYER_LEFT), OFF_CTX_LEFT, 0x111100);
    setup_rinfo(OFF_RINFO_RIGHT, guest_addr(OFF_LAYER_RIGHT), OFF_CTX_RIGHT, 0x222200);
    setup_rinfo(OFF_RINFO_MENU, guest_addr(OFF_MENU_LEFT), OFF_CTX_MENU, 0x333300);
    setup_rinfo(OFF_RINFO_OTHER, guest_addr(OFF_OTHER_LAYER), OFF_CTX_OTHER, 0x444400);

    // PlayerInfo -> Link position
    g_site.player_info = guest_addr(OFF_PLAYER_PTR);
    write_u64(OFF_PLAYER_PTR, guest_addr(OFF_PLAYER_OBJ));
    const float link_pos[3] = {12.5f, 3.0f, -7.25f};
    memcpy(guest_mem + OFF_PLAYER_OBJ + 0x88, link_pos, sizeof link_pos);
}

static void setup_valid_pose(uint64_t frame_id, uint64_t local_def) {
    mock_pose_result = XR_POSE_VALID;
    mock_pose = (XrPoseSnapshot){
        .generation = local_def, .local_definition = local_def, .frame_id = frame_id,
        .active = true, .orientation_valid = true, .orientation_tracked = true,
        .views_valid = true, .native_views_valid = true,
        .orientation_xyzw = {0, 0, 0, 1},
        .calibration = {.epoch = local_def, .heading_xyzw = {0, 0, 0, 1}, .origin_xyz = {0, 1.6f, 0}},
        .eyes = {
            {.orientation_xyzw = {0, 0, 0, 1}, .position_xyz = {-0.032f, 1.6f, 0},
             .fov_left_right_up_down = {-0.94f, 0.70f, 0.77f, -0.96f}},
            {.orientation_xyzw = {0, 0, 0, 1}, .position_xyz = {0.032f, 1.6f, 0},
             .fov_left_right_up_down = {-0.70f, 0.94f, 0.77f, -0.96f}},
        },
    };
}

static void call_eye_camera(size_t layer_off, size_t stack_off) {
    const uint64_t eye_cam = guest_addr(layer_off) + LAYER_EYE_CAMERA;
    Cpu cpu = {0};
    cpu.x[0] = eye_cam;
    cpu.x[1] = eye_cam + 8;
    cpu.x[29] = guest_addr(stack_off);
    cpu.x[30] = EYE_CALLER;
    hook_camera_builder(&cpu);
}

static void call_eye_proj(size_t layer_off) {
    const uint64_t proj = guest_addr(layer_off) + LAYER_PROJECTION;
    Cpu cpu = {0};
    cpu.x[0] = proj;
    cpu.x[1] = proj + 0xc;
    cpu.x[30] = PROJ_BUILD_CALLER;
    hook_proj_builder(&cpu);

    cpu = (Cpu){0};
    cpu.x[0] = proj;
    cpu.x[1] = proj + 0x4c;
    cpu.x[2] = proj + 0xc;
    cpu.x[30] = PROJ_DEVICE_CALLER;
    hook_proj_device(&cpu);
}

static void call_render_begin(uint64_t layer, size_t rinfo_off) {
    Cpu cpu = {0};
    cpu.x[0] = layer;
    cpu.x[1] = guest_addr(rinfo_off);
    cpu.x[30] = RENDER_BEGIN_CALLER;
    hook_render_begin(&cpu);
}

static void call_render_end(uint64_t layer) {
    Cpu cpu = {0};
    cpu.x[0] = layer;
    hook_render_end(&cpu);
}

static void *worker_rebuild_proj(void *arg) {
    (void)arg;
    call_eye_proj(OFF_LAYER_LEFT);
    return NULL;
}

static void run_full_stereo_frame(void) {
    call_eye_camera(OFF_LAYER_LEFT, OFF_STACK_ROOT);
    call_eye_proj(OFF_LAYER_LEFT);
    call_eye_camera(OFF_LAYER_RIGHT, OFF_STACK_SIB);
    call_eye_proj(OFF_LAYER_RIGHT);
}

int main(void) {
    guest_base_addr = GUEST_LO + 0x100000;
    test_pc_vr_configure((const char *const[]){"vr", "1", NULL});
    setup_guest_scene();
    setup_valid_pose(1, 1);

    // 1. Init arms all 5 hooks and initializes camera update, listener & HRTF.
    CHECK(!pc_vr_stereo_enabled());
    pc_vr_stereo_init();
    CHECK(pc_vr_stereo_enabled());
    CHECK(hook_camera_builder && hook_proj_builder && hook_proj_device && hook_render_begin && hook_render_end);
    CHECK(camera_update_inits == 1 && listener_inits == 1 && hrtf_inits == 1);

    // 2. Pre-binding load frame: display_pair recognizes both eye layers, tags them EYE | UNBOUND,
    //    and issues no VrEyeTag yet.
    call_eye_camera(OFF_LAYER_LEFT, OFF_STACK_ROOT);
    call_eye_camera(OFF_LAYER_RIGHT, OFF_STACK_SIB);
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    CHECK(pc_vr_stereo_record_tag(0x111100) == 0);
    const uint32_t prev_draw = rt_layer_draw_begin(PC_VR_LAYER_DRAW_FINAL);
    CHECK(pc_vr_layer_draw_recording() == (PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_EYE | PC_VR_LAYER_DRAW_UNBOUND));
    rt_layer_draw_end(prev_draw);
    call_render_end(guest_addr(OFF_LAYER_LEFT));

    // 3. Invalid controller binding is ignored; valid controller chain binds DefaultCamera.
    pc_vr_stereo_observe_controller(guest_addr(OFF_OTHER_LAYER));
    CHECK(!binding_valid);
    pc_vr_stereo_observe_controller(guest_addr(OFF_CONTROLLER));
    CHECK(binding_valid && binding.base == guest_addr(OFF_BASE_CAMERA));

    // 4. Bound stereo frame: single pose latch, both eyes built & tagged, cull/listener/focus updated.
    pc_vr_stereo_set_jitter(1800, 1920, 18);
    run_full_stereo_frame();
    CHECK(cull_publishes == 1 && last_cull_base == guest_addr(OFF_BASE_CAMERA));
    CHECK(listener_publishes == 1 && last_listener_base == guest_addr(OFF_BASE_CAMERA));
    CHECK(pc_vr_camera_focus_distance() > 0.0);

    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    const VrEyeTag left_tag = pc_vr_stereo_record_tag(0x111100);
    CHECK(pc_vr_stereo_record_tag(0x999999) == 0);  // wrong command buffer gets 0
    const uint32_t left_prev = rt_layer_draw_begin(PC_VR_LAYER_DRAW_FINAL);
    CHECK(pc_vr_layer_draw_recording() == (PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_EYE));
    rt_layer_draw_end(left_prev);
    call_render_end(guest_addr(OFF_LAYER_LEFT));

    call_render_begin(guest_addr(OFF_LAYER_RIGHT), OFF_RINFO_RIGHT);
    const VrEyeTag right_tag = pc_vr_stereo_record_tag(0x222200);
    call_render_end(guest_addr(OFF_LAYER_RIGHT));

    CHECK(left_tag != 0 && right_tag != 0);
    CHECK(vr_eye_tag_eye(left_tag) == 0 && vr_eye_tag_eye(right_tag) == 1);
    CHECK(vr_eye_tag_serial(left_tag) == vr_eye_tag_serial(right_tag));
    const VrStereoFrame *frame = pc_vr_stereo_frame_of(left_tag);
    CHECK(frame != NULL && frame == pc_vr_stereo_frame_of(right_tag));
    CHECK(frame->pose.frame_id == 1 && frame->has_link && fabsf(frame->link_position[0] - 12.5f) < 1e-5f);
    CHECK(frame->jitter_ndc[0] != 0.0f || frame->jitter_ndc[1] != 0.0f);
    CHECK(fabsf(frame->eyes[0].fov_tangents[0] - tanf(-0.94f)) < 1e-5f);
    CHECK(fabsf(frame->eyes[1].fov_tangents[1] - tanf(0.94f)) < 1e-5f);

    // 5. Idempotent FOV rebuild on both main thread and a worker thread keeps tag live (fixes D137 drops!).
    mock_device_proj_tag = 2.0f;
    call_eye_proj(OFF_LAYER_LEFT);
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, worker_rebuild_proj, NULL) == 0);
    CHECK(pthread_join(worker, NULL) == 0);
    mock_device_proj_tag = 1.0f;
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    CHECK(pc_vr_stereo_record_tag(0x111100) == left_tag);
    call_render_end(guest_addr(OFF_LAYER_LEFT));
    float rebuilt_proj[16];
    vr_eye_view_load_projection(&frame->eyes[0], rebuilt_proj);
    CHECK(fabsf(rebuilt_proj[10] - (-2.0004f)) < 1e-4f);

    // 6. Pause-menu isolation: menu pair with different source camera does not overwrite world eye layers
    //    and receives no EYE flag or VrEyeTag.
    call_eye_camera(OFF_MENU_LEFT, OFF_STACK_ROOT);
    call_eye_camera(OFF_MENU_RIGHT, OFF_STACK_SIB);
    call_render_begin(guest_addr(OFF_MENU_LEFT), OFF_RINFO_MENU);
    CHECK(pc_vr_stereo_record_tag(0x333300) == 0);
    const uint32_t menu_prev = rt_layer_draw_begin(PC_VR_LAYER_DRAW_FINAL);
    CHECK(pc_vr_layer_draw_recording() == PC_VR_LAYER_DRAW_FINAL);
    rt_layer_draw_end(menu_prev);
    call_render_end(guest_addr(OFF_MENU_LEFT));

    // 7. Midpoint lookup resolves both current and previous stereo frame eye views.
    float left_view_1[12];
    memcpy(left_view_1, frame->eyes[0].view, sizeof left_view_1);
    float found_midpoint[3] = {0};
    CHECK(pc_vr_stereo_view_midpoint(left_view_1, found_midpoint));
    CHECK(memcmp(found_midpoint, frame->midpoint, sizeof found_midpoint) == 0);
    float bogus_view[12] = {99, 0, 0, 0, 0, 99, 0, 0, 0, 0, 99, 0};
    CHECK(!pc_vr_stereo_view_midpoint(bogus_view, found_midpoint));

    // 8. D101 pose hold within same local_definition, and clean UNBOUND after recenter (new local_definition).
    mock_pose_result = XR_POSE_UNAVAILABLE;
    run_full_stereo_frame();  // same local_definition (1) -> holds last valid pose
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    const VrEyeTag held_tag = pc_vr_stereo_record_tag(0x111100);
    CHECK(held_tag != 0 && vr_eye_tag_serial(held_tag) == vr_eye_tag_serial(left_tag) + 1);
    call_render_end(guest_addr(OFF_LAYER_LEFT));

    mock_pose.local_definition = 2;  // recenter invalidates held pose until new valid pose arrives
    run_full_stereo_frame();
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    CHECK(pc_vr_stereo_record_tag(0x111100) == 0);
    const uint32_t recenter_prev = rt_layer_draw_begin(PC_VR_LAYER_DRAW_FINAL);
    CHECK(pc_vr_layer_draw_recording() == (PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_EYE | PC_VR_LAYER_DRAW_UNBOUND));
    rt_layer_draw_end(recenter_prev);
    call_render_end(guest_addr(OFF_LAYER_LEFT));

    // Restore valid pose in local_definition 2.
    setup_valid_pose(2, 2);
    run_full_stereo_frame();

    // 9. Self-healing TLS RenderScopes: nested non-eye scope suppresses outer eye scope, mismatched end
    //    unwinds cleanly without poisoning, and depth overflow > RENDER_SCOPE_CAP recovers.
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    const VrEyeTag live_tag = pc_vr_stereo_record_tag(0x111100);
    CHECK(live_tag != 0);
    call_render_begin(guest_addr(OFF_OTHER_LAYER), OFF_RINFO_OTHER);
    CHECK(pc_vr_stereo_record_tag(0x111100) == 0);
    // Mismatched end for outer layer unwinds both cleanly without poisoning the thread.
    call_render_end(guest_addr(OFF_LAYER_LEFT));
    CHECK(pc_vr_stereo_record_tag(0x111100) == 0);
    // Subsequent eye scope works immediately!
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    CHECK(pc_vr_stereo_record_tag(0x111100) == live_tag);
    for (unsigned depth = 0; depth < RENDER_SCOPE_CAP + 4; ++depth)
        call_render_begin(guest_addr(OFF_OTHER_LAYER) + depth * 8, OFF_RINFO_OTHER);
    CHECK(pc_vr_stereo_record_tag(0x111100) == 0);
    for (unsigned depth = RENDER_SCOPE_CAP + 4; depth > 0; --depth)
        call_render_end(guest_addr(OFF_OTHER_LAYER) + (depth - 1) * 8);
    CHECK(pc_vr_stereo_record_tag(0x111100) == live_tag);
    call_render_end(guest_addr(OFF_LAYER_LEFT));

    // 10. 16-slot VrStereoFrame ring wrap-around: 16 frames stay live, 17th rotates out earliest slot.
    const uint64_t start_serial = vr_eye_tag_serial(live_tag);
    for (unsigned step = 0; step < VR_STEREO_RING; ++step) {
        setup_valid_pose(10 + step, 2);
        run_full_stereo_frame();
    }
    CHECK(pc_vr_stereo_frame(start_serial, 0) == NULL);
    CHECK(pc_vr_stereo_frame(start_serial + VR_STEREO_RING, 0) != NULL);
    CHECK(pc_vr_stereo_frame(start_serial + VR_STEREO_RING, 1) != NULL);

    // 10b. Labo flat 16:9 viewfinder mode (layer + 0x400 == 1: Camera Rune / Scope): skips eye overrides, clears
    //      cull/listener, suppresses EYE layer tags and midpoint lookups, and resumes stereo cleanly when cleared.
    const unsigned clears_before = cull_clears, listener_clears_before = listener_clears;
    guest_mem[OFF_LAYER_LEFT + LAYER_FLAT_VIEW] = 1;
    guest_mem[OFF_LAYER_RIGHT + LAYER_FLAT_VIEW] = 1;
    run_full_stereo_frame();
    CHECK(cull_clears > clears_before && listener_clears > listener_clears_before);
    CHECK(!pc_vr_stereo_latest_midpoint(NULL, NULL));
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    CHECK(pc_vr_stereo_record_tag(0x111100) == 0);
    const uint32_t flat_prev = rt_layer_draw_begin(PC_VR_LAYER_DRAW_FINAL);
    CHECK(pc_vr_layer_draw_recording() == PC_VR_LAYER_DRAW_FINAL);
    rt_layer_draw_end(flat_prev);
    call_render_end(guest_addr(OFF_LAYER_LEFT));
    guest_mem[OFF_LAYER_LEFT + LAYER_FLAT_VIEW] = 0;
    guest_mem[OFF_LAYER_RIGHT + LAYER_FLAT_VIEW] = 0;
    setup_valid_pose(50, 2);
    run_full_stereo_frame();
    CHECK(pc_vr_stereo_latest_midpoint(NULL, NULL));
    call_render_begin(guest_addr(OFF_LAYER_LEFT), OFF_RINFO_LEFT);
    CHECK(pc_vr_stereo_record_tag(0x111100) != 0);
    call_render_end(guest_addr(OFF_LAYER_LEFT));

    // 11. Stale eye-layer recovery (commit 8166f6b): destroying old world eye layers without reboot lets
    //     display_pair learn a new pair on the next load.
    write_u64(OFF_LAYER_LEFT + LAYER_EYE_CAMERA, 0);
    write_u64(OFF_LAYER_RIGHT + LAYER_EYE_CAMERA, 0);
    call_eye_camera(OFF_MENU_LEFT, OFF_STACK_ROOT);
    call_eye_camera(OFF_MENU_RIGHT, OFF_STACK_SIB);
    call_render_begin(guest_addr(OFF_MENU_LEFT), OFF_RINFO_MENU);
    const uint32_t recovered_prev = rt_layer_draw_begin(PC_VR_LAYER_DRAW_FINAL);
    CHECK(pc_vr_layer_draw_recording() == (PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_EYE | PC_VR_LAYER_DRAW_UNBOUND));
    rt_layer_draw_end(recovered_prev);
    call_render_end(guest_addr(OFF_MENU_LEFT));

    // 12. rt_rune_test_draw_begin sets and restores the rune-test recording flag.
    const uint32_t rune_prev = rt_rune_test_draw_begin();
    CHECK((pc_vr_layer_draw_recording() & PC_VR_LAYER_DRAW_RUNE_TEST) != 0);
    rt_layer_draw_end(rune_prev);
    CHECK((pc_vr_layer_draw_recording() & PC_VR_LAYER_DRAW_RUNE_TEST) == 0);

    // 13. RT_ON_RESET clears boot state (binding, focus, jitter, eye layers) while keeping stereo_serial monotonic.
    const uint64_t serial_before_reset = stereo_serial;
    pc_vr_stereo_reset();
    CHECK(!pc_vr_stereo_enabled() && !binding_valid && pc_vr_camera_focus_distance() == 0.0);
    CHECK(atomic_load(&jitter_setting) == 0 && stereo_serial == serial_before_reset);
    CHECK(held_pose_valid);  // OpenXR session pose survives in-place reboot within same LOCAL definition
    CHECK(camera_builder_calls > 0 && proj_builder_calls > 0 && proj_device_calls > 0);
    CHECK(render_begin_calls > 0 && render_end_calls > 0);

    printf("PC VR stereo fixture: %u checks passed\n", checks);
    return 0;
}
