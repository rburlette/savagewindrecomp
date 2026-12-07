// PC VR water G-buffer wave-normal transform fix.
//
// BOTW's native terrain water G-buffer fragment shader (1.9.0: 50fc37edcd79cf02) computes a
// normalized world-space wave normal (wx, wy, wz) and transforms it to view space for G-buffer
// target c3 using only the first two columns of the view rotation matrix (cb3[11].xyz = V_col0,
// cb3[12].xyz = V_col1), omitting cb3[13].xyz (V_col2) and adding wz raw onto view-space Y:
//
//   view.x = wx * cb3[11][0] + wy * cb3[12][0]
//   view.y = wx * cb3[11][1] + wy * cb3[12][1] + wz
//   view.z = wx * cb3[11][2] + wy * cb3[12][2]
//
// Looking downward tilts cb3[12] away from +Y so raw +wz tilts the decoded world normal strongly
// (choppy ripples), whereas looking near level aligns cb3[12] with (0, +1, 0), saturating c3.y
// to 1.0 (255 in RGBA8) on ~60% of lake pixels and collapsing pitch-wave normal scatter ~5x so
// choppy water snaps into a glassy mirror as the user nods in VR.
//
// Replacing the raw +wz on view.y with wz * cb3[13][0..2] across all three components completes
// the orthonormal view-rotation product V * N_world, eliminating c3.y clipping and making water
// wave reflections pitch- and yaw-invariant.
#pragma once
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../maxwell/shader.h"

#define VR_WATER_NORMAL_VERSION "#version 460\n"
#define VR_WATER_NORMAL_MARK    "// PC VR water normal transform\n"
#define VR_WATER_NORMAL_FS_HASH UINT64_C(0x50fc37edcd79cf02)

// SAVAGEWIND_NO_VR_WATER_NORMAL_FIX=1: opt out of the water wave-normal transform edit.
static inline bool vr_water_normal_enabled(void) {
    return getenv("SAVAGEWIND_NO_VR_WATER_NORMAL_FIX") == NULL;
}

// Matches exec.c's [fshash] (hmix(1469598103934665603ull, code + 0x30, 0x200)), hashing the
// 512 bytes starting at the Shader Program Header (0x30..0x22f).
static inline uint64_t vr_water_normal_fs_hash(const uint8_t *code, size_t binary_size) {
    if (!code || binary_size < 0x230u) return 0u;
    uint64_t h = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < 0x200u; ++i) {
        h ^= code[0x30u + i];
        h *= UINT64_C(0x100000001B3);
    }
    return h;
}

// Structural safety check: scans Maxwell SASS instructions (skipping scheduling words at
// (idx & 3) == 0) for fragment shaders that read all 3 components of cb3[11][0..2]
// (words 0x2c..0x2e) and cb3[12][0..2] (words 0x30..0x32) while reading none of
// cb3[13][0..2] (words 0x34..0x36).
static inline bool vr_water_normal_has_sass_signature(const uint8_t *code, size_t binary_size, int stage) {
    if (stage != STAGE_FRAGMENT || !code || binary_size <= 0x80u) return false;
    unsigned has_row11 = 0u, has_row12 = 0u;
    size_t word_index = 0;
    for (size_t offset = 0x80u; offset + 8u <= binary_size; offset += 8u, ++word_index) {
        if ((word_index & 3u) == 0u) continue;
        uint64_t instruction = 0;
        memcpy(&instruction, code + offset, sizeof instruction);
        if ((instruction >> 60) != 4u && (instruction >> 56) != 0x51u) continue;
        const uint32_t bank_word = (uint32_t)((instruction >> 20) & 0x7ffffu);
        if ((bank_word >> 14) != 3u) continue;
        const uint32_t word = bank_word & 0x3fffu;
        if (word >= 0x2cu && word <= 0x2eu) has_row11 |= 1u << (word - 0x2cu);
        else if (word >= 0x30u && word <= 0x32u) has_row12 |= 1u << (word - 0x30u);
        else if (word >= 0x34u && word <= 0x36u) return false;
    }
    return has_row11 == 7u && has_row12 == 7u;
}

