// PC VR per-eye NVIDIA DLSS / DLAA (implemented in vr_dlss_eye.inc inside dlss.c):
// two independent NGX Super Resolution features (eye 0 left, eye 1 right), kept separate from upstream's flat-scene slot.
#pragma once
#include <stdbool.h>
#include "vk.h"

bool vr_dlss_eye_apply(VkCommandBuffer cb, unsigned eye, TexBackend *color, TexBackend *depth, TexBackend *motion,
                       TexBackend *bias, TexBackend *output, unsigned quality, float jitter_x, float jitter_y,
                       float mv_scale_x, float mv_scale_y, bool reset);
void vr_dlss_eye_shutdown(void);
