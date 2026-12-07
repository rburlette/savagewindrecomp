// Synthetic IPC requests exercise the actual AM handler and PC VR Labo motion state; no game data or guest execution.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_pc_vr_rt_log.h"
#include "../runtime/services/am.c"
#include "../runtime/services/pc_vr_labo_motion.c"

static bool test_pc_vr;
bool pc_vr_enabled(void) { return test_pc_vr; }

// These unrelated dependencies must not be reached by the tested commands.
KMutex g_klock;  // (single-threaded fixture: the kernel lock is a no-op)
void klock(void) {}
void kmutex_unlock(KMutex *m) { (void)m; }
const uint8_t g_user_id[16] = {0};
KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    (void)w; (void)r; abort();
}
void kernel_signal(KObject *o) { (void)o; abort(); }
Service *service_new(const char *name, ServiceHandler handler, void *state) {
    (void)name; (void)handler; (void)state; abort();
}
void ipc_return_object(IpcResp *resp, Service *service) { (void)resp; (void)service; abort(); }
const char *language_text_code(void) { abort(); }

static unsigned checks;
static void check(int ok, const char *what) {
    ++checks;
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); exit(1); }
}

static void query(uint32_t cmd, uint32_t value, uint32_t size) {
    Service service = {.name = "ICommonStateGetter", .handler = common_state_getter};
    Service original_service = service;
    IpcReq req = {.cmd = cmd};
    IpcReq original_req = req;
    struct { uint64_t before; IpcResp response; uint64_t after; } guarded = {0};
    guarded.before = 0x123456789abcdef0ull;
    guarded.after = 0xfedcba9876543210ull;
    service.handler(&service, &req, &guarded.response);
    IpcResp expected = {0};
    if (size == 1) expected.data[0] = (uint8_t)value;
    else if (size == 4) memcpy(expected.data, &value, sizeof value);
    expected.data_size = size;
    check(guarded.response.result == 0, "handler succeeds");
    check(guarded.response.data_size == size, "exact output width");
    check(memcmp(&guarded.response, &expected, sizeof expected) == 0,
          "exact payload with no handles or objects");
    check(memcmp(&req, &original_req, sizeof req) == 0, "request unchanged");
    check(memcmp(&service, &original_service, sizeof service) == 0, "service unchanged");
    check(guarded.before == 0x123456789abcdef0ull &&
          guarded.after == 0xfedcba9876543210ull, "response boundaries unchanged");
}

int main(void) {
    test_pc_vr = false;
    labo_motion_reset();
    am_reset();
    check(!labo_motion_active(), "default disabled");
    check(!labo_motion_sample_acquire(), "default sample acquire fails without holding lock");
    query(5, 1, 1); query(6, 1, 4);
    query(50, 0, 0); query(53, 0, 0); query(50, 0, 0);
    check(!labo_motion_active(), "default begin has no effect");
    query(54, 0, 0);

    test_pc_vr = true;
    query(5, 1, 1); query(6, 1, 4);  // docked + boost retained in PC VR
    query(50, 0, 4);
    check(!labo_motion_sample_acquire(), "inactive sample acquire fails without holding lock");
    query(53, 0, 0);
    check(labo_motion_active(), "begin activates state");
    check(labo_motion_sample_acquire(), "PC VR sample delivery enabled");
    labo_motion_sample_release();
    query(50, 1, 4);
    query(53, 0, 0); query(50, 1, 4);  // idempotent begin
    query(54, 0, 0);
    check(!labo_motion_active(), "end deactivates state");
    check(!labo_motion_sample_acquire(), "PC VR end prevents sample delivery");
    query(50, 0, 4);
    query(54, 0, 0); query(50, 0, 4);  // idempotent end
    query(53, 0, 0);
    labo_motion_reset();
    am_reset();
    query(50, 0, 4);
    query(5, 1, 1); query(6, 1, 4);
    check(!labo_motion_active(), "PC VR reset clears lifecycle while retaining docked/boost");
    test_pc_vr = false;
    printf("PASS: %u AM Labo motion checks; actual handler, PC VR lifecycle and reset\n", checks);
    return 0;
}