// Gates on the recorded fragment-shader hash first (fast 512-byte check, avoiding full SASS
// scans on unrelated fragment shaders), then confirms the Maxwell CB3 row 11/12/!13 signature.
static inline bool vr_water_normal_identify_hash(const uint8_t *code, size_t binary_size, int stage,
                                                 uint64_t expected_hash) {
    if (stage != STAGE_FRAGMENT || expected_hash == 0u) return false;
    if (vr_water_normal_fs_hash(code, binary_size) != expected_hash) return false;
    return vr_water_normal_has_sass_signature(code, binary_size, stage);
}

static inline bool vr_water_normal_identify(const uint8_t *code, size_t binary_size, int stage) {
    return vr_water_normal_identify_hash(code, binary_size, stage, VR_WATER_NORMAL_FS_HASH);
}

static inline bool vr_water_normal_patched(const ShaderInfo *info) {
    return info && info->msl && strstr(info->msl, VR_WATER_NORMAL_MARK) != NULL;
}

static inline bool vr_water_normal_parse_reg(const char *text, const char **end_out, char reg_out[16]) {
    if (!text || text[0] != 'r' || !isdigit((unsigned char)text[1])) return false;
    const char *cursor = text + 1;
    while (isdigit((unsigned char)*cursor)) ++cursor;
    const size_t length = (size_t)(cursor - text);
    if (length >= 16u) return false;
    memcpy(reg_out, text, length);
    reg_out[length] = '\0';
    if (end_out) *end_out = cursor;
    return true;
}

static inline const char *vr_water_normal_line_start(const char *source, const char *pos) {
    while (pos > source && pos[-1] != '\n') --pos;
    return pos;
}

static inline const char *vr_water_normal_line_end(const char *pos) {
    while (*pos && *pos != '\n') ++pos;
    return pos;
}

static inline const char *vr_water_normal_skip_spaces(const char *pos) {
    while (*pos == ' ' || *pos == '\t') ++pos;
    return pos;
}

// Parses `<spaces><dst> = floatBitsToUint((uintBitsToFloat(<src>) * uintBitsToFloat(cb3[<row>][<comp>])));`.
static inline bool vr_water_normal_parse_mul(const char *line_start, const char *line_end,
                                             unsigned row, unsigned comp,
                                             char dst_out[16], char src_out[16]) {
    const char *p = vr_water_normal_skip_spaces(line_start);
    if (!vr_water_normal_parse_reg(p, &p, dst_out)) return false;
    static const char mid[] = " = floatBitsToUint((uintBitsToFloat(";
    if (strncmp(p, mid, sizeof mid - 1u) != 0) return false;
    p += sizeof mid - 1u;
    if (!vr_water_normal_parse_reg(p, &p, src_out)) return false;
    char tail[64];
    const int tail_len = snprintf(tail, sizeof tail, ") * uintBitsToFloat(cb3[%u][%u])));", row, comp);
    if (tail_len <= 0 || (size_t)tail_len >= sizeof tail) return false;
    if (strncmp(p, tail, (size_t)tail_len) != 0) return false;
    p += tail_len;
    return p == line_end;
}

// Parses `<spaces><dst> = floatBitsToUint(fma(uintBitsToFloat(<src>), uintBitsToFloat(cb3[<row>][<comp>]), uintBitsToFloat(<add>)));`.
static inline bool vr_water_normal_parse_fma(const char *line_start, const char *line_end,
                                             unsigned row, unsigned comp,
                                             char dst_out[16], char src_out[16], char add_out[16]) {
    const char *p = vr_water_normal_skip_spaces(line_start);
    if (!vr_water_normal_parse_reg(p, &p, dst_out)) return false;
    static const char mid1[] = " = floatBitsToUint(fma(uintBitsToFloat(";
    if (strncmp(p, mid1, sizeof mid1 - 1u) != 0) return false;
    p += sizeof mid1 - 1u;
    if (!vr_water_normal_parse_reg(p, &p, src_out)) return false;
    char mid2[64];
    const int mid2_len = snprintf(mid2, sizeof mid2, "), uintBitsToFloat(cb3[%u][%u]), uintBitsToFloat(", row, comp);
    if (mid2_len <= 0 || (size_t)mid2_len >= sizeof mid2) return false;
    if (strncmp(p, mid2, (size_t)mid2_len) != 0) return false;
    p += mid2_len;
    if (!vr_water_normal_parse_reg(p, &p, add_out)) return false;
    static const char end_str[] = ")));";
    if (strncmp(p, end_str, sizeof end_str - 1u) != 0) return false;
    p += sizeof end_str - 1u;
    return p == line_end;
}

