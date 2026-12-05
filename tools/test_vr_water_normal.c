// Asset-free fixture for PC VR water G-buffer wave-normal transform edit
// (runtime/nvn/vulkan/vr_water_normal_shader.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_water_normal_shader.h"

static uint64_t make_cb_word(uint32_t bank, uint32_t word_index) {
    return (UINT64_C(4) << 60) | ((uint64_t)(((bank & 0x1fu) << 14) | (word_index & 0x3fffu)) << 20);
}

static uint64_t make_cb_op3_word(uint32_t bank, uint32_t word_index) {
    return (UINT64_C(0x51) << 56) | ((uint64_t)(((bank & 0x1fu) << 14) | (word_index & 0x3fffu)) << 20);
}

static void test_maxwell_detector(void) {
    uint8_t binary[0x120];
    memset(binary, 0, sizeof binary);

    // Non-scheduling indices: 1, 2, 3, 5, 6, 7.
    const uint64_t words[6] = {
        make_cb_word(3u, 0x2cu), make_cb_word(3u, 0x2du), make_cb_word(3u, 0x2eu),
        make_cb_word(3u, 0x30u), make_cb_word(3u, 0x31u), make_cb_word(3u, 0x32u),
    };
    const size_t slots[6] = {1, 2, 3, 5, 6, 7};
    for (size_t i = 0; i < 6; ++i) memcpy(binary + 0x80u + slots[i] * 8u, &words[i], 8u);

    assert(vr_water_normal_identify(binary, sizeof binary, STAGE_FRAGMENT));
    assert(!vr_water_normal_identify(binary, sizeof binary, STAGE_VERTEX));
    assert(!vr_water_normal_identify(NULL, sizeof binary, STAGE_FRAGMENT));

    // Adding any cb3[13][0..2] read (either opcode 4 or 0x51) must disqualify it.
    const uint64_t row13 = make_cb_op3_word(3u, 0x34u);
    memcpy(binary + 0x80u + 9u * 8u, &row13, 8u);
    assert(!vr_water_normal_identify(binary, sizeof binary, STAGE_FRAGMENT));
    memset(binary + 0x80u + 9u * 8u, 0, 8u);
    assert(vr_water_normal_identify(binary, sizeof binary, STAGE_FRAGMENT));

    // Moving one required read into a scheduling word (slot 4) must fail detection.
    memset(binary + 0x80u + 7u * 8u, 0, 8u);
    memcpy(binary + 0x80u + 4u * 8u, &words[5], 8u);
    assert(!vr_water_normal_identify(binary, sizeof binary, STAGE_FRAGMENT));
}

static ShaderInfo make_shader(const char *glsl) {
    ShaderInfo info;
    memset(&info, 0, sizeof info);
    info.stage = STAGE_FRAGMENT;
    info.cbuf_size[3] = 512u;
    info.msl = (char *)malloc(strlen(glsl) + 1u);
    assert(info.msl);
    strcpy(info.msl, glsl);
    return info;
}

