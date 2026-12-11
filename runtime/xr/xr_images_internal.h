// The eye images' path from the renderer to the headset. Private implementation, included once by xr_runtime.c.
//
// The renderer (exec.c vk_vr_present) offers each finished eye pair: images it owns, with the GPU timeline
// value at which they are complete and the pose they were rendered for. xr_runtime_offer_eye_pair checks the offer
// and queues it in a small mailbox (pending, EYE_QUEUE deep). Each display frame the XR owner thread takes the newest
// pair the GPU has finished (eye_take_newest_finished, eye_copy_pair), copies its images into the OpenXR swapchains
// on the queue reserved for XR, hands the pair back to the renderer (its release callback), and keeps the resulting
// layers (layer_views, layer_quad) to submit every display frame until a newer pair replaces them
// (eye_submit_layers).
//
// All OpenXR, command pool, swapchain and reserved-queue operations run under xr_vulkan_lock on the one owner
// thread. Only the mailbox is shared with the renderer.
#include "xr_refresh_target.h"
#define EYE_VK_PROCS(X) \
    X(WaitSemaphores) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
    X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(ResetCommandPool) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyImage) X(QueueSubmit)

// Pairs queued behind the one the owner waits on (D081). With the GPU overlap the game presents up to two frames
// before the GPU has drawn them; one pending pair dropped the newer ones. The owner shows the newest finished pair
// (eye_take_newest_finished).
#define EYE_QUEUE 2
// Two command-pool / fence slots let async swapchain release keep the previous copy's command buffer and source
// VrEyeSlot owned until its fence completes on a later display frame, eliminating the host vkWaitForFences stall
// under xr_vulkan_lock when xr.runtime_queue_completion is off (Meta PC runtime 1.210.0+).
#define EYE_COPY_SLOTS 2

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer command;
    VkFence fence;
    XrOwnedEyePair pair;     // source images retained until fence completes (async mode)
    uint64_t submitted_ns;
    bool in_flight;          // fence submitted on xr.queue; pool/command/fence/pair stay owned until signalled
} EyeCopySlot;

static struct {
#define EYE_DECLARE(name) PFN_vk##name name;
    EYE_VK_PROCS(EYE_DECLARE)
#undef EYE_DECLARE
    VkDevice device;
    uint32_t queue_family;
    EyeCopySlot copy_slots[EYE_COPY_SLOTS];
    unsigned copy_next;  // round-robin next copy slot index
    unsigned sync_slot;  // slot currently held by synchronous copy_pending
    struct {
        XrSwapchain handle;
        XrSwapchainImageVulkanKHR *images;
        uint32_t count;
    } eyes[3];  // left, right, the HUD's (D057: created with the first HUD pair)
    VkFormat format;
    uint32_t width, height;
    uint32_t hud_width, hud_height;
    XrOwnedEyePair pending[EYE_QUEUE], current;  // pending: oldest first, pending_count of them
    uint64_t pending_epoch[EYE_QUEUE], current_epoch, current_taken_ns;
    uint64_t pending_offered_ns[EYE_QUEUE], current_offered_ns;  // when each pair was offered (the timing windows' spare)
    unsigned pending_count;
    unsigned current_unfinished;  // display frames at which the current pair's producer had not finished (late-frame trace)
    bool current_valid, producer_complete, copy_pending;
    XrRefreshTarget target;
    // The latest copied pair, re-submitted every display frame with the poses it was rendered with until a newer pair,
    // a reset or a recenter ends it (D101: held through a hitch, a session state change or lost tracking; the
    // compositor reprojects it).
    // A panel pair (D056) is re-submitted as its quad instead; a HUD pair (D057) as the projection with its quad on
    // top.
    XrCompositionLayerProjectionView layer_views[2];
    XrCompositionLayerQuad layer_quad;
    uint64_t layer_epoch, layer_local;
    uint64_t layer_published_ns;  // when its pose was located: only the perf report's age, never a limit
    bool layer_valid, layer_panel, layer_hud;
    uint64_t submitted, copied, skipped, pending_beats;
    FrameOutcome zero_outcome;
    // The copy in flight (copy_pending): what its completion needs once the pair itself has gone back to its producer.
    // The swapchain images 0 to images - 1 are acquired and waited for it, and released when it completes. It stays in
    // flight across display frames while the GPU has not finished it (eye_copy_finish).
    struct {
        XrCompositionLayerProjectionView views[2];
        XrCompositionLayerQuad quad;
        XrPoseSnapshot render_pose;
        uint64_t epoch, submitted_ns;
        uint32_t images;
        bool panel, hud;
        bool waited;  // the owner has already spent its one bounded wait on this copy; later frames only ask
    } copy;
    uint64_t late_copies;     // copies that outlasted that wait
    uint64_t late_producers;  // bounded waits for a pair's producer that it outlasted
} eye_gpu;
static pthread_mutex_t eye_mailbox_lock = PTHREAD_MUTEX_INITIALIZER;
// Serializes a game reset with the final reset and reference check and EndFrame.
// It is never held across producer waits/copies or for tracking-only frames.
static pthread_mutex_t eye_submission_lock = PTHREAD_MUTEX_INITIALIZER;
// A stalled producer/runtime must not trap the sole frame owner indefinitely.
// Timeout fails closed and retains ownership; only proven completion/device
// loss allows retirement. Shutdown still uses the existing queue-idle guard.
#define EYE_GPU_WAIT_NS UINT64_C(100000000)
// GPU work that has not finished within that wait is late, not lost (a busy GPU: the simulator on the same card, a
// capture's wait, a game frame of a third of a second). The owner's copy of a pair stays in flight, with everything
// it owns, and a pair whose producer has not finished stays the current one; the owner asks again each display frame
// without waiting, showing the pair before meanwhile. Only work still unfinished after this long (a copy since its
// submission, a producer since the owner took its pair) is a stalled GPU, and stops the owner as any timeout did
// before.
#define EYE_COPY_STALL_NS UINT64_C(5000000000)
// The owner's first wait for a copy of its own. The copy takes about 0.3 ms on the GPU but stands behind whatever
// batch the game has just handed the same device: half a millisecond as a rule, now and then 3 to 17 ms (measured on
// Link, 2026-11-15). Waiting those out makes the owner end its display frame late. Past this bound the copy stays in
// flight as any late copy does, and its pair is shown a display frame later. Not zero: a copy that would have finished
// within a millisecond would then always come a display frame late. SAVAGEWIND_PC_VR_COPY_WAIT_MS gives another bound.
#define EYE_COPY_WAIT_NS UINT64_C(3000000)

