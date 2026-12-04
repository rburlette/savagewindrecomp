// Asset-free check of the PC VR frame classification (runtime/nvn/vulkan/vr_frame.h): what a frame offers the XR owner
// at its present. A table of frames reaches every kind (scene, scene with HUD, menu panel) and every rejection (not
// captured, not a game frame, incomplete, misplaced, menu without a pose, menu without a panel), with the scene
// pair's guard broken one comparison at a time. Then the downgrade chain, the log names, and the reset of the
// findings. No renderer, GPU or headset is involved.
#include "../runtime/nvn/vulkan/vr_frame.h"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(condition) do { checks++; if (!(condition)) { failures++; if (failures < 10) printf("FAIL line %d: %s\n", __LINE__, #condition); } } while (0)

#define HUD_DEPTH_SETTING 1.2  // a HUD panel distance setting (times the camera target's distance)

// Both eyes from one stereo frame serial, each placed in its own half, as scene-final and placement draws leave them.
static void tag_scene_pair(VrFrameFindings *findings) {
    findings->eye_serial[0] = 900;
    findings->eye_serial[1] = 900;
    findings->placed_eyes = 3;
    findings->scene_seen = findings->scene_bound_seen = true;
    findings->placement_seen = true;
}

// A frame without a scene whose pose query gave a valid, natively viewed pose and a calibration anchor.
static void anchor_menu(VrFrameInputs *inputs) {
    inputs->pose_valid = inputs->pose_native_views = inputs->anchor_built = true;
}

static void producer_off(VrFrameFindings *findings, VrFrameInputs *inputs) {
    tag_scene_pair(findings);
    inputs->producer_armed = false;
}
static void no_slot_filled(VrFrameFindings *findings, VrFrameInputs *inputs) {
    tag_scene_pair(findings);
    inputs->slot_filled = false;
}
static void no_slot_on_re_presentation(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    inputs->slot_filled = false;
    inputs->game_present_id = 0;
}
static void ui_re_presentation(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    inputs->game_present_id = 0;
}
static void ui_re_presentation_of_scene(VrFrameFindings *findings, VrFrameInputs *inputs) {
    tag_scene_pair(findings);
    inputs->game_present_id = 0;
}
static void scene_pair(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
}
static void scene_pair_with_hud(VrFrameFindings *findings, VrFrameInputs *inputs) {
    tag_scene_pair(findings);
    inputs->slot_has_hud = true;
    inputs->hud_panel_depth = HUD_DEPTH_SETTING;
}
static void scene_pair_hud_panel_off(VrFrameFindings *findings, VrFrameInputs *inputs) {
    scene_pair_with_hud(findings, inputs);
    inputs->hud_panel_depth = 0;
}
static void scene_pair_no_hud_this_frame(VrFrameFindings *findings, VrFrameInputs *inputs) {
    scene_pair_with_hud(findings, inputs);
    inputs->slot_has_hud = false;
}
static void left_eye_missing(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->eye_serial[0] = 0;
    findings->placed_eyes = 2;
}
static void scene_without_stereo(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    findings->scene_seen = findings->scene_bound_seen = true;
}
static void scene_with_the_games_camera(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    findings->scene_seen = true;  // (the eye layers drawn with the game's own camera, as after a load)
}
static void only_left_seen_unplaced(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->eye_serial[1] = 0;
    findings->placed_eyes = 0;
}
static void serials_differ(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->eye_serial[1] = 901;
}
static void eye_placed_in_other_half(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->placed_eyes = 1;
    findings->misplaced = true;
}
static void misplaced_with_all_else_agreeing(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->misplaced = true;
}
static void right_eye_never_placed(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->placed_eyes = 1;
}
static void misplaced_with_serials_disagreeing(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->misplaced = true;
    findings->eye_serial[1] = 901;  // (misplaced wins over the disagreement)
}
static void unplaced_with_serials_differing(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)inputs;
    tag_scene_pair(findings);
    findings->placed_eyes = 2;
    findings->eye_serial[1] = 901;  // (serials disagree: incomplete)
}
static void menu_without_pose(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    (void)inputs;
}
static void menu_pose_without_native_views(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    inputs->pose_valid = true;
}
static void menu_without_anchor(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    inputs->pose_valid = inputs->pose_native_views = true;
}
static void menu(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    anchor_menu(inputs);
}
static void menu_with_hud_slot(VrFrameFindings *findings, VrFrameInputs *inputs) {
    (void)findings;
    anchor_menu(inputs);
    inputs->slot_has_hud = true;
    inputs->hud_panel_depth = HUD_DEPTH_SETTING;
}

