// PC VR's configuration (runtime/pc_vr_config.c) and the launch settings runtime/pc_vr.c answers from it, asset-free.
// From the fixture's own settings (pc_vr_config_parse): vr as upstream reads a switch; PC VR's shader translations with
// it or on their own, switching nothing else on; the settings' defaults, which are the play settings; savagewind.ini's
// lines taken, written back and read again; the units-per-metre override; every setting's accepted and refused values;
// the diagnostics; the configuration line. Then, through pc_vr.c, the exact eye size with raster matching and camera
// preservation (runtime/nvn/output_scale.c) and the quads' depths. With "environment": the process's one read of its
// settings file's lines and the environment, constant after it (its own process, as at startup).
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "test_game_sites_182.h"
#include "test_pc_vr_rt_log.h"
#include "../runtime/hle/labo_guest_memory.c"
#include "../runtime/pc_vr.c"
#include "../runtime/nvn/output_scale.c"
#include "test_pc_vr_settings.h"

Settings g_settings = {.fov = 100, .upscaler = UPSCALE_OFF};
volatile int g_movie_playing;
bool framepace_in_event(void) { return false; }
bool framepace_title_ui(void) { return false; }
bool framepace_menu_ui(void) { return false; }
bool framepace_loading_ui(void) { return false; }
bool framepace_loading_black(void) { return false; }
bool framepace_map_ui(void) { return false; }
uint64_t framepace_shown_frame(void) { return 0; }
bool fsr3_available(void) { return false; }
bool fsr4_available(void) { return false; }
bool vk_dlss_available(void) { return false; }
bool vk_dlssg_available(void) { return false; }  // (output_scale.c: upstream's DLSS frame generation)
int vk_dlssg_max_mult(void) { return 2; }
bool vk_hdr_output(void) { return false; }  // (output_scale.c: upstream's frame generation with HDR)
bool xess_available(void) { return false; }
bool xess_usable(void) { return false; }
float winsize_refresh_rate(void) { return 0; }
WinSize winsize_effective(bool fullscreen) { (void)fullscreen; return (WinSize){1280, 720}; }
bool ui_scope_frame_up(void) { return false; }
bool rt_camera_rune_active(void) { return false; }
uint64_t renderer_present_count(void) { return 0; }

const GameLibTables *gamelib_tables(void) { return NULL; }
Module *loader_module(const char *name) { (void)name; return NULL; }
uint64_t loader_find_symbol_in(const char *module, const char *name) { (void)module; (void)name; abort(); }
Cpu *kernel_current_cpu(void) { abort(); }
void guest_call(Cpu *cpu, uint64_t address) { (void)cpu; (void)address; abort(); }
uint64_t plat_now_ns(void) { return 1000000000ull; }
bool labo_motion_active(void) { abort(); }
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
void pc_vr_motion_contract_timestamp_reset(void) { abort(); }
// (what an eye shot's request reads and marks, runtime/pc_vr.c: nothing here asks for one)
bool control_place_line(char *line, size_t size) { (void)line; (void)size; abort(); }
XrPoseReadResult xr_runtime_get_pose(XrPoseSnapshot *out) { (void)out; abort(); }
// The OpenXR runtime's recommended and max eye sizes (0: discovery has not run / unknown), as xr_runtime.c reports them.
static unsigned mock_view_width, mock_view_height;
static unsigned mock_max_width, mock_max_height;
bool xr_runtime_recommended_eye_size(unsigned *width, unsigned *height) {
    *width = mock_view_width;
    *height = mock_view_height;
    return mock_view_width && mock_view_height;
}
bool xr_runtime_max_eye_size(unsigned *width, unsigned *height) {
    *width = mock_max_width;
    *height = mock_max_height;
    return mock_max_width && mock_max_height;
}

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "PC VR configuration check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// (upstream's own settings that output_scale.c reads, and the process's read in "environment")
static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// One setting on top of vr = 1.
static PcVrConfig with_setting(const char *name, const char *value) {
    PcVrConfig config;
    test_pc_vr_parse((const char *const[]){"vr", "1", name, value, NULL}, &config);
    return config;
}

static bool same_values(const PcVrConfig *first, const PcVrConfig *second) {
    return first->enabled == second->enabled &&
           !memcmp(&first->settings, &second->settings, sizeof first->settings) &&
           first->display_rate_tracking == second->display_rate_tracking &&
           first->target_refresh == second->target_refresh &&
           !memcmp(&first->diagnostics, &second->diagnostics, sizeof first->diagnostics);
}

// vr: on for a number other than 0, as upstream reads its switches; and the settings only PC VR takes.
static void test_enabled(void) {
    const char *off[] = {NULL, "", "0", "true", "no", "00"};
    for (unsigned i = 0; i < sizeof off / sizeof off[0]; ++i) {
        PcVrConfig config;
        test_pc_vr_parse((const char *const[]){"vr", off[i], NULL}, &config);
        CHECK(!config.enabled);
    }
    const char *on[] = {"1", "01", "2", " 1", "1 "};
    for (unsigned i = 0; i < sizeof on / sizeof on[0]; ++i) CHECK(with_setting("vr", on[i]).enabled);
    // The readers in pc_vr.c answer the process's configuration.
    test_pc_vr_configure((const char *const[]){"vr", "1", NULL});
    CHECK(pc_vr_enabled());
    test_pc_vr_configure((const char *const[]){"vr", "true", NULL});
    CHECK(!pc_vr_enabled());
}

// PC VR's shader translations: with PC VR whatever their own setting says, or by SAVAGEWIND_PC_VR_SHADERS exactly 1,
// which leaves PC VR off (no session) and every other value as without it.
static void test_shader_variants(void) {
    const char *values[] = {NULL, "", "0", "true", "01", "1 ", "2", "1"};
    PcVrConfig empty;
    test_pc_vr_parse((const char *const[]){NULL}, &empty);
    CHECK(!empty.enabled && !empty.shader_variants);
    for (unsigned i = 0; i < sizeof values / sizeof values[0]; ++i) {
        PcVrConfig config;
        test_pc_vr_parse((const char *const[]){"SAVAGEWIND_PC_VR_SHADERS", values[i], NULL}, &config);
        CHECK(config.shader_variants == (values[i] && !strcmp(values[i], "1")));
        CHECK(!config.enabled && same_values(&config, &empty));
        test_pc_vr_parse((const char *const[]){"vr", "1", "SAVAGEWIND_PC_VR_SHADERS", values[i], NULL},
                         &config);
        CHECK(config.enabled && config.shader_variants);
    }
    // The readers in pc_vr.c answer the process's configuration.
    test_pc_vr_configure((const char *const[]){"SAVAGEWIND_PC_VR_SHADERS", "1", NULL});
    CHECK(pc_vr_shader_variants() && !pc_vr_enabled());
    test_pc_vr_configure((const char *const[]){"vr", "1", NULL});
    CHECK(pc_vr_shader_variants() && pc_vr_enabled());
    test_pc_vr_configure((const char *const[]){NULL});
    CHECK(!pc_vr_shader_variants() && !pc_vr_enabled());
}