// SAVAGEWIND_PC_VR_SYNC_COPY=1 (or xr.runtime_queue_completion, e.g. Oculus 1.208.0): fall back to waiting on the
// copy fence before xrReleaseSwapchainImage instead of releasing in FIFO queue order via the 2-slot async ring.
static bool eye_force_sync_copy;  // (fixtures may toggle without mutating process env)
static bool eye_async_copy_on(void) {
    static int env_sync = -1;
    if (env_sync < 0) {
        const char *value = getenv("SAVAGEWIND_PC_VR_SYNC_COPY");
        env_sync = value && !strcmp(value, "1") ? 1 : 0;
    }
    return !xr.runtime_queue_completion && !env_sync && !eye_force_sync_copy;
}

// For the late-frame trace (pc_vr_frame_trace.h) and the refresh target, of the pair the copy in flight copies: its
// present, the display frames at which its producer had not finished, and how long before the display frame that
// took it the pair was offered.
static struct {
    uint64_t game_present_id;
    unsigned unfinished;
    uint64_t spare_ns;
} eye_copied_pair;

static bool eye_gpu_bind(VkDevice device, uint32_t queue_family) {
    eye_gpu.device = device;
    eye_gpu.queue_family = queue_family;
#define EYE_LOAD(name) do { \
    eye_gpu.name = (PFN_vk##name)vkGetDeviceProcAddr(device, "vk" #name); \
    if (!eye_gpu.name) return false; \
} while (0);
    EYE_VK_PROCS(EYE_LOAD)
#undef EYE_LOAD
    return true;
}

// One eye's image and a rectangle inside it; a finite, sized, unit-oriented pose.
static bool eye_panel_valid(const XrEyePanel *panel, uint32_t width, uint32_t height) {
    const int32_t *r = panel->rect;
    if (panel->eye > 1 || r[0] < 0 || r[1] < 0 || r[2] <= 0 || r[3] <= 0 ||
        (int64_t)r[0] + r[2] > (int64_t)width || (int64_t)r[1] + r[3] > (int64_t)height) return false;
    float norm = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!isfinite(panel->orientation_xyzw[i])) return false;
        norm += panel->orientation_xyzw[i] * panel->orientation_xyzw[i];
    }
    for (unsigned i = 0; i < 3; ++i) if (!isfinite(panel->position_xyz[i])) return false;
    return norm > 0.99f && norm < 1.01f && isfinite(panel->width_m) && isfinite(panel->height_m) &&
        panel->width_m > 0 && panel->height_m > 0;
}

bool xr_runtime_eye_images_enabled(void) { return eye_images_enabled; }

// Why an offered pair was refused, counted (pc_vr_guards.h, these reasons in its order).
typedef enum {
    OFFER_CONTRACT, OFFER_PANEL, OFFER_HUD, OFFER_STOPPED, OFFER_LOCAL, OFFER_MAILBOX, OFFER_REASON_COUNT
} EyeOfferReject;
_Static_assert(PC_VR_GUARD_OFFER_CONTRACT + OFFER_REASON_COUNT == PC_VR_GUARD_OFFER_MAILBOX + 1,
               "pc_vr_guards.h lists the offer reasons in EyeOfferReject's order");

static bool eye_offer_reject(EyeOfferReject reason) {
    if (reason == OFFER_MAILBOX) atomic_fetch_add_explicit(&mailbox_rejections, 1, memory_order_relaxed);
    pc_vr_guard_count(PC_VR_GUARD_OFFER_CONTRACT + reason);
    return false;
}

// Under eye_mailbox_lock: a queued pair already holds one of these images (the producer gave them away).
static bool eye_images_queued(const XrOwnedEyePair *pair) {
    for (unsigned i = 0; i < eye_gpu.pending_count; ++i)
        for (unsigned side = 0; side < 2; ++side)
            if (pair->images[side] == eye_gpu.pending[i].images[0] ||
                pair->images[side] == eye_gpu.pending[i].images[1])
                return true;
    return false;
}

bool xr_runtime_offer_eye_pair(const XrOwnedEyePair *pair) {
    if (!atomic_load(&accepting) || !eye_images_enabled) return eye_offer_reject(OFFER_STOPPED);
    // The render pose need not be the latest publication, nor recent (D101: a slow frame is still shown, and the
    // compositor reprojects it); it must be a valid sample (its eye poses and FOVs OpenXR's, located with valid flags:
    // used as given, D116).
    if (!pair || !pair->release ||
        !pair->images[0] || !pair->images[1] || pair->images[0] == pair->images[1] ||
        pair->format != VK_FORMAT_R8G8B8A8_SRGB || !pair->ready_timeline || !pair->ready_value ||
        !pair->game_present_id || !pair->width || !pair->height || pair->width > INT32_MAX ||
        pair->height > INT32_MAX || !pair->render_pose.native_views_valid || !pair->render_pose.frame_id ||
        !pair->render_pose.local_definition || !pair->render_pose.active)
        return eye_offer_reject(OFFER_CONTRACT);
    if (pair->panel.valid && (!pair->anchored || !eye_panel_valid(&pair->panel, pair->width, pair->height))) return eye_offer_reject(OFFER_PANEL);
    if (pair->hud.valid && (pair->anchored || !pair->hud_image || pair->hud_image == pair->images[0] ||
        pair->hud_image == pair->images[1] || !pair->hud_width || !pair->hud_height ||
        pair->hud_width > INT32_MAX || pair->hud_height > INT32_MAX ||
        !eye_panel_valid(&pair->hud, pair->hud_width, pair->hud_height))) return eye_offer_reject(OFFER_HUD);
    bool accepted = false;
    EyeOfferReject reason = OFFER_STOPPED;
    pthread_mutex_lock(&eye_mailbox_lock);
    if (!atomic_load(&accepting)) reason = OFFER_STOPPED;
    else if (pair->render_pose.local_definition != atomic_load(&local_definition)) reason = OFFER_LOCAL;
    else if (eye_gpu.pending_count == EYE_QUEUE || eye_images_queued(pair)) reason = OFFER_MAILBOX;
    else {
        XrOwnedEyePair *queued = &eye_gpu.pending[eye_gpu.pending_count];
        *queued = *pair;
        eye_gpu.pending_offered_ns[eye_gpu.pending_count] = xr_runtime_pose_clock_ns();
        // (a reset of the session from here on: the epoch queued with the pair, checked when it is taken)
        eye_gpu.pending_epoch[eye_gpu.pending_count++] = atomic_load(&reset_epoch);
        accepted = true;
    }
    pthread_mutex_unlock(&eye_mailbox_lock);
    return accepted ? true : eye_offer_reject(reason);
}