// One frame of the table: how it differs from the base frame (armed, a slot without HUD, a game present, no scene,
// no pose), and what it must be classified as.
typedef struct {
    const char *name;
    void (*arrange)(VrFrameFindings *findings, VrFrameInputs *inputs);
    VrFrameKind kind;
    VrFrameRejection rejection;
    const char *log_name;
} ClassifyCase;

static const ClassifyCase classify_cases[] = {
    {"producer off", producer_off, VR_FRAME_REJECTED, VR_FRAME_REJECTED_NOT_CAPTURED, "not-captured"},
    {"no slot filled", no_slot_filled, VR_FRAME_REJECTED, VR_FRAME_REJECTED_NOT_CAPTURED, "not-captured"},
    {"no slot on a re-presentation", no_slot_on_re_presentation, VR_FRAME_REJECTED, VR_FRAME_REJECTED_NOT_CAPTURED,
     "not-captured"},
    {"UI re-presentation", ui_re_presentation, VR_FRAME_REJECTED, VR_FRAME_REJECTED_NOT_A_GAME_FRAME, "not-a-game-frame"},
    {"UI re-presentation of a scene pair", ui_re_presentation_of_scene, VR_FRAME_REJECTED,
     VR_FRAME_REJECTED_NOT_A_GAME_FRAME, "not-a-game-frame"},
    {"scene pair", scene_pair, VR_FRAME_SCENE, VR_FRAME_NOT_REJECTED, "scene"},
    {"scene pair with HUD", scene_pair_with_hud, VR_FRAME_SCENE_WITH_HUD, VR_FRAME_NOT_REJECTED, "scene-hud"},
    {"scene pair, HUD panel off", scene_pair_hud_panel_off, VR_FRAME_SCENE, VR_FRAME_NOT_REJECTED, "scene"},
    {"scene pair, no HUD this frame", scene_pair_no_hud_this_frame, VR_FRAME_SCENE, VR_FRAME_NOT_REJECTED, "scene"},
    {"left eye missing", left_eye_missing, VR_FRAME_REJECTED, VR_FRAME_REJECTED_INCOMPLETE, "incomplete"},
    {"scene without stereo", scene_without_stereo, VR_FRAME_REJECTED, VR_FRAME_REJECTED_INCOMPLETE,
     "incomplete"},
    {"scene drawn with the game's camera", scene_with_the_games_camera, VR_FRAME_REJECTED, VR_FRAME_REJECTED_UNBOUND,
     "unbound"},
    {"only the left seen, unplaced", only_left_seen_unplaced, VR_FRAME_REJECTED,
     VR_FRAME_REJECTED_INCOMPLETE, "incomplete"},
    {"serials differ", serials_differ, VR_FRAME_REJECTED, VR_FRAME_REJECTED_INCOMPLETE, "incomplete"},
    {"an eye placed in the other half", eye_placed_in_other_half, VR_FRAME_REJECTED, VR_FRAME_REJECTED_MISPLACED,
     "misplaced"},
    {"misplaced with all else agreeing", misplaced_with_all_else_agreeing, VR_FRAME_REJECTED,
     VR_FRAME_REJECTED_MISPLACED, "misplaced"},
    {"right eye never placed", right_eye_never_placed, VR_FRAME_REJECTED, VR_FRAME_REJECTED_MISPLACED, "misplaced"},
    {"misplaced with serials disagreeing", misplaced_with_serials_disagreeing, VR_FRAME_REJECTED,
     VR_FRAME_REJECTED_MISPLACED, "misplaced"},
    {"one eye unplaced, serials differing", unplaced_with_serials_differing, VR_FRAME_REJECTED,
     VR_FRAME_REJECTED_INCOMPLETE, "incomplete"},
    {"menu without a pose", menu_without_pose, VR_FRAME_REJECTED, VR_FRAME_REJECTED_MENU_WITHOUT_POSE, "menu-no-pose"},
    {"menu, pose without native views", menu_pose_without_native_views, VR_FRAME_REJECTED,
     VR_FRAME_REJECTED_MENU_WITHOUT_POSE, "menu-no-pose"},
    {"menu without a calibration anchor", menu_without_anchor, VR_FRAME_REJECTED, VR_FRAME_REJECTED_MENU_WITHOUT_POSE,
     "menu-no-pose"},
    {"menu", menu, VR_FRAME_MENU_PANEL, VR_FRAME_NOT_REJECTED, "menu-panel"},
    {"menu with a HUD slot", menu_with_hud_slot, VR_FRAME_MENU_PANEL, VR_FRAME_NOT_REJECTED, "menu-panel"},
};

