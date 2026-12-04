// Asset-free fixture for PC VR 3D world-space rain ground splashes
// (runtime/nvn/vulkan/vr_rain_splash_shader.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_rain_splash_shader.h"

static uint64_t mock_hash_value = 0;

uint64_t shader_code_hash(const uint8_t *code, size_t max_size, int stage, uint32_t *bin_size_out) {
    (void)code;
    (void)stage;
    if (bin_size_out) *bin_size_out = (uint32_t)max_size;
    return mock_hash_value;
}

static ShaderInfo make_shader(int stage, const char *glsl) {
    ShaderInfo info;
    memset(&info, 0, sizeof info);
    info.stage = stage;
    info.msl = (char *)malloc(strlen(glsl) + 1u);
    assert(info.msl);
    strcpy(info.msl, glsl);
    return info;
}

static void test_identify_matches_exact_pair_only(void) {
    uint8_t dummy[4096];
    memset(dummy, 0, sizeof dummy);
    mock_hash_value = 0;
    assert(vr_rain_splash_identify(NULL, 4096u, STAGE_VERTEX) == VR_RAIN_SPLASH_NONE);
    assert(vr_rain_splash_identify(dummy, 4096u, STAGE_VERTEX) == VR_RAIN_SPLASH_NONE);
    assert(vr_rain_splash_identify(dummy, 960u, STAGE_FRAGMENT) == VR_RAIN_SPLASH_NONE);

    mock_hash_value = UINT64_C(0x009bf435da96414e);
    assert(vr_rain_splash_identify(dummy, 4096u, STAGE_VERTEX) == VR_RAIN_SPLASH_VERTEX);
    assert(vr_rain_splash_identify(dummy, 4096u, STAGE_FRAGMENT) == VR_RAIN_SPLASH_NONE);
    assert(vr_rain_splash_identify(dummy, 960u, STAGE_VERTEX) == VR_RAIN_SPLASH_NONE);

    mock_hash_value = UINT64_C(0x8f99b3af4a5066f2);
    assert(vr_rain_splash_identify(dummy, 960u, STAGE_FRAGMENT) == VR_RAIN_SPLASH_FRAGMENT);
    assert(vr_rain_splash_identify(dummy, 960u, STAGE_VERTEX) == VR_RAIN_SPLASH_NONE);
    assert(vr_rain_splash_identify(dummy, 4096u, STAGE_FRAGMENT) == VR_RAIN_SPLASH_NONE);
}

static void test_vertex_patch_depth_modes_and_idempotence(void) {
    const char *vertex_dm1 =
        "#version 460\n"
        "layout(std140, set = 0, binding = 1) uniform CB1 { uvec4 cb1[16]; };\n"
        "layout(std140, set = 0, binding = 8) uniform CB8 { uvec4 cb8[32]; };\n"
        "layout(std140, set = 0, binding = 10) uniform CB10 { uvec4 cb10[16]; };\n"
        "layout(set = 0, binding = 32) uniform sampler2D t0;\n"
        "layout(location = 1) in vec4 a1;\n"
        "layout(location = 2) out vec4 v2;\n"
        "layout(location = 3) out vec4 v3;\n"
        "layout(location = 5) out vec4 v5;\n"
        "layout(location = 6) out vec4 v6;\n"
        "void main() {\n"
        "  if (!exited) {\n"
        "  if (!exited) {\n"
        "    v5[2] = uintBitsToFloat(r7);\n"
        "    exited = true;\n"
        "  }\n"
        "  }\n"
        "  gl_Position.y = -gl_Position.y;\n"
        "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n"
        "}\n";

    ShaderInfo info = make_shader(STAGE_VERTEX, vertex_dm1);
    assert(!vr_rain_splash_patched(&info));
    assert(vr_rain_splash_patch(&info, VR_RAIN_SPLASH_VERTEX));
    assert(vr_rain_splash_patched(&info));
    assert(strstr(info.msl, "gl_Position = vec4(vr_ndc.x, vr_ndc.y, -1.0f, 1.0f);"));
    assert(strstr(info.msl, "float vr_age = uintBitsToFloat(cb10[2][0]) - float(a1[3]);"));
    assert(strstr(info.msl, "gl_Position.y = -gl_Position.y;"));

    char *patched_ptr = info.msl;
    assert(vr_rain_splash_patch(&info, VR_RAIN_SPLASH_VERTEX));
    assert(info.msl == patched_ptr);
    free(info.msl);

    // Non-depth_minus_one variant must emit clip_z = 0.0f and integer a1 must reinterpret bits.
    const char *vertex_zero_one =
        "#version 460\n"
        "layout(std140, set = 0, binding = 1) uniform CB1 { uvec4 cb1[16]; };\n"
        "layout(std140, set = 0, binding = 8) uniform CB8 { uvec4 cb8[32]; };\n"
        "layout(std140, set = 0, binding = 10) uniform CB10 { uvec4 cb10[16]; };\n"
        "layout(set = 0, binding = 32) uniform sampler2D t0;\n"
        "layout(location = 1) in uvec4 a1;\n"
        "layout(location = 2) out vec4 v2;\n"
        "layout(location = 3) out vec4 v3;\n"
        "layout(location = 5) out vec4 v5;\n"
        "layout(location = 6) out vec4 v6;\n"
        "void main() {\n"
        "  if (!exited) {\n"
        "  if (!exited) {\n"
        "    exited = true;\n"
        "  }\n"
        "  }\n"
        "}\n";
    ShaderInfo info_z01 = make_shader(STAGE_VERTEX, vertex_zero_one);
    assert(vr_rain_splash_patch(&info_z01, VR_RAIN_SPLASH_VERTEX));
    assert(strstr(info_z01.msl, "gl_Position = vec4(vr_ndc.x, vr_ndc.y, 0.0f, 1.0f);"));
    assert(strstr(info_z01.msl, "float vr_age = uintBitsToFloat(cb10[2][0]) - uintBitsToFloat(uint(a1[3]));"));
    free(info_z01.msl);

    // Vertex shader with mvec or rt_cap must fail cleanly without modifying info->msl.
    ShaderInfo mvec_vs = make_shader(STAGE_VERTEX, vertex_dm1);
    mvec_vs.mvec = true;
    char *orig_ptr = mvec_vs.msl;
    assert(!vr_rain_splash_patch(&mvec_vs, VR_RAIN_SPLASH_VERTEX));
    assert(mvec_vs.msl == orig_ptr && strcmp(mvec_vs.msl, vertex_dm1) == 0);
    free(mvec_vs.msl);
}

