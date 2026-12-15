// PC VR radial depth for shadow cascades and deferred atmospheric/horizon fog.
//
// BOTW's native fragment shaders compare planar eye-Z (distance * cos(theta)) against:
//   1. Sun shadow cascade split distances cb3[58][0..1] (and far fade cb4[53][2]), across 8
//      deferred uking_sys passes and 984 forward material/terrain/foliage/water passes.
//   2. Deferred atmospheric scattering fog (cb4[26]), normal/horizon fog (cb4[28]), and feature
//      fog (cb4[17][3]) across 11 uking_sys passes.
//
// In wide-FOV stereo VR, planar eye-Z changes dramatically with head yaw (cos(50 deg) = 0.64),
// causing distant mountains to shift fog tint as you turn and shadow cascades to crawl and drop
// resolution closest in the center of the view. Replacing planar eye-Z at those exact comparisons
// with Euclidean ray length (`z_lin * length(vec3(v0.zw, 1.0f))` in deferred passes; `length(vK.xyz)`
// in forward passes) makes shadow cascade seams and distant terrain fog yaw-invariant.
#pragma once
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../maxwell/shader.h"
#include "../shader_archive.h"

enum {
    VR_RADIAL_DEPTH_SHADOW_CUTS = 1u << 0,
    VR_RADIAL_DEPTH_DEFERRED_FOG = 1u << 1,
};

#define VR_RADIAL_DEPTH_VERSION "#version 460\n"
#define VR_RADIAL_DEPTH_MARK    "// PC VR radial shadow and fog depth\n"

// Scans Maxwell SASS instructions (skipping scheduling words at (idx & 3) == 0) for direct
// constant-buffer reads of both cb3[58][0] (bank 3, word 0xe8) and cb3[58][1] (bank 3, word 0xe9).
// Verified 100% exact (0 FP, 0 FN) across all 13,997 shaders in BOTW 1.9.0 RomFS.
static inline bool vr_radial_depth_has_shadow_cuts(const uint8_t *code, size_t binary_size) {
    if (!code || binary_size <= 0x80u) return false;
    bool has_cut0 = false, has_cut1 = false;
    size_t word_index = 0;
    for (size_t offset = 0x80u; offset + 8u <= binary_size; offset += 8u, ++word_index) {
        if ((word_index & 3u) == 0u) continue;
        uint64_t instruction = 0;
        memcpy(&instruction, code + offset, sizeof instruction);
        if ((instruction >> 60) != 4u) continue;
        const uint32_t bank_word = (uint32_t)((instruction >> 20) & 0x7ffffu);
        if (bank_word == ((3u << 14) | 0xe8u)) has_cut0 = true;
        else if (bank_word == ((3u << 14) | 0xe9u)) has_cut1 = true;
        if (has_cut0 && has_cut1) return true;
    }
    return false;
}

static inline bool vr_radial_depth_is_deferred_fog(const uint8_t *code, size_t binary_size, int stage) {
    static const struct {
        size_t size;
        uint64_t hash;
    } programs[] = {
        {4864, UINT64_C(0x0e6370f21dc73f35)},
        {5184, UINT64_C(0xbb8b3f82c7c141cc)},
        {4664, UINT64_C(0x5f52f1b39854d0ca)},
        {4992, UINT64_C(0x6425cbe78e36064b)},
        {4992, UINT64_C(0xb926d5db59c622dd)},
        {5232, UINT64_C(0xf9a35365c95c88ee)},
        {4048, UINT64_C(0xdb3ed8f0aa33e2a2)},
        {4416, UINT64_C(0x531e9b02c3e458a2)},
        {3840, UINT64_C(0x3c4e535335a79fb4)},
        {3584, UINT64_C(0xbb451234aeaae9c5)},
        {1856, UINT64_C(0xc9047b22acd16c17)},
    };
    bool size_matched = false;
    for (size_t index = 0; index < sizeof programs / sizeof programs[0]; ++index) {
        if (programs[index].size == binary_size) {
            size_matched = true;
            break;
        }
    }
    if (!size_matched) return false;
    const uint64_t digest = shader_code_hash(code, binary_size, stage, NULL);
    for (size_t index = 0; index < sizeof programs / sizeof programs[0]; ++index) {
        if (programs[index].size == binary_size && programs[index].hash == digest) return true;
    }
    return false;
}

static inline unsigned vr_radial_depth_identify(const uint8_t *code, size_t binary_size, int stage) {
    if (stage != STAGE_FRAGMENT || !code || binary_size <= 0x80u) return 0u;
    unsigned flags = 0u;
    if (vr_radial_depth_has_shadow_cuts(code, binary_size)) flags |= VR_RADIAL_DEPTH_SHADOW_CUTS;
    if (vr_radial_depth_is_deferred_fog(code, binary_size, stage)) flags |= VR_RADIAL_DEPTH_DEFERRED_FOG;
    return flags;
}

