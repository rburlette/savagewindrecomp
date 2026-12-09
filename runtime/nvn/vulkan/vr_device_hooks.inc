// Part of device.c (D133): OpenXR instance/device/queue/shutdown hooks for PC VR.
// Included in device.c so upstream Vulkan setup keeps compact single-line call sites.
#include "../../pc_vr.h"
#include "../../pc_vr_tooling.h"
#include "../../xr/xr_runtime.h"
#include "../../xr/xr_vulkan.h"
#include "vr_mirror.h"
#include "vr_vrs.h"

static void vr_discover_runtime(void) {
    if (pc_vr_enabled() && !xr_runtime_discover())
        FATAL("PC VR OpenXR discovery failed; check Link/runtime availability and the PC VR build\n");
}

static VkResult vr_create_instance(const VkInstanceCreateInfo *create_info, VkInstance *instance) {
    return pc_vr_enabled() ? xr_runtime_create_vulkan_instance(create_info, instance)
                           : vkCreateInstance(create_info, NULL, instance);
}

static VkPhysicalDevice vr_select_physical_device(void) {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    if (!pc_vr_enabled()) return physical;
    if (!xr_runtime_select_vulkan_device(g_vk.inst, &physical))
        FATAL("PC VR runtime did not select a Vulkan GPU\n");
    if (getenv("SAVAGEWIND_GPU"))
        LOG("[pc-vr] SAVAGEWIND_GPU ignored: OpenXR selects the shared graphics device\n");
    return physical;
}

static void vr_enable_device_features(VkPhysicalDeviceFeatures *enabled, const VkPhysicalDeviceFeatures *supported) {
    if (!pc_vr_enabled()) return;
    // Meta's OpenXR runtime xrCreateSession shaders use multisampled storage images; Vulkan 1.3 provides core timelines.
    if (!supported->shaderStorageImageMultisample)
        FATAL("PC VR runtime session requires unsupported shaderStorageImageMultisample\n");
    enabled->shaderStorageImageMultisample = VK_TRUE;
    LOG("[pc-vr] session compatibility shaderStorageImageMultisample supported=1 requested=1; core timeline via Vulkan 1.3\n");
}

#ifdef VK_KHR_fragment_shading_rate
static void vr_setup_vrs(const VkExtensionProperties *ep, uint32_t ne, const char **ext, uint32_t *n_ext,
                         uint32_t max_ext, VkPhysicalDeviceFeatures2 *features,
                         VkPhysicalDeviceFragmentShadingRateFeaturesKHR *vrs_on) {
    g_vk.vrs = false;
    g_vk.vrs_texel_size = (VkExtent2D){0, 0};
    g_vk.vrs_rates_mask = 0;
    const PcVrConfig *cfg = pc_vr_config();
    if (!cfg->enabled || cfg->settings.vrs == PC_VR_VRS_OFF || g_vk.api12) return;
    bool have_ext = false;
    for (uint32_t i = 0; i < ne; ++i)
        if (!strcmp(ep[i].extensionName, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME)) { have_ext = true; break; }
    if (!have_ext) {
        LOG("[pc-vr-vrs] %s requested, but %s is not supported on this GPU\n",
            pc_vr_vrs_names[cfg->settings.vrs], VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
        return;
    }
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR vrs_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 fq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &vrs_have};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &fq);
    if (!vrs_have.attachmentFragmentShadingRate) {
        LOG("[pc-vr-vrs] %s requested, but attachmentFragmentShadingRate is unsupported on this GPU\n",
            pc_vr_vrs_names[cfg->settings.vrs]);
        return;
    }
    VkPhysicalDeviceFragmentShadingRatePropertiesKHR vrs_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 pq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &vrs_props};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &pq);
    uint32_t texel_w = 0, texel_h = 0;
    if (!vr_vrs_choose_texel_size(vrs_props.minFragmentShadingRateAttachmentTexelSize.width,
                                  vrs_props.minFragmentShadingRateAttachmentTexelSize.height,
                                  vrs_props.maxFragmentShadingRateAttachmentTexelSize.width,
                                  vrs_props.maxFragmentShadingRateAttachmentTexelSize.height,
                                  vrs_props.maxFragmentShadingRateAttachmentTexelSizeAspectRatio,
                                  &texel_w, &texel_h)) {
        LOG("[pc-vr-vrs] %s requested, but invalid shading-rate attachment texel limits (%ux%u..%ux%u)\n",
            pc_vr_vrs_names[cfg->settings.vrs],
            vrs_props.minFragmentShadingRateAttachmentTexelSize.width,
            vrs_props.minFragmentShadingRateAttachmentTexelSize.height,
            vrs_props.maxFragmentShadingRateAttachmentTexelSize.width,
            vrs_props.maxFragmentShadingRateAttachmentTexelSize.height);
        return;
    }
    VkFormatProperties fp = {0};
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R8_UINT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR)) {
        LOG("[pc-vr-vrs] %s requested, but R8_UINT lacks FRAGMENT_SHADING_RATE_ATTACHMENT feature\n",
            pc_vr_vrs_names[cfg->settings.vrs]);
        return;
    }
    uint32_t rates_mask = vr_vrs_rate_bit(VR_VRS_RATE_1X1);
    PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR get_rates =
        (PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR)vkGetInstanceProcAddr(
            g_vk.inst, "vkGetPhysicalDeviceFragmentShadingRatesKHR");
    if (get_rates) {
        uint32_t count = 0;
        if (get_rates(g_vk.phys, &count, NULL) == VK_SUCCESS && count > 0) {
            VkPhysicalDeviceFragmentShadingRateKHR rates[32];
            if (count > 32) count = 32;
            for (uint32_t i = 0; i < count; ++i)
                rates[i] = (VkPhysicalDeviceFragmentShadingRateKHR){
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_KHR};
            if (get_rates(g_vk.phys, &count, rates) == VK_SUCCESS) {
                for (uint32_t i = 0; i < count; ++i) {
                    if (rates[i].sampleCounts & VK_SAMPLE_COUNT_1_BIT) {
                        const uint8_t code = vr_vrs_encode_rate(rates[i].fragmentSize.width,
                                                                rates[i].fragmentSize.height);
                        rates_mask |= vr_vrs_rate_bit(code);
                    }
                }
            }
        }
    }
    if (!(rates_mask & vr_vrs_rate_bit(VR_VRS_RATE_2X2))) {
        LOG("[pc-vr-vrs] %s requested, but 2x2 fragment shading rate is unsupported (mask %#x)\n",
            pc_vr_vrs_names[cfg->settings.vrs], rates_mask);
        return;
    }
    if (*n_ext >= max_ext) {
        LOG("[pc-vr-vrs] extension table full; leaving radial VRS off\n");
        return;
    }
    ext[(*n_ext)++] = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
    *vrs_on = (VkPhysicalDeviceFragmentShadingRateFeaturesKHR){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR,
        .pNext = features->pNext,
        .pipelineFragmentShadingRate = vrs_have.pipelineFragmentShadingRate,
        .attachmentFragmentShadingRate = VK_TRUE,
    };
    features->pNext = vrs_on;
    g_vk.vrs = true;
    g_vk.vrs_texel_size = (VkExtent2D){texel_w, texel_h};
    g_vk.vrs_rates_mask = rates_mask;
    LOG("[pc-vr-vrs] radial VRS enabled: mode=%s texel=%ux%u rates=%#x (2x1=%d 1x2=%d 2x2=%d 4x2=%d 2x4=%d)\n",
        pc_vr_vrs_names[cfg->settings.vrs], texel_w, texel_h, rates_mask,
        (rates_mask & vr_vrs_rate_bit(VR_VRS_RATE_2X1)) != 0,
        (rates_mask & vr_vrs_rate_bit(VR_VRS_RATE_1X2)) != 0,
        (rates_mask & vr_vrs_rate_bit(VR_VRS_RATE_2X2)) != 0,
        (rates_mask & vr_vrs_rate_bit(VR_VRS_RATE_4X2)) != 0,
        (rates_mask & vr_vrs_rate_bit(VR_VRS_RATE_2X4)) != 0);
}
#endif

