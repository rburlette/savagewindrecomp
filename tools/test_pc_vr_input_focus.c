// PC VR input focus fixture: verifies unfocused controller input, keyboard focus loss,
// and controller eye-shot capture edge detection in runtime/hle/input.c without modifying upstream's test_input_focus.c.
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle.h"
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/hle/input.c"
uint64_t quick_drop_action_filter_buttons(uint64_t b) { return b; }
#include "test_pointer_disabled.h"
#include "test_pc_vr_rt_log.h"
int bind_pad_family(int type, int vendor, int product, const char *name, bool first) {
    (void)type; (void)vendor; (void)product; (void)name; (void)first;
    return 0;
}

static bool vr_controller_unfocused;
bool pc_vr_controller_without_focus(void) { return vr_controller_unfocused; }
#if defined(__has_include) && __has_include("../runtime/nvn/vulkan/vr_shots.h")
#define TEST_PC_VR_EYE_SHOTS 1
static unsigned eye_shot_requests;
static unsigned eye_shot_key_polls;
void pc_vr_eye_shot_request(void) { ++eye_shot_requests; }
void pc_vr_eye_shot_key_poll(void) { ++eye_shot_key_polls; }
#endif

GameSites g_site;
const char *g_game_version;
uint64_t g_heap_max;
void sheikah_cursor_use(SDL_Window *w) { (void)w; }
int game_opt_get(int id) { (void)id; return 0; }
Settings g_settings;
int16_t g_bind_key[BIND_KEY_COUNT], g_bind_pad[BIND_KEY_COUNT];
int16_t g_bind_key2[BIND_KEY_COUNT], g_bind_pad2[BIND_KEY_COUNT];
__attribute__((constructor)) static void no_second_bindings(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) g_bind_pad2[i] = -1;
}
uint64_t g_watch_lo, g_watch_hi;
static int sensor_events;
static bool vibrating;

bool menu_input_captured(void) { return false; }
bool menu_cursor_free(void) { return false; }
void motion_tilt_held(bool held) { (void)held; }
void motion_mouse(float x, float y) { (void)x; (void)y; }
void motion_pads(SDL_Gamepad *in_use, SDL_Gamepad *const *p, int n) { (void)in_use; (void)p; (void)n; }
void motion_pad_removed(SDL_Gamepad *p) { (void)p; }
bool motion_pad_pressed(SDL_JoystickID id, uint64_t ns) { (void)id; (void)ns; return false; }
bool motion_pads_twins(SDL_JoystickID a, SDL_JoystickID b) { (void)a; (void)b; return false; }
bool motion_pad_sensor_only(SDL_Gamepad *p) { (void)p; return false; }
SDL_JoystickID motion_sensor_pad(void) { return pad ? SDL_GetGamepadID(pad) : 0; }
void motion_sensor_event(const SDL_Event *e) { (void)e; sensor_events++; }
void motion_device_sensor_event(const SDL_Event *e) { (void)e; }
void vibration_update(SDL_Gamepad *p, bool focused) { (void)p; vibrating = focused; }
void vibration_pad_closed(SDL_Gamepad *p) { (void)p; }
uint64_t renderer_present_count(void) { return 0; }
uint64_t plat_now_ns(void) { return 0; }
void plat_accessibility_shortcuts(bool allow) { (void)allow; }

