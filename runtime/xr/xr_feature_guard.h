#ifndef SAVAGEWIND_XR_FEATURE_GUARD_H
#define SAVAGEWIND_XR_FEATURE_GUARD_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <vulkan/vulkan.h>

// Bounded admission of the actual runtime-forwarded chain. Reject, never silently
// strip required game or runtime features. A runtime retry is checked afresh.
static inline bool xr_vulkan_feature_chain_valid(const VkDeviceCreateInfo *info) {
    if (!info || info->enabledExtensionCount > 256 ||
        (info->enabledExtensionCount && !info->ppEnabledExtensionNames)) return false;
    VkStructureType seen[64];
    unsigned count = 0;
    bool v12 = false, timeline = false, features2 = false;
    for (const VkBaseInStructure *next = info->pNext; next; next = next->pNext) {
        if (count == 64) return false;
        for (unsigned i = 0; i < count; ++i) if (seen[i] == next->sType) return false;
        seen[count++] = next->sType;
        v12 |= next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        timeline |= next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        features2 |= next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    }
    return !(v12 && timeline) && !(features2 && info->pEnabledFeatures);
}

typedef struct {
    VkDeviceCreateInfo info;
    VkPhysicalDeviceFeatures2 f2;
    bool normalized;
    bool dropped_timeline;
    bool merged_enabled_features;
    unsigned dropped_prefix_dups;
} XrVulkanDeviceChain;

static inline void xr_vk_features_or(VkPhysicalDeviceFeatures *dst, const VkPhysicalDeviceFeatures *src) {
    const size_t count = sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32);
    VkBool32 *d = (VkBool32 *)dst;
    const VkBool32 *s = (const VkBool32 *)src;
    for (size_t i = 0; i < count; ++i) d[i] = (d[i] || s[i]) ? VK_TRUE : VK_FALSE;
}

static inline bool xr_vk_bool_slice_subset(const void *sub, const void *sup, size_t first_off, size_t end_off) {
    const size_t count = (end_off - first_off) / sizeof(VkBool32);
    const VkBool32 *a = (const VkBool32 *)((const char *)sub + first_off);
    const VkBool32 *b = (const VkBool32 *)((const char *)sup + first_off);
    for (size_t i = 0; i < count; ++i) if (a[i] && !b[i]) return false;
    return true;
}

