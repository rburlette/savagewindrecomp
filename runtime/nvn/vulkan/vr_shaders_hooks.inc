// Part of shaders.c (D133): PC VR shader translation hooks (field-cloud yaw/range, radial
// shadow/fog depth, 3D world-space rain splashes, and water G-buffer wave-normal transform).
// Included once in shaders.c so upstream translation/cache code stays compact.
#include <stdatomic.h>
#include "../../pc_vr.h"
#include "vr_field_cloud_shader.h"
#include "vr_radial_depth_shader.h"
#include "vr_rain_splash_shader.h"
#include "vr_water_normal_shader.h"

#ifndef VR_FIELD_CLOUD_SHADER_ID
#define VR_FIELD_CLOUD_SHADER_ID __DATE__ " " __TIME__
#endif
#ifndef VR_RADIAL_DEPTH_SHADER_ID
#define VR_RADIAL_DEPTH_SHADER_ID __DATE__ " " __TIME__
#endif
#ifndef VR_RAIN_SPLASH_SHADER_ID
#define VR_RAIN_SPLASH_SHADER_ID __DATE__ " " __TIME__
#endif
#ifndef VR_WATER_NORMAL_SHADER_ID
#define VR_WATER_NORMAL_SHADER_ID __DATE__ " " __TIME__
#endif

static VrFieldCloudShader field_cloud_variant(const uint8_t *code, size_t binary_size, int stage) {
    return stage == STAGE_VERTEX && pc_vr_shader_variants() ? vr_field_cloud_identify(code, binary_size, stage)
                                                            : VR_FIELD_CLOUD_NONE;
}

static unsigned radial_depth_variant(const uint8_t *code, size_t binary_size, int stage) {
    return stage == STAGE_FRAGMENT && pc_vr_shader_variants() ? vr_radial_depth_identify(code, binary_size, stage)
                                                              : 0u;
}

static VrRainSplashShader rain_splash_variant(const uint8_t *code, size_t binary_size, int stage) {
    return pc_vr_shader_variants() ? vr_rain_splash_identify(code, binary_size, stage) : VR_RAIN_SPLASH_NONE;
}

static bool water_normal_variant(const uint8_t *code, size_t binary_size, int stage) {
    static _Atomic int enabled = -1;
    if (stage != STAGE_FRAGMENT || !pc_vr_shader_variants()) return false;
    int on = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (on < 0) {
        on = vr_water_normal_enabled() ? 1 : 0;
        atomic_store_explicit(&enabled, on, memory_order_relaxed);
    }
    return on && vr_water_normal_identify(code, binary_size, stage);
}

static void vr_xlate_hash_extra(const uint8_t *code, size_t binary_size, int stage, uint64_t *hash_value) {
    if (field_cloud_variant(code, binary_size, stage) != VR_FIELD_CLOUD_NONE)
        *hash_value = hash64(*hash_value, VR_FIELD_CLOUD_SHADER_ID, sizeof(VR_FIELD_CLOUD_SHADER_ID) - 1);
    const unsigned radial_flags = radial_depth_variant(code, binary_size, stage);
    if (radial_flags) {
        *hash_value = hash64(*hash_value, VR_RADIAL_DEPTH_SHADER_ID, sizeof(VR_RADIAL_DEPTH_SHADER_ID) - 1);
        *hash_value = hash64(*hash_value, &radial_flags, sizeof radial_flags);
    }
    if (rain_splash_variant(code, binary_size, stage) != VR_RAIN_SPLASH_NONE)
        *hash_value = hash64(*hash_value, VR_RAIN_SPLASH_SHADER_ID, sizeof(VR_RAIN_SPLASH_SHADER_ID) - 1);
    if (water_normal_variant(code, binary_size, stage))
        *hash_value = hash64(*hash_value, VR_WATER_NORMAL_SHADER_ID, sizeof(VR_WATER_NORMAL_SHADER_ID) - 1);
}

static ShaderInfo *translate_stage(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key,
                                   size_t binary_size) {
    ShaderInfo *info = maxwell_translate(code, max_size, stage, key);
    if (info && info->msl) {
        const VrFieldCloudShader cloud = field_cloud_variant(code, binary_size, stage);
        if (cloud != VR_FIELD_CLOUD_NONE && !vr_field_cloud_patch(info, cloud))
            LOG("[pc-vr-field-cloud] could not replace the facing direction in vertex shader %d\n", cloud);
        const unsigned radial_flags = radial_depth_variant(code, binary_size, stage);
        if (radial_flags && !vr_radial_depth_patch(info, radial_flags))
            LOG("[pc-vr-radial-depth] could not apply radial depth edit (flags=0x%x size=%zu)\n",
                radial_flags, binary_size);
        const VrRainSplashShader rain_splash = rain_splash_variant(code, binary_size, stage);
        if (rain_splash != VR_RAIN_SPLASH_NONE && !vr_rain_splash_patch(info, rain_splash))
            LOG("[pc-vr-rain-splash] could not apply 3D world-space rain splash edit (stage=%d size=%zu)\n",
                stage, binary_size);
        if (water_normal_variant(code, binary_size, stage) && !vr_water_normal_patch(info))
            LOG("[pc-vr-water-normal] could not apply water normal edit (size=%zu)\n", binary_size);
    }
    return info;
}