// vr = 1 alone: the play settings (D130, D132) and every diagnostic off.
static void test_defaults(void) {
    PcVrConfig config, off;
    test_pc_vr_parse((const char *const[]){"vr", "1", NULL}, &config);
    CHECK(config.enabled);
    CHECK(config.settings.resolution_scale == 1.0 && config.settings.native_view_units_per_meter == 14.53);
    CHECK(config.settings.menu_distance == 0.77 && config.settings.hud_depth == 0.9);
    CHECK(config.settings.model_distance == 0.8);
    CHECK(config.settings.headset_pace == 1 && config.settings.headset_pace_offset_ns == -2500000);
    CHECK(config.settings.pose_wait_budget_ns == 7500000 && !config.settings.desktop_picture);
    CHECK(config.settings.antialiasing == PC_VR_ANTIALIASING_DLSS);
    CHECK(config.settings.dlss_ratio == 1.3);
    CHECK(config.settings.vrs == PC_VR_VRS_HIGH);
    CHECK(!config.settings.drs);
    CHECK(config.settings.pace_adaptive);
    CHECK(config.display_rate_tracking && !config.target_refresh);
    CHECK(!config.diagnostics.perf && !config.diagnostics.shot_count);
    CHECK(!config.diagnostics.bench_head_requested && !config.diagnostics.log_panes && !config.diagnostics.log_screens);
    CHECK(!config.settings_ignored);
    // (PC VR off: the same values, unused)
    test_pc_vr_parse((const char *const[]){NULL}, &off);
    CHECK(!off.enabled && !memcmp(&off.settings, &config.settings, sizeof off.settings));
}

// savagewind.ini's lines (runtime/pc_vr_settings.inc): PC VR takes its own keys only, writes every key back (as read,
// or its default), and what it writes parses to what it read.
static void test_ini_lines(void) {
    CHECK(!pc_vr_settings_value("vr") && !pc_vr_settings_value("vr_resolution_scale"));
    CHECK(!pc_vr_settings_take("anisotropy", "16x") && !pc_vr_settings_take("vr_unknown", "1"));
    CHECK(!atomic_load(&pc_vr_eye_scale_warned));
    CHECK(!pc_vr_settings_take("vr_eye_scale", "2.5") && !pc_vr_settings_take("vr_dlss_eye_scale", "3"));
    CHECK(atomic_load(&pc_vr_eye_scale_warned));
    CHECK(!pc_vr_settings_take("VR", "1") && !pc_vr_settings_value("VR"));
    CHECK(pc_vr_settings_take("vr", "1") && !strcmp(pc_vr_settings_value("vr"), "1"));
    CHECK(pc_vr_settings_take("vr_menu_distance", "30"));  // (written back as read, ignored at the parse)
    FILE *file = tmpfile();
    if (!file) file = fopen("test_pc_vr_config.ini", "w+");
    CHECK(file != NULL);
    pc_vr_settings_write(file);
    rewind(file);
    char written[1024] = "";
    const size_t length = fread(written, 1, sizeof written - 1, file);
    written[length] = 0;
    fclose(file);
    remove("test_pc_vr_config.ini");
    const char *expected = "vr = 1\nvr_resolution_scale = 1\nvr_game_units_per_meter = 14.53\nvr_menu_distance = 30\n"
        "vr_hud_depth = 0.9\nvr_model_distance = 0.8\nvr_headset_pace = 1\nvr_pace_offset_ms = -2.5\n"
        "vr_pose_wait_ms = 7.5\nvr_desktop_picture = 0\nvr_antialiasing = dlss\nvr_dlss_ratio = 1.3\n"
        "vr_vrs = high\nvr_sound_hrtf = 1\nvr_drs = 0\nvr_pace_adaptive = 1\n";
    CHECK(!strcmp(written, expected));
    // (each line back through the settings file's own reading: the parse of every default is the play configuration)
    const char *lines[2 * PC_VR_SETTING_COUNT + 1];
    char keys[PC_VR_SETTING_COUNT][32], values[PC_VR_SETTING_COUNT][32];
    unsigned count = 0;
    for (char *line = strtok(written, "\n"); line && count < PC_VR_SETTING_COUNT; line = strtok(NULL, "\n"), ++count) {
        CHECK(sscanf(line, " %31[^= ] = %31[^\r\n]", keys[count], values[count]) == 2);
        lines[2 * count] = keys[count];
        lines[2 * count + 1] = !strcmp(keys[count], "vr_menu_distance") ? "0.77" : values[count];
    }
    lines[2 * count] = NULL;
    CHECK(count == PC_VR_SETTING_COUNT);
    PcVrConfig reread, plain;
    test_pc_vr_parse(lines, &reread);
    test_pc_vr_parse((const char *const[]){"vr", "1", NULL}, &plain);
    CHECK(same_values(&reread, &plain) && !reread.settings_ignored);
    // CLI validation rejects out-of-range or unknown values for PC VR keys, rejects unknown/removed vr_* keys,
    // emits the one-time D149 warning on removed keys, and lets non-PC-VR keys pass through.
    CHECK(pc_vr_setting_valid("vr", "1") && pc_vr_setting_valid("vr", "0") && !pc_vr_setting_valid("vr", "yes"));
    CHECK(pc_vr_setting_valid("vr_resolution_scale", "1.2") && !pc_vr_setting_valid("vr_resolution_scale", "2.5") &&
          !pc_vr_setting_valid("vr_resolution_scale", "0.4"));
    CHECK(pc_vr_setting_valid("vr_menu_distance", "0.77") && !pc_vr_setting_valid("vr_menu_distance", "30"));
    CHECK(pc_vr_setting_valid("vr_antialiasing", "dlss") && pc_vr_setting_valid("vr_antialiasing", "sgsr2") &&
          !pc_vr_setting_valid("vr_antialiasing", "fxaa"));
    CHECK(pc_vr_setting_valid("vr_vrs", "off") && pc_vr_setting_valid("vr_vrs", "medium") &&
          pc_vr_setting_valid("vr_vrs", "ultra") && !pc_vr_setting_valid("vr_vrs", "extreme"));
    CHECK(pc_vr_setting_valid("vr_sound_hrtf", "0") && !pc_vr_setting_valid("vr_sound_hrtf", "yes"));
    CHECK(pc_vr_setting_valid("vr_drs", "1") && pc_vr_setting_valid("vr_drs", "0") && !pc_vr_setting_valid("vr_drs", "yes"));
    CHECK(pc_vr_setting_valid("vr_pace_adaptive", "1") && pc_vr_setting_valid("vr_pace_adaptive", "0") &&
          !pc_vr_setting_valid("vr_pace_adaptive", "yes"));
    CHECK(pc_vr_setting_valid("vr_headset_pace", "2") && !pc_vr_setting_valid("vr_headset_pace", "2.5"));
    atomic_store(&pc_vr_eye_scale_warned, false);
    CHECK(!pc_vr_setting_valid("vr_eye_scale", "2.5") && atomic_load(&pc_vr_eye_scale_warned));
    CHECK(!pc_vr_setting_valid("vr_dlss_eye_scale", "3") && !pc_vr_setting_valid("vr_unknown", "1"));
    CHECK(pc_vr_setting_valid("anisotropy", "16x"));
    // Reloading settings clears previously stored lines so removed keys fall back to defaults.
    pc_vr_settings_reset();
    CHECK(!pc_vr_settings_value("vr") && !pc_vr_settings_value("vr_menu_distance"));
}

