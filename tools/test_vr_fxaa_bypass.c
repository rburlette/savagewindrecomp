// Asset-free fixture for PC VR's 1-tap Console FXAA-off passthrough matcher and ShaderInfo builder.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vr_fxaa_bypass.h"

static int failures;

static void check(bool cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static const char console_fxaa_sample[] =
    "#version 460\n"
    "layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[16]; };\n"
    "layout(std140, set = 1, binding = 18) uniform RScale { vec4 rscale[65]; };\n"
    "layout(set = 1, binding = 32) uniform sampler2D t0;\n"
    "ivec3 tsize0(int l) { return ivec3(textureSize(t0, l), 1); }\n"
    "layout(location = 0) in vec4 v0;\n"
    "layout(location = 0) out vec4 c0;\n"
    "void main() {\n"
    "  uint r3 = floatBitsToUint(v0[0]);\n"
    "  uint r22 = floatBitsToUint(v0[1]);\n"
    "  vec4 a = texture(t0, vec2(0.0) + vec2(0, 1) * rscale[1].xy / vec2(tsize0(0).xy));\n"
    "  vec4 b = texture(t0, vec2(0.0) + vec2(1, 1) * rscale[1].xy / vec2(tsize0(0).xy));\n"
    "  vec4 c = texture(t0, vec2(0.0) + vec2(1, 0) * rscale[1].xy / vec2(tsize0(0).xy));\n"
    "  vec4 d = texture(t0, vec2(0.0) + vec2(0, 0) * rscale[1].xy / vec2(tsize0(0).xy));\n"
    "  vec4 t = texture(t0, vec2(uintBitsToFloat(r3), uintBitsToFloat(r22)));\n"
    "  float th = max(uintBitsToFloat(cb3[3][0]), uintBitsToFloat(cb3[3][1]));\n"
    "  c0 = t + vec4(th * 0.0) + (a + b + c + d) * 0.0;\n"
    "}\n";

static ShaderInfo make_valid_fi(char *src) {
    ShaderInfo fi = {0};
    fi.stage = STAGE_FRAGMENT;
    fi.msl = src;
    fi.cbuf_mask = 1u << 3;
    fi.cbuf_size[3] = 256;
    fi.ntex = 1;
    fi.tex[0].handle_offset = 0x20;
    fi.tex[0].type = TEXTYPE_2D;
    fi.attr_mask = 1u;
    fi.out_mask = 0xFu;
    fi.uses_rscale = true;
    fi.num_insts = 107;
    return fi;
}

int main(void) {
    ShaderKey fkey = {0};
    ShaderInfo fi = make_valid_fi((char *)console_fxaa_sample);

    check(vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &fi, &fkey), "valid Console FXAA matches");

    // Wrong hash (e.g. pause menu quality FXAA) must be rejected.
    check(!vr_fxaa_bypass_matches(UINT64_C(0x0a849327680eee9f), &fi, &fkey), "rejects non-console FXAA hash");

    // Stage/flag rejections.
    ShaderInfo bad = fi;
    bad.stage = STAGE_VERTEX;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects non-fragment stage");

    bad = fi; bad.uses_tint = true;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects uses_tint");

    bad = fi; bad.writes_depth = true;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects writes_depth");

    bad = fi; bad.uses_discard = true;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects uses_discard");

    bad = fi; bad.mvec = true;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects mvec");

    bad = fi; bad.ntex = 2;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects multi-texture");

    bad = fi; bad.tex[0].type = TEXTYPE_2D_ARRAY;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects non-2D sampler");

    bad = fi; bad.out_mask = 0xFFu;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects MRT out_mask");

    ShaderKey bad_key = fkey;
    bad_key.rt_kind[0] = 2;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &fi, &bad_key), "rejects integer rt_kind");

    // Structural GLSL rejections.
    static const char missing_tap[] =
        "#version 460\n"
        "layout(set = 1, binding = 32) uniform sampler2D t0;\n"
        "layout(location = 0) in vec4 v0;\n"
        "layout(location = 0) out vec4 c0;\n"
        "void main() { float x = cb3[3][0] + cb3[3][1] + v0[0] + v0[1];\n"
        "  rscale[1].xy / vec2(tsize0(0).xy); rscale[1].xy / vec2(tsize0(0).xy); rscale[1].xy / vec2(tsize0(0).xy);\n"
        "  c0 = texture(t0, vec2(uintBitsToFloat(0u), uintBitsToFloat(0u))) + vec4(x); }\n";
    bad = fi; bad.msl = (char *)missing_tap;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects <4 offset taps");

    static const char extra_out[] =
        "#version 460\n"
        "layout(set = 1, binding = 32) uniform sampler2D t0;\n"
        "layout(location = 0) in vec4 v0;\n"
        "layout(location = 0) out vec4 c0;\n"
        "layout(location = 1) out vec4 c1;\n"
        "void main() { float x = cb3[3][0] + cb3[3][1] + v0[0] + v0[1];\n"
        "  rscale[1].xy / vec2(tsize0(0).xy); rscale[1].xy / vec2(tsize0(0).xy);\n"
        "  rscale[1].xy / vec2(tsize0(0).xy); rscale[1].xy / vec2(tsize0(0).xy);\n"
        "  c0 = texture(t0, vec2(uintBitsToFloat(0u), uintBitsToFloat(0u))); c1 = vec4(x); }\n";
    bad = fi; bad.msl = (char *)extra_out;
    check(!vr_fxaa_bypass_matches(VR_FXAA_CONSOLE_FS_HASH, &bad, &fkey), "rejects extra color output");

    // Generated source and ShaderInfo contract.
    char *src = vr_fxaa_bypass_source();
    check(src != NULL, "source allocated");
    check(strstr(src, "layout(set = 1, binding = 32) uniform sampler2D t0;") != NULL, "source declares t0 at binding 32");
    check(strstr(src, "layout(location = 0) in vec4 v0;") != NULL, "source declares v0");
    check(strstr(src, "layout(location = 0) out vec4 c0;") != NULL, "source declares c0");
    check(strstr(src, "c0 = texture(t0, v0.xy);") != NULL, "source performs 1-tap lookup");
    check(!strstr(src, "cb3") && !strstr(src, "rscale") && !strstr(src, "tsize0"), "source drops CB3/RScale/tsize0");

    ShaderInfo out = {0};
    check(vr_fxaa_bypass_init_info(&out, &fi, src), "init_info succeeds");
    check(out.stage == STAGE_FRAGMENT && out.msl == src, "out stage and msl set");
    check(out.cbuf_mask == 0 && !out.uses_rscale && !out.uses_tint && !out.uses_gmem, "out drops UBO/rscale/tint/gmem");
    check(out.ntex == 1 && out.tex[0].handle_offset == 0x20 && out.tex[0].type == TEXTYPE_2D, "out preserves tex[0]");
    check(out.attr_mask == 1u && out.out_mask == 0xFu && out.num_insts == 1, "out preserves attr/out masks");

    free(src);
    if (failures) return 1;
    puts("vr_fxaa_bypass: ok");
    return 0;
}
