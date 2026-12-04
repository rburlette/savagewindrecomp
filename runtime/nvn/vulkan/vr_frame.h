// PC VR renderer: what one game frame turned out to be, for the headset (D048, D056, D057).
//
// Responsible for: the facts the PC VR code in exec.c gathers while it executes one frame's draws (VrFrameFindings),
// and the decision, at the frame's present, of what the frame offers the XR owner (vr_frame_classify): the two eye
// images as a scene, the scene with the HUD on its panel, a menu panel, or nothing, with the reason. Pure: plain
// values in, plain values out, so a fixture (tools/test_vr_frame.c) pins every outcome without the renderer.
//
// Not owned here:
//  - setting the findings: exec.c's draw hooks do it (vr_after_draw for the eye layers' draws), and say which draw
//    sets which field below;
//  - the images: the slot being filled (vr_eyes.filling), the GPU submission that completes its copies
//    (vr_eyes.ready_seq) and the slots themselves stay in exec.c beside the code that hands them to the XR owner;
//  - state that outlives a frame: the eased HUD distance, the settings and the pose query (exec.c reads them and
//    passes the values in VrFrameInputs);
//  - building the panels (exec.c vr_panel) and the offer itself (xr_runtime_offer_eye_pair, runtime/xr/xr_vulkan.h).
//    The XR owner can still refuse a ready offer; that refusal is its answer, not a classification.
//
// How exec.c uses it at each present (vk_vr_present): copy the findings and reset them for the next frame
// (vr_frame_findings_reset); stop early for a frame that has nothing to offer (vr_frame_not_offered); gather the
// remaining inputs; classify; build the panel the kind needs, and where it cannot be built take vr_frame_without_panel's
// answer instead; offer. The two steps are separate because a panel can fail to build after the kind is known, and
// because the eased HUD distance changes only on the scene path, after its kind is decided and before its panel.
//
// Conventions:
//  - Eyes are numbered as OpenXR's views (0 the left eye, 1 the right). A per-eye bit set holds
//    1u << eye, so both eyes is 3.
//  - The final image is the game's final composite: the left eye's scene in its left half, the right eye's in its
//    right half, then the HUD and menus drawn over them (before the Labo lens pass, which PC VR replaces). Its size
//    follows the window (exec.c's vr_capture_eyes reallocates its copies on a resize).
//  - A frame runs from one present (vk_vr_present) to the next; a UI re-presentation of the window has
//    game_present_id 0 and is not a game frame.
#ifndef SAVAGEWIND_VR_FRAME_H
#define SAVAGEWIND_VR_FRAME_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../../hle/pc_vr_stereo.h"

// What executing one frame's draws established about its eye images and its HUD. Every field starts at zero at each
// present and at the game reset (vr_frame_findings_reset); the draws of the frame set them in the order they come.
typedef struct {
    // Each eye's 1-based VrStereoFrame serial recorded at its scene-final draw (0: no stereo view for that eye).
    uint64_t eye_serial[2];
    // Per-eye bits (1u << eye): that eye's placement draw drew into its own half of the final image.
    unsigned placed_eyes;
    // An eye's scene-final draw happened (PC_VR_LAYER_DRAW_FINAL | PC_VR_LAYER_DRAW_EYE). Never offer as a menu panel.
    bool scene_seen;
    // An eye's scene-final draw happened with the headset's stereo view (tag without PC_VR_LAYER_DRAW_UNBOUND).
    bool scene_bound_seen;
    // A stereo eye's placement draw landed in the wrong half of the final image (tripwire).
    bool misplaced;
    // An eye's placement draw happened (PC_VR_LAYER_DRAW_PLACEMENT | PC_VR_LAYER_DRAW_EYE): later 2D draws are HUD.
    bool placement_seen;
} VrFrameFindings;

// Back to the state before any draw of a frame: every byte zero, as the zero-initialised vr_eyes starts. Called at each
// present after the findings were copied for classification, and at the game reset.
static inline void vr_frame_findings_reset(VrFrameFindings *findings) {
    memset(findings, 0, sizeof *findings);
}