// timeout zero polls: VK_TIMEOUT then means "not yet", never a failure.
static bool eye_wait_producer(uint64_t timeout, bool at_target) {
    if (eye_gpu.producer_complete) return true;
    const XrOwnedEyePair *pair = &eye_gpu.current;
    VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
        .pSemaphores = &pair->ready_timeline, .pValues = &pair->ready_value};
    VkResult result = eye_gpu.WaitSemaphores(eye_gpu.device, &wait, timeout);
    if (result == VK_TIMEOUT && at_target) {
        // One retry only, with the time remaining from this XR wake. Never start a fresh millisecond at the poll.
        // With async swapchain release, post-wait CPU work is ~0.15 ms (no 1-3 ms fence wait), so a 2.0 ms catch
        // window recovers near-miss GPU frames (saving a full 13.9 ms repeat) without risking the display deadline.
        const uint64_t elapsed = SDL_GetTicksNS() - atomic_load(&display_frame_start_ns);
        const uint64_t budget = eye_async_copy_on() ? UINT64_C(2000000) : UINT64_C(1000000);
        if (elapsed < budget) {
            result = eye_gpu.WaitSemaphores(eye_gpu.device, &wait, budget - elapsed);
        }
    }
    if (result == VK_TIMEOUT) {
        // Not finished yet: the pair stays the current one and is asked about again, unless its producer has stalled.
        const uint64_t waited_ns = xr_runtime_pose_clock_ns() - eye_gpu.current_taken_ns;
        if (waited_ns < EYE_COPY_STALL_NS) {
            ++eye_gpu.current_unfinished;
            ++eye_gpu.pending_beats;
            if (xr_perf.enabled) ++xr_perf.pending;
            if (timeout && (eye_gpu.late_producers++ < 8 || !(eye_gpu.late_producers % 64)))
                XRLOG("eye producer not finished %llu ms after its pair was taken; the pair waits (late producers: %llu)\n",
                      (unsigned long long)(waited_ns / 1000000), (unsigned long long)eye_gpu.late_producers);
            return false;
        }
    }
    eye_gpu.producer_complete = result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
    if (result != VK_SUCCESS) {
        XRLOG("eye producer wait failed: %d; no image submission\n", result);
        xr.terminal = true;
    }
    return eye_gpu.producer_complete;
}

// Hands the current pair back to its producer once the GPU has finished with it: the producer's own work, and the
// owner's copy of it when one was submitted. False: not yet (a copy still in flight keeps the pair and everything it
// owns), or a failure that stopped the owner. copy_wait_ns bounds the wait for the copy (0 only asks).
static bool eye_retire_current_within(uint64_t copy_wait_ns) {
    if (!eye_gpu.current_valid) return true;
    if (!eye_wait_producer(EYE_GPU_WAIT_NS, false)) return false;
    if (eye_gpu.copy_pending) {
        EyeCopySlot *slot = &eye_gpu.copy_slots[eye_gpu.sync_slot];
        const uint64_t began = xr_perf.enabled ? SDL_GetTicksNS() : 0;
        VkResult result = eye_gpu.WaitForFences(eye_gpu.device, 1, &slot->fence, VK_TRUE, copy_wait_ns);
        if (xr_perf.enabled) xr_perf_add(&xr_perf.fence, SDL_GetTicksNS() - began);
        if (result == VK_TIMEOUT) {
            const uint64_t in_flight_ns = xr_runtime_pose_clock_ns() - eye_gpu.copy.submitted_ns;
            if (in_flight_ns < EYE_COPY_STALL_NS) {
                if (!eye_gpu.copy.waited) {
                    eye_gpu.copy.waited = true;
                    if (eye_gpu.late_copies++ < 8 || !(eye_gpu.late_copies % 64))
                        XRLOG("eye copy not finished after %llu ms; it stays in flight, the pair before is shown "
                              "(late copies: %llu)\n", (unsigned long long)(in_flight_ns / 1000000),
                              (unsigned long long)eye_gpu.late_copies);
                }
                return false;
            }
        }
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
            XRLOG("eye copy wait failed: %d; retaining owned resources\n", result);
            xr.terminal = true;
            return false;
        }
        if (result == VK_ERROR_DEVICE_LOST) xr.terminal = true;
        eye_gpu.copy_pending = false;
        slot->in_flight = false;
    }
    void (*release)(void *) = eye_gpu.current.release;
    void *context = eye_gpu.current.context;
    memset(&eye_gpu.current, 0, sizeof eye_gpu.current);
    eye_gpu.current_valid = eye_gpu.producer_complete = false;
    release(context);
    return true;
}

static bool eye_retire_current(void) { return eye_retire_current_within(EYE_GPU_WAIT_NS); }

// Retires one async copy slot once its fence completes within wait_ns (0: non-blocking poll).
// Source VrEyeSlot ownership (slot->pair) is released only after proven GPU completion or device loss.
static bool eye_retire_async_slot(EyeCopySlot *slot, uint64_t wait_ns) {
    if (!slot->in_flight) return true;
    const uint64_t began = xr_perf.enabled && wait_ns ? SDL_GetTicksNS() : 0;
    const VkResult result = eye_gpu.WaitForFences(eye_gpu.device, 1, &slot->fence, VK_TRUE, wait_ns);
    if (xr_perf.enabled && wait_ns) xr_perf_add(&xr_perf.fence, SDL_GetTicksNS() - began);
    if (result == VK_TIMEOUT) {
        const uint64_t in_flight_ns = xr_runtime_pose_clock_ns() - slot->submitted_ns;
        if (in_flight_ns < EYE_COPY_STALL_NS) return false;
        XRLOG("async eye copy stalled after %llu ms; retaining owned resources\n",
              (unsigned long long)(in_flight_ns / 1000000));
        xr.terminal = true;
        return false;
    }
    if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
        XRLOG("async eye copy wait failed: %d; retaining owned resources\n", result);
        xr.terminal = true;
        return false;
    }
    if (result == VK_ERROR_DEVICE_LOST) xr.terminal = true;
    void (*release)(void *) = slot->pair.release;
    void *context = slot->pair.context;
    memset(&slot->pair, 0, sizeof slot->pair);
    slot->in_flight = false;
    if (release) release(context);
    return true;
}

static void eye_poll_async_copies(void) {
    for (unsigned i = 0; i < EYE_COPY_SLOTS; ++i) {
        if (eye_gpu.copy_pending && i == eye_gpu.sync_slot) continue;
        eye_retire_async_slot(&eye_gpu.copy_slots[i], 0);
    }
}

static bool eye_drain_async_copies(uint64_t wait_ns) {
    bool all_idle = true;
    for (unsigned i = 0; i < EYE_COPY_SLOTS; ++i) {
        if (eye_gpu.copy_pending && i == eye_gpu.sync_slot) continue;
        if (!eye_retire_async_slot(&eye_gpu.copy_slots[i], wait_ns)) all_idle = false;
    }
    return all_idle && !xr.terminal;
}

