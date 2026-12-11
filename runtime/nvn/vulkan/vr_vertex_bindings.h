// The immutable part of each dynamic vertex uniform descriptor. Only the byte offset
// is supplied at bind time. Guest uniform slots 0..13 correspond to c3..c16.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

typedef struct {
    uint32_t mask;
    struct { VkBuffer buffer; VkDeviceSize range; } slot[14];
} VrVertexBindings;

static inline void vr_vertex_binding_store(VrVertexBindings *bindings, uint32_t binding, VkDescriptorBufferInfo info) {
    if (binding < 3 || binding > 16) return;
    const unsigned i = binding - 3;
    bindings->mask |= 1u << i;
    bindings->slot[i].buffer = info.buffer;
    bindings->slot[i].range = info.range;
}
