// PC VR 3D world-space rain ground splashes.
//
// BOTW's native ground rain-splash effect (Pack/Bootup.pack/Effect/GameResident.sesetlist,
// unique 1-to-1 program pair VS 0x009bf435da96414e / FS 0x8f99b3af4a5066f2) draws a single
// camera-facing billboard anchored to base_camera (cb10[4..6]), scrolling a 512x512 speckle
// texture across it and checking the rain shelter heightmap (t2) at the quad's own position.
// In 6DOF stereo VR, looking toward or near that base_camera-anchored quad magnifies the
// 2D speckles into large blurry white blobs with mismatched stereo depth, while looking away
// drops the splashes altogether and silhouette depth jumps trigger floating edge dots.
//
// This patch keeps the native emitter alive/age check, rain intensity (v4.x), colors (v0/v1),
// ambient tint LUT (v5), radial distance fade (cb16[2][3]), and 192x192 rain shelter heightmap
// (t2), but replaces the 2D billboard with a full-screen depth-reconstructed pass that places
// analytically anti-aliased animated raindrop splashes directly on upward-facing 3D world
// surfaces (W.xz), tested per-pixel against t2 at W.xz.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../maxwell/shader.h"
#include "../shader_archive.h"

typedef enum {
    VR_RAIN_SPLASH_NONE = 0,
    VR_RAIN_SPLASH_VERTEX,
    VR_RAIN_SPLASH_FRAGMENT
} VrRainSplashShader;

#define VR_RAIN_SPLASH_VERSION "#version 460\n"
#define VR_RAIN_SPLASH_MARK    "// PC VR 3D world-space rain splashes\n"

static inline VrRainSplashShader vr_rain_splash_identify(const uint8_t *code, size_t binary_size, int stage) {
    if (!code) return VR_RAIN_SPLASH_NONE;
    if (stage == STAGE_VERTEX && binary_size == 4096u &&
        shader_code_hash(code, binary_size, stage, NULL) == UINT64_C(0x009bf435da96414e))
        return VR_RAIN_SPLASH_VERTEX;
    if (stage == STAGE_FRAGMENT && binary_size == 960u &&
        shader_code_hash(code, binary_size, stage, NULL) == UINT64_C(0x8f99b3af4a5066f2))
        return VR_RAIN_SPLASH_FRAGMENT;
    return VR_RAIN_SPLASH_NONE;
}

static inline bool vr_rain_splash_patched(const ShaderInfo *info) {
    const char prefix[] = VR_RAIN_SPLASH_VERSION VR_RAIN_SPLASH_MARK;
    return info && info->msl && !strncmp(info->msl, prefix, sizeof prefix - 1u);
}