// vr_game_units_per_meter: a finite positive number replaces 14.53; anything else is ignored.
static void test_units(void) {
    CHECK(with_setting("vr_game_units_per_meter", "20").settings.native_view_units_per_meter == 20);
    CHECK(with_setting("vr_game_units_per_meter", "14.53").settings.native_view_units_per_meter == 14.53);
    CHECK(with_setting("vr_game_units_per_meter", "2.5e1").settings.native_view_units_per_meter == 25);
    CHECK(!with_setting("vr_game_units_per_meter", "20").settings_ignored);
    const char *bad[] = {"", "0", "-1", "nan", "inf", "1x", " 1", "1 ", "0x1p0", "1e999", "1e-999", "-"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        const PcVrConfig config = with_setting("vr_game_units_per_meter", bad[i]);
        CHECK(config.settings.native_view_units_per_meter == 14.53);
        CHECK(config.settings_ignored == 1u << PC_VR_SETTING_GAME_UNITS_PER_METER);
    }
}

// A number setting's cases: the value, what it gives, and whether it is ignored (the default kept).
typedef struct { const char *value; double expected; bool ignored; } NumberCase;

static void check_numbers(const char *key, unsigned setting, const NumberCase *cases, unsigned count,
                          double (*read)(const PcVrConfig *)) {
    for (unsigned i = 0; i < count; ++i) {
        const PcVrConfig config = with_setting(key, cases[i].value);
        CHECK(read(&config) == cases[i].expected);
        CHECK(config.settings_ignored == (cases[i].ignored ? 1u << setting : 0));
    }
}

static double menu_of(const PcVrConfig *config) { return config->settings.menu_distance; }
static double hud_of(const PcVrConfig *config) { return config->settings.hud_depth; }
static double resolution_scale_of(const PcVrConfig *config) { return config->settings.resolution_scale; }
static double model_of(const PcVrConfig *config) { return config->settings.model_distance; }
static double pace_of(const PcVrConfig *config) { return config->settings.headset_pace; }
static double offset_of(const PcVrConfig *config) { return (double)config->settings.headset_pace_offset_ns; }
static double wait_of(const PcVrConfig *config) { return (double)config->settings.pose_wait_budget_ns; }
static double ratio_of(const PcVrConfig *config) { return config->settings.dlss_ratio; }

#define CASES(list) list, sizeof list / sizeof list[0]