// True when `reg = ` appears as a statement assignment anywhere in [start, end).
static inline bool vr_water_normal_writes_reg(const char *start, const char *end, const char *reg) {
    if (start >= end) return false;
    char pattern[24];
    const int len = snprintf(pattern, sizeof pattern, " %s = ", reg);
    if (len <= 0 || (size_t)len >= sizeof pattern) return true;
    const char *hit = strstr(start, pattern);
    return hit != NULL && hit < end;
}

// Verifies `<out_reg>` is packed by `* 0.5f + ...` (`0x3f000000u`) into `<pack_reg>` and written to `c3[<comp>]`.
static inline bool vr_water_normal_feeds_c3(const char *after_pos, const char *out_reg, unsigned comp) {
    char pack_rhs[96];
    const int rhs_len = snprintf(pack_rhs, sizeof pack_rhs,
                                 " = floatBitsToUint(fma(uintBitsToFloat(%s), uintBitsToFloat(0x3f000000u), ",
                                 out_reg);
    if (rhs_len <= 0 || (size_t)rhs_len >= sizeof pack_rhs) return false;
    const char *hit = strstr(after_pos, pack_rhs);
    if (!hit) return false;
    const char *line_start = vr_water_normal_line_start(after_pos, hit);
    const char *p = vr_water_normal_skip_spaces(line_start);
    char pack_reg[16];
    if (!vr_water_normal_parse_reg(p, &p, pack_reg) || p != hit) return false;
    char store[48];
    snprintf(store, sizeof store, "  c3[%u] = as_f(%s);\n", comp, pack_reg);
    return strstr(hit, store) != NULL;
}

typedef struct {
    unsigned row_a;
    const char *line_a_start[3];
    const char *line_a_end[3];
    char dst_a[3][16];
    char src_a[16];
    char src_z[16];
} VrWaterNormalMatch;