static void eye_destroy_copy_slots(void) {
    for (unsigned i = 0; i < EYE_COPY_SLOTS; ++i) {
        if (eye_gpu.copy_slots[i].fence) eye_gpu.DestroyFence(eye_gpu.device, eye_gpu.copy_slots[i].fence, NULL);
        if (eye_gpu.copy_slots[i].pool) eye_gpu.DestroyCommandPool(eye_gpu.device, eye_gpu.copy_slots[i].pool, NULL);
        eye_gpu.copy_slots[i].fence = VK_NULL_HANDLE;
        eye_gpu.copy_slots[i].pool = VK_NULL_HANDLE;
        eye_gpu.copy_slots[i].command = VK_NULL_HANDLE;
    }
}

static bool eye_destroy_swapchains(void) {
    bool success = true;
    for (unsigned i = 0; i < 3; ++i) {
        if (eye_gpu.eyes[i].handle &&
            (!xr.DestroySwapchain || !xr_destroy_ok(XR_CALL("xrDestroySwapchain",
                xr.DestroySwapchain(eye_gpu.eyes[i].handle)), "xrDestroySwapchain"))) {
            // Keep the actual handle so a subsequent shutdown can retry. Do
            // not report complete cleanup after a failed child destruction.
            xr.terminal = true;
            success = false;
            continue;
        }
        free(eye_gpu.eyes[i].images);
        memset(&eye_gpu.eyes[i], 0, sizeof eye_gpu.eyes[i]);
    }
    eye_gpu.layer_valid = false; // A retained layer names these swapchains.
    eye_gpu.width = eye_gpu.height = 0;
    eye_gpu.hud_width = eye_gpu.hud_height = 0;
    eye_gpu.format = VK_FORMAT_UNDEFINED;
    return success;
}

static bool eye_destroy_hud_swapchain(void) {
    if (!eye_gpu.eyes[2].handle) return true;
    if (!xr.DestroySwapchain || !xr_destroy_ok(XR_CALL("xrDestroySwapchain",
            xr.DestroySwapchain(eye_gpu.eyes[2].handle)), "xrDestroySwapchain")) {
        xr.terminal = true;
        return false;
    }
    free(eye_gpu.eyes[2].images);
    memset(&eye_gpu.eyes[2], 0, sizeof eye_gpu.eyes[2]);
    eye_gpu.layer_valid = false;
    eye_gpu.hud_width = eye_gpu.hud_height = 0;
    return true;
}

static bool eye_create_swapchain(unsigned i, const XrSwapchainCreateInfo *info) {
    uint32_t count = 0;
    if (!xr_ok(XR_CALL("xrCreateSwapchain", xr.CreateSwapchain(xr.session, info, &eye_gpu.eyes[i].handle)), "create eye swapchain") ||
        !xr_ok(xr.EnumerateSwapchainImages(eye_gpu.eyes[i].handle, 0, &count, NULL), "eye image count") ||
        !count || count > 64) return false;
    eye_gpu.eyes[i].images = calloc(count, sizeof *eye_gpu.eyes[i].images);
    if (!eye_gpu.eyes[i].images) return false;
    for (uint32_t image = 0; image < count; ++image)
        eye_gpu.eyes[i].images[image].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
    eye_gpu.eyes[i].count = count;
    if (!xr_ok(xr.EnumerateSwapchainImages(eye_gpu.eyes[i].handle, count, &count,
        (XrSwapchainImageBaseHeader *)eye_gpu.eyes[i].images), "eye image data") || count != eye_gpu.eyes[i].count) return false;
    for (uint32_t image = 0; image < count; ++image) if (!eye_gpu.eyes[i].images[image].image) return false;
    return true;
}

static bool eye_create_targets(const XrOwnedEyePair *pair) {
    const VkFormat target = pair->format;
    XrSwapchainCreateInfo info = {.type = XR_TYPE_SWAPCHAIN_CREATE_INFO,
        .usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
        .format = target, .sampleCount = 1, .width = pair->width, .height = pair->height,
        .faceCount = 1, .arraySize = 1, .mipCount = 1};
    XrSwapchainCreateInfo hud_info = info;
    hud_info.width = pair->hud_width;
    hud_info.height = pair->hud_height;
    if (eye_gpu.eyes[0].handle && eye_gpu.eyes[1].handle && eye_gpu.width == pair->width &&
        eye_gpu.height == pair->height && eye_gpu.format == target) {
        if (!pair->hud.valid) return true;
        if (eye_gpu.eyes[2].handle && eye_gpu.hud_width == pair->hud_width &&
            eye_gpu.hud_height == pair->hud_height)
            return true;
        if (xr.max_eye_width && (pair->hud_width > xr.max_eye_width || pair->hud_height > xr.max_eye_height)) {
            static unsigned reported;
            if (reported++ < 4) XRLOG("hud image %ux%u exceeds the runtime's maximum %ux%u; pair dropped\n",
                                      pair->hud_width, pair->hud_height, xr.max_eye_width, xr.max_eye_height);
            return false;
        }
        if (eye_gpu.eyes[2].handle) {
            if (!eye_drain_async_copies(EYE_GPU_WAIT_NS)) return false;
            if (!eye_destroy_hud_swapchain()) return false;
        }
        if (!eye_create_swapchain(2, &hud_info)) goto fail;  // the HUD swapchain (D057)
        eye_gpu.hud_width = pair->hud_width;
        eye_gpu.hud_height = pair->hud_height;
        XRLOG("hud swapchain created %ux%u format=%d images=%u\n",
              pair->hud_width, pair->hud_height, (int)target, eye_gpu.eyes[2].count);
        return true;
    }
    if (xr.max_eye_width && (pair->width > xr.max_eye_width || pair->height > xr.max_eye_height ||
        (pair->hud.valid && (pair->hud_width > xr.max_eye_width || pair->hud_height > xr.max_eye_height)))) {
        static unsigned reported;
        if (reported++ < 4) XRLOG("eye/hud images %ux%u / %ux%u exceed the runtime's maximum %ux%u; pair dropped\n",
                                  pair->width, pair->height, pair->hud_width, pair->hud_height,
                                  xr.max_eye_width, xr.max_eye_height);
        return false;
    }
    uint32_t count = 0;
    if (!xr_ok(xr.EnumerateSwapchainFormats(xr.session, 0, &count, NULL), "enumerate eye formats") ||
        !count || count > 256) return false;
    int64_t formats[256];
    if (!xr_ok(xr.EnumerateSwapchainFormats(xr.session, count, &count, formats), "eye format data") || count > 256) return false;
    bool supported = false;
    for (uint32_t i = 0; i < count; ++i) if (formats[i] == target) supported = true;
    // Raw copy only: no hidden color conversion/scaling. Validate before destroying live swapchains.
    if (!supported) {
        static unsigned reported;
        if (reported++ < 4) XRLOG("eye swapchain format %d unsupported by runtime; pair dropped\n", (int)target);
        return false;
    }
    // Drain any in-flight async copies into the previous swapchains before destroying them on a resize.
    if (!eye_drain_async_copies(EYE_GPU_WAIT_NS)) return false;
    if (!eye_destroy_swapchains()) return false; // Every prior copy was fenced and released.
    for (unsigned i = 0; i < 2u; ++i) if (!eye_create_swapchain(i, &info)) goto fail;
    if (pair->hud.valid) {
        if (!eye_create_swapchain(2, &hud_info)) goto fail;
        eye_gpu.hud_width = pair->hud_width;
        eye_gpu.hud_height = pair->hud_height;
        XRLOG("hud swapchain created %ux%u format=%d images=%u\n",
              pair->hud_width, pair->hud_height, (int)target, eye_gpu.eyes[2].count);
    }
    eye_gpu.width = pair->width; eye_gpu.height = pair->height; eye_gpu.format = target;
    XRLOG("eye swapchains created %ux%u format=%d images=%u/%u\n",
          pair->width, pair->height, (int)target, eye_gpu.eyes[0].count, eye_gpu.eyes[1].count);
    if (!eye_gpu.copy_slots[0].pool) {
        for (unsigned s = 0; s < EYE_COPY_SLOTS; ++s) {
            VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .queueFamilyIndex = eye_gpu.queue_family};
            if (eye_gpu.CreateCommandPool(eye_gpu.device, &pool, NULL, &eye_gpu.copy_slots[s].pool) != VK_SUCCESS) goto fail;
            VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = eye_gpu.copy_slots[s].pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            if (eye_gpu.AllocateCommandBuffers(eye_gpu.device, &alloc, &eye_gpu.copy_slots[s].command) != VK_SUCCESS) goto fail;
            VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (eye_gpu.CreateFence(eye_gpu.device, &fence, NULL, &eye_gpu.copy_slots[s].fence) != VK_SUCCESS) goto fail;
        }
    }
    return true;