// Each setting's accepted and refused values.
static void test_settings(void) {
    const NumberCase menu[] = {
        {"2", 2, false}, {"7", 7, false}, {"0.1", 0.1, false}, {"20", 20, false}, {"0.77", 0.77, false},
        {"30", 0.77, true}, {"0.05", 0.77, true}, {"", 0.77, true}, {"abc", 0.77, true}, {"nan", 0.77, true}};
    check_numbers("vr_menu_distance", PC_VR_SETTING_MENU_DISTANCE, CASES(menu), menu_of);
    const NumberCase hud[] = {{"1.5", 1.5, false}, {"4", 4, false}, {"0.1", 0.1, false}, {"5", 0.9, true},
                              {"", 0.9, true}};
    check_numbers("vr_hud_depth", PC_VR_SETTING_HUD_DEPTH, CASES(hud), hud_of);
    // (multiplier on OpenXR recommended per-eye size, within [0.5, 2]; 1 is exact 1:1)
    const NumberCase scales[] = {
        {"1", 1, false}, {"0.5", 0.5, false}, {"2", 2, false}, {"1.25", 1.25, false}, {"1.5e0", 1.5, false},
        {"0.49", 1, true}, {"2.01", 1, true}, {"0", 1, true}, {"-1", 1, true}, {"1x", 1, true},
        {" 1", 1, true}, {"", 1, true}, {".", 1, true}};
    check_numbers("vr_resolution_scale", PC_VR_SETTING_RESOLUTION_SCALE, CASES(scales), resolution_scale_of);
    // (a model's distance for its level of detail: a factor in [0.25, 2], or 0 for the game's own measure)
    const NumberCase model[] = {
        {"0.8", 0.8, false}, {"1", 1, false}, {"0.25", 0.25, false}, {"2", 2, false}, {"0", 0, false},
        {"0.6", 0.6, false}, {"0.2", 0.8, true}, {"2.5", 0.8, true}, {"-1", 0.8, true}, {"", 0.8, true},
        {"abc", 0.8, true}, {"nan", 0.8, true}};
    check_numbers("vr_model_distance", PC_VR_SETTING_MODEL_DISTANCE, CASES(model), model_of);
    // (the pace: whole display frames, 0 to 6)
    const NumberCase pace[] = {{"0", 0, false}, {"1", 1, false}, {"6", 6, false}, {"2", 2, false},
        {"7", 1, true}, {"-2", 1, true}, {"2.5", 1, true}, {"abc", 1, true}, {"", 1, true}};
    check_numbers("vr_headset_pace", PC_VR_SETTING_HEADSET_PACE, CASES(pace), pace_of);
    const NumberCase offsets[] = {
        {"4.25", 4250000, false}, {"2.5", 2500000, false}, {"50", 50000000, false}, {"-3", -3000000, false},
        {"-50", -50000000, false}, {"0", 0, false}, {"-1.5", -1500000, false}, {"50.5", -2500000, true},
        {"-50.5", -2500000, true}, {"abc", -2500000, true}, {"", -2500000, true}};
    check_numbers("vr_pace_offset_ms", PC_VR_SETTING_PACE_OFFSET_MS, CASES(offsets), offset_of);
    const NumberCase waits[] = {{"8.5", 8500000, false}, {"0", 0, false}, {"20", 20000000, false},
        {"20.5", 7500000, true}, {"-1", 7500000, true}, {"abc", 7500000, true}};
    check_numbers("vr_pose_wait_ms", PC_VR_SETTING_POSE_WAIT_MS, CASES(waits), wait_of);
    // (DLSS's render ratio, above 1 to 3)
    const NumberCase ratios[] = {{"1.5", 1.5, false}, {"3", 3, false}, {"2", 2, false}, {"1.3", 1.3, false},
        {"1", 1.3, true}, {"0.5", 1.3, true}, {"3.01", 1.3, true}, {"-2", 1.3, true}, {"abc", 1.3, true},
        {"", 1.3, true}, {"1.5x", 1.3, true}};
    check_numbers("vr_dlss_ratio", PC_VR_SETTING_DLSS_RATIO, CASES(ratios), ratio_of);
    // vr_antialiasing: its four words, anything else ignored
    const struct { const char *value; PcVrAntialiasing mode; bool ignored; } modes[] = {
        {"off", PC_VR_ANTIALIASING_OFF, false}, {"dlaa", PC_VR_ANTIALIASING_DLAA, false},
        {"dlss", PC_VR_ANTIALIASING_DLSS, false}, {"sgsr2", PC_VR_ANTIALIASING_SGSR2, false},
        {"DLSS", PC_VR_ANTIALIASING_DLSS, true}, {"none", PC_VR_ANTIALIASING_DLSS, true},
        {"", PC_VR_ANTIALIASING_DLSS, true}};
    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        const PcVrConfig config = with_setting("vr_antialiasing", modes[i].value);
        CHECK(config.settings.antialiasing == modes[i].mode);
        CHECK(config.settings_ignored == (modes[i].ignored ? 1u << PC_VR_SETTING_ANTIALIASING : 0));
    }
    // vr_vrs: its five words, anything else ignored (default high)
    const struct { const char *value; PcVrVrs mode; bool ignored; } vrs_modes[] = {
        {"off", PC_VR_VRS_OFF, false}, {"low", PC_VR_VRS_LOW, false},
        {"medium", PC_VR_VRS_MEDIUM, false}, {"high", PC_VR_VRS_HIGH, false},
        {"ultra", PC_VR_VRS_ULTRA, false}, {"MEDIUM", PC_VR_VRS_HIGH, true},
        {"extreme", PC_VR_VRS_HIGH, true}, {"", PC_VR_VRS_HIGH, true}};
    for (unsigned i = 0; i < sizeof vrs_modes / sizeof vrs_modes[0]; ++i) {
        const PcVrConfig config = with_setting("vr_vrs", vrs_modes[i].value);
        CHECK(config.settings.vrs == vrs_modes[i].mode);
        CHECK(config.settings_ignored == (vrs_modes[i].ignored ? 1u << PC_VR_SETTING_VRS : 0));
    }
    // vr_desktop_picture: a switch, off by default
    CHECK(with_setting("vr_desktop_picture", "1").settings.desktop_picture);
    CHECK(!with_setting("vr_desktop_picture", "0").settings.desktop_picture);
    CHECK(!with_setting("vr_desktop_picture", "yes").settings.desktop_picture);
    // vr_sound_hrtf: a switch, on by default (the play setting)
    CHECK(with_setting("vr_desktop_picture", "0").settings.sound_hrtf);
    CHECK(with_setting("vr_sound_hrtf", "1").settings.sound_hrtf);
    CHECK(!with_setting("vr_sound_hrtf", "0").settings.sound_hrtf);
    CHECK(!with_setting("vr_sound_hrtf", "yes").settings.sound_hrtf);
    // vr_drs: a switch, off by default (opt-in)
    CHECK(!with_setting("vr_desktop_picture", "0").settings.drs);
    CHECK(with_setting("vr_drs", "1").settings.drs);
    CHECK(!with_setting("vr_drs", "0").settings.drs);
    CHECK(!with_setting("vr_drs", "yes").settings.drs);
    // vr_pace_adaptive: a switch, on by default (D153)
    CHECK(with_setting("vr_desktop_picture", "0").settings.pace_adaptive);
    CHECK(with_setting("vr_pace_adaptive", "1").settings.pace_adaptive);
    CHECK(!with_setting("vr_pace_adaptive", "0").settings.pace_adaptive);
    CHECK(!with_setting("vr_pace_adaptive", "yes").settings.pace_adaptive);
    // (parsed without PC VR as well, for savagewind.ini; the renderer scales the eye targets only in PC VR)
    PcVrConfig desktop;
    test_pc_vr_parse((const char *const[]){"vr_resolution_scale", "1.5", NULL}, &desktop);
    CHECK(!desktop.enabled && desktop.settings.resolution_scale == 1.5);
    // The head pose every display frame: with the pace, or without it by its launch option (exactly 1)
    CHECK(with_setting("vr_headset_pace", "1").display_rate_tracking);
    CHECK(!with_setting("vr_headset_pace", "0").display_rate_tracking);
    PcVrConfig tracked;
    test_pc_vr_parse((const char *const[]){"vr", "1", "vr_headset_pace", "0",
        "SAVAGEWIND_PC_VR_DISPLAY_RATE_TRACKING", "1", NULL}, &tracked);
    CHECK(tracked.display_rate_tracking && !tracked.target_refresh);
    test_pc_vr_parse((const char *const[]){"vr", "1", "vr_headset_pace", "0",
        "SAVAGEWIND_PC_VR_DISPLAY_RATE_TRACKING", "true", NULL}, &tracked);
    CHECK(!tracked.display_rate_tracking);
}