static inline bool vr_radial_depth_patched(const ShaderInfo *info) {
    const char prefix[] = VR_RADIAL_DEPTH_VERSION VR_RADIAL_DEPTH_MARK;
    return info && info->msl && !strncmp(info->msl, prefix, sizeof prefix - 1);
}

typedef struct {
    size_t start;
    size_t end;
    char replacement[64];
} VrRadialDepthEdit;

static inline bool vr_radial_depth_push_edit(VrRadialDepthEdit *edits, unsigned *count, unsigned capacity,
                                             size_t start, size_t end, const char *replacement) {
    if (*count >= capacity || start >= end) return false;
    const size_t length = strlen(replacement);
    if (length >= sizeof edits[0].replacement) return false;
    edits[*count].start = start;
    edits[*count].end = end;
    memcpy(edits[*count].replacement, replacement, length + 1u);
    ++(*count);
    return true;
}

static inline bool vr_radial_depth_is_reg_name(const char *text, size_t length) {
    if (length < 2u || length >= 12u || text[0] != 'r') return false;
    for (size_t index = 1u; index < length; ++index)
        if (!isdigit((unsigned char)text[index])) return false;
    return true;
}

static inline bool vr_radial_depth_has_deferred_ray(const char *source) {
    return strstr(source, "in vec4 v0;\n") && strstr(source, "v0[2]") && strstr(source, "v0[3]");
}

// Parses the depth register operand immediately preceding ` > uintBitsToFloat(cb3[58][N])))`.
static inline bool vr_radial_depth_parse_cut(const char *source, const char *cut_pos,
                                             size_t *span_start, size_t *span_end,
                                             char reg_out[16], bool *is_negative_out) {
    const char *line_start = cut_pos;
    while (line_start > source && line_start[-1] != '\n') --line_start;

    const char *operand = strstr(line_start, "(-uintBitsToFloat(r");
    bool is_negative = false;
    const char *reg_start = NULL;
    if (operand && operand < cut_pos) {
        is_negative = true;
        reg_start = operand + sizeof "(-uintBitsToFloat(" - 1u;
    } else {
        operand = strstr(line_start, "uintBitsToFloat(r");
        if (!operand || operand >= cut_pos) return false;
        reg_start = operand + sizeof "uintBitsToFloat(" - 1u;
    }

    const char *reg_end = reg_start;
    while (reg_end < cut_pos && isdigit((unsigned char)reg_end[0]) == 0 && reg_end == reg_start && *reg_end == 'r')
        ++reg_end;
    while (reg_end < cut_pos && isdigit((unsigned char)*reg_end)) ++reg_end;
    const size_t reg_len = (size_t)(reg_end - reg_start);
    if (!vr_radial_depth_is_reg_name(reg_start, reg_len)) return false;

    const char *close_end = is_negative ? reg_end + 2 : reg_end + 1;
    if (close_end != cut_pos) return false;
    if (is_negative ? strncmp(reg_end, "))", 2u) != 0 : *reg_end != ')') return false;

    memcpy(reg_out, reg_start, reg_len);
    reg_out[reg_len] = '\0';
    *span_start = (size_t)(operand - source);
    *span_end = (size_t)(close_end - source);
    *is_negative_out = is_negative;
    return true;
}

// Finds the perspective varying vK whose Z component feeds `rZ = as_u(vK[2]);` (with ipa_track)
// or `rZ = as_u(vK[2] * gl_FragCoord.w...` before `limit`, verifying vK is declared as an
// ordinary perspective `in vec4 vK;`.
static inline int vr_radial_depth_find_view_varying(const char *source, const char *limit, const char *reg_z) {
    char pattern[40];
    snprintf(pattern, sizeof pattern, " %s = as_u(v", reg_z);
    const size_t pattern_len = strlen(pattern);
    const char *last_match = NULL;
    const char *cursor = source;
    while ((cursor = strstr(cursor, pattern)) != NULL && cursor < limit) {
        last_match = cursor;
        cursor += 4;
    }
    if (!last_match) return -1;

    int varying_index = -1, component = -1, consumed = 0;
    const char *after_v = last_match + pattern_len;
    if (sscanf(after_v, "%d[%d]%n", &varying_index, &component, &consumed) != 2 ||
        varying_index < 0 || component != 2 || consumed <= 0)
        return -1;
    const char *tail = after_v + consumed;
    const char *line_end = strchr(tail, '\n');
    const bool plain_ipa = strncmp(tail, ");", 2u) == 0;
    const char *frag_w = strstr(tail, " * gl_FragCoord.w");
    if (!plain_ipa && (!frag_w || (line_end && frag_w > line_end))) return -1;

    char decl[32];
    snprintf(decl, sizeof decl, "in vec4 v%d;\n", varying_index);
    const char *decl_pos = strstr(source, decl);
    if (!decl_pos) return -1;
    const char *decl_line = decl_pos;
    while (decl_line > source && decl_line[-1] != '\n') --decl_line;
    const char *flat_kw = strstr(decl_line, "flat ");
    const char *noper_kw = strstr(decl_line, "noperspective ");
    if ((flat_kw && flat_kw < decl_pos) || (noper_kw && noper_kw < decl_pos)) return -1;
    return varying_index;
}