fail:
    eye_destroy_swapchains();
    eye_destroy_copy_slots();
    return false;
}

static bool eye_take_pending(uint64_t *epoch) {
    if (eye_gpu.current_valid) return false;
    pthread_mutex_lock(&eye_mailbox_lock);
    if (eye_gpu.pending_count) {  // the oldest
        eye_gpu.current = eye_gpu.pending[0];
        *epoch = eye_gpu.pending_epoch[0];
        eye_gpu.current_offered_ns = eye_gpu.pending_offered_ns[0];
        eye_gpu.current_taken_ns = xr_runtime_pose_clock_ns();
        eye_gpu.current_unfinished = 0;
        eye_gpu.current_valid = true;
        const unsigned rest = --eye_gpu.pending_count;
        memmove(eye_gpu.pending, eye_gpu.pending + 1, rest * sizeof *eye_gpu.pending);
        memmove(eye_gpu.pending_epoch, eye_gpu.pending_epoch + 1, rest * sizeof *eye_gpu.pending_epoch);
        memmove(eye_gpu.pending_offered_ns, eye_gpu.pending_offered_ns + 1, rest * sizeof *eye_gpu.pending_offered_ns);
        memset(&eye_gpu.pending[rest], 0, sizeof eye_gpu.pending[rest]);
    }
    pthread_mutex_unlock(&eye_mailbox_lock);
    return eye_gpu.current_valid;
}

// Shown only in the game boot and the LOCAL definition it was rendered in (D101: not refused by age or tracking).
static bool eye_pair_current(uint64_t epoch) {
    return !xr.terminal && !atomic_load(&stop_requested) && epoch == atomic_load(&reset_epoch) &&
        eye_gpu.current.render_pose.local_definition == atomic_load(&local_definition);
}

// The pairs that can no longer be shown go back to their producer unshown: of another game boot or LOCAL definition,
// or offered while the session does not run (running false: the headset taken off, before the session starts). Those
// would otherwise keep their producer's slots until the session ran again, and then show a frame of minutes before
// (the independent review of the cleanup, finding 2). A pair whose copy is in flight stays: its swapchain images are
// released only by eye_copy_finish.
static void eye_retire_obsolete(bool running) {
    eye_poll_async_copies();
    if (!running && !eye_gpu.copy_pending && !eye_retire_current()) return;
    for (unsigned slot = 0; slot < EYE_QUEUE; ++slot) {  // oldest first, while the owner waits on none
        bool obsolete = false;
        pthread_mutex_lock(&eye_mailbox_lock);
        if (eye_gpu.pending_count) {
            obsolete = !running || eye_gpu.pending_epoch[0] != atomic_load(&reset_epoch) ||
                eye_gpu.pending[0].render_pose.local_definition != atomic_load(&local_definition);
        }
        pthread_mutex_unlock(&eye_mailbox_lock);
        uint64_t epoch = 0;
        if (!obsolete || !eye_take_pending(&epoch) || !eye_retire_current()) return;
    }
}

// D081: of the pair the owner waits on and those queued behind it, the newest whose producer has finished is shown;
// the older ones go back to their producer unshown, never copied. A finished pair proves the older ones finished only
// when they signal the same timeline at lower values (one queue, in submission order); otherwise each is taken in turn.
// A single pair keeps the usual poll in eye_copy_pair.
static void eye_take_newest_finished(void) {
    if (eye_gpu.copy_pending) return;
    XrOwnedEyePair queued[EYE_QUEUE];
    pthread_mutex_lock(&eye_mailbox_lock);
    const unsigned count = eye_gpu.pending_count;  // (only this owner removes pairs: these stay queued)
    memcpy(queued, eye_gpu.pending, count * sizeof *queued);
    pthread_mutex_unlock(&eye_mailbox_lock);
    if (count + eye_gpu.current_valid < 2) return;
    int newest = -1;
    for (int i = (int)count - 1; i >= 0 && newest < 0; --i) {
        const XrOwnedEyePair *pair = &queued[i];
        bool ordered = !eye_gpu.current_valid || (eye_gpu.current.ready_timeline == pair->ready_timeline &&
                                                  eye_gpu.current.ready_value <= pair->ready_value);
        for (int j = 0; j < i && ordered; ++j)
            ordered = queued[j].ready_timeline == pair->ready_timeline && queued[j].ready_value <= pair->ready_value;
        if (!ordered) continue;
        VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
            .pSemaphores = &pair->ready_timeline, .pValues = &pair->ready_value};
        if (eye_gpu.WaitSemaphores(eye_gpu.device, &wait, 0) == VK_SUCCESS) newest = i;
    }
    if (newest < 0) return;
    // The older ones finished before it: their producer waits return at once, then their release.
    const bool waited_on = eye_gpu.current_valid;
    if (!eye_retire_current()) return;
    unsigned skipped = waited_on;
    uint64_t epoch = 0;
    for (int i = 0; i < newest; ++i, ++skipped)
        if (!eye_take_pending(&epoch) || !eye_retire_current()) return;
    eye_gpu.skipped += skipped;
    if (xr_perf.enabled) xr_perf.skipped += skipped;
    if (eye_take_pending(&eye_gpu.current_epoch)) eye_gpu.producer_complete = true;
}