// The diagnostics: each one on its own, no setting changes.
static void test_diagnostics(void) {
    PcVrConfig plain;
    test_pc_vr_parse((const char *const[]){"vr", "1", NULL}, &plain);
    PcVrConfig config = with_setting("SAVAGEWIND_PC_VR_PERF", "0");  // (any value)
    CHECK(config.diagnostics.perf && !config.diagnostics.stall_sampler &&
          !memcmp(&config.settings, &plain.settings, sizeof plain.settings));
    CHECK(with_setting("SAVAGEWIND_PC_VR_STALL_SAMPLER", "1").diagnostics.stall_sampler);
    CHECK(!with_setting("SAVAGEWIND_PC_VR_STALL_SAMPLER", "0").diagnostics.stall_sampler);
    CHECK(!with_setting("SAVAGEWIND_PC_VR_STALL_SAMPLER", "yes").diagnostics.stall_sampler);
    // Alternate refreshes targeted: pace 2 with the head pose every display frame (D128)
    const struct { const char *pace, *tracking; bool enabled; } target_cases[] = {
        {"2", NULL, true}, {"2", "1", true}, {"0", "1", false}, {"1", NULL, false}, {"3", "1", false}};
    for (unsigned i = 0; i < sizeof target_cases / sizeof target_cases[0]; ++i) {
        test_pc_vr_parse((const char *const[]){"vr", "1", "vr_headset_pace", target_cases[i].pace,
            "SAVAGEWIND_PC_VR_DISPLAY_RATE_TRACKING", target_cases[i].tracking, NULL}, &config);
        CHECK(config.target_refresh == target_cases[i].enabled);
        char target_line[1024];
        pc_vr_config_describe(&config, target_line, sizeof target_line);
        CHECK((strstr(target_line, "alternate refreshes targeted") != NULL) == target_cases[i].enabled);
    }
    config = with_setting("SAVAGEWIND_PC_VR_SHOT", "5498");
    CHECK(config.diagnostics.shot_count == 1 && config.diagnostics.shot_presents[0] == 5498);
    config = with_setting("SAVAGEWIND_PC_VR_SHOT", "1,2,3,4,5,6,7,8,9");
    CHECK(config.diagnostics.shot_count == 8 && config.diagnostics.shot_presents[7] == 8);
    // (a present list skips zeros and stops at the first part that is not a number)
    config = with_setting("SAVAGEWIND_PC_VR_SHOT", "100,0,300");
    CHECK(config.diagnostics.shot_count == 2 && config.diagnostics.shot_presents[1] == 300);
    CHECK(!with_setting("SAVAGEWIND_PC_VR_SHOT", "abc").diagnostics.shot_count);
    config = with_setting("SAVAGEWIND_PC_VR_SHOT", "7x,9");
    CHECK(config.diagnostics.shot_count == 1 && config.diagnostics.shot_presents[0] == 7);
    config = with_setting("SAVAGEWIND_PC_VR_BENCH_HEAD", "3000");
    CHECK(config.diagnostics.bench_head_requested && config.diagnostics.bench_head_start == 3000);
    const char *bad_bench[] = {"0", "100001", "-5", "abc", ""};
    for (unsigned i = 0; i < sizeof bad_bench / sizeof bad_bench[0]; ++i) {
        config = with_setting("SAVAGEWIND_PC_VR_BENCH_HEAD", bad_bench[i]);
        CHECK(config.diagnostics.bench_head_requested && !config.diagnostics.bench_head_start);
    }
    CHECK(with_setting("SAVAGEWIND_LOG_PANES", "1").diagnostics.log_panes);
    CHECK(!with_setting("SAVAGEWIND_LOG_PANES", "0").diagnostics.log_panes);
    CHECK(with_setting("SAVAGEWIND_LOG_SCREENS", "2").diagnostics.log_screens);
    CHECK(!with_setting("SAVAGEWIND_LOG_SCREENS", "-1").diagnostics.log_screens);
    config = with_setting("SAVAGEWIND_LOG_SCREENS", "1");
    CHECK(!memcmp(&config.settings, &plain.settings, sizeof plain.settings) && !config.settings_ignored);
}

// The "[pc-vr] configuration:" line: vr = 1 alone (what the play runs' settings file holds), ignored settings with
// diagnostics, every other diagnostic, and a line cut off.
static void test_describe(void) {
    PcVrConfig config;
    test_pc_vr_parse((const char *const[]){"vr", "1", NULL}, &config);
    char text[1024];
    const char *play = "vr_resolution_scale=1 vr_game_units_per_meter=14.53 vr_menu_distance=0.77 vr_hud_depth=0.9 "
        "vr_model_distance=0.8 vr_headset_pace=1 vr_pace_offset_ms=-2.5 vr_pose_wait_ms=7.5 vr_desktop_picture=0 "
        "vr_antialiasing=dlss vr_dlss_ratio=1.3 vr_vrs=high vr_sound_hrtf=1 vr_drs=0 vr_pace_adaptive=1; head pose every display frame; "
        "diagnostics: none; ignored: none";
    CHECK(pc_vr_config_describe(&config, text, sizeof text) == strlen(play) && !strcmp(text, play));
    printf("[pc-vr] configuration: %s\n", text);
    test_pc_vr_parse((const char *const[]){"vr", "1", "vr_menu_distance", "30", "vr_headset_pace", "0",
        "vr_game_units_per_meter", "x", "SAVAGEWIND_LOG_SCREENS", "1", NULL}, &config);
    pc_vr_config_describe(&config, text, sizeof text);
    CHECK(strstr(text, " vr_menu_distance=0.77 ") && strstr(text, " vr_headset_pace=0 "));
    CHECK(strstr(text, "; head pose every game present; diagnostics: LOG_SCREENS; ignored: "
                       "vr_game_units_per_meter vr_menu_distance"));
    test_pc_vr_parse((const char *const[]){"vr", "1", "SAVAGEWIND_PC_VR_PERF", "1", "SAVAGEWIND_PC_VR_STALL_SAMPLER", "1",
        "SAVAGEWIND_PC_VR_SHOT", "5498",
        "SAVAGEWIND_PC_VR_BENCH_HEAD", "x", "SAVAGEWIND_LOG_PANES", "1",
        "SAVAGEWIND_LOG_SCREENS", "1", NULL}, &config);
    pc_vr_config_describe(&config, text, sizeof text);
    CHECK(strstr(text, "; diagnostics: PERF STALL_SAMPLER SHOT=5498 BENCH_HEAD=invalid LOG_PANES LOG_SCREENS; "
        "ignored: none"));
    // (cut off: the length it needed, and a terminated text)
    char short_text[16];
    memset(short_text, 'x', sizeof short_text);
    CHECK(pc_vr_config_describe(&config, short_text, sizeof short_text) == strlen(text));
    CHECK(short_text[15] == 0 && !strncmp(short_text, text, 15));
}