static inline bool vr_radial_depth_collect_shadow_edits(const char *source, VrRadialDepthEdit *edits,
                                                        unsigned *edit_count, unsigned edit_capacity) {
    const char *cut0_suffix = " > uintBitsToFloat(cb3[58][0])))";
    const char *cut1_suffix = " > uintBitsToFloat(cb3[58][1])))";
    const char *cut0 = strstr(source, cut0_suffix);
    const char *cut1 = strstr(source, cut1_suffix);
    if (!cut0 || !cut1 || !strstr(source, "sampler2DArrayShadow")) return false;
    if (strstr(cut0 + 1, cut0_suffix) || strstr(cut1 + 1, cut1_suffix)) return false;

    size_t start0 = 0, end0 = 0, start1 = 0, end1 = 0;
    char reg0[16] = "", reg1[16] = "";
    bool neg0 = false, neg1 = false;
    if (!vr_radial_depth_parse_cut(source, cut0, &start0, &end0, reg0, &neg0) ||
        !vr_radial_depth_parse_cut(source, cut1, &start1, &end1, reg1, &neg1) ||
        strcmp(reg0, reg1) != 0 || neg0 != neg1)
        return false;

    char replacement[64];
    if (!neg0) {
        if (!vr_radial_depth_has_deferred_ray(source)) return false;
        snprintf(replacement, sizeof replacement, "(uintBitsToFloat(%s) * length(vec3(v0.zw, 1.0f)))", reg0);
        if (!vr_radial_depth_push_edit(edits, edit_count, edit_capacity, start0, end0, replacement) ||
            !vr_radial_depth_push_edit(edits, edit_count, edit_capacity, start1, end1, replacement))
            return false;

        // Also radialize sun shadow far fade `(uintBitsToFloat(rZ) + (-uintBitsToFloat(cb4[53][2])))`
        // when present in the deferred shadow mask / deferred lighting passes.
        char fade_pattern[80];
        snprintf(fade_pattern, sizeof fade_pattern, "(uintBitsToFloat(%s) + (-uintBitsToFloat(cb4[53][2])))", reg0);
        const char *fade = strstr(source, fade_pattern);
        if (fade) {
            const size_t fade_start = (size_t)(fade + 1 - source);
            const size_t fade_end = fade_start + strlen("uintBitsToFloat(") + strlen(reg0) + 1u;
            if (!vr_radial_depth_push_edit(edits, edit_count, edit_capacity, fade_start, fade_end, replacement))
                return false;
        }
        return true;
    }

    const char *first_cut = cut0 < cut1 ? cut0 : cut1;
    const int varying_index = vr_radial_depth_find_view_varying(source, first_cut, reg0);
    if (varying_index < 0) return false;
    snprintf(replacement, sizeof replacement, "length(v%d.xyz)", varying_index);
    return vr_radial_depth_push_edit(edits, edit_count, edit_capacity, start0, end0, replacement) &&
           vr_radial_depth_push_edit(edits, edit_count, edit_capacity, start1, end1, replacement);
}