// Releases acquired swapchain images for eye_gpu.copy and promotes its layers if the epoch/LOCAL/session still match.
// Used both immediately after vkQueueSubmit in async FIFO mode and after fence completion in sync mode.
static void eye_release_and_promote(bool copied) {
    const uint64_t epoch = eye_gpu.copy.epoch;
    const XrPoseSnapshot *render_pose = &eye_gpu.copy.render_pose;
    const bool panel = eye_gpu.copy.panel, hud = eye_gpu.copy.hud;
    bool success = copied && epoch == atomic_load(&reset_epoch) &&
        render_pose->local_definition == atomic_load(&local_definition) && !atomic_load(&stop_requested);
    for (unsigned i = 0; i < eye_gpu.copy.images && copied; ++i) {
        XrSwapchainImageReleaseInfo release = {.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (!xr_ok(XR_CALL("xrReleaseSwapchainImage", xr.ReleaseSwapchainImage(eye_gpu.eyes[i].handle, &release)), "release eye")) {
            xr.terminal = true;
            success = false;
        }
    }
    if (success) {
        memcpy(eye_gpu.layer_views, eye_gpu.copy.views, sizeof eye_gpu.layer_views);
        eye_gpu.layer_quad = eye_gpu.copy.quad;
        eye_gpu.layer_panel = panel;
        eye_gpu.layer_hud = hud;
        eye_gpu.layer_epoch = epoch;
        eye_gpu.layer_local = render_pose->local_definition;
        eye_gpu.layer_published_ns = render_pose->published_monotonic_ns;
        eye_gpu.layer_valid = true;
        ++eye_gpu.copied;
    } else eye_gpu.layer_valid = false;
}

// Synchronous copy completion (Oculus 1.208.0 or SAVAGEWIND_PC_VR_SYNC_COPY=1): waits on the copy's fence, hands the
// pair back to its producer, releases swapchain images, and promotes the layers.
static void eye_copy_finish(void) {
    // Completion before xrReleaseSwapchainImage also protects source ownership. The first time the owner waits, within
    // the copy's bound (EYE_COPY_WAIT_NS); a copy already late is only asked about.
    if (!eye_retire_current_within(eye_gpu.copy.waited ? 0 : EYE_COPY_WAIT_NS)) {
        if (xr.terminal) eye_gpu.layer_valid = false;
        return;
    }
    if (eye_gpu.copy.waited && (eye_gpu.late_copies <= 8 || !(eye_gpu.late_copies % 64)))
        XRLOG("late eye copy finished after %llu ms\n",
              (unsigned long long)((xr_runtime_pose_clock_ns() - eye_gpu.copy.submitted_ns) / 1000000));
    eye_release_and_promote(!xr.terminal);
}

// Copies a newly admitted pair once into fresh swapchain images. A producer
// that has not signalled yet keeps its pair for the next display frame, and so does a copy the GPU has not finished.
static void eye_copy_pair(bool may_render) {
    eye_poll_async_copies();
    if (xr.terminal) {
        eye_gpu.layer_valid = false;
        return;
    }
    if (eye_gpu.copy_pending) {  // a synchronous copy from an earlier display frame, still in flight
        eye_copy_finish();
        return;
    }
    eye_take_newest_finished();
    if (!eye_gpu.current_valid && !eye_take_pending(&eye_gpu.current_epoch)) return;
    const uint64_t epoch = eye_gpu.current_epoch;
    const XrOwnedEyePair *pair = &eye_gpu.current;
    const bool target_world = xr_target_refresh_enabled && may_render && !pair->panel.valid &&
                              eye_pair_current(epoch);
    const bool at_target = target_world && xr_refresh_target_distance(&eye_gpu.target, pair->game_present_id) == 0;
    if (!eye_wait_producer(0, at_target)) return;
    if (target_world && xr_refresh_target_hold_ready(&eye_gpu.target, pair->game_present_id))
        return;  // Retain the source pair before acquiring any swapchain image.
    // The pair's spare time: how long before this display frame started it was offered (0 when offered after;
    // over a display period when its producer had not finished at an earlier display frame). Used by both the
    // late-frame trace and adaptive headset pacing (pc_vr_pace.c).
    const uint64_t frame_start_ns = atomic_load(&display_frame_start_ns);
    const uint64_t spare_ns = frame_start_ns > eye_gpu.current_offered_ns ? frame_start_ns - eye_gpu.current_offered_ns : 0;
    eye_copied_pair.spare_ns = spare_ns;
    eye_copied_pair.unfinished = eye_gpu.current_unfinished;
    XrCompositionLayerProjectionView views[2];
    XrCompositionLayerQuad quad = {.type = XR_TYPE_COMPOSITION_LAYER_QUAD};
    bool panel = false, hud = false;
    uint32_t index[3] = {0, 0, 0}, images = 2;
    if (!may_render || !eye_pair_current(epoch)) goto done;
    panel = pair->panel.valid;
    hud = pair->hud.valid;
    images = hud ? 3 : 2;
    if (!eye_create_targets(pair)) goto done;
    // Pick an idle copy slot; if every slot is still in flight (2 consecutive GPU copies unfinished), do one bounded
    // wait on the oldest slot and defer this pair to the next display frame on timeout rather than blocking or overwriting.
    unsigned slot_index = EYE_COPY_SLOTS;
    for (unsigned offset = 0; offset < EYE_COPY_SLOTS; ++offset) {
        const unsigned candidate = (eye_gpu.copy_next + offset) % EYE_COPY_SLOTS;
        if (!eye_gpu.copy_slots[candidate].in_flight) { slot_index = candidate; break; }
    }
    if (slot_index == EYE_COPY_SLOTS) {
        unsigned oldest = 0;
        for (unsigned i = 1; i < EYE_COPY_SLOTS; ++i)
            if (eye_gpu.copy_slots[i].submitted_ns < eye_gpu.copy_slots[oldest].submitted_ns) oldest = i;
        if (!eye_retire_async_slot(&eye_gpu.copy_slots[oldest], EYE_COPY_WAIT_NS)) {
            if (xr.terminal) { eye_gpu.layer_valid = false; return; }
            if (eye_gpu.late_copies++ < 8 || !(eye_gpu.late_copies % 64))
                XRLOG("all %u async eye copy slots busy; deferring new pair (late copies: %llu)\n",
                      (unsigned)EYE_COPY_SLOTS, (unsigned long long)eye_gpu.late_copies);
            return;
        }
        slot_index = oldest;
    }
    EyeCopySlot *slot = &eye_gpu.copy_slots[slot_index];
    for (unsigned i = 0; i < images; ++i) {
        XrSwapchainImageAcquireInfo acquire = {.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (!xr_ok(XR_CALL("xrAcquireSwapchainImage", xr.AcquireSwapchainImage(eye_gpu.eyes[i].handle, &acquire, &index[i])), "acquire eye")) goto failed_xr;
        XrSwapchainImageWaitInfo wait = {.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, .timeout = (XrDuration)EYE_GPU_WAIT_NS};
        XrResult result = XR_CALL("xrWaitSwapchainImage", xr.WaitSwapchainImage(eye_gpu.eyes[i].handle, &wait));
        // A timeout keeps the same acquisition pending. Retry it once, never
        // acquire another image or copy/release before a successful wait.
        // Keep the owner bounded: persistent stalls still fail closed.
        if (result == XR_TIMEOUT_EXPIRED && !atomic_load(&stop_requested)) {
            XRLOG("eye swapchain wait timeout eye=%u; retrying same acquisition once\n", i);
            result = XR_CALL("xrWaitSwapchainImage(retry)", xr.WaitSwapchainImage(eye_gpu.eyes[i].handle, &wait));
        }
        // XR_TIMEOUT_EXPIRED is a success-class code but does NOT grant access.
        // (an acquired image whose wait failed is left to session destruction: never copied into or released)
        if (result != XR_SUCCESS || index[i] >= eye_gpu.eyes[i].count) goto failed_xr;
    }
    if (eye_gpu.ResetCommandPool(eye_gpu.device, slot->pool, 0) != VK_SUCCESS ||
        eye_gpu.ResetFences(eye_gpu.device, 1, &slot->fence) != VK_SUCCESS) goto failed_gpu;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (eye_gpu.BeginCommandBuffer(slot->command, &begin) != VK_SUCCESS) goto failed_gpu;
    // Batch all swapchain image layout transitions into 2 pipeline barriers (pre-copy and post-copy) so the GPU can
    // overlap left, right, and HUD image copies concurrently.
    VkImageMemoryBarrier pre_barriers[3], post_barriers[3];
    uint32_t barrier_count = 0;
    for (unsigned i = 0; i < images; ++i) {
        VkImage image = eye_gpu.eyes[i].images[index[i]].image;
        pre_barriers[barrier_count] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
            .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1}};
        post_barriers[barrier_count] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
            .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1}};
        ++barrier_count;
    }
    eye_gpu.CmdPipelineBarrier(slot->command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, barrier_count, pre_barriers);
    for (unsigned i = 0; i < images; ++i) {
        VkImage image = eye_gpu.eyes[i].images[index[i]].image;
        const uint32_t copy_width = i < 2 ? pair->width : pair->hud_width;
        const uint32_t copy_height = i < 2 ? pair->height : pair->hud_height;
        VkImageCopy region = {.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .extent = {copy_width, copy_height, 1}};
        eye_gpu.CmdCopyImage(slot->command, i < 2 ? pair->images[i] : pair->hud_image, VK_IMAGE_LAYOUT_GENERAL,
            image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        if (i == 2) continue;  // (the HUD: its quad below)
        const XrEyeSnapshot *eye = &pair->render_pose.eyes[i];
        views[i] = (XrCompositionLayerProjectionView){.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
            .pose = {.orientation = {eye->orientation_xyzw[0], eye->orientation_xyzw[1], eye->orientation_xyzw[2], eye->orientation_xyzw[3]},
                .position = {eye->position_xyz[0], eye->position_xyz[1], eye->position_xyz[2]}},
            .fov = {eye->fov_left_right_up_down[0], eye->fov_left_right_up_down[1], eye->fov_left_right_up_down[2], eye->fov_left_right_up_down[3]},
            .subImage = {.swapchain = eye_gpu.eyes[i].handle,
                .imageRect = {.extent = {(int32_t)pair->width, (int32_t)pair->height}}, .imageArrayIndex = 0}};
    }
    eye_gpu.CmdPipelineBarrier(slot->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        0, 0, NULL, 0, NULL, barrier_count, post_barriers);
    if (panel || hud) {
        // A menu panel shows one eye image; the HUD its own image, premultiplied, over the projection (D057).
        const XrEyePanel *shown = hud ? &pair->hud : &pair->panel;
        quad = (XrCompositionLayerQuad){.type = XR_TYPE_COMPOSITION_LAYER_QUAD, .space = xr.local,
            .layerFlags = hud ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0,
            .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
            .subImage = {.swapchain = eye_gpu.eyes[hud ? 2 : shown->eye].handle, .imageArrayIndex = 0,
                .imageRect = {.offset = {shown->rect[0], shown->rect[1]}, .extent = {shown->rect[2], shown->rect[3]}}},
            .pose = {.orientation = {shown->orientation_xyzw[0], shown->orientation_xyzw[1], shown->orientation_xyzw[2],
                                     shown->orientation_xyzw[3]},
                .position = {shown->position_xyz[0], shown->position_xyz[1], shown->position_xyz[2]}},
            .size = {shown->width_m, shown->height_m}};
    }
    if (eye_gpu.EndCommandBuffer(slot->command) != VK_SUCCESS) goto failed_gpu;
    // The GPU wait provides cross-queue memory visibility even though the CPU
    // already waited to make drop/retirement paths safe. Host waiting alone is
    // not a substitute for the image read's semaphore memory dependency.
    VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &pair->ready_value};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &timeline,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &pair->ready_timeline, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &slot->command};
    eye_copied_pair.game_present_id = pair->game_present_id;
    if (eye_gpu.QueueSubmit(xr.queue, 1, &submit, slot->fence) != VK_SUCCESS) goto failed_gpu;
    const uint64_t submitted_ns = xr_runtime_pose_clock_ns();
    // What the copy's completion needs: from here the pair's images are the GPU's until slot->fence, and every
    // swapchain image 0 to images - 1 is acquired and waited.
    memcpy(eye_gpu.copy.views, views, sizeof views);
    eye_gpu.copy.quad = quad;
    eye_gpu.copy.render_pose = pair->render_pose;
    eye_gpu.copy.epoch = epoch;
    eye_gpu.copy.submitted_ns = submitted_ns;
    eye_gpu.copy.images = images;
    eye_gpu.copy.panel = panel;
    eye_gpu.copy.hud = hud;
    eye_gpu.copy.waited = false;
    slot->submitted_ns = submitted_ns;
    slot->in_flight = true;
    eye_gpu.copy_next = (slot_index + 1) % EYE_COPY_SLOTS;
    if (eye_async_copy_on()) {
        // Under XR_KHR_vulkan_enable2, the compositor reads released swapchain images on xr.queue in FIFO order after
        // this submission. Release swapchains and promote layers immediately (zero host fence wait); slot->pair keeps
        // the producer's VrEyeSlot owned until slot->fence signals on a later display frame.
        slot->pair = eye_gpu.current;
        memset(&eye_gpu.current, 0, sizeof eye_gpu.current);
        eye_gpu.current_valid = eye_gpu.producer_complete = false;
        eye_release_and_promote(true);
        return;
    }
    eye_gpu.sync_slot = slot_index;
    eye_gpu.copy_pending = true;
    eye_copy_finish();
    return;