// What a frame offers the XR owner.
typedef enum {
    VR_FRAME_SCENE,                // the two eye images on the projection layer, with the pose they were rendered for
    VR_FRAME_SCENE_WITH_HUD,       // the same, with the HUD's own image on its panel over them (D057)
    VR_FRAME_MENU_PANEL,           // no scene: the left half on the menu panel, at the calibration pose (D053, D056)
    VR_FRAME_REJECTED,             // nothing is offered; VrFrameRejection says why
} VrFrameKind;

// Why a frame offers nothing.
typedef enum {
    VR_FRAME_NOT_REJECTED,
    // The eye-image producer is off, or no slot was filled this frame (no lens pass, or every slot busy): there is
    // nothing to offer and nothing to hand back.
    VR_FRAME_REJECTED_NOT_CAPTURED,
    // A UI re-presentation of the window, not a game frame: the filled slot is handed back unoffered.
    VR_FRAME_REJECTED_NOT_A_GAME_FRAME,
    // A scene was drawn but the two eyes do not share one complete stereo frame (missing eye or mismatched serial).
    VR_FRAME_REJECTED_INCOMPLETE,
    // A scene was drawn only with the game's own camera, not the headset's view (scene_bound_seen): nothing to show,
    // and not a refusal. The headset keeps the last image; after a load that is the game's fade.
    VR_FRAME_REJECTED_UNBOUND,
    // A scene was drawn with a valid stereo frame, but an eye's image was not found placed in its own half.
    VR_FRAME_REJECTED_MISPLACED,
    // No scene, and no pose to anchor a menu panel: the pose query failed, its eyes lacked native views, or no
    // calibration anchor could be made from it.
    VR_FRAME_REJECTED_MENU_WITHOUT_POSE,
    // No scene, and the menu panel could not be built (its distance setting is 0, the images have no size yet, or the
    // calibration gives no panel pose).
    VR_FRAME_REJECTED_MENU_WITHOUT_PANEL,
} VrFrameRejection;

// A frame's classification: its kind, and for VR_FRAME_REJECTED the reason (VR_FRAME_NOT_REJECTED otherwise).
typedef struct {
    VrFrameKind kind;
    VrFrameRejection rejection;
} VrFrameOutcome;

// Everything the classification depends on, as plain values. exec.c fills them at the present; the pose fields only
// for a frame without a scene (the pose is not queried for a scene frame).
typedef struct {
    const VrFrameFindings *findings;  // this frame's findings, copied before the reset
    bool producer_armed;              // the eye-image producer is configured and on (vr_eyes.state > 0)
    bool slot_filled;                 // a slot was claimed and filled at this frame's lens pass (vr_eyes.filling)
    bool slot_has_hud;                // that slot also holds this frame's HUD image (the HUD was drawn this frame)
    uint64_t game_present_id;         // the present's game frame number; 0 for a UI re-presentation
    // The HUD panel's distance setting (pc_vr_panel_depth(PC_VR_PANEL_HUD), times the camera target's distance); 0:
    // the HUD panel is off, and the HUD stays in the eye images.
    double hud_panel_depth;
    bool pose_valid;         // the pose query returned a valid pose (frames without a scene only)
    bool pose_native_views;  // with both eyes' native views, positions and orientations, tracked
    bool anchor_built;       // and a calibration anchor (xr_calibration_anchor) was made from it
} VrFrameInputs;

// The early part of the classification: whether the frame has anything to offer at all. exec.c calls it before its
// per-frame side effects (the held-scene counters, the submission of the copies), as it decided this before them.
static inline VrFrameRejection vr_frame_not_offered(const VrFrameInputs *inputs) {
    if (!inputs->producer_armed || !inputs->slot_filled) return VR_FRAME_REJECTED_NOT_CAPTURED;
    if (!inputs->game_present_id) return VR_FRAME_REJECTED_NOT_A_GAME_FRAME;
    return VR_FRAME_NOT_REJECTED;
}

// Both eyes must come from the same VrStereoFrame serial and each be placed in its own half.
static inline bool vr_frame_eyes_agree(const VrFrameFindings *findings) {
    return findings->eye_serial[0] && findings->eye_serial[0] == findings->eye_serial[1] &&
           findings->placed_eyes == 3u && !findings->misplaced;
}

