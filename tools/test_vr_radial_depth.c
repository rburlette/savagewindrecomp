// Asset-free fixture for PC VR radial shadow-cascade and deferred-fog fragment shader edits
// (runtime/nvn/vulkan/vr_radial_depth_shader.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_radial_depth_shader.h"

static uint64_t make_cb_word(uint32_t bank, uint32_t word_index) {
    return (UINT64_C(4) << 60) | ((uint64_t)(((bank & 0x1fu) << 14) | (word_index & 0x3fffu)) << 20);
}

static void test_maxwell_detector(void) {
    uint8_t binary[0x100];
    memset(binary, 0, sizeof binary);

    // Put cb3[58][0] at word 1 (non-scheduling) and cb3[58][1] at word 2 (non-scheduling).
    const uint64_t cut0 = make_cb_word(3u, 0xe8u);
    const uint64_t cut1 = make_cb_word(3u, 0xe9u);
    memcpy(binary + 0x80u + 8u, &cut0, 8u);
    memcpy(binary + 0x80u + 16u, &cut1, 8u);
    assert(vr_radial_depth_identify(binary, sizeof binary, STAGE_FRAGMENT) == VR_RADIAL_DEPTH_SHADOW_CUTS);
    assert(vr_radial_depth_identify(binary, sizeof binary, STAGE_VERTEX) == 0u);

    // Missing cut1 -> not identified.
    memset(binary + 0x80u + 16u, 0, 8u);
    assert(vr_radial_depth_identify(binary, sizeof binary, STAGE_FRAGMENT) == 0u);

    // Put cut1 at word 0 (scheduling word: (idx & 3) == 0) -> must be ignored.
    memcpy(binary + 0x80u, &cut1, 8u);
    assert(vr_radial_depth_identify(binary, sizeof binary, STAGE_FRAGMENT) == 0u);
}

static ShaderInfo make_shader(const char *glsl) {
    ShaderInfo info;
    memset(&info, 0, sizeof info);
    info.stage = STAGE_FRAGMENT;
    info.msl = (char *)malloc(strlen(glsl) + 1u);
    assert(info.msl);
    strcpy(info.msl, glsl);
    return info;
}

static void test_deferred_shadow_and_fog(void) {
    const char *deferred_src =
        "#version 460\n"
        "layout(set = 1, binding = 32) uniform sampler2DArrayShadow t0;\n"
        "layout(location = 0) in vec4 v0;\n"
        "void main() {\n"
        "  r1 = as_u(v0[2]);\n"
        "  r2 = as_u(v0[3]);\n"
        "  r24 = floatBitsToUint((uintBitsToFloat(r32) + (-uintBitsToFloat(cb4[53][2]))));\n"
        "  r12 = ((((uintBitsToFloat(r32) > uintBitsToFloat(cb3[58][0]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r10 = ((((uintBitsToFloat(r32) > uintBitsToFloat(cb3[58][1]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r0 = floatBitsToUint(saturate(fma(uintBitsToFloat(r32), uintBitsToFloat(r1), (-uintBitsToFloat(cb4[26][1])))));\n"
        "  r3 = floatBitsToUint(saturate(fma(uintBitsToFloat(r32), uintBitsToFloat(r4), (-uintBitsToFloat(cb4[28][1])))));\n"
        "  r5 = floatBitsToUint(saturate(fma(uintBitsToFloat(r32), uintBitsToFloat(r6), uintBitsToFloat(cb4[17][3]))));\n"
        "}\n";
    ShaderInfo info = make_shader(deferred_src);
    assert(!vr_radial_depth_patched(&info));
    assert(vr_radial_depth_patch(&info, VR_RADIAL_DEPTH_SHADOW_CUTS | VR_RADIAL_DEPTH_DEFERRED_FOG));
    assert(vr_radial_depth_patched(&info));

    const char *needle = "(uintBitsToFloat(r32) * length(vec3(v0.zw, 1.0f)))";
    unsigned occurrences = 0;
    const char *cursor = info.msl;
    while ((cursor = strstr(cursor, needle)) != NULL) {
        ++occurrences;
        cursor += strlen(needle);
    }
    // 2 cascade cuts + 1 far fade + 3 fog curves = 6 radialized expressions.
    assert(occurrences == 6u);

    // Idempotent: second call keeps same buffer.
    char *patched_ptr = info.msl;
    assert(vr_radial_depth_patch(&info, VR_RADIAL_DEPTH_SHADOW_CUTS | VR_RADIAL_DEPTH_DEFERRED_FOG));
    assert(info.msl == patched_ptr);
    free(info.msl);
}

