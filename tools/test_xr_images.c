// Asset-free graphics boundary fixture. Fake images/queues only: no driver,
// loader, runtime, headset or game files. Reuse the existing owner fixture.
#include <stdint.h>
#include <SDL3/SDL_timer.h>
static uint64_t target_clock_ns;
static uint64_t image_clock_ns(void) { return target_clock_ns ? target_clock_ns : SDL_GetTicksNS(); }
#define SDL_GetTicksNS image_clock_ns
#define main tracking_fixture_main
#include "test_xr_runtime.c"
#undef main
#undef SDL_GetTicksNS

static struct {
    unsigned creates, destroys, acquires, waits, releases, copies, barriers;
    unsigned submits, fences, fence_asks, retirements, producer_waits, pools, pool_destroys, fence_destroys;
    bool pending_copy[EYE_COPY_SLOTS];
    bool producer_done, unsupported, reset_at_fence, reset_at_release;
    unsigned fail_create, fail_acquire, fail_wait, fail_release, fail_destroy;
    XrResult destroy_error;
    bool wait_always_timeout, wait_hard_error, stop_at_timeout, reset_at_timeout;
    XrSwapchain retry_swapchain;
    VkResult producer_result, submit_result, fence_result;
    VkResult slot_fence_result[EYE_COPY_SLOTS];  // non-zero overrides fence_result per slot
    bool slot_fence_override[EYE_COPY_SLOTS];
    uint32_t expected_width;
    uint32_t expected_hud_width, expected_hud_height;
    VkFormat expected_format;
    XrEyeSnapshot expected_eyes[2];
    const XrEyePanel *expected_panel; // D056: frames must carry its quad instead of the projection
    const XrEyePanel *expected_hud;   // D057: frames carry the projection and this quad over it
    unsigned pair_copies;            // copies recorded for the current pair: left, right, then the HUD's
    // D081 queue: pairs signal timeline 30 at 7 and up; with finished_upto set, those above it have not finished.
    // The pair copied reads images source_base + eye (default 20) and waits for expected_value (default 7).
    uint64_t finished_upto, expected_value;
    uintptr_t source_base;
    uint64_t fence_timeout;  // the timeout of the latest wait on the copy's fence
    unsigned target_retries;
    uint64_t target_timeout, poll_cost_ns;
    bool finish_on_retry;
    unsigned allocated_cmds, created_fences;
    bool allow_async_release;  // true when testing async FIFO release (release allowed before fence signals)
} gpu_mock;

static bool any_pending_copy(void) {
    for (unsigned s = 0; s < EYE_COPY_SLOTS; ++s)
        if (gpu_mock.pending_copy[s]) return true;
    return false;
}

static unsigned slot_of_fence(VkFence fence) {
    const uintptr_t raw = (uintptr_t)fence;
    CHECK(raw >= 60 && raw < 60 + EYE_COPY_SLOTS);
    return (unsigned)(raw - 60);
}

static unsigned slot_of_pool(VkCommandPool pool) {
    const uintptr_t raw = (uintptr_t)pool;
    CHECK(raw >= 40 && raw < 40 + EYE_COPY_SLOTS);
    return (unsigned)(raw - 40);
}

static unsigned slot_of_command(VkCommandBuffer command) {
    const uintptr_t raw = (uintptr_t)command;
    CHECK(raw >= 50 && raw < 50 + EYE_COPY_SLOTS);
    return (unsigned)(raw - 50);
}