// The exact eye size through pc_vr.c and output_scale.c: one size for every renderer and XR thread, the original 800x900
// eye chains and the final image's halves on identical pixels, the camera's FOV kept.
static void test_eye_size(void) {
    set_env("SAVAGEWIND_SCALE", "2");  // (upstream's final-image scale, read once by output_scale.c: the exact size wins)
    set_env("SAVAGEWIND_WIDE_TEST", "");
    const struct {
        const char *name; const char *const *settings; unsigned view_w, view_h, expect_w, expect_h; bool enabled, exact;
    } modes[] = {
        {"default-1x", (const char *const[]){"vr", "1", NULL}, 2112, 2304, 2112, 2304, true, true},
        {"supersample", (const char *const[]){"vr", "1", "vr_resolution_scale", "1.25", NULL}, 2112, 2304, 2640, 2880,
         true, true},
        {"pre-discovery", (const char *const[]){"vr", "1", NULL}, 0, 0, 0, 0, true, false},
        {"vr-off", (const char *const[]){"vr", "0", "vr_resolution_scale", "1.25", NULL}, 2112, 2304, 0, 0, false, false},
    };
    for (unsigned mode = 0; mode < sizeof modes / sizeof modes[0]; ++mode) {
        mock_view_width = modes[mode].view_w;
        mock_view_height = modes[mode].view_h;
        test_pc_vr_configure(modes[mode].settings);
        const bool exact = modes[mode].exact, enabled = modes[mode].enabled;
        unsigned width = 42, height = 42;
        CHECK(pc_vr_eye_size(&width, &height) == exact);
        CHECK(width == modes[mode].expect_w && height == modes[mode].expect_h);
        OutScale out;
        output_scale(3840, 2400, true, &out);
        // (desktop: upstream widens or narrows the views to the window's shape, here 16:10; PC VR keeps 16:9,
        // capping RS_OUT at 2.0x = 3840x2160 and flat 16:9 RS_SCENE at 1.2x = 1920x1080)
        const long expect_out_w = exact ? (2 * width > 3840 ? 3840L : (long)(2 * width)) : (enabled ? 3840L : 3456L);
        const long expect_out_h = exact ? (height > 2160 ? 2160L : (long)height) : 2160L;
        CHECK(lround(1920 * out.sx) == expect_out_w);
        CHECK(lround(1080 * out.sy) == expect_out_h);
        if (exact) {
            CHECK(lround(1600 * out.scene_sx) <= 1920 && lround(900 * out.scene_sy) <= 1080);
            CHECK(lround(1600 * out.scene_sx) == (expect_out_w * 12 / 10 > 1920 ? 1920L : expect_out_w * 12 / 10));
            CHECK(lround(900 * out.scene_sy) == (expect_out_h * 12 / 10 > 1080 ? 1080L : expect_out_h * 12 / 10));
            CHECK(fabs(out.vw / out.vh - (2.0 * width) / height) < 1e-12);
            CHECK(out.shape == 1 && g_view_shape == 1 && g_fov == 1); // raster size cannot widen native camera FOV
            CHECK(out.crop[0] == 0 && out.crop[1] == 0 && out.crop[2] == 1 && out.crop[3] == 1);
            CHECK(!output_ui_needs_centering((float)out.sx, (float)out.sy, pc_vr_enabled()));
            CHECK(output_ui_needs_centering(2.2f, 2.0f, false)); // desktop ultrawide stays centered
            CHECK(!output_ui_needs_centering(2, 2, false));
            CHECK(!output_capture_needs_aspect_crop(pc_vr_enabled(), false)); // flat-16:9 Camera Rune / menu-panel
            CHECK(output_capture_needs_aspect_crop(pc_vr_enabled(), true));   // 6DoF stereo gameplay capture
            CHECK(output_capture_needs_aspect_crop(false, false) && output_capture_needs_aspect_crop(false, true));
        }
    }
    mock_view_width = mock_view_height = 0;
}