// Non-mutating lossless normalization for OpenXR runtimes (e.g. VirtualDesktopXR 1.1.0, Meta Quest Link) that prepend
// redundant timeline/feature structs or set pEnabledFeatures alongside the game's Vulkan 1.3 VkPhysicalDeviceFeatures2
// + VkPhysicalDeviceVulkan12Features chain without retrying on VK_ERROR_INITIALIZATION_FAILED.
// Never mutates caller/runtime structs and never drops an enabled feature bit; still rejects any unresolved conflict.
static inline bool xr_vulkan_feature_chain_normalize(const VkDeviceCreateInfo *in, XrVulkanDeviceChain *out) {
    if (!in || !out) return false;
    memset(out, 0, sizeof *out);
    if (in->enabledExtensionCount > 256 || (in->enabledExtensionCount && !in->ppEnabledExtensionNames)) return false;

    const VkBaseInStructure *nodes[64];
    unsigned n = 0;
    for (const VkBaseInStructure *cur = in->pNext; cur; cur = cur->pNext) {
        if (n == 64) return false;
        for (unsigned j = 0; j < n; ++j) if (nodes[j] == cur) return false;  // cycle
        nodes[n++] = cur;
    }

    out->info = *in;
    if (xr_vulkan_feature_chain_valid(in)) return true;

    int last_f2 = -1, last_v11 = -1, last_v12 = -1, last_v13 = -1, last_tl = -1;
    for (unsigned j = 0; j < n; ++j) {
        switch (nodes[j]->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: last_f2 = (int)j; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: last_v11 = (int)j; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: last_v12 = (int)j; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: last_v13 = (int)j; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: last_tl = (int)j; break;
        default: break;
        }
    }

    bool has_local_f2 = false;
    unsigned i = 0;
    for (; i < n; ++i) {
        const VkBaseInStructure *cur = nodes[i];
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
            const VkPhysicalDeviceTimelineSemaphoreFeatures *tl =
                (const VkPhysicalDeviceTimelineSemaphoreFeatures *)cur;
            if (last_v12 > (int)i) {
                const VkPhysicalDeviceVulkan12Features *v12 =
                    (const VkPhysicalDeviceVulkan12Features *)nodes[last_v12];
                if (!tl->timelineSemaphore || v12->timelineSemaphore) {
                    out->dropped_timeline = true;
                    out->normalized = true;
                    continue;
                }
            } else if (last_tl > (int)i) {
                const VkPhysicalDeviceTimelineSemaphoreFeatures *kept =
                    (const VkPhysicalDeviceTimelineSemaphoreFeatures *)nodes[last_tl];
                if (!tl->timelineSemaphore || kept->timelineSemaphore) {
                    ++out->dropped_prefix_dups;
                    out->normalized = true;
                    continue;
                }
            }
            break;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            const VkPhysicalDeviceFeatures2 *f2 = (const VkPhysicalDeviceFeatures2 *)cur;
            if ((int)i < last_f2) {
                if (!has_local_f2) {
                    out->f2 = *f2;
                    has_local_f2 = true;
                } else {
                    xr_vk_features_or(&out->f2.features, &f2->features);
                }
                ++out->dropped_prefix_dups;
                out->normalized = true;
                continue;
            }
            if ((int)i == last_f2 && (has_local_f2 || in->pEnabledFeatures != NULL)) {
                if (!has_local_f2) {
                    out->f2 = *f2;
                    has_local_f2 = true;
                } else {
                    xr_vk_features_or(&out->f2.features, &f2->features);
                }
                if (in->pEnabledFeatures != NULL) {
                    xr_vk_features_or(&out->f2.features, in->pEnabledFeatures);
                    out->info.pEnabledFeatures = NULL;
                    out->merged_enabled_features = true;
                    out->normalized = true;
                }
                ++i;
                break;
            }
            break;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES && (int)i < last_v11) {
            if (xr_vk_bool_slice_subset(cur, nodes[last_v11],
                                        offsetof(VkPhysicalDeviceVulkan11Features, storageBuffer16BitAccess),
                                        offsetof(VkPhysicalDeviceVulkan11Features, shaderDrawParameters) + sizeof(VkBool32))) {
                ++out->dropped_prefix_dups;
                out->normalized = true;
                continue;
            }
            break;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES && (int)i < last_v12) {
            if (xr_vk_bool_slice_subset(cur, nodes[last_v12],
                                        offsetof(VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge),
                                        offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId) + sizeof(VkBool32))) {
                ++out->dropped_prefix_dups;
                out->normalized = true;
                continue;
            }
            break;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES && (int)i < last_v13) {
            if (xr_vk_bool_slice_subset(cur, nodes[last_v13],
                                        offsetof(VkPhysicalDeviceVulkan13Features, robustImageAccess),
                                        offsetof(VkPhysicalDeviceVulkan13Features, maintenance4) + sizeof(VkBool32))) {
                ++out->dropped_prefix_dups;
                out->normalized = true;
                continue;
            }
            break;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES && last_v13 > (int)i) {
            const VkPhysicalDeviceSynchronization2Features *s2 =
                (const VkPhysicalDeviceSynchronization2Features *)cur;
            const VkPhysicalDeviceVulkan13Features *v13 =
                (const VkPhysicalDeviceVulkan13Features *)nodes[last_v13];
            if (!s2->synchronization2 || v13->synchronization2) {
                ++out->dropped_prefix_dups;
                out->normalized = true;
                continue;
            }
            break;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES && last_v13 > (int)i) {
            const VkPhysicalDeviceDynamicRenderingFeatures *dr =
                (const VkPhysicalDeviceDynamicRenderingFeatures *)cur;
            const VkPhysicalDeviceVulkan13Features *v13 =
                (const VkPhysicalDeviceVulkan13Features *)nodes[last_v13];
            if (!dr->dynamicRendering || v13->dynamicRendering) {
                ++out->dropped_prefix_dups;
                out->normalized = true;
                continue;
            }
            break;
        }
        break;
    }

    const void *suffix = (i < n) ? (const void *)nodes[i] : NULL;
    if (has_local_f2) {
        out->f2.pNext = (void *)suffix;
        out->info.pNext = &out->f2;
    } else {
        out->info.pNext = suffix;
    }
    return xr_vulkan_feature_chain_valid(&out->info);
}
#endif