static inline bool vr_radial_depth_collect_fog_edits(const char *source, VrRadialDepthEdit *edits,
                                                     unsigned *edit_count, unsigned edit_capacity) {
    if (!vr_radial_depth_has_deferred_ray(source)) return false;
    static const char *const bias_markers[] = {
        ", (-uintBitsToFloat(cb4[26][1])))))",
        ", (-uintBitsToFloat(cb4[28][1])))))",
        ", uintBitsToFloat(cb4[17][3]))))",
    };
    const char *fma_prefix = "saturate(fma(uintBitsToFloat(";
    const size_t fma_prefix_len = strlen(fma_prefix);
    unsigned added = 0;

    for (unsigned marker_index = 0; marker_index < sizeof bias_markers / sizeof bias_markers[0]; ++marker_index) {
        const char *cursor = source;
        while ((cursor = strstr(cursor, bias_markers[marker_index])) != NULL) {
            const char *line_start = cursor;
            while (line_start > source && line_start[-1] != '\n') --line_start;
            const char *fma = strstr(line_start, fma_prefix);
            if (!fma || fma >= cursor) return false;

            const char *operand_start = fma + sizeof "saturate(fma(" - 1u;
            const char *reg_start = fma + fma_prefix_len;
            const char *reg_end = reg_start;
            if (*reg_end == 'r') ++reg_end;
            while (reg_end < cursor && isdigit((unsigned char)*reg_end)) ++reg_end;
            const size_t reg_len = (size_t)(reg_end - reg_start);
            if (!vr_radial_depth_is_reg_name(reg_start, reg_len) ||
                strncmp(reg_end, "), uintBitsToFloat(", sizeof "), uintBitsToFloat(" - 1u) != 0)
                return false;

            char reg_name[16];
            memcpy(reg_name, reg_start, reg_len);
            reg_name[reg_len] = '\0';
            char replacement[64];
            snprintf(replacement, sizeof replacement, "(uintBitsToFloat(%s) * length(vec3(v0.zw, 1.0f)))", reg_name);
            const size_t span_start = (size_t)(operand_start - source);
            const size_t span_end = (size_t)(reg_end + 1 - source);
            if (!vr_radial_depth_push_edit(edits, edit_count, edit_capacity, span_start, span_end, replacement))
                return false;
            ++added;
            cursor += strlen(bias_markers[marker_index]);
        }
    }
    return added > 0u;
}

// Applies all requested radial-depth edits atomically. On any contract mismatch `info->msl` is
// left completely untouched and false is returned.
static inline bool vr_radial_depth_patch(ShaderInfo *info, unsigned flags) {
    if (!info || !info->msl || info->stage != STAGE_FRAGMENT || !flags) return false;
    if (vr_radial_depth_patched(info)) return true;

    const char *source = info->msl;
    const size_t version_len = sizeof VR_RADIAL_DEPTH_VERSION - 1u;
    if (strncmp(source, VR_RADIAL_DEPTH_VERSION, version_len) != 0) return false;

    VrRadialDepthEdit edits[16];
    unsigned edit_count = 0;
    if ((flags & VR_RADIAL_DEPTH_SHADOW_CUTS) &&
        !vr_radial_depth_collect_shadow_edits(source, edits, &edit_count, 16u))
        return false;
    if ((flags & VR_RADIAL_DEPTH_DEFERRED_FOG) &&
        !vr_radial_depth_collect_fog_edits(source, edits, &edit_count, 16u))
        return false;
    if (!edit_count) return false;

    // Sort edits by ascending source offset and reject any overlap.
    for (unsigned outer = 1u; outer < edit_count; ++outer) {
        const VrRadialDepthEdit key = edits[outer];
        unsigned inner = outer;
        while (inner > 0u && edits[inner - 1u].start > key.start) {
            edits[inner] = edits[inner - 1u];
            --inner;
        }
        edits[inner] = key;
    }
    size_t extra_bytes = sizeof VR_RADIAL_DEPTH_MARK - 1u;
    for (unsigned index = 0; index < edit_count; ++index) {
        if (edits[index].start < version_len) return false;
        if (index > 0u && edits[index].start < edits[index - 1u].end) return false;
        const size_t repl_len = strlen(edits[index].replacement);
        const size_t span_len = edits[index].end - edits[index].start;
        if (repl_len > span_len) extra_bytes += repl_len - span_len;
    }

    const size_t source_len = strlen(source);
    char *patched = (char *)malloc(source_len + extra_bytes + 1u);
    if (!patched) return false;

    char *output = patched;
    memcpy(output, VR_RADIAL_DEPTH_VERSION VR_RADIAL_DEPTH_MARK,
           version_len + sizeof VR_RADIAL_DEPTH_MARK - 1u);
    output += version_len + sizeof VR_RADIAL_DEPTH_MARK - 1u;

    size_t cursor = version_len;
    for (unsigned index = 0; index < edit_count; ++index) {
        const size_t copy_len = edits[index].start - cursor;
        memcpy(output, source + cursor, copy_len);
        output += copy_len;
        const size_t repl_len = strlen(edits[index].replacement);
        memcpy(output, edits[index].replacement, repl_len);
        output += repl_len;
        cursor = edits[index].end;
    }
    const size_t tail_len = source_len - cursor;
    memcpy(output, source + cursor, tail_len + 1u);

    free(info->msl);
    info->msl = patched;
    return true;
}
