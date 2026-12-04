// Part of device.c (D133): OpenXR instance/device/queue/shutdown hooks for PC VR.
// Included in device.c so upstream Vulkan setup keeps compact single-line call sites.
#include "../../pc_vr.h"
#include "../../pc_vr_tooling.h"
#include "../../xr/xr_runtime.h"
#include "../../xr/xr_vulkan.h"
#include "vr_mirror.h"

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