// The outcome of a frame that offers kind (any kind but VR_FRAME_REJECTED).
static inline VrFrameOutcome vr_frame_offers(VrFrameKind kind) {
    return (VrFrameOutcome){kind, VR_FRAME_NOT_REJECTED};
}

// The outcome of a frame that offers nothing, for this reason.
static inline VrFrameOutcome vr_frame_rejects(VrFrameRejection rejection) {
    return (VrFrameOutcome){VR_FRAME_REJECTED, rejection};
}

static inline VrFrameOutcome vr_frame_classify(const VrFrameInputs *inputs) {
    const VrFrameRejection not_offered = vr_frame_not_offered(inputs);
    if (not_offered != VR_FRAME_NOT_REJECTED) return vr_frame_rejects(not_offered);
    const VrFrameFindings *findings = inputs->findings;
    if (findings->scene_seen) {
        if (vr_frame_eyes_agree(findings))
            return vr_frame_offers(inputs->slot_has_hud && inputs->hud_panel_depth != 0 ? VR_FRAME_SCENE_WITH_HUD
                                                                                        : VR_FRAME_SCENE);
        if (!findings->eye_serial[0] && !findings->eye_serial[1] && !findings->scene_bound_seen)
            return vr_frame_rejects(VR_FRAME_REJECTED_UNBOUND);
        if (findings->misplaced ||
            (findings->eye_serial[0] && findings->eye_serial[0] == findings->eye_serial[1] &&
             findings->placed_eyes != 3u))
            return vr_frame_rejects(VR_FRAME_REJECTED_MISPLACED);
        return vr_frame_rejects(VR_FRAME_REJECTED_INCOMPLETE);
    }
    if (!(inputs->pose_valid && inputs->pose_native_views && inputs->anchor_built))
        return vr_frame_rejects(VR_FRAME_REJECTED_MENU_WITHOUT_POSE);
    return vr_frame_offers(VR_FRAME_MENU_PANEL);
}

// What a frame becomes when the panel its kind needs cannot be built: the scene without its HUD panel (the HUD's
// image is then not shown); the menu panel becomes rejected (menu without a panel). Kinds that need no panel are
// returned as they are.
static inline VrFrameOutcome vr_frame_without_panel(VrFrameOutcome outcome) {
    switch (outcome.kind) {
    case VR_FRAME_SCENE_WITH_HUD: return vr_frame_offers(VR_FRAME_SCENE);
    case VR_FRAME_MENU_PANEL: return vr_frame_rejects(VR_FRAME_REJECTED_MENU_WITHOUT_PANEL);
    case VR_FRAME_SCENE:
    case VR_FRAME_REJECTED: break;
    }
    return outcome;
}

// The outcome's name in the log ("[pc-vr-eyes] kind ..." and "offer=... kind=..."): keep these exact strings, which
// the evidence notes quote and log searches look for. The two outcomes that end before any offer is made are never
// logged; they have names for the fixture and for debugging.
static inline const char *vr_frame_kind_name(VrFrameOutcome outcome) {
    switch (outcome.kind) {
    case VR_FRAME_SCENE: return "scene";
    case VR_FRAME_SCENE_WITH_HUD: return "scene-hud";
    case VR_FRAME_MENU_PANEL: return "menu-panel";
    case VR_FRAME_REJECTED: break;
    }
    switch (outcome.rejection) {
    case VR_FRAME_REJECTED_NOT_CAPTURED: return "not-captured";
    case VR_FRAME_REJECTED_NOT_A_GAME_FRAME: return "not-a-game-frame";
    case VR_FRAME_REJECTED_INCOMPLETE: return "incomplete";
    case VR_FRAME_REJECTED_UNBOUND: return "unbound";
    case VR_FRAME_REJECTED_MISPLACED: return "misplaced";
    case VR_FRAME_REJECTED_MENU_WITHOUT_POSE: return "menu-no-pose";
    case VR_FRAME_REJECTED_MENU_WITHOUT_PANEL: return "menu-no-panel";
    case VR_FRAME_NOT_REJECTED: break;
    }
    return "none";
}

#endif
