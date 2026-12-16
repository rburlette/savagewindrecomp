// Asset-free unit check for PC VR's 32-bit + uvec4 SSBO global-memory translator path (maxwell_gmem_vec32):
// synthesizes minimal Maxwell compute and vertex programs exercising LDG.8/16/32/64/128 and STG.8/16/32/64/128
// and verifies 32-bit uaddCarry address math, uvec4 SSBO declarations, vector GLD2/GLD4/GST2/GST4, sub-word
// uvec4 atomics, translation variant versioning ("v32"), and clean fallbacks when BDA or >=4 GB heaps are active.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shaderc/shaderc.h>

#include "../runtime/nvn/maxwell/shader.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "VR gmem_vec32 check failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void check_glsl_compiles(shaderc_compiler_t comp, const char *src, int stage, const char *label) {
    shaderc_compile_options_t opt = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(opt, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    shaderc_compile_options_set_optimization_level(opt, shaderc_optimization_level_zero);
    const shaderc_shader_kind kind = stage == STAGE_COMPUTE ? shaderc_compute_shader : shaderc_vertex_shader;
    shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, strlen(src), kind, label, "main", opt);
    shaderc_compile_options_release(opt);
    const bool ok = shaderc_result_get_compilation_status(r) == shaderc_compilation_status_success &&
                    shaderc_result_get_length(r) > 0;
    if (!ok) {
        fprintf(stderr, "GLSL compile failed (%s):\n%s\n%s\n", label, shaderc_result_get_error_message(r), src);
    }
    shaderc_result_release(r);
    CHECK(ok);
}

static void append_insns(uint8_t *buf, size_t *pos, const uint64_t *insns, size_t n) {
    // Maxwell code: 0x80-byte header followed by 4-instruction packets (1 control word + 3 instructions).
    // Place EXIT (0xe30000000007000f) at the end; translate.c reads 8-byte words starting at offset 0x80,
    // skipping every 4th word (control word at slot 0 of each 32-byte bundle).
    size_t idx = 0;
    while (idx < n) {
        uint64_t sched = 0x000fc000fe0007e0ull;
        memcpy(buf + *pos, &sched, 8);
        *pos += 8;
        for (int s = 0; s < 3; s++) {
            uint64_t w = idx < n ? insns[idx++] : 0x50b0000000070f00ull;  // NOP
            memcpy(buf + *pos, &w, 8);
            *pos += 8;
        }
    }
}

static uint64_t enc_ldg(int size, bool wide, int rd, int ra, int32_t off) {
    uint64_t w = 0xeed0000000000000ull;
    w |= ((uint64_t)(size & 7)) << 48;
    w |= ((uint64_t)(wide ? 1 : 0)) << 45;
    w |= ((uint64_t)((uint32_t)off & 0xFFFFFFu)) << 20;
    w |= ((uint64_t)(ra & 0xFF)) << 8;
    w |= (uint64_t)(rd & 0xFF);
    w |= 7ull << 16;  // predicate PT (always)
    return w;
}

static uint64_t enc_stg(int size, bool wide, int rd, int ra, int32_t off) {
    return enc_ldg(size, wide, rd, ra, off) | (1ull << 51);
}