static _Noreturn void unexpected_helper(void) { fputs("unexpected runtime helper\n", stderr); abort(); }
Cpu *kernel_current_cpu(void) { unexpected_helper(); }
void watch_arm(void) { unexpected_helper(); }
int bind_pad_from_name(const char *name) { (void)name; unexpected_helper(); }
int bind_slot_from_name(const char *name) { (void)name; unexpected_helper(); }
bool bind_capture_event(const SDL_Event *e) { (void)e; unexpected_helper(); }
void bind_capture_begin(int dev, int slot) { (void)dev; (void)slot; unexpected_helper(); }
void bind_reset(int dev) { (void)dev; unexpected_helper(); }
uint64_t act_scan_keys(uint64_t b, int (*held)(int)) { (void)b; (void)held; return 0; }
uint64_t act_scan_pad(uint64_t b, uint32_t host) { (void)b; (void)host; return 0; }
uint64_t act_gameplay_buttons(uint64_t raw, int (*held)(int), uint32_t host) { (void)held; (void)host; return raw; }
void act_publish(uint64_t keys, uint64_t pads) { (void)keys; (void)pads; }
uint64_t act_poll(bool live, uint64_t buttons, int crouch_mode, int scope_mode) {
    (void)live; (void)crouch_mode; (void)scope_mode; return buttons;
}
bool act_cycle_live(void) { return false; }
bool act_sprint_custom(void) { return false; }
void act_jump_swap(bool on) { (void)on; }
void act_moving(bool on) { (void)on; }
bool bench_active(void) { return false; }
void motion_script(float p, float r, float ps, float ys) { (void)p; (void)r; (void)ps; (void)ys; unexpected_helper(); }
bool control_enabled(void) { return false; }
bool control_fly_toggle(void) { unexpected_helper(); }
void control_fly_wheel(float notches) { (void)notches; unexpected_helper(); }
bool freecam_active(void) { return false; }
void freecam_toggle(void) { abort(); }
void freecam_key(int scancode, bool down) { (void)scancode; (void)down; abort(); }
void freecam_pad_buttons(uint32_t buttons) { (void)buttons; }
void freecam_mouse(float dx, float dy) { (void)dx; (void)dy; abort(); }
void freecam_pad(float lx, float ly, float rx, float ry, float up, float down, bool fast, bool slow) {
    (void)lx; (void)ly; (void)rx; (void)ry; (void)up; (void)down; (void)fast; (void)slow;
}
void control_input_frame(uint64_t frame) { (void)frame; }
void photo_pad(uint32_t buttons) { (void)buttons; }
void control_input_apply(uint64_t *b, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    (void)b; (void)lx; (void)ly; (void)rx; (void)ry;
}
bool pc_gyro_keyboard_active(void) { return false; }
void pc_gyro_scene_tick(void) {}
bool motion_has_sensors(void) { return false; }
void motion_keyboard(int p, int r, int y, bool c) { (void)p; (void)r; (void)y; (void)c; }
void motion_mouse_yaw(float s) { (void)s; unexpected_helper(); }
void motion_dualstick(float lx, float ly, float rx, float ry, double dt, bool reset) {
    (void)lx; (void)ly; (void)rx; (void)ry; (void)dt; (void)reset; unexpected_helper();
}
void motion_poll(void) {}
bool framepace_title_ui(void) { return false; }
bool framepace_menu_ui(void) { return false; }
bool framepace_quick_ui(void) { return false; }
bool framepace_map_ui(void) { return false; }
bool framepace_in_event(void) { return false; }
bool framepace_dialogue_ui(void) { return false; }
bool game_options_hold_a(void) { return false; }
uint64_t quick_replace_buttons(uint64_t b) { return b; }
void tilinkbeats_input(uint64_t *b, int32_t *rx, int32_t *ry, bool p, uint64_t r, uint64_t l, uint64_t rt) {
    (void)b; (void)rx; (void)ry; (void)p; (void)r; (void)l; (void)rt;
}
bool tilinkbeats_wheel(float notches) { (void)notches; return false; }
bool tilinkbeats_key(int key) { (void)key; return false; }
bool ui_layout_mirror_rotate(void) { return false; }

static void set_focus(bool focused) {
    SDL_Event ev = {0};
    ev.type = focused ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST;
    assert(!input_user_blocked(&ev));
    input_handle_event(&ev);
}

static void pump(void) {
    SDL_UpdateJoysticks();
    SDL_Event ev;
    while (SDL_PollEvent(&ev))
        if (!input_user_blocked(&ev)) input_handle_event(&ev);
}

static uint64_t read_buttons(void) {
    uint64_t state[5] = {0};
    uint32_t id = 0;
    Cpu cpu = {0};
    cpu.x[0] = (uintptr_t)state;
    cpu.x[1] = (uintptr_t)&id;
    fill_state(&cpu);
    return state[1];
}

int main(void) {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    SDL_VirtualJoystickDesc desc = {0};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    desc.name = "PC VR focus test";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    assert(id);
    SDL_Joystick *joy = SDL_OpenJoystick(id);
    assert(joy);
    pad = SDL_OpenGamepad(id);
    assert(pad);
    for (int i = 0; i < BIND_PAD_COUNT; i++) g_bind_pad[i] = -1;
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_EAST;
    g_bind_pad[BIND_FLY] = SDL_GAMEPAD_BUTTON_MISC1;
    g_bind_key[BIND_B] = SDL_SCANCODE_X;
    pump();

    // 1. Desktop mode: losing focus mutes gamepad and sensors.
    vr_controller_unfocused = false;
    set_focus(true);
    assert(SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, true));
    pump();
    assert(read_buttons() == (1ull << BTN_A));
    set_focus(false);
    assert(read_buttons() == 0);
    assert(!vibrating);

    // 2. PC VR mode: controller and vibration stay active when window loses focus; keyboard still releases.
    vr_controller_unfocused = true;
    set_focus(true);
    keys_down[SDL_SCANCODE_X] = 1;
    recompute_keyboard();
    assert(read_buttons() == ((1ull << BTN_A) | (1ull << BTN_B)));
    set_focus(false);
    assert(read_buttons() == (1ull << BTN_A));
    assert(input_buttons_now() == (1ull << BTN_A));
    assert(vibrating);
    SDL_Event sensor = {0};
    sensor.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    sensor.gsensor.which = id;
    assert(!input_user_blocked(&sensor));
    input_handle_event(&sensor);
    assert(sensor_events == 1);

#ifdef TEST_PC_VR_EYE_SHOTS
    // 3. Eye-shot capture fires once per press edge of BIND_FLY even while unfocused, and mouse update polls key.
    assert(SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_MISC1, true));
    pump();
    assert(eye_shot_requests == 1);
    recompute_pad();
    assert(eye_shot_requests == 1);
    assert(SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_MISC1, false));
    pump();
    assert(SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_MISC1, true));
    pump();
    assert(eye_shot_requests == 2);
    input_mouse_update(NULL);
    assert(eye_shot_key_polls == 1);
#endif

    assert(SDL_DetachVirtualJoystick(id));
    SDL_CloseJoystick(joy);
    SDL_Quit();
    puts("PASS: PC VR input focus and eye-shot capture checks");
    return 0;
}
