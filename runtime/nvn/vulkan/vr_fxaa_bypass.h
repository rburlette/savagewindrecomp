// PC VR renderer: 1-tap passthrough replacement for BOTW 1.9.0's Console FXAA shader (058188a1db3e22e9)
// when FXAA is disabled (e.g. under DLSS/SGSR2/TAA or game_fxaa=0). Upstream's fxaa_patch() sets cb3[3].xy
// to 1e30f so the edge-blur branch never runs, leaving the shader returning texture(t0, v0.xy) verbatim
// while still executing 4 diagonal neighbor texture fetches, 4 textureSize() divisions, 5 luma dots, and
// 8 min/max ops per output pixel (~0.255 ms/pair at Quest 3 resolution). Replacing the fragment stage
// dynamically with a 1-tap texture(t0, v0.xy) keeps identical output, preserves runtime FXAA toggling,
// skips the per-draw CB3 patch copy, and keeps the original VS, lens polygon, and direct sRGB pass intact.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../maxwell/shader.h"

#define VR_FXAA_CONSOLE_FS_HASH UINT64_C(0x058188a1db3e22e9)

// Structurally verifies that `fi` is BOTW 1.9.0's Console FXAA fragment shader whose disabled path
// (cb3[3].xy = 1e30f) outputs `texture(t0, v0.xy)` directly to color target 0 with no side effects.
static inline bool vr_fxaa_bypass_matches(uint64_t fs_hash, const ShaderInfo *fi, const ShaderKey *fkey) {
    if (fs_hash != VR_FXAA_CONSOLE_FS_HASH || !fi || !fkey || !fi->msl || fi->stage != STAGE_FRAGMENT)
        return false;
    if (fi->mvec || fi->mvec_mask || fi->mvec_still || fi->hdr || fi->uses_tint ||
        fi->writes_depth || fi->uses_discard || fi->uses_gmem)
        return false;
    if (fi->ntex != 1 || fi->tex[0].type != TEXTYPE_2D || fi->tex[0].shadow || fi->tex[0].is_array)
        return false;
    if (fi->out_mask != 0xFu || fi->attr_mask != 1u || fkey->rt_kind[0] != 0)
        return false;

    const char *src = fi->msl;
    if (!strstr(src, "layout(set = 1, binding = 32) uniform sampler2D t0;\n") ||
        !strstr(src, "layout(location = 0) in vec4 v0;\n") ||
        !strstr(src, "layout(location = 0) out vec4 c0;\n"))
        return false;
    if (strstr(src, "gl_FragDepth") || strstr(src, "mv_out") || strstr(src, "layout(location = 1) out "))
        return false;
    if (!strstr(src, "cb3[3][0]") || !strstr(src, "cb3[3][1]") ||
        !strstr(src, "v0[0]") || !strstr(src, "v0[1]") ||
        !strstr(src, "texture(t0, vec2(uintBitsToFloat("))
        return false;

    static const char offset_marker[] = "rscale[1].xy / vec2(tsize0(0).xy)";
    int offset_taps = 0;
    for (const char *p = strstr(src, offset_marker); p && offset_taps < 4; p = strstr(p + sizeof(offset_marker) - 1, offset_marker))
        offset_taps++;
    return offset_taps >= 4;
}

static inline char *vr_fxaa_bypass_source(void) {
    static const char src[] =
        "#version 460\n"
        "// SavageWind PC VR: 1-tap passthrough replacing disabled Console FXAA.\n"
        "layout(set = 1, binding = 32) uniform sampler2D t0;\n"
        "layout(location = 0) in vec4 v0;\n"
        "layout(location = 0) out vec4 c0;\n"
        "void main() {\n"
        "  c0 = texture(t0, v0.xy);\n"
        "}\n";
    char *copy = (char *)malloc(sizeof src);
    if (copy) memcpy(copy, src, sizeof src);
    return copy;
}

static inline bool vr_fxaa_bypass_init_info(ShaderInfo *out, const ShaderInfo *orig, char *src) {
    if (!out || !orig || !src) return false;
    memset(out, 0, sizeof *out);
    out->stage = STAGE_FRAGMENT;
    out->msl = src;
    out->ntex = 1;
    out->tex[0] = orig->tex[0];
    out->attr_mask = 1u;
    out->out_mask = 0xFu;
    out->num_insts = 1;
    return true;
}