static inline bool vr_water_normal_find_block(const char *source, unsigned row_a, unsigned row_b,
                                              VrWaterNormalMatch *out) {
    char needle_a1[32];
    snprintf(needle_a1, sizeof needle_a1, "cb3[%u][1]", row_a);
    const char *search = source;
    while ((search = strstr(search, needle_a1)) != NULL) {
        const char *a1_start = vr_water_normal_line_start(source, search);
        const char *a1_end = vr_water_normal_line_end(search);
        search = a1_end;

        char dst1[16], src_a[16], src_z[16];
        if (!vr_water_normal_parse_fma(a1_start, a1_end, row_a, 1u, dst1, src_a, src_z)) continue;
        if (strcmp(src_a, src_z) == 0) continue;

        // Locate matching row_a[0] and row_a[2] multiplies with the same src_a in the same block.
        const char *a_start[3] = {NULL, a1_start, NULL};
        const char *a_end[3] = {NULL, a1_end, NULL};
        char dst_a[3][16];
        memset(dst_a, 0, sizeof dst_a);
        strcpy(dst_a[1], dst1);

        bool matched_a = true;
        for (unsigned comp = 0; comp < 3u; comp += 2u) {
            char needle[32];
            snprintf(needle, sizeof needle, "cb3[%u][%u]", row_a, comp);
            const char *cur = source;
            unsigned hits = 0;
            while ((cur = strstr(cur, needle)) != NULL) {
                const char *ls = vr_water_normal_line_start(source, cur);
                const char *le = vr_water_normal_line_end(cur);
                cur = le;
                char dst_c[16], src_c[16];
                if (!vr_water_normal_parse_mul(ls, le, row_a, comp, dst_c, src_c)) continue;
                if (strcmp(src_c, src_a) != 0) continue;
                a_start[comp] = ls;
                a_end[comp] = le;
                strcpy(dst_a[comp], dst_c);
                ++hits;
            }
            if (hits != 1u) {
                matched_a = false;
                break;
            }
        }
        if (!matched_a) continue;
        if (strcmp(dst_a[0], dst_a[1]) == 0 || strcmp(dst_a[0], dst_a[2]) == 0 || strcmp(dst_a[1], dst_a[2]) == 0)
            continue;

        // All three row_a statements must lie in the same brace-free block, and src_z must not be
        // overwritten between the first row_a statement and row_a[1].
        const char *first_a = a_start[0];
        if (a_start[1] < first_a) first_a = a_start[1];
        if (a_start[2] < first_a) first_a = a_start[2];
        const char *last_a_end = a_end[0];
        if (a_end[1] > last_a_end) last_a_end = a_end[1];
        if (a_end[2] > last_a_end) last_a_end = a_end[2];

        bool brace_in_span = false;
        for (const char *p = first_a; p < last_a_end; ++p) {
            if (*p == '{' || *p == '}') {
                brace_in_span = true;
                break;
            }
        }
        if (brace_in_span) continue;
        if (vr_water_normal_writes_reg(first_a, a_start[1], src_z)) continue;

        // Locate row_b[0..2] FMAs after row_a[0..2] consuming dst_a[0..2] with one shared src_b.
        char src_b[16] = "";
        char out_b[3][16];
        const char *b_end[3] = {NULL, NULL, NULL};
        bool matched_b = true;
        for (unsigned comp = 0; comp < 3u; ++comp) {
            char needle[32];
            snprintf(needle, sizeof needle, "cb3[%u][%u]", row_b, comp);
            const char *cur = a_end[comp];
            bool found = false;
            while ((cur = strstr(cur, needle)) != NULL) {
                const char *ls = vr_water_normal_line_start(source, cur);
                const char *le = vr_water_normal_line_end(cur);
                cur = le;
                char dst_c[16], src_c[16], add_c[16];
                if (!vr_water_normal_parse_fma(ls, le, row_b, comp, dst_c, src_c, add_c)) continue;
                if (strcmp(add_c, dst_a[comp]) != 0) continue;
                if (vr_water_normal_writes_reg(a_end[comp], ls, dst_a[comp])) continue;
                if (src_b[0] == '\0') strcpy(src_b, src_c);
                else if (strcmp(src_b, src_c) != 0) continue;
                strcpy(out_b[comp], dst_c);
                b_end[comp] = le;
                found = true;
                break;
            }
            if (!found) {
                matched_b = false;
                break;
            }
        }
        if (!matched_b) continue;
        if (strcmp(src_b, src_a) == 0 || strcmp(src_b, src_z) == 0) continue;

        // Confirm all three outputs feed the G-buffer normal packing into c3[0..2].
        if (!vr_water_normal_feeds_c3(b_end[0], out_b[0], 0u) ||
            !vr_water_normal_feeds_c3(b_end[1], out_b[1], 1u) ||
            !vr_water_normal_feeds_c3(b_end[2], out_b[2], 2u))
            continue;

        out->row_a = row_a;
        for (unsigned comp = 0; comp < 3u; ++comp) {
            out->line_a_start[comp] = a_start[comp];
            out->line_a_end[comp] = a_end[comp];
            strcpy(out->dst_a[comp], dst_a[comp]);
        }
        strcpy(out->src_a, src_a);
        strcpy(out->src_z, src_z);
        return true;
    }
    return false;
}

typedef struct {
    size_t start;
    size_t end;
    char replacement[192];
} VrWaterNormalEdit;