static void test_fragment_patch_and_reactive_mask_epilogue(void) {
    const char *fragment_mvec =
        "#version 460\n"
        "float saturate(float x) { return clamp(x, 0.0f, 1.0f); }\n"
        "layout(std140, set = 1, binding = 8) uniform CB8 { uvec4 cb8[32]; };\n"
        "layout(std140, set = 1, binding = 9) uniform CB9 { uvec4 cb9[96]; };\n"
        "layout(std140, set = 1, binding = 15) uniform CB15 { uvec4 cb15[48]; };\n"
        "layout(std140, set = 1, binding = 16) uniform CB16 { uvec4 cb16[16]; };\n"
        "layout(std140, set = 1, binding = 19) uniform Tint { vec4 ltint[2]; };\n"
        "layout(set = 1, binding = 32) uniform sampler2D t0;\n"
        "layout(set = 1, binding = 33) uniform sampler2D t1;\n"
        "layout(set = 1, binding = 34) uniform sampler2D t2;\n"
        "layout(location = 0) in vec4 v0;\n"
        "layout(location = 1) in vec4 v1;\n"
        "layout(location = 2) in vec4 v2;\n"
        "layout(location = 3) in vec4 v3;\n"
        "layout(location = 4) in vec4 v4;\n"
        "layout(location = 5) in vec4 v5;\n"
        "layout(location = 6) in vec4 v6;\n"
        "layout(location = 0) out vec4 c0;\n"
        "layout(location = 1) out vec4 mv_out;\n"
        "void main() {\n"
        "  uint r0 = 0u, r1 = 0u, r2 = 0u, r3 = 0u;\n"
        "  c0[0] = as_f(r0);\n"
        "  c0[1] = as_f(r1);\n"
        "  c0[2] = as_f(r2);\n"
        "  c0[3] = as_f(r3);\n"
        "  if (ltint[0].w > 0.0f) { c0.rgb = ltint[0].rgb; }\n"
        "  mv_out = vec4(0.0f, 0.0f, clamp(c0.a, 0.0f, 1.0f), 0.0f);\n"
        "}\n";

    ShaderInfo info = make_shader(STAGE_FRAGMENT, fragment_mvec);
    assert(!vr_rain_splash_patched(&info));
    assert(vr_rain_splash_patch(&info, VR_RAIN_SPLASH_FRAGMENT));
    assert(vr_rain_splash_patched(&info));
    assert(strstr(info.msl, "vr_rain_splash_layer("));
    assert(strstr(info.msl, "c0 = vec4(mix(v1.rgb, v0.rgb, splash_val) * v5.rgb, splash_alpha);"));
    assert(strstr(info.msl, "if (ltint[0].w > 0.0f)"));
    assert(strstr(info.msl, "mv_out = vec4(0.0f, 0.0f, clamp(c0.a, 0.0f, 1.0f), 0.0f);"));
    assert(!strstr(info.msl, "c0[3] = as_f(r3);"));

    char *patched_ptr = info.msl;
    assert(vr_rain_splash_patch(&info, VR_RAIN_SPLASH_FRAGMENT));
    assert(info.msl == patched_ptr);
    free(info.msl);

    // Missing v6 varying (e.g. vs_out_mask=0) must fail cleanly without modifying info->msl.
    const char *missing_varying =
        "#version 460\n"
        "layout(std140, set = 1, binding = 8) uniform CB8 { uvec4 cb8[32]; };\n"
        "layout(std140, set = 1, binding = 9) uniform CB9 { uvec4 cb9[96]; };\n"
        "layout(std140, set = 1, binding = 15) uniform CB15 { uvec4 cb15[48]; };\n"
        "layout(std140, set = 1, binding = 16) uniform CB16 { uvec4 cb16[16]; };\n"
        "layout(set = 1, binding = 33) uniform sampler2D t1;\n"
        "layout(set = 1, binding = 34) uniform sampler2D t2;\n"
        "layout(location = 0) out vec4 c0;\n"
        "void main() {\n"
        "  c0[3] = as_f(r3);\n"
        "}\n";
    ShaderInfo rejected = make_shader(STAGE_FRAGMENT, missing_varying);
    char *orig_ptr = rejected.msl;
    assert(!vr_rain_splash_patch(&rejected, VR_RAIN_SPLASH_FRAGMENT));
    assert(rejected.msl == orig_ptr && strcmp(rejected.msl, missing_varying) == 0);
    free(rejected.msl);
}

int main(void) {
    test_identify_matches_exact_pair_only();
    test_vertex_patch_depth_modes_and_idempotence();
    test_fragment_patch_and_reactive_mask_epilogue();
    puts("vr_rain_splash passed");
    return 0;
}