static void test_forward_shadow(void) {
    const char *forward_src =
        "#version 460\n"
        "layout(set = 1, binding = 38) uniform sampler2DArrayShadow t6;\n"
        "layout(location = 3) in vec4 v3;\n"
        "void main() {\n"
        "  r30 = as_u(v3[2] * gl_FragCoord.w * uintBitsToFloat(r31));\n"
        "  r27 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][0]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r0 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][1]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "}\n";
    ShaderInfo info = make_shader(forward_src);
    assert(vr_radial_depth_patch(&info, VR_RADIAL_DEPTH_SHADOW_CUTS));
    assert(vr_radial_depth_patched(&info));
    assert(strstr(info.msl, "(length(v3.xyz) > uintBitsToFloat(cb3[58][0])))"));
    assert(strstr(info.msl, "(length(v3.xyz) > uintBitsToFloat(cb3[58][1])))"));
    free(info.msl);

    // Lean ipa_track form (attr / w * w folded to plain v3[2]) must also patch.
    const char *lean_ipa_src =
        "#version 460\n"
        "layout(set = 1, binding = 38) uniform sampler2DArrayShadow t6;\n"
        "layout(location = 3) in vec4 v3;\n"
        "void main() {\n"
        "  r30 = as_u(v3[2]);\n"
        "  r27 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][0]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r0 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][1]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "}\n";
    ShaderInfo lean_info = make_shader(lean_ipa_src);
    assert(vr_radial_depth_patch(&lean_info, VR_RADIAL_DEPTH_SHADOW_CUTS));
    assert(vr_radial_depth_patched(&lean_info));
    assert(strstr(lean_info.msl, "(length(v3.xyz) > uintBitsToFloat(cb3[58][0])))"));
    assert(strstr(lean_info.msl, "(length(v3.xyz) > uintBitsToFloat(cb3[58][1])))"));
    free(lean_info.msl);

    // Divided varying (MAXWELL_LEAN_IPA_W: v3[2] / v4[3]) is not view-space Z and must be rejected.
    const char *div_src =
        "#version 460\n"
        "layout(set = 1, binding = 38) uniform sampler2DArrayShadow t6;\n"
        "layout(location = 3) in vec4 v3;\n"
        "layout(location = 4) in vec4 v4;\n"
        "void main() {\n"
        "  r30 = as_u(v3[2] / v4[3]);\n"
        "  r27 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][0]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r0 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][1]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "}\n";
    ShaderInfo div_rejected = make_shader(div_src);
    char *div_ptr = div_rejected.msl;
    assert(!vr_radial_depth_patch(&div_rejected, VR_RADIAL_DEPTH_SHADOW_CUTS));
    assert(div_rejected.msl == div_ptr && strcmp(div_rejected.msl, div_src) == 0);
    free(div_rejected.msl);

    // Non-perspective varying must be rejected without modifying info->msl.
    const char *flat_src =
        "#version 460\n"
        "layout(set = 1, binding = 38) uniform sampler2DArrayShadow t6;\n"
        "layout(location = 3) flat in vec4 v3;\n"
        "void main() {\n"
        "  r30 = as_u(v3[2] * gl_FragCoord.w * uintBitsToFloat(r31));\n"
        "  r27 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][0]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r0 = (((((-uintBitsToFloat(r30)) > uintBitsToFloat(cb3[58][1]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "}\n";
    ShaderInfo rejected = make_shader(flat_src);
    char *orig_ptr = rejected.msl;
    assert(!vr_radial_depth_patch(&rejected, VR_RADIAL_DEPTH_SHADOW_CUTS));
    assert(rejected.msl == orig_ptr && strcmp(rejected.msl, flat_src) == 0);
    free(rejected.msl);
}

static void test_rollback_on_missing_fog(void) {
    const char *missing_fog =
        "#version 460\n"
        "layout(set = 1, binding = 32) uniform sampler2DArrayShadow t0;\n"
        "layout(location = 0) in vec4 v0;\n"
        "void main() {\n"
        "  r1 = as_u(v0[2]); r2 = as_u(v0[3]);\n"
        "  r12 = ((((uintBitsToFloat(r32) > uintBitsToFloat(cb3[58][0]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "  r10 = ((((uintBitsToFloat(r32) > uintBitsToFloat(cb3[58][1]))) && true) ? 0xFFFFFFFFu : 0u);\n"
        "}\n";
    ShaderInfo info = make_shader(missing_fog);
    char *orig_ptr = info.msl;
    assert(!vr_radial_depth_patch(&info, VR_RADIAL_DEPTH_SHADOW_CUTS | VR_RADIAL_DEPTH_DEFERRED_FOG));
    assert(info.msl == orig_ptr && strcmp(info.msl, missing_fog) == 0);
    free(info.msl);
}

int main(void) {
    test_maxwell_detector();
    test_deferred_shadow_and_fog();
    test_forward_shadow();
    test_rollback_on_missing_fog();
    puts("vr_radial_depth passed");
    return 0;
}