static inline bool vr_rain_splash_patch_vertex(ShaderInfo *info) {
    if (info->stage != STAGE_VERTEX || info->mvec || info->rt_cap) return false;
    const char *source = info->msl;
    const size_t version_len = sizeof VR_RAIN_SPLASH_VERSION - 1u;
    if (strncmp(source, VR_RAIN_SPLASH_VERSION, version_len) != 0) return false;

    if (!strstr(source, "cb1[") || !strstr(source, "cb8[") || !strstr(source, "cb10[") ||
        !strstr(source, "uniform sampler2D t0;") || !strstr(source, "out vec4 v2;") ||
        !strstr(source, "out vec4 v3;") || !strstr(source, "out vec4 v5;") || !strstr(source, "out vec4 v6;"))
        return false;

    const char *anchor = "    exited = true;\n  }\n  }\n";
    const char *insert_pos = strstr(source, anchor);
    if (!insert_pos || strstr(insert_pos + 1, anchor)) return false;

    const bool has_depth_minus_one =
        strstr(source, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;") != NULL;
    const bool numeric_attr1 = strstr(source, "in vec4 a1;") != NULL || strstr(source, "as_u(float(a1[") != NULL;
    const char *attr1_w_expr = numeric_attr1 ? "float(a1[3])" : "uintBitsToFloat(uint(a1[3]))";
    const char *clip_near_z = has_depth_minus_one ? "-1.0f" : "0.0f";

    char injected[1600];
    const int injected_len = snprintf(
        injected, sizeof injected,
        "    {\n"
        "      vec2 vr_ndc = vec2(((gl_VertexIndex & 1) != 0) ? 1.0f : -1.0f,\n"
        "                         ((gl_VertexIndex & 2) != 0) ? 1.0f : -1.0f);\n"
        "      gl_Position = vec4(vr_ndc.x, vr_ndc.y, %s, 1.0f);\n"
        "      float vr_screen_u = 0.5f * vr_ndc.x + 0.5f;\n"
        "      float vr_screen_v = 0.5f - 0.5f * vr_ndc.y;\n"
        "      v3 = vec4(vr_screen_u, vr_screen_v, 0.0f, 1.0f);\n"
        "      float vr_proj_00 = uintBitsToFloat(cb8[4][0]);\n"
        "      float vr_proj_02 = uintBitsToFloat(cb8[4][2]);\n"
        "      float vr_proj_11 = uintBitsToFloat(cb8[5][1]);\n"
        "      float vr_proj_12 = uintBitsToFloat(cb8[5][2]);\n"
        "      vec3 vr_ray_view = vec3((vr_ndc.x + vr_proj_02) / vr_proj_00,\n"
        "                              (vr_ndc.y + vr_proj_12) / vr_proj_11,\n"
        "                              -1.0f);\n"
        "      vec3 vr_ray_world = vec3(\n"
        "          dot(uintBitsToFloat(cb8[12].xyz), vr_ray_view),\n"
        "          dot(uintBitsToFloat(cb8[13].xyz), vr_ray_view),\n"
        "          dot(uintBitsToFloat(cb8[14].xyz), vr_ray_view));\n"
        "      v6 = vec4(vr_ray_world, 1.0f);\n"
        "      float vr_age = uintBitsToFloat(cb10[2][0]) - %s;\n"
        "      v2 = vec4(vr_age, 0.0f, 0.0f, 1.0f);\n"
        "      float vr_lut_u = (9.5f - saturate(fma(vr_screen_v, -uintBitsToFloat(cb1[0][3]), 0.85f))) * (1.0f / 12.0f);\n"
        "      v5.xyz = textureLod(t0, vec2(vr_lut_u, 0.0f), 0.0f).rgb;\n"
        "    }\n",
        clip_near_z, attr1_w_expr);
    if (injected_len <= 0 || (size_t)injected_len >= sizeof injected) return false;

    const size_t mark_len = sizeof VR_RAIN_SPLASH_MARK - 1u;
    const size_t source_len = strlen(source);
    const size_t prefix_span = (size_t)(insert_pos - source) - version_len;
    const size_t tail_len = source_len - (size_t)(insert_pos - source);
    char *patched = (char *)malloc(source_len + mark_len + (size_t)injected_len + 1u);
    if (!patched) return false;

    char *output = patched;
    memcpy(output, VR_RAIN_SPLASH_VERSION VR_RAIN_SPLASH_MARK, version_len + mark_len);
    output += version_len + mark_len;
    memcpy(output, source + version_len, prefix_span);
    output += prefix_span;
    memcpy(output, injected, (size_t)injected_len);
    output += injected_len;
    memcpy(output, insert_pos, tail_len + 1u);

    free(info->msl);
    info->msl = patched;
    return true;
}

static inline bool vr_rain_splash_patch_fragment(ShaderInfo *info) {
    if (info->stage != STAGE_FRAGMENT) return false;
    const char *source = info->msl;
    const size_t version_len = sizeof VR_RAIN_SPLASH_VERSION - 1u;
    if (strncmp(source, VR_RAIN_SPLASH_VERSION, version_len) != 0) return false;

    if (!strstr(source, "cb8[") || !strstr(source, "cb9[") || !strstr(source, "cb15[") ||
        !strstr(source, "cb16[") || !strstr(source, "uniform sampler2D t1;") ||
        !strstr(source, "uniform sampler2D t2;") || !strstr(source, "in vec4 v0;") ||
        !strstr(source, "in vec4 v1;") || !strstr(source, "in vec4 v2;") || !strstr(source, "in vec4 v3;") ||
        !strstr(source, "in vec4 v4;") || !strstr(source, "in vec4 v5;") || !strstr(source, "in vec4 v6;") ||
        !strstr(source, "out vec4 c0;"))
        return false;

    const char *main_header = "void main() {\n";
    const char *main_pos = strstr(source, main_header);
    const char *color_write_end = "  c0[3] = as_f(r3);\n";
    const char *epilogue_anchor = main_pos ? strstr(main_pos, color_write_end) : NULL;
    if (!main_pos || !epilogue_anchor) return false;
    const char *epilogue_pos = epilogue_anchor + strlen(color_write_end);

    static const char helper_and_body[] =
        "uint vr_rain_hash(uvec3 key) {\n"
        "  uint state = key.x * 374761393u + key.y * 668265263u + key.z * 2147483647u;\n"
        "  state = (state ^ (state >> 13u)) * 1274126177u;\n"
        "  return state ^ (state >> 16u);\n"
        "}\n"
        "float vr_rain_splash_layer(vec2 world_xz, float time_ticks, float cell_size,\n"
        "                           float cycle_ticks, float pixel_footprint, uint layer_seed) {\n"
        "  vec2 scaled_xz = world_xz / cell_size;\n"
        "  ivec2 cell = ivec2(floor(scaled_xz));\n"
        "  uint cell_seed = vr_rain_hash(uvec3(uint(cell.x), uint(cell.y), layer_seed));\n"
        "  float phase_offset = float(cell_seed & 65535u) * (1.0f / 65536.0f);\n"
        "  float cycle_pos = time_ticks / cycle_ticks + phase_offset;\n"
        "  uint cycle_index = uint(floor(cycle_pos));\n"
        "  float cycle_frac = fract(cycle_pos);\n"
        "  const float active_span = 0.32f;\n"
        "  if (cycle_frac >= active_span) return 0.0f;\n"
        "  float life = cycle_frac / active_span;\n"
        "  uint drop_seed = vr_rain_hash(uvec3(uint(cell.x), uint(cell.y),\n"
        "                                      cycle_index * 747796405u + layer_seed));\n"
        "  float jitter_x = 0.22f + 0.56f * (float(drop_seed & 1023u) * (1.0f / 1023.0f));\n"
        "  float jitter_z = 0.22f + 0.56f * (float((drop_seed >> 10u) & 1023u) * (1.0f / 1023.0f));\n"
        "  float rand_var = float((drop_seed >> 20u) & 1023u) * (1.0f / 1023.0f);\n"
        "  float rand_gain = 0.55f + 0.45f * rand_var;\n"
        "  vec2 local_delta = (fract(scaled_xz) - vec2(jitter_x, jitter_z)) * cell_size;\n"
        "  float dist_m = length(local_delta);\n"
        "  float max_radius = cell_size * (0.085f + 0.035f * rand_var);\n"
        "  float aa_m = clamp(pixel_footprint, 0.004f, 0.032f);\n"
        "  if (dist_m > max_radius + aa_m * 2.0f) return 0.0f;\n"
        "  // Brief soft droplet impact flash (fades before spray crown expands, avoiding bullseye look).\n"
        "  float impact_fade = pow(max(1.0f - life * 3.4f, 0.0f), 1.6f);\n"
        "  float impact_r = 0.011f + aa_m * 0.75f;\n"
        "  float impact_energy = min(1.0f, 0.014f / impact_r);\n"
        "  float impact_hit = (1.0f - smoothstep(0.0f, impact_r, dist_m)) * impact_fade * impact_energy;\n"
        "  // Soft, organically broken splash spray crown (~3-5 cm radius) dissolving into mist.\n"
        "  float crown_r = mix(0.006f, max_radius, sqrt(life));\n"
        "  float crown_half_w = 0.0075f + life * 0.006f + aa_m * 0.70f;\n"
        "  float crown_energy = min(1.0f, 0.012f / crown_half_w);\n"
        "  float angle = atan(local_delta.y, local_delta.x);\n"
        "  float angle_phase = rand_var * 6.2831853f;\n"
        "  float breakup = 0.45f + 0.35f * cos(angle * 5.0f + angle_phase)\n"
        "                        + 0.20f * sin(angle * 8.0f - angle_phase * 1.7f);\n"
        "  float crown_fade = smoothstep(0.14f, 0.34f, life) * pow(1.0f - life, 2.0f);\n"
        "  float crown_ring = 1.0f - smoothstep(0.0f, crown_half_w, abs(dist_m - crown_r));\n"
        "  float crown_hit = crown_ring * crown_ring * crown_fade * crown_energy * breakup;\n"
        "  return max(impact_hit * 0.55f, crown_hit * 0.36f) * rand_gain;\n"
        "}\n"
        "void main() {\n"
        "  vec2 depth_uv = v3.xy;\n"
        "  float depth_norm = texture(t1, depth_uv).r;\n"
        "  float near_plane = uintBitsToFloat(cb8[18][0]);\n"
        "  float depth_span = uintBitsToFloat(cb8[18][3]);\n"
        "  float fade_start = uintBitsToFloat(cb16[2][3]);\n"
        "  float fade_range = fade_start + 5.0f;\n"
        "  float max_dist = fade_start + fade_range;\n"
        "  float linear_z = depth_norm * depth_span + near_plane;\n"
        "  if (depth_norm >= 0.999f || linear_z >= max_dist || v4.x <= 0.001f) {\n"
        "    discard;\n"
        "  }\n"
        "  vec3 ray_world = v6.xyz;\n"
        "  vec3 eye_pos = uintBitsToFloat(cb8[17].xyz);\n"
        "  vec3 world_offset = ray_world * linear_z;\n"
        "  float radial_dist = length(world_offset);\n"
        "  float dist_fade = 1.0f - saturate((radial_dist - fade_start) / max(fade_range, 0.001f));\n"
        "  if (dist_fade <= 0.001f) {\n"
        "    discard;\n"
        "  }\n"
        "  vec3 world_pos = eye_pos + world_offset;\n"
        "  vec2 shelter_uv = vec2(world_pos.x * uintBitsToFloat(cb15[32][2]) - uintBitsToFloat(cb15[32][0]),\n"
        "                         world_pos.z * uintBitsToFloat(cb15[32][2]) - uintBitsToFloat(cb15[32][1]));\n"
        "  float shelter_mask = 1.0f;\n"
        "  if (shelter_uv.x >= 0.0f && shelter_uv.x <= 1.0f &&\n"
        "      shelter_uv.y >= 0.0f && shelter_uv.y <= 1.0f) {\n"
        "    float roof_height = uintBitsToFloat(cb15[32][3]) * (1.0f - texture(t2, shelter_uv).r);\n"
        "    shelter_mask = smoothstep(roof_height - 1.15f, roof_height - 0.35f, world_pos.y);\n"
        "  }\n"
        "  if (shelter_mask <= 0.001f) {\n"
        "    discard;\n"
        "  }\n"
        "  vec2 inv_depth_size = 1.0f / vec2(textureSize(t1, 0));\n"
        "  float depth_l = texture(t1, depth_uv - vec2(inv_depth_size.x, 0.0f)).r;\n"
        "  float depth_r = texture(t1, depth_uv + vec2(inv_depth_size.x, 0.0f)).r;\n"
        "  float depth_u = texture(t1, depth_uv - vec2(0.0f, inv_depth_size.y)).r;\n"
        "  float depth_d = texture(t1, depth_uv + vec2(0.0f, inv_depth_size.y)).r;\n"
        "  bool use_right = abs(depth_r - depth_norm) < abs(depth_l - depth_norm);\n"
        "  bool use_down = abs(depth_d - depth_norm) < abs(depth_u - depth_norm);\n"
        "  float dz_x = (use_right ? (depth_r - depth_norm) : (depth_norm - depth_l)) * depth_span;\n"
        "  float dz_y = (use_down ? (depth_d - depth_norm) : (depth_norm - depth_u)) * depth_span;\n"
        "  if (abs(dz_x) > linear_z * 0.20f || abs(dz_y) > linear_z * 0.20f) {\n"
        "    discard;\n"
        "  }\n"
        "  float z_x = (use_right ? depth_r : depth_l) * depth_span + near_plane;\n"
        "  float z_y = (use_down ? depth_d : depth_u) * depth_span + near_plane;\n"
        "  vec3 cam_right = vec3(uintBitsToFloat(cb8[12][0]), uintBitsToFloat(cb8[13][0]), uintBitsToFloat(cb8[14][0]));\n"
        "  vec3 cam_up = vec3(uintBitsToFloat(cb8[12][1]), uintBitsToFloat(cb8[13][1]), uintBitsToFloat(cb8[14][1]));\n"
        "  vec3 d_ray_u = cam_right * (2.0f * inv_depth_size.x / uintBitsToFloat(cb8[4][0]));\n"
        "  vec3 d_ray_v = cam_up * (-2.0f * inv_depth_size.y / uintBitsToFloat(cb8[5][1]));\n"
        "  vec3 d_world_u = ray_world * dz_x + d_ray_u * z_x;\n"
        "  vec3 d_world_v = ray_world * dz_y + d_ray_v * z_y;\n"
        "  vec3 raw_normal = cross(d_world_v, d_world_u);\n"
        "  float normal_len_sq = dot(raw_normal, raw_normal);\n"
        "  if (normal_len_sq <= 1e-12f) {\n"
        "    discard;\n"
        "  }\n"
        "  float up_dot = raw_normal.y * inversesqrt(normal_len_sq);\n"
        "  float surface_mask = smoothstep(0.45f, 0.80f, up_dot);\n"
        "  if (surface_mask <= 0.001f) {\n"
        "    discard;\n"
        "  }\n"
        "  float pixel_footprint = length(d_world_u) * 1.15f;\n"
        "  float time_ticks = v2.x;\n"
        "  vec2 layer2_xz = vec2(world_pos.x * 0.8f - world_pos.z * 0.6f,\n"
        "                        world_pos.x * 0.6f + world_pos.z * 0.8f);\n"
        "  float splash_val = saturate(\n"
        "      vr_rain_splash_layer(world_pos.xz, time_ticks, 0.42f, 13.0f, pixel_footprint, 1013904223u) +\n"
        "      vr_rain_splash_layer(layer2_xz, time_ticks, 0.33f, 10.0f, pixel_footprint, 2891336453u));\n"
        "  float near_fade = smoothstep(0.35f, 0.90f, radial_dist);\n"
        "  float splash_alpha = saturate(splash_val * v1.a * v4.x * surface_mask *\n"
        "                                shelter_mask * dist_fade * near_fade);\n"
        "  if (splash_alpha <= uintBitsToFloat(cb9[94][2])) {\n"
        "    discard;\n"
        "  }\n"
        "  c0 = vec4(mix(v1.rgb, v0.rgb, splash_val) * v5.rgb, splash_alpha);\n";

    const size_t mark_len = sizeof VR_RAIN_SPLASH_MARK - 1u;
    const size_t header_span = (size_t)(main_pos - source) - version_len;
    const size_t body_len = sizeof helper_and_body - 1u;
    const size_t epilogue_len = strlen(epilogue_pos);
    char *patched = (char *)malloc(version_len + mark_len + header_span + body_len + epilogue_len + 1u);
    if (!patched) return false;

    char *output = patched;
    memcpy(output, VR_RAIN_SPLASH_VERSION VR_RAIN_SPLASH_MARK, version_len + mark_len);
    output += version_len + mark_len;
    memcpy(output, source + version_len, header_span);
    output += header_span;
    memcpy(output, helper_and_body, body_len);
    output += body_len;
    memcpy(output, epilogue_pos, epilogue_len + 1u);

    free(info->msl);
    info->msl = patched;
    return true;
}

static inline bool vr_rain_splash_patch(ShaderInfo *info, VrRainSplashShader shader) {
    if (!info || !info->msl || shader == VR_RAIN_SPLASH_NONE) return false;
    if (vr_rain_splash_patched(info)) return true;
    if (shader == VR_RAIN_SPLASH_VERTEX) return vr_rain_splash_patch_vertex(info);
    if (shader == VR_RAIN_SPLASH_FRAGMENT) return vr_rain_splash_patch_fragment(info);
    return false;
}