static VkResult vr_create_device_and_bind(const VkDeviceCreateInfo *create_info, uint32_t *xr_queue_index_out,
                                          bool two_desktop_queues) {
    VkDeviceCreateInfo local_info = *create_info;
    VkDeviceQueueCreateInfo queue_info = *create_info->pQueueCreateInfos;
    static const float priorities[3] = {1.0f, 1.0f, 1.0f};
    const uint32_t desktop_queues = two_desktop_queues ? 2u : 1u;
    *xr_queue_index_out = desktop_queues;
    if (pc_vr_enabled()) {
        queue_info.queueCount = desktop_queues + 1u;
        queue_info.pQueuePriorities = priorities;
        local_info.pQueueCreateInfos = &queue_info;
        return xr_runtime_create_vulkan_device(g_vk.phys, &local_info, &g_vk.dev);
    }
    return vkCreateDevice(g_vk.phys, create_info, NULL, &g_vk.dev);
}

static void vr_bind_vulkan_session(uint32_t xr_queue_index) {
    if (pc_vr_enabled() && !xr_runtime_bind_vulkan(g_vk.inst, g_vk.phys, g_vk.dev, g_vk.qfam, xr_queue_index))
        FATAL("PC VR session creation failed on the game's Vulkan device\n");
}

static void vr_exit_after_screenshot(void) {
    xr_runtime_shutdown();
    fflush(stderr);
#ifdef _WIN32
    // Match quick_exit_handler's Windows termination path so background threads do not stall CRT _exit teardown.
    plat_terminate();
#else
    _exit(0);
#endif
}

static void vr_register_exit_handler(void (*handler)(void)) {
    // Khronos' static loader initializes C++ singletons during discovery whose atexit destructors were registered
    // after the early partial-init handler; re-register full shutdown so it runs before loader teardown.
    if (pc_vr_enabled() && atexit(handler) != 0)
        FATAL("could not register PC VR shutdown before loader destruction\n");
}

void vk_vr_present(uint64_t game_present_id);  // exec.c (D048: the PC VR eye images)

static uint64_t vr_present_begin(void) {
    const uint64_t id = pc_vr_present_take_id();
    pc_vr_frame_trace_present_begin(id);
    return id;
}

static void vr_present_offer(uint64_t game_present_id) {
    vk_vr_present(game_present_id);
}

static void vr_present_end(uint64_t game_present_id) {
    pc_vr_frame_trace_present_end(game_present_id);
}