static inline bool vr_water_normal_patch(ShaderInfo *info) {
    if (!info || !info->msl || info->stage != STAGE_FRAGMENT) return false;
    if (vr_water_normal_patched(info)) return true;

    const char *source = info->msl;
    const size_t version_len = sizeof VR_WATER_NORMAL_VERSION - 1u;
    if (strncmp(source, VR_WATER_NORMAL_VERSION, version_len) != 0) return false;
    if (!strstr(source, "out vec4 c3;")) return false;
    if (strstr(source, "cb3[13][0]") || strstr(source, "cb3[13][1]") || strstr(source, "cb3[13][2]")) return false;

    const char *cb3_decl = strstr(source, "uniform CB3 { uvec4 cb3[");
    if (!cb3_decl) return false;
    unsigned cb3_len = 0;
    if (sscanf(cb3_decl, "uniform CB3 { uvec4 cb3[%u]; };", &cb3_len) != 1 || cb3_len < 14u) return false;
    if (info->cbuf_size[3] != 0u && info->cbuf_size[3] < 14u * 16u) return false;

    VrWaterNormalMatch match;
    if (!vr_water_normal_find_block(source, 11u, 12u, &match) &&
        !vr_water_normal_find_block(source, 12u, 11u, &match))
        return false;

    // Insert the patch marker after `#version 460\n` and any leading `//` comment lines so it
    // composes cleanly with other shader patches that check a leading marker line.
    const char *mark_pos = source + version_len;
    while (strncmp(mark_pos, "//", 2u) == 0) {
        const char *nl = strchr(mark_pos, '\n');
        if (!nl) return false;
        mark_pos = nl + 1;
    }

    const char *first_a = match.line_a_start[0];
    if (match.line_a_start[1] < first_a) first_a = match.line_a_start[1];
    if (match.line_a_start[2] < first_a) first_a = match.line_a_start[2];

    VrWaterNormalEdit edits[4];
    edits[0].start = (size_t)(mark_pos - source);
    edits[0].end = edits[0].start;
    strcpy(edits[0].replacement, VR_WATER_NORMAL_MARK);

    for (unsigned comp = 0; comp < 3u; ++comp) {
        VrWaterNormalEdit *e = &edits[1u + comp];
        e->start = (size_t)(match.line_a_start[comp] - source);
        e->end = (size_t)(match.line_a_end[comp] - source);
        const char *indent_end = vr_water_normal_skip_spaces(match.line_a_start[comp]);
        const size_t indent_len = (size_t)(indent_end - match.line_a_start[comp]);
        if (indent_len > 16u) return false;
        char indent[17];
        memcpy(indent, match.line_a_start[comp], indent_len);
        indent[indent_len] = '\0';

        int written = 0;
        if (match.line_a_start[comp] == first_a) {
            written = snprintf(
                e->replacement, sizeof e->replacement,
                "%sfloat vr_wn_z = uintBitsToFloat(%s);\n"
                "%s%s = floatBitsToUint(fma(uintBitsToFloat(%s), uintBitsToFloat(cb3[%u][%u]), "
                "(vr_wn_z * uintBitsToFloat(cb3[13][%u]))));",
                indent, match.src_z, indent, match.dst_a[comp], match.src_a, match.row_a, comp, comp);
        } else {
            written = snprintf(
                e->replacement, sizeof e->replacement,
                "%s%s = floatBitsToUint(fma(uintBitsToFloat(%s), uintBitsToFloat(cb3[%u][%u]), "
                "(vr_wn_z * uintBitsToFloat(cb3[13][%u]))));",
                indent, match.dst_a[comp], match.src_a, match.row_a, comp, comp);
        }
        if (written <= 0 || (size_t)written >= sizeof e->replacement) return false;
    }

    // Sort edits by start offset and verify they do not overlap.
    for (unsigned i = 1u; i < 4u; ++i) {
        VrWaterNormalEdit key = edits[i];
        unsigned j = i;
        while (j > 0u && edits[j - 1u].start > key.start) {
            edits[j] = edits[j - 1u];
            --j;
        }
        edits[j] = key;
    }
    for (unsigned i = 1u; i < 4u; ++i)
        if (edits[i].start < edits[i - 1u].end) return false;

    const size_t source_len = strlen(source);
    size_t extra = 0;
    for (unsigned i = 0; i < 4u; ++i) extra += strlen(edits[i].replacement);
    char *patched = (char *)malloc(source_len + extra + 1u);
    if (!patched) return false;

    char *out = patched;
    size_t cursor = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        const size_t copy_len = edits[i].start - cursor;
        memcpy(out, source + cursor, copy_len);
        out += copy_len;
        const size_t rep_len = strlen(edits[i].replacement);
        memcpy(out, edits[i].replacement, rep_len);
        out += rep_len;
        cursor = edits[i].end;
    }
    const size_t tail_len = source_len - cursor;
    memcpy(out, source + cursor, tail_len + 1u);

    info->cbuf_rows[3][0] |= UINT64_C(1) << 13;
    free(info->msl);
    info->msl = patched;
    return true;
}
