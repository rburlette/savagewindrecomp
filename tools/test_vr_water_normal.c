// Asset-free fixture for PC VR water G-buffer wave-normal transform edit
// (runtime/nvn/vulkan/vr_water_normal_shader.h).
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_water_normal_shader.h"

static void set_env_var(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

static uint64_t make_cb_word(uint32_t bank, uint32_t word_index) {
    return (UINT64_C(4) << 60) | ((uint64_t)(((bank & 0x1fu) << 14) | (word_index & 0x3fffu)) << 20);
}

static uint64_t make_cb_op3_word(uint32_t bank, uint32_t word_index) {
    return (UINT64_C(0x51) << 56) | ((uint64_t)(((bank & 0x1fu) << 14) | (word_index & 0x3fffu)) << 20);
}

static void test_maxwell_detector_and_hash_gate(void) {
    uint8_t binary[0x240];
    memset(binary, 0, sizeof binary);

    // Non-scheduling indices: 1, 2, 3, 5, 6, 7.
    const uint64_t words[6] = {
        make_cb_word(3u, 0x2cu), make_cb_word(3u, 0x2du), make_cb_word(3u, 0x2eu),
        make_cb_word(3u, 0x30u), make_cb_word(3u, 0x31u), make_cb_word(3u, 0x32u),
    };
    const size_t slots[6] = {1, 2, 3, 5, 6, 7};
    for (size_t i = 0; i < 6; ++i) memcpy(binary + 0x80u + slots[i] * 8u, &words[i], 8u);

    assert(vr_water_normal_has_sass_signature(binary, sizeof binary, STAGE_FRAGMENT));
    assert(!vr_water_normal_has_sass_signature(binary, sizeof binary, STAGE_VERTEX));
    assert(!vr_water_normal_has_sass_signature(NULL, sizeof binary, STAGE_FRAGMENT));

    // Hash covers [0x30, 0x230): short binaries return 0, bytes outside [0x30, 0x230) do not affect hash.
    assert(vr_water_normal_fs_hash(NULL, sizeof binary) == 0u);
    assert(vr_water_normal_fs_hash(binary, 0x22fu) == 0u);
    const uint64_t hash = vr_water_normal_fs_hash(binary, sizeof binary);
    assert(hash != 0u && hash != VR_WATER_NORMAL_FS_HASH);
    binary[0x00u] ^= 0xffu;
    binary[0x230u] ^= 0xffu;
    assert(vr_water_normal_fs_hash(binary, sizeof binary) == hash);
    binary[0x30u] ^= 0x01u;
    assert(vr_water_normal_fs_hash(binary, sizeof binary) != hash);
    binary[0x30u] ^= 0x01u;
    assert(vr_water_normal_fs_hash(binary, sizeof binary) == hash);

    // Production identifier gates on the recorded hash (0x50fc37edcd79cf02), rejecting unrelated shaders even
    // when their SASS matches the CB3 11/12/!13 pattern.
    assert(!vr_water_normal_identify(binary, sizeof binary, STAGE_FRAGMENT));
    assert(vr_water_normal_identify_hash(binary, sizeof binary, STAGE_FRAGMENT, hash));
    assert(!vr_water_normal_identify_hash(binary, sizeof binary, STAGE_VERTEX, hash));
    assert(!vr_water_normal_identify_hash(binary, sizeof binary, STAGE_FRAGMENT, hash ^ 1u));
    assert(!vr_water_normal_identify_hash(binary, 0x22fu, STAGE_FRAGMENT, hash));

    // Adding any cb3[13][0..2] read (either opcode 4 or 0x51) must disqualify it even on matching hash.
    const uint64_t row13 = make_cb_op3_word(3u, 0x34u);
    memcpy(binary + 0x80u + 9u * 8u, &row13, 8u);
    const uint64_t hash_row13 = vr_water_normal_fs_hash(binary, sizeof binary);
    assert(!vr_water_normal_has_sass_signature(binary, sizeof binary, STAGE_FRAGMENT));
    assert(!vr_water_normal_identify_hash(binary, sizeof binary, STAGE_FRAGMENT, hash_row13));
    memset(binary + 0x80u + 9u * 8u, 0, 8u);
    assert(vr_water_normal_identify_hash(binary, sizeof binary, STAGE_FRAGMENT, hash));

    // Moving one required read into a scheduling word (slot 4) must fail detection.
    memset(binary + 0x80u + 7u * 8u, 0, 8u);
    memcpy(binary + 0x80u + 4u * 8u, &words[5], 8u);
    const uint64_t hash_sched = vr_water_normal_fs_hash(binary, sizeof binary);
    assert(!vr_water_normal_has_sass_signature(binary, sizeof binary, STAGE_FRAGMENT));
    assert(!vr_water_normal_identify_hash(binary, sizeof binary, STAGE_FRAGMENT, hash_sched));

    // Environment opt-out toggle.
    set_env_var("SAVAGEWIND_NO_VR_WATER_NORMAL_FIX", NULL);
    assert(vr_water_normal_enabled());
    set_env_var("SAVAGEWIND_NO_VR_WATER_NORMAL_FIX", "1");
    assert(!vr_water_normal_enabled());
    set_env_var("SAVAGEWIND_NO_VR_WATER_NORMAL_FIX", NULL);
    assert(vr_water_normal_enabled());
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
    // Models BOTW 1.9.0 50fc37edcd79cf02: an earlier Fresnel cb3[12] dot product, followed by
    // world wave-normal (r9=wx, r23=wy, r28=wz) transform with in-place clobber of r28 at
    // cb3[11][1] before cb3[11][0] and cb3[11][2].
    const char *src =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[32]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  do {\n"
        "    r28 = floatBitsToUint((uintBitsToFloat(r28) * uintBitsToFloat(cb3[12][2])));\n"
        "    r28 = floatBitsToUint(fma(uintBitsToFloat(r7), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r28)));\n"
        "    r23 = floatBitsToUint(fma(uintBitsToFloat(r23), uintBitsToFloat(cb3[12][0]), uintBitsToFloat(r28)));\n"
        "    r23 = r12;\n"
        "    r28 = r13;\n"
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
    bool ok = vr_water_normal_patch(&info);
    assert(ok);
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
    ok = vr_water_normal_patch(&info);
    assert(ok);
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
    const bool ok = vr_water_normal_patch(&info);
    assert(ok);
    // Preserves preceding radial-depth marker at line 2.
    assert(strncmp(info.msl, "#version 460\n// PC VR radial shadow and fog depth\n// PC VR water normal transform\n", 82u) == 0);
    const char *save = strstr(info.msl, "  float vr_wn_z = uintBitsToFloat(r6);\n");
    const char *c0 = strstr(info.msl, "  r2 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][0]), (vr_wn_z * uintBitsToFloat(cb3[13][0]))));");
    const char *c1 = strstr(info.msl, "  r3 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][1]), (vr_wn_z * uintBitsToFloat(cb3[13][1]))));");
    const char *c2 = strstr(info.msl, "  r5 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][2]), (vr_wn_z * uintBitsToFloat(cb3[13][2]))));");
    assert(save && c0 && c1 && c2 && save < c0 && c0 < c1 && c1 < c2);
    free(info.msl);
}

// Executes the emitted GLSL statements of a patched water-normal block against register values
// and cb3[11..13] (BOTW's InvView rows = View rotation columns), returning packed c3[0..2].
static void eval_patched_glsl(const char *glsl, float regs[32], const float cb3_cols[3][3], float c3_out[3]) {
    float vr_wn_z = 0.0f;
    bool has_vr_wn_z = false;
    const char *line = strstr(glsl, "void main()");
    assert(line != NULL);
    line = strchr(line, '\n');
    while (line && *line) {
        ++line;
        const char *end = strchr(line, '\n');
        char buf[256];
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len < sizeof buf) {
            memcpy(buf, line, len);
            buf[len] = '\0';
            unsigned d = 0, s = 0, a = 0, row = 0, comp = 0, comp2 = 0, cidx = 0;
            int consumed = 0;
            if (sscanf(buf, " float vr_wn_z = uintBitsToFloat(r%u);%n", &s, &consumed) == 1 &&
                consumed > 0 && buf[consumed] == '\0') {
                vr_wn_z = regs[s];
                has_vr_wn_z = true;
            } else if (sscanf(buf,
                              " r%u = floatBitsToUint(fma(uintBitsToFloat(r%u), uintBitsToFloat(cb3[%u][%u]), "
                              "(vr_wn_z * uintBitsToFloat(cb3[13][%u]))));%n",
                              &d, &s, &row, &comp, &comp2, &consumed) == 5 &&
                       consumed > 0 && buf[consumed] == '\0') {
                assert(has_vr_wn_z && (row == 11u || row == 12u) && comp < 3u && comp2 == comp);
                regs[d] = fmaf(regs[s], cb3_cols[row - 11u][comp], vr_wn_z * cb3_cols[2u][comp]);
            } else if (sscanf(buf,
                              " r%u = floatBitsToUint(fma(uintBitsToFloat(r%u), uintBitsToFloat(cb3[%u][%u]), "
                              "uintBitsToFloat(r%u)));%n",
                              &d, &s, &row, &comp, &a, &consumed) == 5 &&
                       consumed > 0 && buf[consumed] == '\0') {
                assert((row == 11u || row == 12u) && comp < 3u);
                regs[d] = fmaf(regs[s], cb3_cols[row - 11u][comp], regs[a]);
            } else if (sscanf(buf, " r%u = 0x3f000000u;%n", &d, &consumed) == 1 &&
                       consumed > 0 && buf[consumed] == '\0') {
                regs[d] = 0.5f;
            } else if (sscanf(buf,
                              " r%u = floatBitsToUint(fma(uintBitsToFloat(r%u), uintBitsToFloat(0x3f000000u), "
                              "uintBitsToFloat(r%u)));%n",
                              &d, &s, &a, &consumed) == 3 &&
                       consumed > 0 && buf[consumed] == '\0') {
                regs[d] = fmaf(regs[s], 0.5f, regs[a]);
            } else if (sscanf(buf, " c3[%u] = as_f(r%u);%n", &cidx, &s, &consumed) == 2 &&
                       consumed > 0 && buf[consumed] == '\0' && cidx < 3u) {
                c3_out[cidx] = regs[s];
            }
        }
        line = end;
    }
    assert(has_vr_wn_z);
}

static void test_numeric_orthonormal_transform(void) {
    // Both native order (row 11 then 12, in-place r28 clobber) and swapped order (row 12 then 11).
    const char *native_src =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[32]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  r28 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(cb3[11][1]), uintBitsToFloat(r28)));\n"
        "  r25 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][0])));\n"
        "  r1 = floatBitsToUint((uintBitsToFloat(r9) * uintBitsToFloat(cb3[11][2])));\n"
        "  r10 = 0x3f000000u;\n"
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
    const char *swapped_src =
        "#version 460\n"
        "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[16]; };\n"
        "layout(location = 3) out vec4 c3;\n"
        "void main() {\n"
        "  r2 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(cb3[12][0])));\n"
        "  r3 = floatBitsToUint(fma(uintBitsToFloat(r4), uintBitsToFloat(cb3[12][1]), uintBitsToFloat(r6)));\n"
        "  r5 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(cb3[12][2])));\n"
        "  r10 = 0x3f000000u;\n"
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

    ShaderInfo native_info = make_shader(native_src);
    ShaderInfo swapped_info = make_shader(swapped_src);
    bool ok = vr_water_normal_patch(&native_info);
    assert(ok);
    ok = vr_water_normal_patch(&swapped_info);
    assert(ok);

    const float pitches[] = {-0.8f, -0.35f, 0.0f, 0.25f, 0.7f};
    const float yaws[] = {-2.1f, -0.9f, 0.0f, 0.65f, 1.57f, 2.8f};
    const float normals[][3] = {
        {0.0f, 1.0f, 0.0f},
        {0.18f, 0.96f, 0.2144761f},
        {-0.30f, 0.90f, 0.3162278f},
        {0.25f, 0.92f, -0.3018278f},
        {-0.12f, 0.98f, -0.1587451f},
    };

    for (unsigned pi = 0; pi < sizeof pitches / sizeof pitches[0]; ++pi) {
        const float cp = cosf(pitches[pi]), sp = sinf(pitches[pi]);
        for (unsigned yi = 0; yi < sizeof yaws / sizeof yaws[0]; ++yi) {
            const float cy = cosf(yaws[yi]), sy = sinf(yaws[yi]);
            // View rotation V = R_x(pitch) * R_y(yaw) (row-major).
            // BOTW cb3[11..13] stores InvView = V^T, so cb3[11+k].xyz is column k of V.
            const float V[3][3] = {
                { cy,       0.0f, -sy      },
                { sp * sy,  cp,    sp * cy },
                { cp * sy, -sp,    cp * cy },
            };
            float cb3_cols[3][3];
            for (unsigned col = 0; col < 3u; ++col)
                for (unsigned row = 0; row < 3u; ++row)
                    cb3_cols[col][row] = V[row][col];

            for (unsigned ni = 0; ni < sizeof normals / sizeof normals[0]; ++ni) {
                const float nlen = sqrtf(normals[ni][0] * normals[ni][0] +
                                         normals[ni][1] * normals[ni][1] +
                                         normals[ni][2] * normals[ni][2]);
                const float wx = normals[ni][0] / nlen;
                const float wy = normals[ni][1] / nlen;
                const float wz = normals[ni][2] / nlen;

                const float expected[3] = {
                    V[0][0] * wx + V[0][1] * wy + V[0][2] * wz,
                    V[1][0] * wx + V[1][1] * wy + V[1][2] * wz,
                    V[2][0] * wx + V[2][1] * wy + V[2][2] * wz,
                };

                // Native-order patched shader (r9=wx, r23=wy, r28=wz).
                float regs_native[32] = {0};
                regs_native[9] = wx;
                regs_native[23] = wy;
                regs_native[28] = wz;
                float c3_native[3] = {0};
                eval_patched_glsl(native_info.msl, regs_native, cb3_cols, c3_native);
                float out_native[3];
                for (unsigned c = 0; c < 3u; ++c) {
                    assert(c3_native[c] >= -1e-5f && c3_native[c] <= 1.0f + 1e-5f);
                    out_native[c] = c3_native[c] * 2.0f - 1.0f;
                    assert(fabsf(out_native[c] - expected[c]) < 1e-5f);
                }
                const float norm_native = sqrtf(out_native[0] * out_native[0] +
                                                out_native[1] * out_native[1] +
                                                out_native[2] * out_native[2]);
                assert(fabsf(norm_native - 1.0f) < 1e-5f);

                // Swapped-row patched shader (r7=wx, r4=wy, r6=wz).
                float regs_swapped[32] = {0};
                regs_swapped[7] = wx;
                regs_swapped[4] = wy;
                regs_swapped[6] = wz;
                float c3_swapped[3] = {0};
                eval_patched_glsl(swapped_info.msl, regs_swapped, cb3_cols, c3_swapped);
                for (unsigned c = 0; c < 3u; ++c) {
                    const float out_c = c3_swapped[c] * 2.0f - 1.0f;
                    assert(fabsf(out_c - expected[c]) < 1e-5f);
                }
            }
        }
    }

    free(native_info.msl);
    free(swapped_info.msl);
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
    bool ok = vr_water_normal_patch(&info);
    assert(!ok);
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
    ok = vr_water_normal_patch(&info2);
    assert(!ok);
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
    ok = vr_water_normal_patch(&info3);
    assert(!ok);
    assert(info3.msl == orig && strcmp(info3.msl, small_cb3) == 0);
    free(info3.msl);
}

int main(void) {
    test_maxwell_detector_and_hash_gate();
    test_water_normal_patch_native_order();
    test_reordered_and_swapped_rows();
    test_numeric_orthonormal_transform();
    test_rejects_mismatched_contracts();
    puts("vr_water_normal passed");
    return 0;
}