// The eye output size from OpenXR runtime recommended dimensions x vr_resolution_scale, proportionally capped at
// min(4096, maxImageRectWidth/Height) and rounded per axis to multiples of 4 without exceeding runtime max.
static void test_eye_size_from_view(void) {
    unsigned width = 42, height = 42;
    // Exact 1:1 with runtime recommended sizes across Virtual Desktop, Meta Link, and XR Simulator.
    CHECK(pc_vr_eye_size_for_view(1.0, 2112, 2304, 0, 0, &width, &height) && width == 2112 && height == 2304);
    CHECK(pc_vr_eye_size_for_view(1.0, 2496, 2592, 0, 0, &width, &height) && width == 2496 && height == 2592);
    CHECK(pc_vr_eye_size_for_view(1.0, 1648, 1824, 0, 0, &width, &height) && width == 1648 && height == 1824);
    CHECK(pc_vr_eye_size_for_view(1.0, 1824, 1968, 0, 0, &width, &height) && width == 1824 && height == 1968);
    CHECK(pc_vr_eye_size_for_view(1.0, 1680, 1760, 0, 0, &width, &height) && width == 1680 && height == 1760);
    CHECK(pc_vr_eye_size_for_view(0.5, 2112, 2304, 0, 0, &width, &height) && width == 1056 && height == 1152);
    // Rounding non-multiple-of-4 runtime values and lower bound (uncapped max).
    CHECK(pc_vr_eye_size_for_view(1.0, 1825, 1969, 0, 0, &width, &height) && width == 1824 && height == 1968);
    CHECK(pc_vr_eye_size_for_view(1.0, 1826, 1970, 0, 0, &width, &height) && width == 1828 && height == 1972);
    CHECK(pc_vr_eye_size_for_view(0.5, 100, 200, 0, 0, &width, &height) && width == 128 && height == 128);
    // Proportional 4096 cap preserves the runtime's aspect ratio.
    CHECK(pc_vr_eye_size_for_view(2.0, 2496, 2592, 0, 0, &width, &height) && width == 3944 && height == 4096);
    CHECK(width % 4 == 0 && height % 4 == 0);
    CHECK(fabs((double)width / height - 2496.0 / 2592.0) < 0.002);
    CHECK(pc_vr_eye_size_for_view(2.0, 100, 3000, 0, 0, &width, &height) && width == 136 && height == 4096);
    // Runtime maxImageRectWidth/Height < 4096 caps proportionally and rounds down so max is never exceeded (D116).
    CHECK(pc_vr_eye_size_for_view(1.5, 2112, 2304, 2500, 2500, &width, &height) && width == 2288 && height == 2500);
    CHECK(width <= 2500 && height <= 2500 && width % 4 == 0 && height % 4 == 0);
    CHECK(fabs((double)width / height - 2112.0 / 2304.0) < 0.002);
    // max == recommended where recommended is not a multiple of 4: must NOT round up to 1828x1972.
    CHECK(pc_vr_eye_size_for_view(1.0, 1826, 1970, 1826, 1970, &width, &height) && width == 1824 && height == 1968);
    CHECK(width <= 1826 && height <= 1970 && width % 4 == 0 && height % 4 == 0);
    // scale 2.0 capped by a non-multiple-of-4 runtime max.
    CHECK(pc_vr_eye_size_for_view(2.0, 2112, 2304, 3070, 3070, &width, &height) && width == 2812 && height == 3068);
    CHECK(width <= 3070 && height <= 3070 && width % 4 == 0 && height % 4 == 0);
    CHECK(fabs((double)width / height - 2112.0 / 2304.0) < 0.002);
    // Tiny runtime max (< 128) still stays <= max; degenerate max (< 4) rejected.
    CHECK(pc_vr_eye_size_for_view(1.0, 200, 200, 100, 100, &width, &height) && width == 100 && height == 100);
    CHECK(!pc_vr_eye_size_for_view(1.0, 200, 200, 2, 200, &width, &height) && !width && !height);
    // Out-of-range scales and zero runtime views are rejected.
    CHECK(!pc_vr_eye_size_for_view(0.49, 2112, 2304, 0, 0, &width, &height) && !width && !height);
    CHECK(!pc_vr_eye_size_for_view(2.01, 2112, 2304, 0, 0, &width, &height) && !width && !height);
    CHECK(!pc_vr_eye_size_for_view(0.0, 2112, 2304, 0, 0, &width, &height) && !width && !height);
    CHECK(!pc_vr_eye_size_for_view(NAN, 2112, 2304, 0, 0, &width, &height) && !width && !height);
    CHECK(!pc_vr_eye_size_for_view(1.0, 0, 2304, 0, 0, &width, &height) && !width && !height);
    CHECK(!pc_vr_eye_size_for_view(1.0, 2112, 0, 0, 0, &width, &height) && !width && !height);
    // Internal render size (DLAA/off and DLSS) rounds UP to multiples of 4 so float-scaled 800x900, 400x450 and
    // 200x225 targets keep exact 2x ratios AND effective ratio output / render never exceeds vr_dlss_ratio.
    const double ratios[] = {1.0, 1.3, 1.5, 1.7, 2.0, 3.0};
    for (unsigned index = 0; index < sizeof ratios / sizeof ratios[0]; ++index) {
        unsigned render_width = 0, render_height = 0;
        CHECK(pc_vr_eye_render_size(2112, 2304, ratios[index], &render_width, &render_height) &&
              render_width % 4 == 0 && render_height % 4 == 0);
        CHECK(render_width <= 2112 && render_height <= 2304);
        CHECK((double)2112 / (double)render_width <= ratios[index] + 1e-12);
        CHECK((double)2304 / (double)render_height <= ratios[index] + 1e-12);
        const float scale_x = (float)render_width / 800.0f, scale_y = (float)render_height / 900.0f;
        CHECK(lroundf(800.0f * scale_x) == (long)render_width &&
              lroundf(400.0f * scale_x) * 2 == (long)render_width &&
              lroundf(200.0f * scale_x) * 4 == (long)render_width);
        CHECK(lroundf(900.0f * scale_y) == (long)render_height &&
              lroundf(450.0f * scale_y) * 2 == (long)render_height &&
              lroundf(225.0f * scale_y) * 4 == (long)render_height);
    }
    unsigned dlss_width = 0, dlss_height = 0;
    CHECK(pc_vr_eye_render_size(2112, 2304, 1.5, &dlss_width, &dlss_height) && dlss_width == 1408 && dlss_height == 1536);
    CHECK(pc_vr_eye_render_size(2496, 2592, 1.5, &dlss_width, &dlss_height) && dlss_width == 1664 && dlss_height == 1728);
    CHECK(pc_vr_eye_render_size(1648, 1824, 1.5, &dlss_width, &dlss_height) && dlss_width == 1100 && dlss_height == 1216);
    // Ceil rounding prevents exceeding 3.0x on non-multiple-of-12 outputs (1648 / 3 = 549.33 -> 552, ratio 2.986 <= 3.0).
    CHECK(pc_vr_eye_render_size(1648, 1824, 3.0, &dlss_width, &dlss_height) && dlss_width == 552 && dlss_height == 608);
    CHECK((double)1648 / (double)dlss_width <= 3.0 && (double)1824 / (double)dlss_height <= 3.0);
    // Exact mathematical division does not overshoot by 4 from binary float representation of 1.4.
    CHECK(pc_vr_eye_render_size(1344, 1344, 1.4, &dlss_width, &dlss_height) && dlss_width == 960 && dlss_height == 960);
    CHECK(!pc_vr_eye_render_size(0, 2304, 1.5, &dlss_width, &dlss_height) && !dlss_width && !dlss_height);
    CHECK(!pc_vr_eye_render_size(2112, 2304, 0.0, &dlss_width, &dlss_height) && !dlss_width && !dlss_height);
    // Through pc_vr.c: only in PC VR, only once the runtime is discovered, and bounded by xr_runtime_max_eye_size.
    test_pc_vr_configure((const char *const[]){"vr", "1", "vr_resolution_scale", "1.25", NULL});
    mock_view_width = mock_view_height = mock_max_width = mock_max_height = 0;
    CHECK(!pc_vr_eye_size(&width, &height));
    mock_view_width = 2112, mock_view_height = 2304;
    CHECK(pc_vr_eye_size(&width, &height) && width == 2640 && height == 2880);
    mock_max_width = 2400, mock_max_height = 2400;
    CHECK(pc_vr_eye_size(&width, &height) && width == 2200 && height == 2400);
    mock_max_width = mock_max_height = 0;
    test_pc_vr_configure((const char *const[]){"vr", "0", "vr_resolution_scale", "1.25", NULL});
    CHECK(!pc_vr_eye_size(&width, &height));
    // (vr = 1 alone: exact 1:1 with the runtime's recommended size)
    test_pc_vr_configure((const char *const[]){"vr", "1", NULL});
    CHECK(pc_vr_eye_size(&width, &height) && width == 2112 && height == 2304);
    mock_view_width = mock_view_height = mock_max_width = mock_max_height = 0;
}

