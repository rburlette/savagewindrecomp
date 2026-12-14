// Part of exec.c / exec_desc.c (D133): records the resolved buffer and range of
// stage 0 and stage 1 dynamic uniform bindings so vr_exec_fast.inc can reuse
// descriptor sets and consecutive draws across per-object dynamic UBO changes.
#pragma once
#include <stdint.h>
#include "exec/internal.h"

VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz);

typedef struct {
    uint16_t mask;
    VkBuffer buf[14];
    VkDeviceSize range[14];
} VrDynUboBindings;

#ifdef SAVAGEWIND_PC_VR
extern VrDynUboBindings vr_last_dyn_ubo[2];
static inline void vr_vs_dyn_clear(int stage) {
    if ((unsigned)stage < 2u) vr_last_dyn_ubo[stage].mask = 0;
}
static inline void vr_vs_dyn_note(int stage, uint32_t binding, VkBuffer buf, VkDeviceSize range) {
    if ((unsigned)stage < 2u && binding >= 3 && binding < 17) {
        const unsigned slot = binding - 3;
        vr_last_dyn_ubo[stage].mask |= (uint16_t)(1u << slot);
        vr_last_dyn_ubo[stage].buf[slot] = buf;
        vr_last_dyn_ubo[stage].range[slot] = range;
    }
}
#else
static inline void vr_vs_dyn_clear(int stage) { (void)stage; }
static inline void vr_vs_dyn_note(int stage, uint32_t binding, VkBuffer buf, VkDeviceSize range) {
    (void)stage; (void)binding; (void)buf; (void)range;
}
#endif