static void test_water_normal_patch_native_order(void) {
    // Matches BOTW 1.9.0 50fc37edcd79cf02 (including an earlier cb3[12] dot product and
    // in-place clobber of r28 at cb3[11][1] before cb3[11][0] and cb3[11][2]).
    const char *src =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[32]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  do {\n"
        "    r28 = floatBitsToUint((uintBitsToFloat(r28) * uintBitsToFloat(cb3[12][2])));\n"
        "    r28 = floatBitsToUint(fma(uintBitsToFloat(r7), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r28)));\n"
        "    r23 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][0]), uintBitsToFloat(r28)));\n"
        "    r28 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][1]), uintBitsToFloat(r28)));\n"
        "    r16 = floatBitsToUint(floor(uintBitsToFloat(r16)));\n"
        "    r25 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][0])));\n"
        "    r1 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][2])));\n"
        "    r10 = 0x3f000000u;\n"
        "    r9 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r28)));\n"
        "    r25 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][0]), uintBitsToFloat(r25)));\n"
        "    r1 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][2]), uintBitsToFloat(r1)));\n"
        "    r9 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "    r8 = floatBitsToUint(fma(uintBitsToFloat(r25), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "    r10 = floatBitsToUint(fma(uintBitsToFloat(r1), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  } while (false);\n"
        "  c3[0] = as_f(r8);\n"
        "  c3[1] = as_f(r9);\n"
        "  c3[2] = as_f(r10);\n"
        "  c3[3] = as_f(r11);\n"
        "}\n";
    ShaderInfo info = make_shader(src);
    assert(!vr_water_normal_patched(&info));
    assert(vr_water_normal_patch(&info));
    assert(vr_water_normal_patched(&info));
    assert((info.cbuf_rows[3][0] & (UINT64_C(1) << 13)) != 0u);

    // Captures r28 once before clobber and transforms it with cb3[13][0..2].
    const char *save = strstr(info.msl, "    float vr_wn_z = uintBitsToFloat(r28);\n");
    const char *c1 = strstr(info.msl, "    r28 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][1]), (vr_wn_z * uintBitsToFloat(cb3[13][1]))));");
    const char *c0 = strstr(info.msl, "    r25 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][0]), (vr_wn_z * uintBitsToFloat(cb3[13][0]))));");
    const char *c2 = strstr(info.msl, "    r1 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][2]), (vr_wn_z * uintBitsToFloat(cb3[13][2]))));");
    assert(save && c1 && c0 && c2);
    assert(save < c1 && c1 < c0 && c0 < c2);

    // Earlier Fresnel cb3[12] dot product stays untouched.
    assert(strstr(info.msl, "r28 = floatBitsToUint((uintBitsToFloat(r28) * uintBitsToFloat(cb3[12][2])));"));

    // Idempotent.
    char *patched_ptr = info.msl;
    assert(vr_water_normal_patch(&info));
    assert(info.msl == patched_ptr);
    free(info.msl);
}

static void test_reordered_and_swapped_rows(void) {
    // Row 12 scheduled before Row 11, and comp 0 before comp 1.
    const char *src =
        "#version 460\n"
        "// PC VR radial shadow and fog depth\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[16]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  r2 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(cb3[12][0])));\n"
        "  r3 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r6)));\n"
        "  r5 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(cb3[12][2])));\n"
        "  r2 = floatBitsToUint(fma(uintBitsToFloat(r7), uintBitsToFloat(cb3[11][0]), uintBitsToFloat(r2)));\n"
        "  r3 = floatBitsToUint(fma(uintBitsToFloat(r7), uintBitsToFloat(cb3[11][1]), uintBitsToFloat(r3)));\n"
        "  r5 = floatBitsToUint(fma(uintBitsToFloat(r7), uintBitsToFloat(cb3[11][2]), uintBitsToFloat(r5)));\n"
        "  r8 = floatBitsToUint(fma(uintBitsToFloat(r2), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  r9 = floatBitsToUint(fma(uintBitsToFloat(r3), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  r10 = floatBitsToUint(fma(uintBitsToFloat(r5), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  c3[0] = as_f(r8);\n"
        "  c3[1] = as_f(r9);\n"
        "  c3[2] = as_f(r10);\n"
        "}\n";
    ShaderInfo info = make_shader(src);
    assert(vr_water_normal_patch(&info));
    // Preserves preceding radial-depth marker at line 2.
    assert(strncmp(info.msl, "#version 460\n// PC VR radial shadow and fog depth\n// PC VR water normal transform\n", 82u) == 0);
    const char *save = strstr(info.msl, "  float vr_wn_z = uintBitsToFloat(r6);\n");
    const char *c0 = strstr(info.msl, "  r2 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][0]), (vr_wn_z * uintBitsToFloat(cb3[13][0]))));");
    const char *c1 = strstr(info.msl, "  r3 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][1]), (vr_wn_z * uintBitsToFloat(cb3[13][1]))));");
    const char *c2 = strstr(info.msl, "  r5 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][2]), (vr_wn_z * uintBitsToFloat(cb3[13][2]))));");
    assert(save && c0 && c1 && c2 && save < c0 && c0 < c1 && c1 < c2);
    free(info.msl);
}

static void test_rejects_mismatched_contracts(void) {
    // Already uses cb3[13] -> untouched.
    const char *already_has_13 =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[32]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  r0 = cb3[13][0];\n"
        "  r28 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][1]), uintBitsToFloat(r28)));\n"
        "  r25 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][0])));\n"
        "  r1 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][2])));\n"
        "  r9 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r28)));\n"
        "  r25 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][0]), uintBitsToFloat(r25)));\n"
        "  r1 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][2]), uintBitsToFloat(r1)));\n"
        "  c3[0] = as_f(r25); c3[1] = as_f(r9); c3[2] = as_f(r1);\n"
        "}\n";
    ShaderInfo info = make_shader(already_has_13);
    char *orig = info.msl;
    assert(!vr_water_normal_patch(&info));
    assert(info.msl == orig && strcmp(info.msl, already_has_13) == 0);
    free(info.msl);

    // src_z overwritten between row_a[0] and row_a[1] -> rejected safely.
    const char *clobbered_z =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[32]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  r25 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][0])));\n"
        "  r28 = 0u;\n"
        "  r28 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][1]), uintBitsToFloat(r28)));\n"
        "  r1 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][2])));\n"
        "  r9 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r28)));\n"
        "  r25 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][0]), uintBitsToFloat(r25)));\n"
        "  r1 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][2]), uintBitsToFloat(r1)));\n"
        "  r9 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  r8 = floatBitsToUint(fma(uintBitsToFloat(r25), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  r10 = floatBitsToUint(fma(uintBitsToFloat(r1), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  c3[0] = as_f(r8);\n"
        "  c3[1] = as_f(r9);\n"
        "  c3[2] = as_f(r10);\n"
        "}\n";
    ShaderInfo info2 = make_shader(clobbered_z);
    orig = info2.msl;
    assert(!vr_water_normal_patch(&info2));
    assert(info2.msl == orig && strcmp(info2.msl, clobbered_z) == 0);
    free(info2.msl);

    // CB3 too small (< 14 rows) -> rejected safely.
    const char *small_cb3 =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[13]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  r28 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][1]), uintBitsToFloat(r28)));\n"
        "  r25 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][0])));\n"
        "  r1 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][2])));\n"
        "  r9 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r28)));\n"
        "  r25 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][0]), uintBitsToFloat(r25)));\n"
        "  r1 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][2]), uintBitsToFloat(r1)));\n"
        "  r9 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  r8 = floatBitsToUint(fma(uintBitsToFloat(r25), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  r10 = floatBitsToUint(fma(uintBitsToFloat(r1), uintBitsToFloat(0x3f000000u), uintBitsToFloat(r10)));\n"
        "  c3[0] = as_f(r8);\n"
        "  c3[1] = as_f(r9);\n"
        "  c3[2] = as_f(r10);\n"
        "}\n";
    ShaderInfo info3 = make_shader(small_cb3);
    orig = info3.msl;
    assert(!vr_water_normal_patch(&info3));
    assert(info3.msl == orig && strcmp(info3.msl, small_cb3) == 0);
    free(info3.msl);
}

int main(void) {
    test_maxwell_detector();
    test_water_normal_patch_native_order();
    test_reordered_and_swapped_rows();
    test_rejects_mismatched_contracts();
    puts("vr_water_normal passed");
    return 0;
}