// Quad depths (menus D056 in metres, HUD D057 as a multiple of the camera target's distance) from the process-latched
// configuration; 0 without PC VR. 2D content reaches the headset only on quads (D068), so neither panel can be turned off.
static void test_panel_depths(void) {
    test_pc_vr_configure((const char *const[]){"vr", "1", "vr_menu_distance", "2",
                                               "vr_hud_depth", "", NULL});
    CHECK(pc_vr_panel_depth(PC_VR_PANEL_MENU) == 2 && pc_vr_panel_depth(PC_VR_PANEL_HUD) == 0.9);
    CHECK(pc_vr_panel_depth((PcVrPanel)2) == 0);
    // The HUD distance: the target at once without a previous one or after a long gap, eased in log distance
    // (one time constant covers 1 - 1/e of the way), clamped, and held without a focus distance.
    CHECK(fabs(pc_vr_hud_distance(0.9, 0.4, 0, 0.03) - 0.36) < 1e-12);
    CHECK(fabs(pc_vr_hud_distance(0.9, 0.4, 1.5, INFINITY) - 0.36) < 1e-12);
    CHECK(fabs(pc_vr_hud_distance(1, 0.2, 0.2, 0.03) - 0.2) < 1e-12);
    const double eased = pc_vr_hud_distance(1, 0.8, 0.2, 0.25);
    CHECK(fabs(log(eased / 0.2) - (1 - exp(-1.0)) * log(4.0)) < 1e-12);
    CHECK(fabs(pc_vr_hud_distance(1, 0.8, 0.2, 0) - 0.2) < 1e-12);
    CHECK(pc_vr_hud_distance(0.1, 0.2, 0, 1) == 0.1 && pc_vr_hud_distance(4, 9, 0, 1) == 20);
    CHECK(fabs(pc_vr_hud_distance(0.9, 0, 0.5, 0.03) - 0.5) < 1e-12 && pc_vr_hud_distance(0.9, NAN, 0, 0.03) == 0.77);
    CHECK(fabs(pc_vr_hud_distance(0.9, 0.4, 0.5, NAN) - 0.36) < 1e-12);
}

// Without PC VR's eye images (PC VR off), no quad.
static void test_panels_off(void) {
    test_pc_vr_configure((const char *const[]){"vr_menu_distance", "2", NULL});
    CHECK(pc_vr_panel_depth(PC_VR_PANEL_MENU) == 0 && pc_vr_panel_depth(PC_VR_PANEL_HUD) == 0);
}

// The process's one read (its own process): savagewind.ini's lines as settings.c hands them over and the launch
// options in the environment, the values given before it, constant after it. A setting's name in the environment and
// a launch option's in the settings file are not read.
static int environment_test(void) {
    CHECK(pc_vr_settings_take("vr", "1") && pc_vr_settings_take("vr_game_units_per_meter", "20"));
    set_env("vr_resolution_scale", "1.5");  // (not a launch option)
    set_env("SAVAGEWIND_LOG_SCREENS", "1");
    set_env("SAVAGEWIND_LOG_PANES", "1");
    CHECK(!pc_vr_settings_take("SAVAGEWIND_PC_VR_PERF", "1"));  // (not a setting)
    const PcVrConfig *config = pc_vr_config();  // (logs its "[pc-vr] configuration:" line)
    CHECK(config->enabled && pc_vr_enabled() && config->diagnostics.log_screens && !config->diagnostics.perf);
    CHECK(config->settings.native_view_units_per_meter == 20 && config->diagnostics.log_panes);
    CHECK(config->settings.resolution_scale == 1.0);
    CHECK(pc_vr_settings_take("vr", "0") && pc_vr_settings_take("vr_game_units_per_meter", "30"));
    set_env("SAVAGEWIND_LOG_SCREENS", "0");
    CHECK(pc_vr_config() == config && pc_vr_enabled() && config->diagnostics.log_screens);
    CHECK(config->settings.native_view_units_per_meter == 20);
    printf("PC VR configuration, its one read: %u checks passed (constant after)\n", checks);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "environment")) return environment_test();
    if (argc != 1) return 2;
    test_enabled();
    test_shader_variants();
    test_defaults();
    test_ini_lines();
    test_units();
    test_settings();
    test_diagnostics();
    test_describe();
    test_panels_off();
    test_eye_size();
    test_eye_size_from_view();
    test_panel_depths();
    printf("PC VR configuration fixture: %u checks passed\n", checks);
    return 0;
}

// hle/labo_guest_memory.h: a new access generation per call keeps its page cache cold here.
uint64_t plat_guest_access_generation(void) { static uint64_t generation; return ++generation; }
