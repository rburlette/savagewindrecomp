// PC VR tags carried on recorded NVN integer draws (CmdRec::f[0..3], unused by draw commands):
// eye tag (f[2..3]), UI screen / capture-backdrop epoch / pane role / layer-draw flags (f[0]), and marker seq (f[1]).
// Keeping these out of nvn.h leaves nvn.h untouched by PC VR.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "nvn.h"
#include "../pc_vr.h"
#include "../hle/pc_vr_stereo.h"
#include "../pc_vr_hud.h"

static inline bool nvn_direct_integer_draw(uint32_t op) {
    return op == CMD_DRAW_ARRAYS || op == CMD_DRAW_ELEMENTS;
}

static inline bool nvn_has_vr_tags(const CmdRec *command) {
    return command && nvn_direct_integer_draw(command->op) && (!command->hdr || command->hdr >= sizeof(CmdRec));
}

static inline void nvn_set_eye_tag(CmdRec *command, uint64_t eye_tag) {
    if (nvn_has_vr_tags(command))
        memcpy(&command->f[2], &eye_tag, sizeof eye_tag);
}

static inline uint64_t nvn_eye_tag(const CmdRec *command) {
    uint64_t eye_tag = 0;
    if (nvn_has_vr_tags(command)) memcpy(&eye_tag, &command->f[2], sizeof eye_tag);
    return eye_tag;
}

// D088: the game UI screen that recorded an integer draw, its id + 1 (0: none; runtime/pc_vr_hud.c), in f[0]
// bits 0..11 (a draw's s0, which nothing reads).
static inline void nvn_set_screen_tag(CmdRec *command, uint32_t tag) {
    if (nvn_has_vr_tags(command)) memcpy(&command->f[0], &tag, sizeof tag);
}

static inline uint32_t nvn_screen_tag(const CmdRec *command) {
    uint32_t tag = 0;
    if (nvn_has_vr_tags(command)) memcpy(&tag, &command->f[0], sizeof tag);
    return tag & 0xfff;
}

// Rolling 4-bit capture-backdrop epoch (1..15; 0: none; runtime/pc_vr_hud.c) in the screen tag's bits 12..15.
static inline uint32_t nvn_capture_epoch(const CmdRec *command) {
    uint32_t tag = 0;
    if (nvn_has_vr_tags(command)) memcpy(&tag, &command->f[0], sizeof tag);
    return tag >> 12 & 0xf;
}

// Role of the UI pane that recorded an integer draw (PcVrPaneRole, runtime/pc_vr_hud.h, six roles; 0: none),
// in the screen tag's bits 16..19.
static inline uint32_t nvn_pane_role(const CmdRec *command) {
    uint32_t tag = 0;
    if (nvn_has_vr_tags(command)) memcpy(&tag, &command->f[0], sizeof tag);
    return tag >> 16 & 0xf;
}

// What an integer draw is to the eye-image producer (PcVrLayerDraw with its layer's flags,
// runtime/hle/pc_vr_stereo.h PC_VR_LAYER_DRAW_BITS; 0: nothing), in the screen tag's bits 20..31.
static inline uint32_t nvn_layer_draw(const CmdRec *command) {
    uint32_t tag = 0;
    if (nvn_has_vr_tags(command)) memcpy(&tag, &command->f[0], sizeof tag);
    return tag >> 20;
}

// D088: the marker report an integer draw's pane was positioned at (runtime/pc_vr_hud.c pc_vr_marker_drawing;
// 0: none), in f[1] (a draw's s1, which nothing reads).
static inline void nvn_set_marker_tag(CmdRec *command, uint32_t seq) {
    if (nvn_has_vr_tags(command)) memcpy(&command->f[1], &seq, sizeof seq);
}

static inline uint32_t nvn_marker_tag(const CmdRec *command) {
    uint32_t seq = 0;
    if (nvn_has_vr_tags(command)) memcpy(&seq, &command->f[1], sizeof seq);
    return seq;
}

// Called from cmdbuf.c record() to stamp PC VR tags onto recorded direct draw commands.
static inline void pc_vr_cmdbuf_tag(CmdRec *command, uint32_t op, uint64_t cmdbuf) {
    if (!nvn_direct_integer_draw(op) || (command->hdr && command->hdr < sizeof(CmdRec))) return;
    if (!pc_vr_enabled()) {
        memset(command->f, 0, sizeof command->f);
        return;
    }
    const VrEyeTag eye_tag = pc_vr_stereo_enabled() ? pc_vr_stereo_record_tag(cmdbuf) : 0;
    nvn_set_eye_tag(command, eye_tag);
    const uint32_t screen = pc_vr_screen_drawing();
    _Static_assert(PC_VR_SCREEN_UI_EFFECT > 256u && PC_VR_SCREEN_UI_EFFECT <= 0xfffu, "the UI effect screen tag");
    _Static_assert(PC_VR_LAYER_DRAW_BITS < 1u << 12 && PC_VR_PANE_BOX < 16, "the screen tag's fields");
    nvn_set_screen_tag(command, screen | (screen ? (pc_vr_capture_epoch_drawing() & 0xfu) << 12 : 0) |
                                (screen ? (uint32_t)pc_vr_pane_role(screen) << 16 : 0) |
                                pc_vr_layer_draw_recording() << 20);
    uint32_t marker = screen ? pc_vr_marker_drawing(screen) : 0;
    if (!marker && screen && pc_vr_pane_log_on()) marker = PC_VR_PANE_LOG_TAG | pc_vr_pane_log_drawing(screen);
    nvn_set_marker_tag(command, marker);
}