int main(void) {
    maxwell_gmem_base = 0x7240000000ull;
    maxwell_gmem_size = 0xd0000000ull;
    maxwell_gmem_snap = true;
    maxwell_gmem_split = false;
    maxwell_gmem_bda = false;
    maxwell_gmem_bda64 = false;
    maxwell_plain_minmax = true;

    // 1. Translation variant string tags "v32" only when single-SSBO <4 GB and vec32 is enabled.
    maxwell_gmem_vec32 = false;
    CHECK(strstr(maxwell_translation_variant(), "v32") == NULL);
    maxwell_gmem_vec32 = true;
    CHECK(strstr(maxwell_translation_variant(), "v32") != NULL);
    maxwell_gmem_bda = true;
    CHECK(strstr(maxwell_translation_variant(), "a32") != NULL);
    CHECK(strstr(maxwell_translation_variant(), "v32") == NULL);
    maxwell_gmem_bda = false;
    maxwell_gmem_size = 0x100000000ull;
    CHECK(strstr(maxwell_translation_variant(), "v32") == NULL);
    maxwell_gmem_size = 0xd0000000ull;

    // 2. Build a Maxwell compute program (compute code starts at offset 0, no 0x80 SPH header)
    //    with LDG.U8/32/64/128 and STG.U8/32/64/128.
    uint8_t code[1024];
    memset(code, 0, sizeof code);
    size_t pos = 0;
    const uint64_t insns[] = {
        enc_ldg(0, true, 0, 10, 0),    // LDG.E.U8  r0, [r10]
        enc_ldg(4, true, 1, 10, 4),    // LDG.E.32  r1, [r10 + 4]
        enc_ldg(5, true, 2, 10, 8),    // LDG.E.64  r2..r3, [r10 + 8]
        enc_ldg(6, true, 4, 10, 16),   // LDG.E.128 r4..r7, [r10 + 16]
        enc_stg(0, true, 0, 12, 0),    // STG.E.U8  [r12], r0
        enc_stg(4, true, 1, 12, 4),    // STG.E.32  [r12 + 4], r1
        enc_stg(5, true, 2, 12, 8),    // STG.E.64  [r12 + 8], r2..r3
        enc_stg(6, true, 4, 12, 16),   // STG.E.128 [r12 + 16], r4..r7
        0xe30000000007000full,         // EXIT
    };
    append_insns(code, &pos, insns, sizeof insns / sizeof insns[0]);

    ShaderKey key = {.glsl = 1};
    ShaderInfo *cs = maxwell_translate(code, pos, STAGE_COMPUTE, &key);
    CHECK(cs != NULL && cs->msl != NULL);
    CHECK(cs->uses_gmem && cs->writes_gmem);
    // Verify uvec4 SSBO declarations for both GMem and compute GSnap.
    CHECK(strstr(cs->msl, "buffer GMem { uvec4 q[]; } gmem_;") != NULL);
    CHECK(strstr(cs->msl, "readonly buffer GSnap { uvec4 q[]; } gsnap_;") != NULL);
    // Verify 32-bit uaddCarry math, single-compare compute load bound (0xd0100000u), and zero 64-bit ga!
    CHECK(strstr(cs->msl, "uint ga = uaddCarry(r10,") != NULL);
    CHECK(strstr(cs->msl, "ga < 0xd0100000u") != NULL);
    CHECK(strstr(cs->msl, "ga < 0xd0000000u") != NULL);
    CHECK(strstr(cs->msl, "uint64_t ga") == NULL);
    // Verify vector GLD2/GLD4/GST2/GST4 and sub-word uvec4 atomics!
    CHECK(strstr(cs->msl, "gv = GLD2(ga >> 2);") != NULL);
    CHECK(strstr(cs->msl, "gv = GLD4(ga >> 2);") != NULL);
    CHECK(strstr(cs->msl, "GST2(ga >> 2, r2, r3);") != NULL);
    CHECK(strstr(cs->msl, "GST4(ga >> 2, uvec4(r4, r5, r6, r7));") != NULL);
    CHECK(strstr(cs->msl, "atomicAnd(gmem_.q[wi >> 2][wi & 3u], gm);") != NULL);
    maxwell_free(cs);

    // 3. Verify read-only vertex shader with GSnap keeps gs_r[4] + uint w[] GSnap while using GMem uvec4 q[].
    uint8_t vs_code[512];
    memset(vs_code, 0, sizeof vs_code);
    size_t vpos = 0x80;
    const uint64_t vs_insns[] = {
        enc_ldg(4, true, 0, 10, 0),
        enc_ldg(6, true, 4, 10, 16),
        0xe30000000007000full,
    };
    append_insns(vs_code, &vpos, vs_insns, sizeof vs_insns / sizeof vs_insns[0]);
    ShaderInfo *vs = maxwell_translate(vs_code, vpos, STAGE_VERTEX, &key);
    CHECK(vs != NULL && vs->msl != NULL);
    CHECK(vs->uses_gmem && !vs->writes_gmem);
    CHECK(strstr(vs->msl, "readonly buffer GMem { uvec4 q[]; } gmem_;") != NULL);
    CHECK(strstr(vs->msl, "readonly buffer GSnap { uvec4 gs_r[4]; uint w[]; } gsnap_;") != NULL);
    CHECK(strstr(vs->msl, "if (gsnap_.gs_r[0].w == 0u) return gmem_.q[i >> 2];") != NULL);
    CHECK(strstr(vs->msl, "uint64_t ga") == NULL);
    maxwell_free(vs);

    // 4. Verify disabling maxwell_gmem_vec32 restores the exact original uint w[] SSBO path.
    maxwell_gmem_vec32 = false;
    ShaderInfo *cs_off = maxwell_translate(code, pos, STAGE_COMPUTE, &key);
    CHECK(cs_off != NULL && cs_off->msl != NULL);
    CHECK(strstr(cs_off->msl, "buffer GMem { uint w[]; } gmem_;") != NULL);
    CHECK(strstr(cs_off->msl, "uint64_t ga =") != NULL);
    maxwell_free(cs_off);

    // 5. Compile the full {v32=0,1} x {snap=0,1} x {read-only,read-write} x {vertex,compute} matrix through shaderc.
    //    Read-only shaders must keep `readonly buffer GMem` and omit write helper `GST2` so GLSL compiles cleanly.
    uint8_t rw_vs_code[1024];
    memset(rw_vs_code, 0, sizeof rw_vs_code);
    size_t rw_vpos = 0x80;
    append_insns(rw_vs_code, &rw_vpos, insns, sizeof insns / sizeof insns[0]);
    shaderc_compiler_t comp = shaderc_compiler_initialize();
    CHECK(comp != NULL);
    for (int v32 = 0; v32 < 2; v32++) {
        for (int snap = 0; snap < 2; snap++) {
            for (int rw = 0; rw < 2; rw++) {
                for (int is_cs = 0; is_cs < 2; is_cs++) {
                    maxwell_gmem_vec32 = v32 != 0;
                    maxwell_gmem_snap = snap != 0;
                    const uint8_t *prog = rw ? (is_cs ? code : rw_vs_code) : (is_cs ? vs_code + 0x80 : vs_code);
                    const size_t psz = rw ? (is_cs ? pos : rw_vpos) : (is_cs ? vpos - 0x80 : vpos);
                    const int stage = is_cs ? STAGE_COMPUTE : STAGE_VERTEX;
                    ShaderInfo *si = maxwell_translate(prog, psz, stage, &key);
                    CHECK(si != NULL && si->msl != NULL && si->uses_gmem && si->writes_gmem == (rw != 0));
                    if (!rw) {
                        CHECK(strstr(si->msl, "readonly buffer GMem") != NULL);
                        CHECK(strstr(si->msl, "void GST2(") == NULL);
                    } else {
                        CHECK(strstr(si->msl, "readonly buffer GMem") == NULL);
                        if (v32) CHECK(strstr(si->msl, "void GST2(") != NULL);
                    }
                    char label[64];
                    snprintf(label, sizeof label, "v32_%d_snap_%d_%s_%s", v32, snap, rw ? "rw" : "ro",
                             is_cs ? "comp" : "vert");
                    check_glsl_compiles(comp, si->msl, stage, label);
                    maxwell_free(si);
                }
            }
        }
    }
    shaderc_compiler_release(comp);

    printf("test_vr_gmem_vec32: %u checks OK\n", checks);
    return 0;
}