static VKAPI_ATTR VkResult VKAPI_CALL image_wait_sem(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
    const uint64_t max_retry = eye_async_copy_on() ? 2000000 : 1000000;
    const bool target_retry = timeout > 0 && timeout <= max_retry && xr_target_refresh_enabled;
    CHECK(device == eye_gpu.device && (timeout == EYE_GPU_WAIT_NS || timeout == 0 || target_retry));
    CHECK(info->semaphoreCount == 1 && info->pSemaphores[0] == (VkSemaphore)(uintptr_t)30 && info->pValues[0] >= 7);
    ++gpu_mock.producer_waits;
    VkResult result = gpu_mock.finished_upto && info->pValues[0] > gpu_mock.finished_upto ? VK_TIMEOUT : gpu_mock.producer_result;
    if (target_clock_ns && !timeout) target_clock_ns += gpu_mock.poll_cost_ns;
    if (target_retry) {
        ++gpu_mock.target_retries;
        gpu_mock.target_timeout = timeout;
        if (gpu_mock.finish_on_retry) result = VK_SUCCESS;
    }
    gpu_mock.producer_done = result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
    return result;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_create_pool(VkDevice device, const VkCommandPoolCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkCommandPool *pool) {
    (void)allocator;
    CHECK(device == eye_gpu.device && info->queueFamilyIndex == 4);
    const unsigned idx = gpu_mock.pools % EYE_COPY_SLOTS;
    ++gpu_mock.pools; *pool = (VkCommandPool)(uintptr_t)(40 + idx); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL image_destroy_pool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *allocator) {
    (void)device; (void)allocator;
    CHECK(!gpu_mock.pending_copy[slot_of_pool(pool)]); ++gpu_mock.pool_destroys;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_allocate(VkDevice device, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *command) {
    (void)device;
    CHECK(info->commandBufferCount == 1 && info->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY);
    const unsigned idx = slot_of_pool(info->commandPool);
    ++gpu_mock.allocated_cmds;
    *command = (VkCommandBuffer)(uintptr_t)(50 + idx); return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_create_fence(VkDevice device, const VkFenceCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkFence *fence) {
    (void)device; (void)allocator;
    CHECK(info->flags == 0);
    const unsigned idx = gpu_mock.created_fences % EYE_COPY_SLOTS;
    ++gpu_mock.created_fences;
    *fence = (VkFence)(uintptr_t)(60 + idx); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL image_destroy_fence(VkDevice device, VkFence fence, const VkAllocationCallbacks *allocator) {
    (void)device; (void)allocator;
    CHECK(!gpu_mock.pending_copy[slot_of_fence(fence)]); ++gpu_mock.fence_destroys;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_wait_fence(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout) {
    (void)device;
    // (the owner's one bounded wait for a copy, the longer one of a retirement, or 0: asking about a copy already late)
    CHECK(count == 1 && all &&
          (timeout == EYE_COPY_WAIT_NS || timeout == EYE_GPU_WAIT_NS || timeout == 0));
    const unsigned slot = slot_of_fence(*fences);
    CHECK(gpu_mock.pending_copy[slot]);
    gpu_mock.fence_timeout = timeout;
    ++gpu_mock.fences;
    gpu_mock.fence_asks += !timeout;
    if (gpu_mock.reset_at_fence) xr_runtime_reset_game();
    const VkResult res = gpu_mock.slot_fence_override[slot] ? gpu_mock.slot_fence_result[slot] : gpu_mock.fence_result;
    if (res == VK_SUCCESS || res == VK_ERROR_DEVICE_LOST) gpu_mock.pending_copy[slot] = false;
    return res;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_reset_fence(VkDevice device, uint32_t count, const VkFence *fences) {
    (void)device;
    const unsigned slot = slot_of_fence(*fences);
    CHECK(count == 1 && !gpu_mock.pending_copy[slot]); return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_reset_pool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags) {
    (void)device; (void)flags;
    const unsigned slot = slot_of_pool(pool);
    CHECK(!gpu_mock.pending_copy[slot]); return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_begin(VkCommandBuffer command, const VkCommandBufferBeginInfo *info) {
    const unsigned slot = slot_of_command(command);
    CHECK(command == eye_gpu.copy_slots[slot].command && info->flags == VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    gpu_mock.pair_copies = 0;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_end(VkCommandBuffer command) {
    const unsigned slot = slot_of_command(command);
    CHECK(command == eye_gpu.copy_slots[slot].command); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL image_barrier(VkCommandBuffer command, VkPipelineStageFlags src, VkPipelineStageFlags dst,
        VkDependencyFlags dep, uint32_t memory_count, const VkMemoryBarrier *memory, uint32_t buffer_count,
        const VkBufferMemoryBarrier *buffer, uint32_t image_count, const VkImageMemoryBarrier *barriers) {
    (void)command; (void)dep; (void)memory; (void)buffer;
    CHECK(!memory_count && !buffer_count && image_count >= 1 && image_count <= 3);
    for (uint32_t i = 0; i < image_count; ++i) {
        const VkImageMemoryBarrier *barrier = &barriers[i];
        CHECK(barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && barrier->dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
        CHECK(barrier->subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && barrier->subresourceRange.levelCount == 1 &&
              barrier->subresourceRange.layerCount == 1);
        CHECK(barrier->image == (VkImage)(uintptr_t)100 || barrier->image == (VkImage)(uintptr_t)101 ||
              (eye_gpu.eyes[2].handle && barrier->image == (VkImage)(uintptr_t)102));
        if (!(gpu_mock.barriers % 2)) {
            CHECK(src == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT && dst == VK_PIPELINE_STAGE_TRANSFER_BIT);
            CHECK(barrier->oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && barrier->newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            CHECK(barrier->dstAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
        } else {
            CHECK(src == VK_PIPELINE_STAGE_TRANSFER_BIT && dst == VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            CHECK(barrier->oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && barrier->newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            CHECK(barrier->srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
        }
    }
    ++gpu_mock.barriers;
}
static VKAPI_ATTR void VKAPI_CALL image_copy(VkCommandBuffer command, VkImage source, VkImageLayout source_layout,
        VkImage destination, VkImageLayout destination_layout, uint32_t count, const VkImageCopy *regions) {
    (void)command;
    // In order: left, right, then 2: the HUD image, 22, into its swapchain's 102.
    const unsigned eye = (unsigned)((uintptr_t)destination - 100);
    CHECK(eye < 3 && eye >= gpu_mock.pair_copies && (eye < 2 || eye_gpu.eyes[2].handle));
    gpu_mock.pair_copies = eye + 1;
    CHECK(source == (VkImage)((gpu_mock.source_base ? gpu_mock.source_base : 20) + eye));
    CHECK(source_layout == VK_IMAGE_LAYOUT_GENERAL && destination_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const uint32_t expected_w = eye == 2 ? gpu_mock.expected_hud_width : gpu_mock.expected_width;
    const uint32_t expected_h = eye == 2 ? gpu_mock.expected_hud_height : 900;
    CHECK(count == 1 && regions->extent.width == expected_w && regions->extent.height == expected_h && regions->extent.depth == 1);
    CHECK(regions->srcSubresource.mipLevel == 0 && regions->srcSubresource.baseArrayLayer == 0 && regions->srcSubresource.layerCount == 1);
    ++gpu_mock.copies;
}
static VKAPI_ATTR VkResult VKAPI_CALL image_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence) {
    const unsigned slot = slot_of_fence(fence);
    CHECK(queue == xr.queue && count == 1 && fence == eye_gpu.copy_slots[slot].fence && !gpu_mock.pending_copy[slot]);
    CHECK(gpu_mock.producer_done && info->commandBufferCount == 1 && info->pCommandBuffers[0] == eye_gpu.copy_slots[slot].command);
    CHECK(info->waitSemaphoreCount == 1 && info->pWaitSemaphores[0] == (VkSemaphore)(uintptr_t)30);
    CHECK(info->pWaitDstStageMask[0] == VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkTimelineSemaphoreSubmitInfo *timeline = info->pNext;
    CHECK(timeline && timeline->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO &&
          timeline->waitSemaphoreValueCount == 1 &&
          timeline->pWaitSemaphoreValues[0] == (gpu_mock.expected_value ? gpu_mock.expected_value : 7));
    ++gpu_mock.submits;
    if (gpu_mock.submit_result == VK_SUCCESS) gpu_mock.pending_copy[slot] = true;
    return gpu_mock.submit_result;
}

static PFN_vkVoidFunction image_proc(VkDevice device, const char *name) {
    CHECK(device == (VkDevice)(uintptr_t)10);
#define PROC(name_, fn_) if (!strcmp(name, "vk" #name_)) return (PFN_vkVoidFunction)fn_
    PROC(WaitSemaphores, image_wait_sem); PROC(CreateCommandPool, image_create_pool);
    PROC(DestroyCommandPool, image_destroy_pool); PROC(AllocateCommandBuffers, image_allocate);
    PROC(CreateFence, image_create_fence); PROC(DestroyFence, image_destroy_fence);
    PROC(WaitForFences, image_wait_fence); PROC(ResetFences, image_reset_fence); PROC(ResetCommandPool, image_reset_pool);
    PROC(BeginCommandBuffer, image_begin); PROC(EndCommandBuffer, image_end);
    PROC(CmdPipelineBarrier, image_barrier); PROC(CmdCopyImage, image_copy); PROC(QueueSubmit, image_submit);
#undef PROC
    return NULL;
}

static XrResult XRAPI_CALL image_formats(XrSession session, uint32_t capacity, uint32_t *count, int64_t *formats) {
    CHECK(session == xr.session);
    *count = 1;
    if (capacity) {
        CHECK(capacity == *count);
        formats[0] = gpu_mock.unsupported ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_SRGB;
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL image_create(XrSession session, const XrSwapchainCreateInfo *info, XrSwapchain *swapchain) {
    const bool is_hud = eye_gpu.eyes[0].handle && eye_gpu.eyes[1].handle;
    const uint32_t expected_w = is_hud ? gpu_mock.expected_hud_width : gpu_mock.expected_width;
    const uint32_t expected_h = is_hud ? gpu_mock.expected_hud_height : 900;
    CHECK(session == xr.session && info->width == expected_w && info->height == expected_h);
    CHECK(info->format == gpu_mock.expected_format && info->sampleCount == 1 && info->arraySize == 1 &&
          info->faceCount == 1 && info->mipCount == 1);
    CHECK(info->usageFlags == (XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT));
    ++gpu_mock.creates;
    if (gpu_mock.creates == gpu_mock.fail_create) return XR_ERROR_RUNTIME_FAILURE;
    // 50 and 51 for the eyes, 52 for the HUD's: the first slot without a handle yet.
    *swapchain = (XrSwapchain)(uintptr_t)(!eye_gpu.eyes[0].handle ? 50 : !eye_gpu.eyes[1].handle ? 51 : 52);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL image_destroy(XrSwapchain swapchain) {
    CHECK(swapchain && !any_pending_copy() && atomic_load(&mock.destroy_sessions) == 0);
    ++gpu_mock.destroys;
    return gpu_mock.destroys == gpu_mock.fail_destroy ?
        (gpu_mock.destroy_error ? gpu_mock.destroy_error : XR_ERROR_RUNTIME_FAILURE) : XR_SUCCESS;
}
static XrResult XRAPI_CALL image_enumerate(XrSwapchain swapchain, uint32_t capacity, uint32_t *count, XrSwapchainImageBaseHeader *images) {
    *count = 1;
    if (capacity) {
        CHECK(capacity == 1 && images[0].type == XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR);
        ((XrSwapchainImageVulkanKHR *)images)[0].image = (VkImage)(uintptr_t)(100 + ((uintptr_t)swapchain - 50));
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL image_acquire(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo *info, uint32_t *index) {
    (void)swapchain;
    CHECK(info->type == XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
    ++gpu_mock.acquires; *index = 0;
    return gpu_mock.acquires == gpu_mock.fail_acquire ? XR_ERROR_RUNTIME_FAILURE : XR_SUCCESS;
}
static XrResult XRAPI_CALL image_wait(XrSwapchain swapchain, const XrSwapchainImageWaitInfo *info) {
    CHECK(info->timeout == (XrDuration)EYE_GPU_WAIT_NS);
    ++gpu_mock.waits;
    if (gpu_mock.retry_swapchain) {
        CHECK(swapchain == gpu_mock.retry_swapchain); // no new acquire between waits
        gpu_mock.retry_swapchain = XR_NULL_HANDLE;
    }
    if (gpu_mock.wait_hard_error) return XR_ERROR_RUNTIME_FAILURE;
    if (gpu_mock.wait_always_timeout || gpu_mock.waits == gpu_mock.fail_wait) {
        CHECK(!gpu_mock.copies && !gpu_mock.releases);
        gpu_mock.retry_swapchain = swapchain;
        if (gpu_mock.stop_at_timeout) atomic_store(&stop_requested, true);
        if (gpu_mock.reset_at_timeout) xr_runtime_reset_game();
        return XR_TIMEOUT_EXPIRED;
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL image_release(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo *info) {
    (void)swapchain;
    CHECK(info->type == XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
    if (!gpu_mock.allow_async_release) CHECK(!any_pending_copy() && gpu_mock.fences > 0);
    ++gpu_mock.releases;
    if (gpu_mock.reset_at_release && !(gpu_mock.releases % 2)) xr_runtime_reset_game();
    return gpu_mock.releases == gpu_mock.fail_release ? XR_ERROR_RUNTIME_FAILURE : XR_SUCCESS;
}
static void image_retire(void *context) {
    if (!gpu_mock.allow_async_release) CHECK(!any_pending_copy());
    CHECK(context == &gpu_mock && gpu_mock.producer_done);
    ++gpu_mock.retirements;
}
static void image_inspect_end(const XrFrameEndInfo *info) {
    if (!info->layerCount) return;
    CHECK(pthread_mutex_trylock(&eye_submission_lock) != 0);
    CHECK(info->layerCount == (gpu_mock.expected_hud ? 2u : 1u) && gpu_mock.releases >= 2);
    if (!gpu_mock.allow_async_release) CHECK(gpu_mock.retirements >= 1);
    if (gpu_mock.expected_panel || gpu_mock.expected_hud) {
        // A menu panel alone, or the HUD's quad over the projection (checked below), blended by its alpha.
        const bool hud = gpu_mock.expected_hud != NULL;
        const XrEyePanel *panel = hud ? gpu_mock.expected_hud : gpu_mock.expected_panel;
        const XrCompositionLayerQuad *quad = (const XrCompositionLayerQuad *)info->layers[hud ? 1 : 0];
        CHECK(quad->type == XR_TYPE_COMPOSITION_LAYER_QUAD && quad->space == xr.local &&
              quad->layerFlags == (hud ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0));
        // One image for both eyes.
        CHECK(quad->eyeVisibility == XR_EYE_VISIBILITY_BOTH);
        CHECK(quad->subImage.swapchain == eye_gpu.eyes[hud ? 2 : panel->eye].handle && quad->subImage.imageArrayIndex == 0);
        CHECK(quad->subImage.swapchain != XR_NULL_HANDLE);
        CHECK(quad->subImage.imageRect.offset.x == panel->rect[0] && quad->subImage.imageRect.offset.y == panel->rect[1]);
        CHECK(quad->subImage.imageRect.extent.width == panel->rect[2] && quad->subImage.imageRect.extent.height == panel->rect[3]);
        // World-locked: the panel's pose, not any eye pose.
        CHECK(quad->pose.position.x == panel->position_xyz[0] && quad->pose.position.z == panel->position_xyz[2]);
        CHECK(quad->pose.orientation.y == panel->orientation_xyzw[1] && quad->pose.orientation.w == panel->orientation_xyzw[3]);
        CHECK(quad->size.width == panel->width_m && quad->size.height == panel->height_m);
        if (!hud) return;
    }
    const XrCompositionLayerProjection *layer = (const XrCompositionLayerProjection *)info->layers[0];
    CHECK(layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && layer->space == xr.local && layer->viewCount == 2);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(layer->views[i].subImage.swapchain == eye_gpu.eyes[i].handle);
        CHECK(layer->views[i].subImage.imageRect.extent.width == (int32_t)gpu_mock.expected_width);
        CHECK(layer->views[i].subImage.imageRect.offset.x == 0 && layer->views[i].subImage.imageArrayIndex == 0);
        // Current locate is deliberately shifted. Layers must describe the
        // native views that rendered these pixels, not the newer locate call.
        CHECK(layer->views[i].pose.position.x == gpu_mock.expected_eyes[i].position_xyz[0]);
        CHECK(layer->views[i].pose.orientation.w == gpu_mock.expected_eyes[i].orientation_xyzw[3]);
        CHECK(layer->views[i].fov.angleLeft == gpu_mock.expected_eyes[i].fov_left_right_up_down[0]);
        CHECK(layer->views[i].pose.position.y == gpu_mock.expected_eyes[i].position_xyz[1] &&
              layer->views[i].pose.position.z == gpu_mock.expected_eyes[i].position_xyz[2]);
        CHECK(layer->views[i].pose.orientation.x == gpu_mock.expected_eyes[i].orientation_xyzw[0] &&
              layer->views[i].pose.orientation.y == gpu_mock.expected_eyes[i].orientation_xyzw[1] &&
              layer->views[i].pose.orientation.z == gpu_mock.expected_eyes[i].orientation_xyzw[2]);
        CHECK(layer->views[i].fov.angleRight == gpu_mock.expected_eyes[i].fov_left_right_up_down[1] &&
              layer->views[i].fov.angleUp == gpu_mock.expected_eyes[i].fov_left_right_up_down[2] &&
              layer->views[i].fov.angleDown == gpu_mock.expected_eyes[i].fov_left_right_up_down[3]);
    }
}

static XrOwnedEyePair image_prepare(void) {
    prepare();
    memset(&gpu_mock, 0, sizeof gpu_mock);
    gpu_mock.allow_async_release = !eye_force_sync_copy;
    gpu_mock.expected_width = 800;
    gpu_mock.expected_hud_width = 640;
    gpu_mock.expected_hud_height = 360;
    gpu_mock.expected_format = VK_FORMAT_R8G8B8A8_SRGB;
    test_device_proc = image_proc;
    CHECK(eye_gpu_bind((VkDevice)(uintptr_t)10, 4));
    xr.EnumerateSwapchainFormats = image_formats; xr.CreateSwapchain = image_create; xr.DestroySwapchain = image_destroy;
    xr.EnumerateSwapchainImages = image_enumerate; xr.AcquireSwapchainImage = image_acquire;
    xr.WaitSwapchainImage = image_wait; xr.ReleaseSwapchainImage = image_release;
    mock.view_flags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
        XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    // SDL's clock starts at its first read; a zero publication time is invalid.
    (void)xr_runtime_pose_clock_ns();
    SDL_Delay(1);
    tracking_frame(1);
    eye_images_enabled = true;  // (the PC VR play configuration: offers are refused without it)
    XrOwnedEyePair pair = {.images = {(VkImage)(uintptr_t)20, (VkImage)(uintptr_t)21}, .format = VK_FORMAT_R8G8B8A8_SRGB,
        .width = 800, .height = 900, .ready_timeline = (VkSemaphore)(uintptr_t)30, .ready_value = 7,
        .game_present_id = 2, .release = image_retire, .context = &gpu_mock};
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID && pair.render_pose.native_views_valid);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    mock.eye_shift = 1;
    ++mock.predicted;
    test_end_inspect = image_inspect_end;
    return pair;
}

static void image_close(void) {
    // Avoid the worker's exit request in this direct-owner fixture.
    xr.running = false;
    xr_runtime_shutdown();
    eye_images_enabled = false;
    CHECK(!eye_gpu.device && !eye_gpu.current_valid && !eye_gpu.pending_count);
    CHECK(gpu_mock.pool_destroys == gpu_mock.pools && !any_pending_copy());
}

// Each offered pose has a distinct publication time so the retained projection identifies the actual pixels
// submitted on each refresh, including while a newer copy is in flight.
enum { TARGET_PERIOD_NS = 11111111 };
static uint64_t target_pose_origin;

static void target_offer(XrOwnedEyePair *pair, uint64_t present) {
    pair->game_present_id = present;
    pair->render_pose.published_monotonic_ns = target_pose_origin + present;
    CHECK(xr_runtime_offer_eye_pair(pair));
}

static void target_frame(unsigned periods, uint64_t expected_present) {
    mock.predicted += (XrDuration)periods * TARGET_PERIOD_NS;
    target_clock_ns += (uint64_t)periods * TARGET_PERIOD_NS;
    tracking_frame(0);
    if (expected_present)
        CHECK(eye_gpu.layer_valid && eye_gpu.layer_published_ns == target_pose_origin + expected_present);
}

static XrOwnedEyePair target_seed(void) {
    XrOwnedEyePair pair = image_prepare();
    xr_target_refresh_enabled = true;
    target_clock_ns = SDL_GetTicksNS();
    target_pose_origin = target_clock_ns - 100;
    mock.expected_layers = 1;
    target_offer(&pair, 2);
    target_frame(1, 2);
    target_frame(1, 2);
    target_offer(&pair, 3);
    target_frame(1, 3);
    CHECK(gpu_mock.retirements == (eye_force_sync_copy ? 2u : 1u) && !gpu_mock.target_retries);
    return pair;
}

static void target_close(void) {
    image_close();
    xr_target_refresh_enabled = false;
    target_clock_ns = 0;
}

static void test_target_refresh(void) {
    XrOwnedEyePair pair = target_seed();
    target_offer(&pair, 4);
    target_frame(1, 3); // one refresh early, retain the stereo layer and the owned source
    CHECK(gpu_mock.retirements == 2 && gpu_mock.acquires == 4 && gpu_mock.releases == 4);
    target_frame(1, 4);
    target_offer(&pair, 5);
    target_frame(1, 5); // second consecutive early arrival advances the phase
    target_frame(1, 5);
    CHECK(gpu_mock.retirements == 4 && !gpu_mock.target_retries);

    // Exactly due. The normal poll used 0.25 ms of the 1 ms allowance from the owner's wake.
    gpu_mock.producer_result = VK_TIMEOUT;
    gpu_mock.finish_on_retry = true;
    gpu_mock.poll_cost_ns = 250000;
    target_offer(&pair, 6);
    target_frame(1, 6);
    CHECK(gpu_mock.target_retries == 1 && gpu_mock.target_timeout > 0 && gpu_mock.target_timeout <= 750000);

    // Before target and after target only poll. Missing one target leaves the following image's target in place.
    gpu_mock.finish_on_retry = false;
    target_offer(&pair, 7);
    target_frame(1, 6);
    CHECK(gpu_mock.target_retries == 1);
    target_frame(1, 6);
    CHECK(gpu_mock.target_retries == 2 && gpu_mock.retirements == 5);
    gpu_mock.producer_result = VK_SUCCESS;
    target_frame(1, 7);
    target_offer(&pair, 8);
    target_frame(1, 8);
    CHECK(gpu_mock.retirements == 7 && gpu_mock.target_retries == 2);

    target_frame(1, 8);
    gpu_mock.producer_result = VK_TIMEOUT;
    gpu_mock.poll_cost_ns = 1200000; // owner's budget already exhausted on the target refresh
    target_offer(&pair, 9);
    target_frame(1, 8);
    CHECK(gpu_mock.target_retries == 2);
    gpu_mock.producer_result = VK_SUCCESS;
    target_frame(1, 9);
    gpu_mock.fence_result = VK_TIMEOUT;
    target_offer(&pair, 10);
    target_frame(1, 9); // the projection stays with its old pose while the new swapchains remain acquired
    CHECK(eye_gpu.copy_pending && gpu_mock.releases + 2 == gpu_mock.acquires && gpu_mock.retirements == 8);
    gpu_mock.fence_result = VK_SUCCESS;
    target_frame(1, 10);
    CHECK(!eye_gpu.copy_pending && gpu_mock.acquires == gpu_mock.releases && gpu_mock.retirements == 9);
    target_close();
}

static void test_target_refresh_transitions(void) {
    XrOwnedEyePair pair = target_seed();
    XrOwnedEyePair panel = pair;
    panel.anchored = true;
    panel.panel = (XrEyePanel){.valid = true, .eye = 1, .rect = {100, 200, 600, 340},
        .position_xyz = {0, 0, -1.5f}, .orientation_xyzw = {0, 0, 0, 1}, .width_m = 2.5f, .height_m = 1.4f};
    gpu_mock.expected_panel = &panel.panel;
    target_offer(&panel, 4);
    target_frame(1, 4); // panel bypasses an old world target
    gpu_mock.expected_panel = NULL;
    target_offer(&pair, 5);
    target_frame(1, 5); // first world image reseeds immediately
    target_frame(1, 5);
    target_offer(&pair, 6);
    target_frame(1, 6);
    target_offer(&pair, 7);
    target_frame(1, 6);
    target_frame(2, 7); // a skipped physical refresh ends the old cadence
    target_offer(&pair, 8);
    target_frame(1, 8);
    CHECK(gpu_mock.retirements == (eye_force_sync_copy ? 7u : 6u) && !gpu_mock.target_retries);
    target_frame(1, 8);
    target_offer(&pair, 9);
    target_frame(1, 9);
    target_offer(&pair, 10);
    target_frame(1, 9);
    xr_runtime_reset_game();
    mock.expected_layers = 0;
    target_frame(1, 0);
    CHECK(!eye_gpu.layer_valid && !eye_gpu.current_valid && gpu_mock.retirements == 9);
    target_close();
}

static void test_runtime_queue_completion_images(void) {
    XrOwnedEyePair pair = image_prepare();
    xr.runtime_queue_completion = true;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(2);
    CHECK(eye_gpu.submitted == 1 && atomic_load(&mock.queue_idles) == 1 && xr.queue_completion_waits == 1 &&
        !xr.queue_completion_zero_layers);
    const unsigned copies = gpu_mock.copies;
    ++mock.predicted;
    tracking_frame(0); // Reproject the retained image, without offering/copying another pair.
    CHECK(eye_gpu.submitted == 2 && gpu_mock.copies == copies && xr.queue_completion_waits == 2 &&
        atomic_load(&mock.queue_idles) == 2 && !xr.queue_completion_zero_layers);
    mock.no_render = true; mock.expected_layers = 0;
    tracking_frame(3);
    CHECK(xr.queue_completion_waits == 3 && xr.queue_completion_zero_layers == 1 &&
        atomic_load(&mock.queue_idles) == 3 && !xr.terminal);
    image_close();
}

static void test_display_only_owned_pose(void) {
    XrOwnedEyePair pair = image_prepare();
    xr.display_rate_tracking = true;
    mock.rich_views = true;
    tracking_frame(0);
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID && !pair.render_pose.game_present_id);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    const XrPoseSnapshot retained = pair.render_pose;
    mock.eye_shift = 2;
    mock.rich_views = false; // Every pose/FOV member now differs from the retained render sample.
    xr.runtime_queue_completion = true;
    CHECK(pair.game_present_id && xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    for (unsigned i = 0; i < 4; ++i) {
        ++mock.predicted;
        tracking_frame(0);
        CHECK(eye_gpu.layer_local == retained.local_definition);
        CHECK(!published.game_present_id && published.frame_id > retained.frame_id);
    }
    CHECK(eye_gpu.submitted == 4 && eye_gpu.copied == 1 && gpu_mock.copies == 2 &&
          gpu_mock.retirements == 1 && xr.queue_completion_waits == 4 && !xr.queue_completion_zero_layers);
    image_close();
}

static void test_image_admission(void) {
    XrOwnedEyePair pair = image_prepare(), bad;
    CHECK(!xr_runtime_offer_eye_pair(NULL));
#define REJECT(edit) do { bad = pair; edit; CHECK(!xr_runtime_offer_eye_pair(&bad)); } while (0)
    eye_images_enabled = false;  // (not the PC VR play configuration)
    CHECK(!xr_runtime_eye_images_enabled() && !xr_runtime_offer_eye_pair(&pair));
    eye_images_enabled = true;
    REJECT(bad.images[1] = VK_NULL_HANDLE); REJECT(bad.images[1] = bad.images[0]);
    REJECT(bad.ready_timeline = VK_NULL_HANDLE); REJECT(bad.ready_value = 0);
    REJECT(bad.width = 0); REJECT(bad.height = UINT32_MAX); REJECT(bad.format = VK_FORMAT_D32_SFLOAT);
    REJECT(bad.format = VK_FORMAT_R8G8B8A8_UNORM); // only the sRGB images the producer makes
    REJECT(bad.game_present_id = 0); REJECT(bad.release = NULL);
    REJECT(bad.render_pose.frame_id = 0); REJECT(++bad.render_pose.local_definition);
    REJECT(bad.render_pose.local_definition = 0);
    REJECT(bad.render_pose.native_views_valid = false); REJECT(bad.render_pose.active = false);
#undef REJECT
    CHECK(gpu_mock.retirements == 0 && gpu_mock.creates == 0 && gpu_mock.submits == 0);
    CHECK(xr_runtime_offer_eye_pair(&pair));
    CHECK(!xr_runtime_offer_eye_pair(&pair)); // mailbox never overwrites an owned pair
    CHECK(gpu_mock.retirements == 0);
    xr_runtime_reset_game();
    CHECK(gpu_mock.retirements == 0); // reset does not prematurely free producer work
    eye_retire_obsolete(true);
    CHECK(gpu_mock.retirements == 1 && gpu_mock.producer_waits == 1 && gpu_mock.submits == 0);
    image_close();
    // A newer publication does not invalidate the pose the eyes rendered with.
    pair = image_prepare();
    tracking_frame(2);
    CHECK(xr_runtime_eye_images_enabled() && xr_runtime_offer_eye_pair(&pair));
    image_close();
    // D101: a pose of any age is shown (a slow frame; anchored 2D content's latched sample), and so is one of an
    // earlier tracking generation in the same LOCAL definition (tracking lost and recovered, a session state change).
    pair = image_prepare();
    SDL_Delay(260);
    ++pair.render_pose.generation;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(0);
    CHECK(eye_gpu.submitted == 1 && eye_gpu.layer_valid);
    image_close();
}

static void test_image_copy_and_resize(void) {
    XrOwnedEyePair pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(2);
    CHECK(gpu_mock.creates == 2 && gpu_mock.copies == 2 && gpu_mock.barriers == 2);
    CHECK(gpu_mock.acquires == 2 && gpu_mock.waits == 2 && gpu_mock.releases == 2);
    CHECK(gpu_mock.submits == 1 && gpu_mock.fences == 1 && gpu_mock.retirements == 1 && eye_gpu.submitted == 1);
    CHECK(!eye_gpu.pending_count && !eye_gpu.current_valid && !eye_gpu.copy_pending);
    // Same dimensions reuse targets and fence safely; resized owned images
    // destroy only completed prior swapchains and adopt a new generation.
    for (unsigned n = 0; n < 2; ++n) {
        CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
        memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
        pair.game_present_id = 3 + n;
        if (n) pair.width = gpu_mock.expected_width = 1024;
        CHECK(xr_runtime_offer_eye_pair(&pair));
        ++mock.predicted;
        tracking_frame(pair.game_present_id);
    }
    CHECK(gpu_mock.creates == 4 && gpu_mock.destroys == 2 && gpu_mock.submits == 3 && gpu_mock.retirements == 3);
    image_close();
    CHECK(gpu_mock.destroys == 4 && gpu_mock.fence_destroys == EYE_COPY_SLOTS);
}

static void test_image_drops(void) {
    // D101: held, not dropped: a render pose older than 250 ms by the first display frame, one predicted after this
    // display frame, tracking lost at the copy, a session state change (a new tracking generation).
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        XrOwnedEyePair pair = image_prepare();
        CHECK(xr_runtime_offer_eye_pair(&pair));
        if (scenario == 0) SDL_Delay(260);
        if (scenario == 1) --mock.predicted, --mock.predicted;
        if (scenario == 2) mock.view_flags &= ~XR_VIEW_STATE_POSITION_TRACKED_BIT;
        if (scenario == 3) atomic_fetch_add(&reference_generation, 1);
        mock.expected_layers = 1;
        tracking_frame(pair.game_present_id);
        CHECK(gpu_mock.retirements == 1 && eye_gpu.submitted == 1 && eye_gpu.copied == 1);
        image_close();
    }
    for (unsigned scenario = 1; scenario < 7; ++scenario) {
        if (scenario == 2 || scenario == 3) continue;
        XrOwnedEyePair pair = image_prepare();
        CHECK(xr_runtime_offer_eye_pair(&pair));
        if (scenario == 1) atomic_fetch_add(&local_definition, 1);  // a recenter applied: LOCAL redefined
        if (scenario == 4) gpu_mock.unsupported = true;
        if (scenario == 5) gpu_mock.reset_at_fence = true;
        if (scenario == 6) gpu_mock.reset_at_release = true;
        tracking_frame(pair.game_present_id);
        CHECK(gpu_mock.retirements == 1 && eye_gpu.submitted == 0);
        CHECK(gpu_mock.submits == (scenario >= 5 ? 1u : 0u));
        image_close();
    }
    XrOwnedEyePair pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    image_close(); // pending producer work is retired before device/session destruction
    CHECK(gpu_mock.retirements == 1 && gpu_mock.producer_waits == 1 && gpu_mock.creates == 0);
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    SDL_Delay(260);
    eye_retire_obsolete(true);  // not by age
    CHECK(gpu_mock.retirements == 0);
    atomic_fetch_add(&local_definition, 1);
    eye_retire_obsolete(true);
    CHECK(gpu_mock.retirements == 1 && gpu_mock.creates == 0);
    // A pair offered while the session does not run (the headset taken off) goes back unshown: it would otherwise hold
    // its producer's slot until the session ran again, and then be shown minutes old.
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    eye_retire_obsolete(true);
    CHECK(gpu_mock.retirements == 0);  // (running: it stays queued)
    eye_retire_obsolete(false);
    CHECK(gpu_mock.retirements == 1 && gpu_mock.creates == 0 && !eye_gpu.current_valid && !eye_gpu.pending_count);
    image_close();
}

static void test_image_failures(void) {
    for (unsigned scenario = 0; scenario < 11; ++scenario) {
        XrOwnedEyePair pair = image_prepare();
        CHECK(xr_runtime_offer_eye_pair(&pair));
        switch (scenario) {
            case 0: gpu_mock.fail_create = 2; break;
            case 1: gpu_mock.fail_acquire = 2; break;
            case 2: gpu_mock.wait_always_timeout = true; break;
            case 3: gpu_mock.wait_hard_error = true; break;
            case 4: gpu_mock.submit_result = VK_ERROR_DEVICE_LOST; break;
            case 5: gpu_mock.fail_release = 1; break;
            case 6: gpu_mock.producer_result = VK_ERROR_DEVICE_LOST; break;
            case 7: gpu_mock.producer_result = VK_ERROR_UNKNOWN; break;
            case 8: gpu_mock.fence_result = VK_TIMEOUT; break;
            case 9: gpu_mock.producer_result = VK_TIMEOUT; break;
            case 10: gpu_mock.fence_result = VK_ERROR_DEVICE_LOST; break;
        }
        tracking_frame(2);
        CHECK(eye_gpu.submitted == 0);
        if (scenario == 7 || scenario == 8 || scenario == 9) {
            CHECK(eye_gpu.current_valid && gpu_mock.retirements == 0);
            CHECK(gpu_mock.releases == 0); // wait failure never grants reuse
            gpu_mock.producer_result = gpu_mock.fence_result = VK_SUCCESS;
        } else CHECK(gpu_mock.retirements == 1);
        if (scenario == 1 || scenario == 2 || scenario == 3) CHECK(gpu_mock.submits == 0 && gpu_mock.releases == 0);
        if (scenario == 2) CHECK(xr.terminal && gpu_mock.acquires == 1 && gpu_mock.waits == 2);
        if (scenario == 3) CHECK(xr.terminal && gpu_mock.acquires == 1 && gpu_mock.waits == 1);
        image_close();
        CHECK(gpu_mock.retirements == 1);
    }
    const XrResult destroy_errors[] = {XR_ERROR_RUNTIME_FAILURE, XR_TIMEOUT_EXPIRED, XR_SESSION_LOSS_PENDING};
    for (unsigned i = 0; i < 3; ++i) {
        XrOwnedEyePair pair = image_prepare();
        CHECK(xr_runtime_offer_eye_pair(&pair));
        mock.expected_layers = 1;
        tracking_frame(2);
        gpu_mock.fail_destroy = 1;
        gpu_mock.destroy_error = destroy_errors[i];
        xr.running = false;
        CHECK(!xr_runtime_shutdown_checked());
        CHECK(eye_gpu.device && eye_gpu.eyes[0].handle && !eye_gpu.eyes[1].handle);
        CHECK(xr.session && atomic_load(&mock.destroy_sessions) == 0 && atomic_load(&mock.destroy_instances) == 0);
        CHECK(gpu_mock.pool_destroys == 0 && gpu_mock.fence_destroys == 0);
        gpu_mock.fail_destroy = 0;
        image_close();
        CHECK(gpu_mock.destroys == 3 && gpu_mock.retirements == 1);
    }
}

// A copy the GPU has not finished within the owner's wait stays in flight: nothing is acquired again, released or
// retired, the owner keeps running and showing the pair before, and the display frame that finds it finished completes
// it. Only a copy unfinished after EYE_COPY_STALL_NS stops the owner.
static void test_image_late_copy(void) {
    XrOwnedEyePair pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(2);
    CHECK(eye_gpu.submitted == 1 && eye_gpu.copied == 1 && gpu_mock.fence_asks == 0);
    // (the owner's first wait for its copy: the copy's own short bound, well under a display period)
    CHECK(gpu_mock.fence_timeout == EYE_COPY_WAIT_NS && EYE_COPY_WAIT_NS < 11111111 && EYE_COPY_WAIT_NS > 0);
    // The next pair's copy is late.
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
    pair.game_present_id = 3;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    gpu_mock.fence_result = VK_TIMEOUT;
    ++mock.predicted;
    tracking_frame(3);  // (the pair before is still what is shown: image_inspect_end checks its poses)
    CHECK(gpu_mock.fence_timeout == EYE_COPY_WAIT_NS);
    CHECK(!xr.terminal && eye_gpu.copy_pending && eye_gpu.current_valid && eye_gpu.late_copies == 1);
    CHECK(eye_gpu.submitted == 2 && eye_gpu.copied == 1 && eye_gpu.layer_valid);
    CHECK(gpu_mock.submits == 2 && gpu_mock.acquires == 4 && gpu_mock.releases == 2 && gpu_mock.retirements == 1);
    CHECK(gpu_mock.fences == 2 && gpu_mock.fence_asks == 0);
    // Still late: the owner only asks, and offers behind it wait in the queue.
    ++mock.predicted;
    tracking_frame(0);
    CHECK(!xr.terminal && eye_gpu.copy_pending && eye_gpu.submitted == 3 && eye_gpu.copied == 1);
    CHECK(gpu_mock.submits == 2 && gpu_mock.acquires == 4 && gpu_mock.releases == 2 && gpu_mock.retirements == 1);
    CHECK(gpu_mock.fences == 3 && gpu_mock.fence_asks == 1 && eye_gpu.late_copies == 1);
    // Finished: its images are released, the pair goes back, and its layers are shown.
    gpu_mock.fence_result = VK_SUCCESS;
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    ++mock.predicted;
    tracking_frame(0);
    CHECK(!xr.terminal && !eye_gpu.copy_pending && !eye_gpu.current_valid);
    CHECK(eye_gpu.submitted == 4 && eye_gpu.copied == 2 && gpu_mock.releases == 4 && gpu_mock.retirements == 2);
    CHECK(gpu_mock.fences == 4 && gpu_mock.fence_asks == 2 && gpu_mock.submits == 2);
    image_close();
    // A producer that outlasts a bounded wait (the retirement of an obsolete pair) keeps its pair, and the owner.
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    gpu_mock.producer_result = VK_TIMEOUT;
    atomic_fetch_add(&local_definition, 1);  // (a recenter: the pair's pose is in the old LOCAL)
    eye_retire_obsolete(true);
    CHECK(!xr.terminal && eye_gpu.current_valid && gpu_mock.retirements == 0 && eye_gpu.late_producers == 1);
    tracking_frame(0);
    CHECK(!xr.terminal && eye_gpu.current_valid && gpu_mock.retirements == 0 && gpu_mock.submits == 0);
    gpu_mock.producer_result = VK_SUCCESS;
    tracking_frame(0);
    CHECK(!xr.terminal && !eye_gpu.current_valid && gpu_mock.retirements == 1 && gpu_mock.submits == 0);
    image_close();
    // A producer still unfinished after the stall limit stops the owner.
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    gpu_mock.producer_result = VK_TIMEOUT;
    tracking_frame(0);
    CHECK(!xr.terminal && eye_gpu.current_valid);
    eye_gpu.current_taken_ns -= EYE_COPY_STALL_NS;
    tracking_frame(0);
    CHECK(xr.terminal && eye_gpu.current_valid && gpu_mock.retirements == 0);
    gpu_mock.producer_result = VK_SUCCESS;
    image_close();
    CHECK(gpu_mock.retirements == 1);
    // A copy still unfinished after the stall limit stops the owner, keeping what it owns.
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    gpu_mock.fence_result = VK_TIMEOUT;
    tracking_frame(2);
    CHECK(!xr.terminal && eye_gpu.copy_pending);
    eye_gpu.copy.submitted_ns -= EYE_COPY_STALL_NS;
    tracking_frame(0);
    CHECK(xr.terminal && eye_gpu.copy_pending && eye_gpu.current_valid && !eye_gpu.layer_valid);
    CHECK(gpu_mock.releases == 0 && gpu_mock.retirements == 0);
    gpu_mock.fence_result = VK_SUCCESS;
    image_close();
    CHECK(gpu_mock.retirements == 1);
}

static void test_visible_and_wait_recovery(void) {
    XrOwnedEyePair pair = image_prepare();
    xr.state = XR_SESSION_STATE_VISIBLE;
    tracking_frame(2);
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID && !pair.render_pose.focused);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(0);
    CHECK(eye_gpu.submitted == 1 && gpu_mock.copies == 2);
    CHECK(xr.outcomes[FRAME_IMAGE] == 1 && xr.visible_images == 1);
    image_close();
    // Timeout each eye (and HUD) in turn; retry the same acquired image,
    // with no copy/release before every wait succeeds.
    for (unsigned slot = 1; slot <= 3; ++slot) {
        pair = image_prepare();
        if (slot == 3) {
            pair.hud_image = (VkImage)(uintptr_t)22;
            pair.hud_width = 640;
            pair.hud_height = 360;
            pair.hud = (XrEyePanel){.valid = true, .rect = {0, 0, 640, 360},
                .orientation_xyzw = {0, 0, 0, 1}, .width_m = 1, .height_m = 1};
            gpu_mock.expected_hud = &pair.hud;
        }
        gpu_mock.fail_wait = slot;
        CHECK(xr_runtime_offer_eye_pair(&pair));
        mock.expected_layers = slot == 3 ? 2 : 1;
        tracking_frame(0);
        CHECK(!xr.terminal && eye_gpu.submitted == 1 && gpu_mock.retirements == 1);
        const unsigned count = slot == 3 ? 3 : 2;
        CHECK(gpu_mock.acquires == count && gpu_mock.waits == count + 1 && gpu_mock.releases == count);
        image_close();
    }
    for (unsigned reset = 0; reset < 2; ++reset) {
        pair = image_prepare();
        gpu_mock.fail_wait = 1;
        gpu_mock.stop_at_timeout = !reset;
        gpu_mock.reset_at_timeout = reset;
        CHECK(xr_runtime_offer_eye_pair(&pair));
        tracking_frame(0);
        CHECK(eye_gpu.submitted == 0 && gpu_mock.retirements == 1);
        CHECK(gpu_mock.waits == (reset ? 3u : 1u));
        image_close();
    }
}

static void test_image_resubmission(void) {
    XrOwnedEyePair pair = image_prepare();
    // A producer that has not signalled is polled, not waited on or dropped.
    gpu_mock.producer_result = VK_TIMEOUT;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    tracking_frame(0);
    CHECK(eye_gpu.current_valid && gpu_mock.retirements == 0 && !xr.terminal && gpu_mock.copies == 0);
    CHECK(xr.outcomes[FRAME_PRODUCER_PENDING] == 1);
    gpu_mock.producer_result = VK_SUCCESS;
    mock.expected_layers = 1;
    tracking_frame(0);
    CHECK(gpu_mock.copies == 2 && gpu_mock.retirements == (eye_force_sync_copy ? 1u : 0u) &&
          eye_gpu.copied == 1 && eye_gpu.submitted == 1);
    // Display frames without a new pair re-submit the same images and render
    // poses (image_inspect_end checks them against the shifted locate).
    for (unsigned n = 0; n < 3; ++n) { ++mock.predicted; tracking_frame(0); }
    CHECK(eye_gpu.submitted == 4 && gpu_mock.copies == 2 && gpu_mock.acquires == 2 && gpu_mock.releases == 2 &&
          gpu_mock.retirements == 1);
    // Lost tracking, and its recovery's new tracking generation, keep the layer (D101).
    mock.view_flags &= ~XR_VIEW_STATE_POSITION_TRACKED_BIT;
    tracking_frame(0);
    mock.view_flags |= XR_VIEW_STATE_POSITION_TRACKED_BIT;
    tracking_frame(0);
    CHECK(eye_gpu.submitted == 6 && xr.outcomes[FRAME_TRACKING] == 0);
    // A recenter (LOCAL redefined) and a reset end re-submission; age does not.
    atomic_fetch_add(&local_definition, 1);
    mock.expected_layers = 0;
    tracking_frame(0);
    CHECK(!eye_gpu.layer_valid && eye_gpu.submitted == 6);
    CHECK(xr.outcomes[FRAME_REFERENCE] == 1);
    image_close();
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(0);
    xr_runtime_reset_game();
    mock.expected_layers = 0;
    tracking_frame(0);
    CHECK(!eye_gpu.layer_valid && eye_gpu.submitted == 1);
    image_close();
    pair = image_prepare();
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(0);
    SDL_Delay(510);
    tracking_frame(0);
    CHECK(eye_gpu.layer_valid && eye_gpu.submitted == 2);
    xr_runtime_reset_game();
    mock.expected_layers = 0;
    tracking_frame(0);
    tracking_frame(0);
    CHECK(!eye_gpu.layer_valid && eye_gpu.submitted == 2 && xr.outcomes[FRAME_NO_PAIR] >= 1);
    image_close();
}

// D081: pairs queue behind the one the owner waits on; each display frame shows the newest finished pair and returns
// the older finished ones unshown, never copied. Unfinished pairs stay queued; a full queue, or images already queued,
// refuse the offer instead of overwriting an owned pair.
static void test_image_queue(void) {
    XrOwnedEyePair pair[4];
    pair[0] = image_prepare();
    for (unsigned i = 1; i < 4; ++i) {
        pair[i] = pair[0];
        pair[i].images[0] = (VkImage)(uintptr_t)(20 + 10 * i);
        pair[i].images[1] = (VkImage)(uintptr_t)(21 + 10 * i);
        pair[i].ready_value = 7 + i;
        pair[i].game_present_id = 2 + i;
    }
    gpu_mock.finished_upto = 6;  // none finished yet
    CHECK(xr_runtime_offer_eye_pair(&pair[0]));
    tracking_frame(0);  // taken and polled: its producer has not finished
    CHECK(eye_gpu.current_valid && !eye_gpu.pending_count && gpu_mock.copies == 0);
    CHECK(xr.outcomes[FRAME_PRODUCER_PENDING] == 1);
    CHECK(xr_runtime_offer_eye_pair(&pair[1]) && xr_runtime_offer_eye_pair(&pair[2]));
    CHECK(!xr_runtime_offer_eye_pair(&pair[3]));  // full: refused, the queue unchanged
    CHECK(eye_gpu.pending_count == 2 && eye_gpu.pending[1].ready_value == 9 && gpu_mock.retirements == 0);
    // The first two finish: the newer is copied, the one waited on goes back unshown; the third stays queued.
    gpu_mock.finished_upto = 8;
    gpu_mock.source_base = 30;
    gpu_mock.expected_value = 8;
    mock.expected_layers = 1;
    ++mock.predicted;
    tracking_frame(0);
    CHECK(gpu_mock.copies == 2 && eye_gpu.copied == 1 && eye_gpu.skipped == 1 &&
          gpu_mock.retirements == (eye_force_sync_copy ? 2u : 1u));
    CHECK(eye_gpu.pending_count == 1 && eye_gpu.pending[0].ready_value == 9 && !eye_gpu.current_valid);
    CHECK(!xr_runtime_offer_eye_pair(&pair[2]));  // its images are queued already
    // Two queued, both finished: the newer is shown, the older returned without a copy.
    CHECK(xr_runtime_offer_eye_pair(&pair[3]));
    gpu_mock.finished_upto = 10;
    gpu_mock.source_base = 50;
    gpu_mock.expected_value = 10;
    ++mock.predicted;
    tracking_frame(0);
    CHECK(gpu_mock.copies == 4 && eye_gpu.copied == 2 && eye_gpu.skipped == 2 &&
          gpu_mock.retirements == (eye_force_sync_copy ? 4u : 3u));
    CHECK(!eye_gpu.pending_count && !eye_gpu.current_valid);
    image_close();
    CHECK(gpu_mock.retirements == 4);
}

// D056: an anchored pair may carry a panel, then re-submitted as one world-locked
// quad showing one eye's image to both eyes; the next scene pair returns to the
// projection layer.
static void test_image_panel(void) {
    XrOwnedEyePair pair = image_prepare(), bad;
    pair.anchored = true;
    pair.panel = (XrEyePanel){.valid = true, .eye = 1, .rect = {100, 200, 600, 340},
        .position_xyz = {0.1f, 0.4f, -1.5f}, .orientation_xyzw = {0, 0.0998f, 0, 0.995f}, .width_m = 2.5f, .height_m = 1.4f};
#define REJECT(edit) do { bad = pair; edit; CHECK(!xr_runtime_offer_eye_pair(&bad)); } while (0)
    REJECT(bad.anchored = false); // only 2D content without a render pose
    REJECT(bad.panel.eye = 2);
    REJECT(bad.panel.rect[0] = 201); REJECT(bad.panel.rect[1] = 561); // beyond the 800x900 image
    REJECT(bad.panel.rect[1] = -1); REJECT(bad.panel.rect[2] = 0); REJECT(bad.panel.rect[3] = -4);
    REJECT(bad.panel.width_m = 0); REJECT(bad.panel.height_m = INFINITY);
    REJECT(bad.panel.position_xyz[2] = NAN); REJECT(bad.panel.orientation_xyzw[3] = 0.5f);
#undef REJECT
    CHECK(gpu_mock.retirements == 0 && gpu_mock.creates == 0);
    CHECK(xr_runtime_offer_eye_pair(&pair));
    gpu_mock.expected_panel = &pair.panel;
    mock.expected_layers = 1;
    tracking_frame(0);
    CHECK(eye_gpu.submitted == 1 && eye_gpu.layer_panel && gpu_mock.copies == 2);
    ++mock.predicted;
    tracking_frame(0); // re-submitted without a new copy
    CHECK(eye_gpu.submitted == 2 && gpu_mock.copies == 2);
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    pair.anchored = pair.panel.valid = false;
    pair.game_present_id = 3;
    gpu_mock.expected_panel = NULL;
    mock.expected_layers = 1;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    ++mock.predicted;
    tracking_frame(3);
    CHECK(eye_gpu.submitted == 3 && !eye_gpu.layer_panel && gpu_mock.copies == 4);
    image_close();
}

// D057: a scene pair may carry the HUD's own image: copied into a third
// swapchain made with the first HUD pair, shown as a quad over the projection.
// A pair without one submits the projection alone and keeps the swapchains.
static void test_image_hud(void) {
    XrOwnedEyePair pair = image_prepare(), bad;
    pair.hud_image = (VkImage)(uintptr_t)22;
    pair.hud_width = 640;
    pair.hud_height = 360;
    pair.hud = (XrEyePanel){.valid = true, .rect = {0, 0, 640, 360}, .position_xyz = {0.1f, 0.4f, -0.77f},
        .orientation_xyzw = {0, 0.0998f, 0, 0.995f}, .width_m = 1.28f, .height_m = 0.72f};
#define REJECT(edit) do { bad = pair; edit; CHECK(!xr_runtime_offer_eye_pair(&bad)); } while (0)
    REJECT(bad.hud_image = VK_NULL_HANDLE); REJECT(bad.hud_image = bad.images[1]);
    REJECT(bad.hud_width = 0); REJECT(bad.hud_height = 0);
    REJECT(bad.hud_width = UINT32_MAX); REJECT(bad.hud_height = UINT32_MAX);
    REJECT(bad.hud.rect[2] = 641); REJECT(bad.hud.rect[3] = 361); REJECT(bad.hud.width_m = NAN);
    // (menus: no HUD)
    REJECT(bad.anchored = true);
#undef REJECT
    CHECK(gpu_mock.retirements == 0 && gpu_mock.creates == 0);
    CHECK(xr_runtime_offer_eye_pair(&pair));
    gpu_mock.expected_hud = &pair.hud;
    mock.expected_layers = 2;
    tracking_frame(2);
    CHECK(gpu_mock.creates == 3 && gpu_mock.copies == 3 && eye_gpu.eyes[2].handle && eye_gpu.layer_hud);
    CHECK(eye_gpu.hud_width == 640 && eye_gpu.hud_height == 360);
    CHECK(eye_gpu.submitted == 1);
    ++mock.predicted;
    tracking_frame(0); // re-submitted: the projection and the quad, no new copy
    CHECK(eye_gpu.submitted == 2 && gpu_mock.copies == 3);
    for (unsigned n = 0; n < 2; ++n) {
        CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
        memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
        pair.game_present_id = 3 + n;
        pair.hud.valid = n == 1;
        gpu_mock.expected_hud = n ? &pair.hud : NULL;
        mock.expected_layers = n ? 2 : 1;
        CHECK(xr_runtime_offer_eye_pair(&pair));
        ++mock.predicted;
        tracking_frame(pair.game_present_id);
        CHECK(eye_gpu.layer_hud == (n == 1));
    }
    CHECK(gpu_mock.creates == 3 && gpu_mock.copies == 8 &&
          gpu_mock.retirements == (eye_force_sync_copy ? 3u : 2u) && eye_gpu.submitted == 4);
    // Independent HUD resize recreates only the HUD swapchain, keeping eye swapchains alive.
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    pair.game_present_id = 5;
    pair.hud_width = gpu_mock.expected_hud_width = 720;
    pair.hud_height = gpu_mock.expected_hud_height = 405;
    pair.hud.rect[2] = 720;
    pair.hud.rect[3] = 405;
    gpu_mock.expected_hud = &pair.hud;
    mock.expected_layers = 2;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    ++mock.predicted;
    tracking_frame(pair.game_present_id);
    CHECK(gpu_mock.creates == 4 && gpu_mock.destroys == 1 && eye_gpu.hud_width == 720 && eye_gpu.hud_height == 405);
    CHECK(gpu_mock.copies == 11 && eye_gpu.submitted == 5);
    image_close();
    CHECK(gpu_mock.destroys == 4 && gpu_mock.retirements == 4);
}

// Each refused offer counted by its reason (pc_vr_guards.h when Commit 5 is present), the pair left as it was.
static void test_offer_refusals(void) {
    XrOwnedEyePair pair = image_prepare(), bad;
#ifdef SAVAGEWIND_PC_VR_GUARDS_H
#define REFUSED(guard, edit) do { bad = pair; edit; const XrOwnedEyePair before = bad; const uint64_t count = atomic_load(&pc_vr_guard_counts[guard]); CHECK(!xr_runtime_offer_eye_pair(&bad)); CHECK(atomic_load(&pc_vr_guard_counts[guard]) == count + 1); CHECK(!memcmp(&before, &bad, sizeof bad) && !eye_gpu.pending_count); } while (0)
    const uint64_t contract_before = atomic_load(&pc_vr_guard_counts[PC_VR_GUARD_OFFER_CONTRACT]);
    CHECK(!xr_runtime_offer_eye_pair(NULL));
    CHECK(atomic_load(&pc_vr_guard_counts[PC_VR_GUARD_OFFER_CONTRACT]) == contract_before + 1);
#else
#define REFUSED(guard, edit) do { (void)(guard); bad = pair; edit; const XrOwnedEyePair before = bad; CHECK(!xr_runtime_offer_eye_pair(&bad)); CHECK(!memcmp(&before, &bad, sizeof bad) && !eye_gpu.pending_count); } while (0)
    CHECK(!xr_runtime_offer_eye_pair(NULL));
#endif
    REFUSED(PC_VR_GUARD_OFFER_LOCAL, ++bad.render_pose.local_definition);
    REFUSED(PC_VR_GUARD_OFFER_CONTRACT, bad.render_pose.active = false);
    REFUSED(PC_VR_GUARD_OFFER_CONTRACT, bad.render_pose.frame_id = 0);
    // An owner that no longer takes pairs refuses them as stopped, whatever they hold.
    eye_images_enabled = false;
    REFUSED(PC_VR_GUARD_OFFER_STOPPED, (void)0);
    REFUSED(PC_VR_GUARD_OFFER_STOPPED, bad.render_pose.frame_id = 0);
    eye_images_enabled = true;
#undef REFUSED
    CHECK(xr_runtime_offer_eye_pair(&pair));
    const XrOwnedEyePair pending = eye_gpu.pending[0];
#ifdef SAVAGEWIND_PC_VR_GUARDS_H
    const uint64_t mailbox_before = atomic_load(&pc_vr_guard_counts[PC_VR_GUARD_OFFER_MAILBOX]);
    CHECK(!xr_runtime_offer_eye_pair(&pair));
    CHECK(atomic_load(&pc_vr_guard_counts[PC_VR_GUARD_OFFER_MAILBOX]) == mailbox_before + 1);
#else
    CHECK(!xr_runtime_offer_eye_pair(&pair));
#endif
    CHECK(!memcmp(&pending, &eye_gpu.pending[0], sizeof pending) && eye_gpu.pending_count == 1);
    image_close();
    CHECK(gpu_mock.retirements == 1);
}

// Async 2-slot copy ring (Meta PC runtime 1.210.0+ where runtime_queue_completion is false):
// releases swapchain images immediately after vkQueueSubmit without host vkWaitForFences, keeps source VrEyeSlots
// owned until their slot fence signals on a later display frame, handles 2-slot overlap + full-ring backpressure +
// resize drain + reset-at-release + STOPPING drain + async stall fail-closed + 2 ms at_target producer catch window.
static void test_async_two_slot_copy(void) {
    eye_force_sync_copy = false;
    XrOwnedEyePair pair = image_prepare();
    gpu_mock.allow_async_release = true;
    // Frame 1: submits copy slot 0, releases swapchains immediately, promotes layer, ZERO fence waits, source retained.
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(2);
    CHECK(eye_gpu.submitted == 1 && eye_gpu.copied == 1 && !eye_gpu.copy_pending && !eye_gpu.current_valid);
    CHECK(gpu_mock.submits == 1 && gpu_mock.barriers == 2 && gpu_mock.releases == 2);
    CHECK(gpu_mock.fences == 0 && gpu_mock.retirements == 0 && eye_gpu.copy_slots[0].in_flight && gpu_mock.pending_copy[0]);

    // Frame 2: slot 0 still running on GPU (timeout on poll), new pair uses slot 1 without waiting!
    gpu_mock.slot_fence_override[0] = true;
    gpu_mock.slot_fence_result[0] = VK_TIMEOUT;
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    pair.game_present_id = 3;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    ++mock.predicted;
    tracking_frame(3);
    CHECK(eye_gpu.submitted == 2 && eye_gpu.copied == 2 && gpu_mock.submits == 2 && gpu_mock.releases == 4);
    CHECK(eye_gpu.copy_slots[0].in_flight && eye_gpu.copy_slots[1].in_flight && gpu_mock.retirements == 0);
    CHECK(gpu_mock.fences == 1 && gpu_mock.fence_asks == 1);  // non-blocking poll of slot 0 only

    // Frame 3: both slots still in flight -> full-ring backpressure waits EYE_COPY_WAIT_NS on oldest (slot 0) and defers.
    gpu_mock.slot_fence_override[1] = true;
    gpu_mock.slot_fence_result[1] = VK_TIMEOUT;
    pair.game_present_id = 4;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    ++mock.predicted;
    tracking_frame(4);
    CHECK(!xr.terminal && eye_gpu.current_valid && gpu_mock.submits == 2 && gpu_mock.retirements == 0);
    CHECK(gpu_mock.fence_timeout == EYE_COPY_WAIT_NS && eye_gpu.late_copies == 1);

    // Frame 4: slot 0 finishes -> poll retires slot 0, deferred pair copies into slot 0 cleanly.
    gpu_mock.slot_fence_result[0] = VK_SUCCESS;
    ++mock.predicted;
    tracking_frame(0);
    CHECK(!xr.terminal && !eye_gpu.current_valid && gpu_mock.submits == 3 && gpu_mock.retirements == 1);
    CHECK(eye_gpu.copy_slots[0].in_flight && eye_gpu.copy_slots[1].in_flight);

    // Frame 5: resize drains BOTH in-flight async slots BEFORE destroying previous swapchains!
    gpu_mock.slot_fence_override[0] = gpu_mock.slot_fence_override[1] = false;
    gpu_mock.fence_result = VK_SUCCESS;
    CHECK(xr_runtime_get_pose(&pair.render_pose) == XR_POSE_VALID);
    memcpy(gpu_mock.expected_eyes, pair.render_pose.eyes, sizeof gpu_mock.expected_eyes);
    pair.width = gpu_mock.expected_width = 1024;
    pair.game_present_id = 5;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    ++mock.predicted;
    tracking_frame(5);
    CHECK(gpu_mock.creates == 4 && gpu_mock.destroys == 2 && gpu_mock.retirements == 3 && gpu_mock.submits == 4);

    // STOPPING drains any remaining in-flight async slot before xrEndSession.
    eye_finish_pending_for_stop();
    CHECK(gpu_mock.retirements == 4 && !eye_gpu.copy_slots[0].in_flight && !eye_gpu.copy_slots[1].in_flight);
    image_close();
    CHECK(gpu_mock.pool_destroys == EYE_COPY_SLOTS && gpu_mock.fence_destroys == EYE_COPY_SLOTS);

    // Game reset during xrReleaseSwapchainImage in async mode: swapchains released, layer NOT promoted, source retained until fence!
    pair = image_prepare();
    gpu_mock.allow_async_release = true;
    gpu_mock.reset_at_release = true;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 0;
    tracking_frame(2);
    CHECK(!eye_gpu.layer_valid && gpu_mock.releases == 2 && gpu_mock.retirements == 0 && eye_gpu.copy_slots[0].in_flight);
    gpu_mock.reset_at_release = false;
    image_close();
    CHECK(gpu_mock.retirements == 1);

    // Async stall timeout fails closed and retains source until shutdown's queue-idle drain.
    pair = image_prepare();
    gpu_mock.allow_async_release = true;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    mock.expected_layers = 1;
    tracking_frame(2);
    CHECK(eye_gpu.copy_slots[0].in_flight && !xr.terminal);
    gpu_mock.fence_result = VK_TIMEOUT;
    eye_gpu.copy_slots[0].submitted_ns -= EYE_COPY_STALL_NS;
    mock.expected_layers = 0;
    ++mock.predicted;
    tracking_frame(0);
    CHECK(xr.terminal && !eye_gpu.layer_valid && gpu_mock.retirements == 0 && eye_gpu.copy_slots[0].in_flight);
    gpu_mock.fence_result = VK_SUCCESS;
    image_close();
    CHECK(gpu_mock.retirements == 1);

    // Async mode widens at_target producer retry budget from 1.0 ms to 2.0 ms.
    pair = image_prepare();
    gpu_mock.allow_async_release = true;
    xr_target_refresh_enabled = true;
    target_clock_ns = SDL_GetTicksNS();
    target_pose_origin = target_clock_ns - 100;
    mock.expected_layers = 1;
    target_offer(&pair, 2);
    target_frame(1, 2);
    target_frame(1, 2);
    target_offer(&pair, 3);
    target_frame(1, 3);
    target_frame(1, 3);
    gpu_mock.producer_result = VK_TIMEOUT;
    gpu_mock.finish_on_retry = true;
    gpu_mock.poll_cost_ns = 1200000;  // 1.2 ms elapsed: would have missed 1.0 ms sync budget, caught within 2.0 ms async budget!
    target_offer(&pair, 4);
    target_frame(1, 4);
    CHECK(gpu_mock.target_retries == 1 && gpu_mock.target_timeout > 0 && gpu_mock.target_timeout <= 800000);
    target_close();
    eye_force_sync_copy = true;
}

static void test_pace_feedback(void) {
    XrPaceFeedback fb = {0};
    CHECK(!xr_runtime_pace_feedback(&fb));

    XrOwnedEyePair pair = image_prepare();
    gpu_mock.allow_async_release = !eye_force_sync_copy;
    target_clock_ns = 1000000000ull;
    pair.render_pose.published_monotonic_ns = target_clock_ns - 15000000ull;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    target_clock_ns += 4000000ull;  // offered 4 ms before display beat
    mock.expected_layers = 1;
    ++mock.predicted;
    tracking_frame(2);
    CHECK(xr_runtime_pace_feedback(&fb));
    CHECK(fb.delivery_seq == 1 && fb.pending_count == 0 && fb.repeated_count == 0 && fb.skipped_count == 0);
    CHECK(fb.last_offer_spare_ns == 4000000ull && fb.last_unfinished == 0 && !fb.last_is_panel);
    CHECK(fb.last_pose_age_ns == 19000000ull);
    CHECK(fb.generation == atomic_load(&reference_generation));
    const uint64_t rejected = fb.mailbox_rejections;

    // Next pair offered with unfinished GPU on beat 1 -> pending_count & repeated_count increment; finishes beat 2.
    gpu_mock.producer_result = VK_TIMEOUT;
    pair.game_present_id = 3;
    CHECK(xr_runtime_offer_eye_pair(&pair));
    CHECK(!xr_runtime_offer_eye_pair(&pair));  // already queued
    CHECK(xr_runtime_pace_feedback(&fb) && fb.mailbox_rejections == rejected + 1);
    target_clock_ns += 3000000ull;
    ++mock.predicted;
    tracking_frame(3);
    CHECK(xr_runtime_pace_feedback(&fb));
    CHECK(fb.delivery_seq == 1 && fb.pending_count == 1 && fb.repeated_count == 1);

    gpu_mock.producer_result = VK_SUCCESS;
    target_clock_ns += 13888889ull;
    ++mock.predicted;
    tracking_frame(0);
    CHECK(xr_runtime_pace_feedback(&fb));
    CHECK(fb.delivery_seq == 2 && fb.pending_count == 1 && fb.last_unfinished == 1);
    CHECK(fb.last_offer_spare_ns == 16888889ull);

    target_clock_ns = 0;
    image_close();
    CHECK(!xr_runtime_pace_feedback(&fb));
}

int main(void) {
    // Exercise the default async 2-slot copy path across the full layer/queue/transition contract.
    eye_force_sync_copy = false;
    test_target_refresh_transitions();
    test_image_admission();
    test_image_panel();
    test_image_hud();
    test_image_resubmission();
    test_image_queue();
    test_offer_refusals();
    test_async_two_slot_copy();
    test_pace_feedback();

    // Also verify the synchronous fallback contract (Oculus 1.208.0 / SAVAGEWIND_PC_VR_SYNC_COPY=1).
    eye_force_sync_copy = true;
    test_target_refresh();
    test_target_refresh_transitions();
    test_runtime_queue_completion_images();
    test_display_only_owned_pose();
    test_image_admission();
    test_image_panel();
    test_image_hud();
    test_image_resubmission();
    test_image_queue();
    test_image_copy_and_resize();
    test_image_drops();
    test_image_failures();
    test_image_late_copy();
    test_visible_and_wait_recovery();
    test_offer_refusals();
    printf("OpenXR owned-image fake-boundary fixture: %u checks passed (no runtime/device/game data)\n", checks);
    return 0;
}