failed_gpu:
    XRLOG("eye copy Vulkan operation failed; restart required\n");
failed_xr:
    xr.terminal = true;
done:
    // Nothing was submitted: the pair goes back uncopied, and no swapchain image is released (one acquired before a
    // failure is left to session destruction).
    eye_retire_current();
    if (xr.terminal) eye_gpu.layer_valid = false;
}

// The retained layers for this display frame, as a count: the projection
// with the poses/FOV the eyes were rendered with (never the newer locate, so
// the compositor reprojects them) and a HUD pair's quad on top, or a menu
// panel's quad alone.
static uint32_t eye_layer_current(bool may_render, XrCompositionLayerProjection *projection,
                                  const XrCompositionLayerBaseHeader *layers[2]) {
    if (!eye_gpu.layer_valid) {
        // Age/reference count the frame that retires the retained layer.
        // Later frames have no current pair; do not carry an obsolete cause
        // across a new producer attempt, reset or reference-space definition.
        eye_gpu.zero_outcome = eye_gpu.current_valid ? FRAME_PRODUCER_PENDING : FRAME_NO_PAIR;
        return 0;
    }
    if (xr.terminal || atomic_load(&stop_requested)) {
        eye_gpu.zero_outcome = xr.terminal ? FRAME_TERMINAL : FRAME_CANCELLED;
        eye_gpu.layer_valid = false;
        return 0;
    }
    if (eye_gpu.layer_epoch != atomic_load(&reset_epoch) ||
        eye_gpu.layer_local != atomic_load(&local_definition)) {
        eye_gpu.zero_outcome = FRAME_REFERENCE;
        eye_gpu.layer_valid = false;
        return 0;
    }
    if (!may_render) return 0;  // (run_frame names the outcome: not visible, or should not render)
    eye_gpu.zero_outcome = FRAME_NO_PAIR;
    if (eye_gpu.layer_panel) {
        layers[0] = (const XrCompositionLayerBaseHeader *)&eye_gpu.layer_quad;
        return 1;
    }
    *projection = (XrCompositionLayerProjection){.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION,
        .space = xr.local, .viewCount = 2, .views = eye_gpu.layer_views};
    layers[0] = (const XrCompositionLayerBaseHeader *)projection;
    if (!eye_gpu.layer_hud) return 1;
    layers[1] = (const XrCompositionLayerBaseHeader *)&eye_gpu.layer_quad;
    return 2;
}