// The base frame of the table: the producer armed, a filled slot without a HUD, a game present, nothing drawn yet.
static void base_frame(VrFrameFindings *findings, VrFrameInputs *inputs) {
    memset(findings, 0, sizeof *findings);
    *inputs = (VrFrameInputs){.findings = findings, .producer_armed = true, .slot_filled = true,
                              .game_present_id = 500};
}

static bool outcome_is(VrFrameOutcome outcome, VrFrameKind kind, VrFrameRejection rejection) {
    return outcome.kind == kind && outcome.rejection == rejection;
}

int main(void) {
    VrFrameFindings findings;
    VrFrameInputs inputs;

    // Every frame of the table, and its log name.
    unsigned kinds_reached = 0, rejections_reached = 0;
    for (size_t index = 0; index < sizeof classify_cases / sizeof classify_cases[0]; ++index) {
        const ClassifyCase *frame_case = &classify_cases[index];
        base_frame(&findings, &inputs);
        frame_case->arrange(&findings, &inputs);
        const VrFrameOutcome outcome = vr_frame_classify(&inputs);
        const bool as_expected = outcome_is(outcome, frame_case->kind, frame_case->rejection) &&
            !strcmp(vr_frame_kind_name(outcome), frame_case->log_name);
        CHECK(as_expected);
        if (!as_expected) printf("  case \"%s\": got %s\n", frame_case->name, vr_frame_kind_name(outcome));
        // The early step agrees with the whole classification about whether anything is offered.
        const VrFrameRejection not_offered = vr_frame_not_offered(&inputs);
        CHECK(not_offered == (outcome.rejection == VR_FRAME_REJECTED_NOT_CAPTURED ||
                              outcome.rejection == VR_FRAME_REJECTED_NOT_A_GAME_FRAME ? outcome.rejection
                                                                                       : VR_FRAME_NOT_REJECTED));
        kinds_reached |= 1u << outcome.kind;
        rejections_reached |= 1u << outcome.rejection;
    }
    // Every kind and every rejection was reached by some frame.
    CHECK(kinds_reached == (1u << VR_FRAME_SCENE | 1u << VR_FRAME_SCENE_WITH_HUD |
                            1u << VR_FRAME_MENU_PANEL | 1u << VR_FRAME_REJECTED));
    CHECK(rejections_reached == (1u << VR_FRAME_NOT_REJECTED | 1u << VR_FRAME_REJECTED_NOT_CAPTURED |
                                 1u << VR_FRAME_REJECTED_NOT_A_GAME_FRAME | 1u << VR_FRAME_REJECTED_INCOMPLETE |
                                 1u << VR_FRAME_REJECTED_UNBOUND | 1u << VR_FRAME_REJECTED_MISPLACED |
                                 1u << VR_FRAME_REJECTED_MENU_WITHOUT_POSE));
    // (menu without a panel comes only from a panel that cannot be built: below)

    // The downgrade chain: a menu whose panel fails is rejected; a scene whose HUD panel fails is still a scene.
    base_frame(&findings, &inputs);
    anchor_menu(&inputs);
    const VrFrameOutcome menu_outcome = vr_frame_classify(&inputs);
    const VrFrameOutcome menu_without_panel = vr_frame_without_panel(menu_outcome);
    CHECK(outcome_is(menu_without_panel, VR_FRAME_REJECTED, VR_FRAME_REJECTED_MENU_WITHOUT_PANEL));
    CHECK(!strcmp(vr_frame_kind_name(menu_without_panel), "menu-no-panel"));
    base_frame(&findings, &inputs);
    scene_pair_with_hud(&findings, &inputs);
    const VrFrameOutcome scene_without_hud_panel = vr_frame_without_panel(vr_frame_classify(&inputs));
    CHECK(outcome_is(scene_without_hud_panel, VR_FRAME_SCENE, VR_FRAME_NOT_REJECTED));
    CHECK(!strcmp(vr_frame_kind_name(scene_without_hud_panel), "scene"));
    // Kinds that need no panel stay as they are.
    CHECK(outcome_is(vr_frame_without_panel(vr_frame_offers(VR_FRAME_SCENE)), VR_FRAME_SCENE, VR_FRAME_NOT_REJECTED));
    const VrFrameRejection every_rejection[] = {VR_FRAME_REJECTED_NOT_CAPTURED, VR_FRAME_REJECTED_NOT_A_GAME_FRAME,
        VR_FRAME_REJECTED_INCOMPLETE, VR_FRAME_REJECTED_UNBOUND, VR_FRAME_REJECTED_MISPLACED,
        VR_FRAME_REJECTED_MENU_WITHOUT_POSE,
        VR_FRAME_REJECTED_MENU_WITHOUT_PANEL};
    for (size_t index = 0; index < sizeof every_rejection / sizeof every_rejection[0]; ++index)
        CHECK(outcome_is(vr_frame_without_panel(vr_frame_rejects(every_rejection[index])), VR_FRAME_REJECTED,
                         every_rejection[index]));

    // The log names of every outcome exec.c logs, exactly as the evidence quotes them.
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_offers(VR_FRAME_SCENE)), "scene"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_offers(VR_FRAME_SCENE_WITH_HUD)), "scene-hud"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_offers(VR_FRAME_MENU_PANEL)), "menu-panel"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_INCOMPLETE)), "incomplete"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_UNBOUND)), "unbound"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_MISPLACED)), "misplaced"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_MENU_WITHOUT_POSE)), "menu-no-pose"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_MENU_WITHOUT_PANEL)), "menu-no-panel"));
    // And the two outcomes that end before any offer (never logged).
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_NOT_CAPTURED)), "not-captured"));
    CHECK(!strcmp(vr_frame_kind_name(vr_frame_rejects(VR_FRAME_REJECTED_NOT_A_GAME_FRAME)), "not-a-game-frame"));

    // The reset: every field of a frame's findings back to its initial value, zero, as vr_eyes starts.
    memset(&findings, 0xa5, sizeof findings);
    tag_scene_pair(&findings);
    findings.misplaced = true;
    vr_frame_findings_reset(&findings);
    static const VrFrameFindings initial_findings;
    CHECK(!memcmp(&findings, &initial_findings, sizeof findings));
    CHECK(!findings.scene_seen && !findings.eye_serial[0] && !findings.eye_serial[1] && !findings.placed_eyes &&
          !findings.misplaced && !findings.placement_seen);
    // A reset frame with a filled slot at a game present is a menu frame: it never passes for a scene.
    inputs = (VrFrameInputs){.findings = &findings, .producer_armed = true, .slot_filled = true, .game_present_id = 501};
    CHECK(outcome_is(vr_frame_classify(&inputs), VR_FRAME_REJECTED, VR_FRAME_REJECTED_MENU_WITHOUT_POSE));

    printf("vr_frame fixture: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