// may_render: the session is visible and the runtime asks for this frame's layers.
static uint32_t eye_submit_layers(bool may_render, XrCompositionLayerProjection *projection,
                                  const XrCompositionLayerBaseHeader *layers[2]) {
    eye_copy_pair(may_render);
    return eye_layer_current(may_render, projection, layers);
}

// Called on XR_SESSION_STATE_STOPPING after vkQueueWaitIdle(xr.queue) and before xrEndSession: retire any in-flight
// copy and release its acquired swapchain images without promoting a stale frame as the retained layer.
static void eye_finish_pending_for_stop(void) {
    eye_drain_async_copies(EYE_GPU_WAIT_NS);
    if (!eye_gpu.copy_pending) return;
    const bool retired = eye_retire_current_within(EYE_GPU_WAIT_NS);
    eye_gpu.layer_valid = false;
    if (!retired || xr.terminal) return;
    for (unsigned i = 0; i < eye_gpu.copy.images; ++i) {
        XrSwapchainImageReleaseInfo release = {.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (!xr_ok(XR_CALL("xrReleaseSwapchainImage", xr.ReleaseSwapchainImage(eye_gpu.eyes[i].handle, &release)), "release eye"))
            xr.terminal = true;
    }
}

static bool eye_retire_async_shutdown(void) {
    const uint64_t began = xr_runtime_pose_clock_ns();
    for (;;) {
        bool any_in_flight = false;
        for (unsigned i = 0; i < EYE_COPY_SLOTS; ++i) {
            if (eye_gpu.copy_pending && i == eye_gpu.sync_slot) continue;
            if (!eye_gpu.copy_slots[i].in_flight) continue;
            if (!eye_retire_async_slot(&eye_gpu.copy_slots[i], EYE_GPU_WAIT_NS)) any_in_flight = true;
        }
        if (!any_in_flight) return true;
        if (xr.terminal || xr_runtime_pose_clock_ns() - began >= EYE_COPY_STALL_NS) return false;
        SDL_Delay(5);
    }
}

static bool eye_retire_current_shutdown(void) {
    if (!eye_gpu.current_valid) return true;
    const uint64_t began = xr_runtime_pose_clock_ns();
    while (!eye_retire_current()) {
        if (xr.terminal || xr_runtime_pose_clock_ns() - began >= EYE_COPY_STALL_NS) return false;
        SDL_Delay(5);
    }
    return true;
}

static bool eye_gpu_shutdown(void) {
    if (!eye_retire_async_shutdown()) return false;
    if (!eye_retire_current_shutdown()) return false;
    uint64_t epoch = 0;
    while (eye_take_pending(&epoch)) if (!eye_retire_current_shutdown()) return false;
    if (!eye_destroy_swapchains()) return false;
    eye_destroy_copy_slots();
    memset(&eye_copied_pair, 0, sizeof eye_copied_pair);
    pthread_mutex_lock(&eye_mailbox_lock);
    memset(&eye_gpu, 0, sizeof eye_gpu);
    pthread_mutex_unlock(&eye_mailbox_lock);
    return true;
}
