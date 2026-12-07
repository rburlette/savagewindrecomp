// Asset-free check of PC VR's marker links (runtime/pc_vr_hud.c, [pc-vr-marker-link]): the game's stores of the HUD
// helper's result into a pane bind that pane to the helper's report, by where the helper wrote it and never by
// position, and the binding answers each draw (pc_vr_marker_drawing). Covers a bind, a rebind, the lookup through a
// parent pane, no binding (0), refused stores (no report left, another buffer, a dropped report, a balloon's dropped
// report, a report from before a reboot) leaving the pane's world point unknown (0) until a good store binds it again,
// the game's fixed HUD place (flat), a component's pane, a speech balloon, a bound report older than the ring, the
// table cleared when a world screen comes with a new object, the totals' cadence and counts, the reset, a full table
// and the report numbers' wrap. The guest memory is a block allocated at the guest heap's address; no game, GPU or
// headset is involved. --log keeps the runtime's log lines.
#include "test_pc_vr_rt_log.h"
#include "../runtime/pc_vr_hud.c"
#include "test_pc_vr_settings.h"  // (the play configuration's defaults: no pane or screen log)

#include <math.h>
#include <windows.h>

GameSites g_site;
static uint64_t fixture_present = 100;
static bool fixture_pc_vr = true;
uint64_t renderer_present_count(void) { return fixture_present; }
bool pc_vr_enabled(void) { return fixture_pc_vr; }
void rt_fatal_trace(void) { abort(); }

#define FIXTURE_HEAP_BYTES 0x400000ull
uint64_t kernel_heap_size(void) { return FIXTURE_HEAP_BYTES; }

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; if (failures < 10) printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

// Where things are in the fixture's guest memory.
#define CHILD_PANE (HEAP_BASE + 0x1000)       // a pane drawn under PARENT_PANE
#define PARENT_PANE (HEAP_BASE + 0x2000)      // the pane the stores write
#define BALLOON_PANE (HEAP_BASE + 0x3000)
#define COMPONENT (HEAP_BASE + 0x4000)        // a HUD component, its pane at [[+8] + 0x18]
#define PANE_HOLDER (HEAP_BASE + 0x4100)
#define COMPONENT_PANE (HEAP_BASE + 0x5000)
#define EMPTY_COMPONENT (HEAP_BASE + 0x6000)  // a component without a pane holder
#define LONE_PANE (HEAP_BASE + 0x7000)        // a pane no store writes
#define SPARE_PANE (HEAP_BASE + 0x7800)
#define HELPER_OUTPUT (HEAP_BASE + 0x8000)    // the buffer the helper writes (a caller's stack)
#define HELPER_CAMERA (HEAP_BASE + 0x8010)
#define OTHER_BUFFER (HEAP_BASE + 0x8040)
#define BALLOON_STACK (HEAP_BASE + 0x9000)
#define BALLOON_FRAME (HEAP_BASE + 0x9100)
#define WORLD_SCREEN (HEAP_BASE + 0xa000)     // a world screen's object (MainScreen3D_00)
#define NEW_WORLD_SCREEN (HEAP_BASE + 0xa400) // the same screen made anew
#define FLAT_SCREEN (HEAP_BASE + 0xa800)      // another screen's object (MainScreen_00)
#define NEW_FLAT_SCREEN (HEAP_BASE + 0xac00)
#define SCREEN_NAMES (HEAP_BASE + 0xb000)     // their layout names, 0x40 apart
#define MANY_PANES (HEAP_BASE + 0x100000)     // the panes that fill the table, 0x80 apart
#define SCREEN_TAG 1

static Cpu cpu;

static void put_float(uint64_t address, float value) { memcpy((void *)(uintptr_t)address, &value, 4); }
static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, 4);
    return bits;
}
static void put_pointer(uint64_t address, uint64_t value) { memcpy((void *)(uintptr_t)address, &value, 8); }

// The helper reports a position written to HELPER_OUTPUT; returns the report's number (0: dropped).
static uint32_t helper_reports(float x, float y) {
    const uint32_t before = last_seq;
    put_float(HELPER_OUTPUT, x);
    put_float(HELPER_OUTPUT + 4, y);
    put_float(HELPER_CAMERA, 1);
    put_float(HELPER_CAMERA + 4, 2);
    put_float(HELPER_CAMERA + 8, -30);
    rt_hud_point(&cpu, HELPER_OUTPUT, HELPER_CAMERA);
    return last_seq != before ? last_seq : 0;
}

// The marker a draw under the pane gets (pc_vr_marker_drawing).
static uint32_t draw_under(uint64_t pane) {
    const uint64_t previous = rt_pane_draw_begin(pane);
    const uint32_t marker = pc_vr_marker_drawing(SCREEN_TAG);
    rt_pane_draw_end(previous);
    return marker;
}

// The table's entry for the pane (NULL: none).
static const MarkerLink *entry(uint64_t pane) { return marker_link_slot(pane, false); }

static bool in_state(uint64_t pane, MarkerPaneState state) {
    const MarkerLink *link = entry(pane);
    return link && link->state == state;
}

static bool bound_to(uint64_t pane, uint32_t seq) {
    const MarkerLink *link = entry(pane);
    return link && link->state == MARKER_PANE_BOUND && link->report.seq == seq;
}

static void reboot(void) {
    pc_vr_hud_reset();
    pc_vr_marker_link_reset();
}

int main(int argc, char **argv) {
    if (!(argc > 1 && !strcmp(argv[1], "--log"))) (void)!freopen("NUL", "w", stderr);
    test_pc_vr_configure((const char *const[]){"vr", "1", NULL});
    void *heap = VirtualAlloc((void *)(uintptr_t)HEAP_BASE, FIXTURE_HEAP_BYTES, MEM_RESERVE | MEM_COMMIT,
                              PAGE_READWRITE);
    if (heap != (void *)(uintptr_t)HEAP_BASE) {
        printf("marker link fixture: the guest heap's address is taken\n");
        return 1;
    }
    put_pointer(CHILD_PANE + PANE_PARENT, PARENT_PANE);
    memcpy((void *)(uintptr_t)(PARENT_PANE + PANE_NAME), "P_Fixture_00", 13);
    put_pointer(COMPONENT + COMPONENT_PANE_HOLDER, PANE_HOLDER);
    put_pointer(PANE_HOLDER + HOLDER_PANE, COMPONENT_PANE);

    // A bind: the store reads the buffer the helper just wrote. The report is used up.
    const uint32_t first = helper_reports(100, 200);
    CHECK(first);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 3);
    CHECK(bound_to(PARENT_PANE, first));
    CHECK(marker_link_counts.bound == 1 && marker_link_panes == 1);
    CHECK(helper_report.state == HELPER_REPORT_USED);
    // A draw under the bound pane's child: the binding found through the parent answers.
    CHECK(draw_under(CHILD_PANE) == first);
    CHECK(draw_under(PARENT_PANE) == first);
    // A pane no store wrote: 0, no marker.
    CHECK(draw_under(LONE_PANE) == 0);
    CHECK(marker_link_counts.draws_bound == 2 && !marker_link_counts.draws_flat);

    // A second store without a new report binds nothing: refused, the pane's world point unknown, its draws 0 (the
    // renderer leaves a world screen's such draws out), never flat.
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 3);
    CHECK(in_state(PARENT_PANE, MARKER_PANE_UNKNOWN));
    CHECK(marker_link_counts.unknown == 1 && !marker_link_counts.released);
    CHECK(draw_under(CHILD_PANE) == 0);
    // A store that reads another buffer than the helper wrote: refused too.
    CHECK(helper_reports(100, 200));
    rt_marker_pane_bind(PARENT_PANE, OTHER_BUFFER, 4);
    CHECK(in_state(PARENT_PANE, MARKER_PANE_UNKNOWN) && marker_link_counts.unknown == 2);
    CHECK(helper_report.state == HELPER_REPORT_USED);
    CHECK(draw_under(CHILD_PANE) == 0);

    // A good store binds the pane again; a rebind replaces its report.
    const uint32_t rebound = helper_reports(100, 200);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 5);
    CHECK(bound_to(PARENT_PANE, rebound) && marker_link_panes == 1);
    CHECK(draw_under(CHILD_PANE) == rebound);
    // A newer report at the same position, stored into another pane, does not change this pane's answer.
    CHECK(helper_reports(100, 200));
    rt_marker_pane_bind(SPARE_PANE, HELPER_OUTPUT, 6);
    CHECK(draw_under(CHILD_PANE) == rebound);
    // Presents later, without new reports: no age limits a binding.
    fixture_present = 110;
    CHECK(draw_under(CHILD_PANE) == rebound);

    // A component's pane, bound, then given the game's fixed HUD place: flat.
    const uint32_t wheel = helper_reports(7, 8);
    rt_marker_component_bind(COMPONENT, HELPER_OUTPUT, 9);
    CHECK(bound_to(COMPONENT_PANE, wheel));
    CHECK(draw_under(COMPONENT_PANE) == wheel);
    rt_marker_component_release(COMPONENT, 11);
    CHECK(in_state(COMPONENT_PANE, MARKER_PANE_FLAT) && marker_link_counts.released == 1);
    CHECK(draw_under(COMPONENT_PANE) == PC_VR_MARKER_FLAT);
    CHECK(marker_link_counts.draws_flat == 1);
    // ... and bound again when it follows Link again.
    const uint32_t wheel_again = helper_reports(9, 8);
    rt_marker_component_bind(COMPONENT, HELPER_OUTPUT, 10);
    CHECK(draw_under(COMPONENT_PANE) == wheel_again);
    // A component without a pane: nothing kept, the report used up, so the next store is refused.
    CHECK(helper_reports(7, 8));
    rt_marker_component_bind(EMPTY_COMPONENT, HELPER_OUTPUT, 9);
    CHECK(marker_link_counts.no_pane == 1);
    CHECK(helper_report.state == HELPER_REPORT_USED);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 1);
    CHECK(in_state(PARENT_PANE, MARKER_PANE_UNKNOWN));

    // A report the ring drops (not a finite position) leaves none to bind: unknown, until a good store.
    CHECK(!helper_reports(NAN, 8));
    CHECK(helper_report.state == HELPER_REPORT_NONE);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 2);
    CHECK(in_state(PARENT_PANE, MARKER_PANE_UNKNOWN) && draw_under(CHILD_PANE) == 0);
    const uint32_t recovered = helper_reports(100, 201);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 2);
    CHECK(draw_under(CHILD_PANE) == recovered);

    // A speech balloon binds its own pane (x8) to the report it makes; a balloon whose report is dropped: unknown.
    cpu.x[8] = BALLOON_PANE;
    cpu.sp = BALLOON_STACK;
    cpu.x[29] = BALLOON_FRAME;
    cpu.v[0] = float_bits(660);  // (the pane's x)
    cpu.v[8] = float_bits(300);  // (its y)
    cpu.v[9] = float_bits(640);  // (its x before the horizontal offset)
    put_float(BALLOON_FRAME - 0x18, 640);
    put_float(BALLOON_STACK + 0x1c, 0);
    put_float(BALLOON_STACK + 0x20, 1);
    put_float(BALLOON_STACK + 0x24, -40);
    rt_balloon_point(&cpu);
    CHECK(bound_to(BALLOON_PANE, last_seq));
    CHECK(entry(BALLOON_PANE) && fabsf(entry(BALLOON_PANE)->report.offset - 20.0f / 640) < 1e-6f);
    CHECK(draw_under(BALLOON_PANE) == last_seq);
    cpu.v[8] = 0x7fc00000;  // (NaN: the report is dropped)
    rt_balloon_point(&cpu);
    CHECK(in_state(BALLOON_PANE, MARKER_PANE_UNKNOWN) && draw_under(BALLOON_PANE) == 0);
    cpu.v[0] = cpu.v[8] = cpu.v[9] = 0;

    // Outside PC VR nothing is bound, released or counted.
    fixture_pc_vr = false;
    const MarkerLinkCounts before_off = marker_link_counts;
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 1);
    rt_marker_component_release(COMPONENT, 11);
    CHECK(!memcmp(&marker_link_counts, &before_off, sizeof before_off) && draw_under(CHILD_PANE) == 0);
    fixture_pc_vr = true;

    // A bound report older than the ring (many newer reports since): the binding still answers with it, and the
    // renderer still gets it (pc_vr_hud_point_by_seq). After a rebind, the report before it too (a draw recorded
    // before the rebind). A report no pane keeps is gone with the ring.
    const uint32_t unkept = helper_reports(300, 400);
    const uint32_t old_report = helper_reports(50, 60);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 8);
    for (unsigned index = 0; index < 2 * HUD_POINTS; ++index) helper_reports(1000.0f + (float)index, 1);
    PcVrHudPoint copy = {0};
    CHECK(draw_under(CHILD_PANE) == old_report);
    CHECK(pc_vr_hud_point_by_seq(old_report, &copy) && copy.seq == old_report && copy.layout[0] == 50 &&
          copy.layout[1] == 60 && copy.camera[2] == -30);
    const uint32_t next_report = helper_reports(51, 61);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 8);
    for (unsigned index = 0; index < 2 * HUD_POINTS; ++index) helper_reports(2000.0f + (float)index, 1);
    CHECK(pc_vr_hud_point_by_seq(next_report, &copy) && copy.layout[0] == 51);
    CHECK(pc_vr_hud_point_by_seq(old_report, &copy) && copy.layout[0] == 50);
    CHECK(unkept && !pc_vr_hud_point_by_seq(unkept, &copy));
    CHECK(!pc_vr_hud_point_by_seq(0, &copy) && !pc_vr_hud_point_by_seq(PC_VR_MARKER_FLAT, &copy));

    // The table is cleared when a world screen comes with a new object, and only then: not for the same object again,
    // not when another screen does.
    memcpy((void *)(uintptr_t)SCREEN_NAMES, "MainScreen3D_00", 16);
    memcpy((void *)(uintptr_t)(SCREEN_NAMES + 0x40), "MainScreen_00", 14);
    put_pointer(WORLD_SCREEN + SCREEN_LAYOUT_NAME, SCREEN_NAMES);
    put_pointer(NEW_WORLD_SCREEN + SCREEN_LAYOUT_NAME, SCREEN_NAMES);
    put_pointer(FLAT_SCREEN + SCREEN_LAYOUT_NAME, SCREEN_NAMES + 0x40);
    put_pointer(NEW_FLAT_SCREEN + SCREEN_LAYOUT_NAME, SCREEN_NAMES + 0x40);
    rt_screen_draw_end(rt_screen_draw_begin(WORLD_SCREEN, 7));
    rt_screen_draw_end(rt_screen_draw_begin(FLAT_SCREEN, 8));
    // A transient null screen object must not erase the tracked world screen or prevent a subsequent replacement clear.
    rt_screen_draw_end(rt_screen_draw_begin(0, 7));
    rt_screen_draw_end(rt_screen_draw_begin(WORLD_SCREEN, 7));
    rt_screen_draw_end(rt_screen_draw_begin(NEW_FLAT_SCREEN, 8));
    CHECK(marker_link_panes && !marker_link_counts.clears && entry(PARENT_PANE));
    rt_screen_draw_end(rt_screen_draw_begin(NEW_WORLD_SCREEN, 7));
    CHECK(!marker_link_panes && marker_link_counts.clears == 1 && !entry(PARENT_PANE));
    CHECK(draw_under(CHILD_PANE) == 0 && !pc_vr_screen_drawing());
    const uint32_t after_clear = helper_reports(100, 200);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 5);
    CHECK(draw_under(CHILD_PANE) == after_clear);

    // The totals line: logged by a draw, at most once every MARKER_LINK_TOTALS_PRESENTS presents.
    fixture_present = MARKER_LINK_TOTALS_PRESENTS + 5;
    draw_under(LONE_PANE);
    CHECK(marker_link_totals_present == MARKER_LINK_TOTALS_PRESENTS + 5);
    fixture_present += MARKER_LINK_TOTALS_PRESENTS - 1;
    draw_under(LONE_PANE);
    CHECK(marker_link_totals_present == MARKER_LINK_TOTALS_PRESENTS + 5);

    // A reboot empties the table, and a report from before it binds nothing after it.
    CHECK(helper_reports(1, 2));
    reboot();
    CHECK(!marker_link_panes && !entry(PARENT_PANE) && !marker_link_counts.bound);
    CHECK(draw_under(CHILD_PANE) == 0);
    rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 1);
    CHECK(marker_link_counts.unknown == 1 && in_state(PARENT_PANE, MARKER_PANE_UNKNOWN));

    // A full table keeps what it has: another pane is not kept, a pane it has is still rebound.
    reboot();
    unsigned bound_panes = 0;
    for (unsigned index = 0; index < MARKER_LINK_PANES; ++index) {
        helper_reports((float)index, 1);
        rt_marker_pane_bind(MANY_PANES + 0x80ull * index, HELPER_OUTPUT, 7);
        bound_panes += entry(MANY_PANES + 0x80ull * index) != NULL;
    }
    CHECK(bound_panes == MARKER_LINK_PANES && marker_link_panes == MARKER_LINK_PANES && !marker_link_counts.full);
    helper_reports(-1, 1);
    rt_marker_pane_bind(MANY_PANES + 0x80ull * MARKER_LINK_PANES, HELPER_OUTPUT, 7);
    CHECK(marker_link_counts.full == 1 && !entry(MANY_PANES + 0x80ull * MARKER_LINK_PANES));
    const uint32_t again = helper_reports(5, 5);
    rt_marker_pane_bind(MANY_PANES, HELPER_OUTPUT, 8);
    CHECK(bound_to(MANY_PANES, again));
    for (unsigned index = 0; index < MARKER_LINK_PANES; index += 97)
        CHECK(entry(MANY_PANES + 0x80ull * index) && entry(MANY_PANES + 0x80ull * index)->pane ==
              MANY_PANES + 0x80ull * index);

    // The report numbers run from 1 to PC_VR_MARKER_SEQ_MAX and start again at 1: never 0 or the flat answer.
    last_seq = PC_VR_MARKER_SEQ_MAX - 1;
    CHECK(helper_reports(1, 1) == PC_VR_MARKER_SEQ_MAX);
    CHECK(helper_reports(1, 1) == 1);

    // ---- Pane subclass vtable role classification (g_site.pcvr_pane_*_vtable + pc_vr_pane_role)
    {
        // Set up a synthetic ScreenMgr in the fixture heap for pc_vr_pane_role() end-to-end checks.
        reboot();
        const uint64_t mgr_slot = HEAP_BASE + 0x20000;
        const uint64_t mgr_obj = HEAP_BASE + 0x20100;
        const uint64_t screen_table = HEAP_BASE + 0x20200;
        const char *const screen_list[10] = {
            "MessageDialog", "SystemWindow_00", "MessageSp_00", "Fade", "FadeDemo_00", "GameOver_00", "MessageGet_00",
            "AppMap_00", "PauseMenuBG_00", "SeekPadMenuBG_00",
        };
        put_pointer(mgr_slot, mgr_obj);
        const uint32_t screen_total = 10;
        memcpy((void *)(uintptr_t)(mgr_obj + SCREEN_MGR_COUNT), &screen_total, sizeof screen_total);
        put_pointer(mgr_obj + SCREEN_MGR_SCREENS, screen_table);
        for (unsigned i = 0; i < screen_total; ++i) {
            const uint64_t scr_obj = HEAP_BASE + 0x21000 + 0x200ull * i;
            const uint64_t scr_name = HEAP_BASE + 0x22000 + 0x40ull * i;
            memcpy((void *)(uintptr_t)scr_name, screen_list[i], strlen(screen_list[i]) + 1);
            put_pointer(scr_obj + SCREEN_LAYOUT_NAME, scr_name);
            put_pointer(screen_table + 8ull * i, scr_obj);
        }
        g_site.screen_mgr = mgr_slot;

        // Populate all 8 pane vtable sites (as game_sites.py / gamelib_load does for 1.9.0).
        const uint64_t vt_base = 0x7001d00000ull;
        g_site.pcvr_pane_fb_window_vtable = vt_base + 0x100;
        g_site.pcvr_pane_fb_picture_vtable = vt_base + 0x200;
        g_site.pcvr_pane_capture_vtable = vt_base + 0x300;
        g_site.pcvr_pane_dyncap_vtable = vt_base + 0x400;
        g_site.pcvr_pane_cap_use_window_vtable = vt_base + 0x500;
        g_site.pcvr_pane_cap_use_picture_vtable = vt_base + 0x600;
        g_site.pcvr_pane_dyncap_use_window_vtable = vt_base + 0x700;
        g_site.pcvr_pane_dyncap_use_picture_vtable = vt_base + 0x800;
        CHECK(pane_vtables_ready());

        const uint64_t screen_cap = HEAP_BASE + 0x24000;
        const uint64_t clear_cap = HEAP_BASE + 0x24200;
        const uint64_t child_cap = HEAP_BASE + 0x24400;
        const uint64_t clear_color_addr = HEAP_BASE + 0x24600;
        put_pointer(screen_cap, g_site.pcvr_pane_capture_vtable);
        put_pointer(screen_cap + PANE_CHILDREN_NEXT, screen_cap + PANE_CHILDREN_ROOT);  // empty m_ChildList
        put_pointer(screen_cap + PANE_CAPTURE_CLEAR_COLOR, 0);  // NULL clear color -> pure live screen capture
        put_pointer(clear_cap, g_site.pcvr_pane_dyncap_vtable);
        put_pointer(clear_cap + PANE_CHILDREN_NEXT, clear_cap + PANE_CHILDREN_ROOT);  // empty m_ChildList
        put_pointer(clear_cap + PANE_DYNCAP_CLEAR_COLOR, clear_color_addr);  // non-NULL -> clears instead of screen copy
        put_pointer(child_cap, g_site.pcvr_pane_capture_vtable);
        put_pointer(child_cap + PANE_CHILDREN_NEXT, CHILD_PANE);  // non-empty m_ChildList (e.g. clock/sound glow)
        put_pointer(child_cap + PANE_CAPTURE_CLEAR_COLOR, 0);  // NULL clear color, but renders UI children on top

        // Helper block for testing panes at distinct guest addresses.
        const uint64_t pane_base = HEAP_BASE + 0x25000;
        uint64_t p_addr = pane_base;
        // 1. FrameBufferUse window (MessageDialog/W_SysBase_00) -> PC_VR_PANE_BOX
        put_pointer(p_addr, g_site.pcvr_pane_fb_window_vtable);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "W_SysBase_00", 13);
        uint32_t prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000, 0);
        uint64_t prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_BOX);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);

        // 2. FrameBufferUse picture (P_FBLayout_00 / P_FireInd_00) -> PC_VR_PANE_BOX
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_fb_picture_vtable);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "P_FBLayout_00", 14);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000, 0);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_BOX);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);

        // 3. Screen-capture CaptureUseName (SystemWindow_00/P_Capture_00): unlinked first (not cached), then linked.
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_cap_use_picture_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, 0);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "P_Capture_00", 13);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21200, 1);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, screen_cap);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_WORLD_PICTURE);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);

        // 4. Screen-capture P_CaptureSlide, P_CaptureMask_, and CaptureUse window (PaShortCutIcon_00/W_Base_00)
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_cap_use_picture_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, screen_cap);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "P_CaptureSlideR_00", 19);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21200, 1);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_BOX);
        rt_pane_draw_end(prev_p);
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_cap_use_picture_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, screen_cap);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "P_CaptureMask_00", 17);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_EDGE_MASK);
        rt_pane_draw_end(prev_p);
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_dyncap_use_window_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_WINDOW, screen_cap);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "W_Base_00", 10);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_BOX);
        rt_pane_draw_end(prev_p);
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_cap_use_window_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_WINDOW, screen_cap);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "W_Base_01", 10);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_BOX);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);

        // 5. Clear-color or non-empty DynamicCaptureUseName (MessageSp_00/P_Sh_01, MainScreen_00/P_Glow_00) -> NONE,
        // and re-evaluates cleanly when the source pane's clear-color pointer, children, or source pointer later change.
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_dyncap_use_picture_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, clear_cap);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "P_Sh_01", 8);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21400, 2);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        put_pointer(clear_cap + PANE_DYNCAP_CLEAR_COLOR, 0);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_WORLD_PICTURE);
        put_pointer(clear_cap + PANE_CHILDREN_NEXT, CHILD_PANE);  // adding a UI child invalidates cache -> NONE
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        put_pointer(clear_cap + PANE_CHILDREN_NEXT, clear_cap + PANE_CHILDREN_ROOT);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_WORLD_PICTURE);
        put_pointer(clear_cap + PANE_DYNCAP_CLEAR_COLOR, clear_color_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, child_cap);  // clear_color==0 with children -> stays HUD
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, screen_cap);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_WORLD_PICTURE);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, clear_cap);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);

        // 5b. AppMap_00/P_MapCapture_00 holds the rendered Hyrule Map texture (not a 2D world capture) -> PC_VR_PANE_NONE.
        p_addr += 0x200;
        put_pointer(p_addr, g_site.pcvr_pane_cap_use_picture_vtable);
        put_pointer(p_addr + PANE_CAPTURE_SOURCE_PICTURE, 0);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "P_MapCapture_00", 16);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000 + 0x200ull * 7, 7);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);

        // 5c. Visible screen-capture CaptureOn/DynamicCaptureOn advances pc_vr_capture_epoch_drawing(); hidden or
        // clear-color capture panes do not; entering a new top-level screen resets the epoch to 0.
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000, 0);
        CHECK(pc_vr_capture_epoch_drawing() == 0);
        *(uint8_t *)(uintptr_t)(screen_cap + 0x58) = 0;  // hidden
        prev_p = rt_pane_draw_begin(screen_cap);
        CHECK(pc_vr_capture_epoch_drawing() == 0);
        rt_pane_draw_end(prev_p);
        *(uint8_t *)(uintptr_t)(clear_cap + 0x58) = 1;  // visible, clear-color capture
        prev_p = rt_pane_draw_begin(clear_cap);
        CHECK(pc_vr_capture_epoch_drawing() == 0);
        rt_pane_draw_end(prev_p);
        *(uint8_t *)(uintptr_t)(screen_cap + 0x58) = 1;  // visible, live screen capture
        prev_p = rt_pane_draw_begin(screen_cap);
        const uint32_t epoch1 = pc_vr_capture_epoch_drawing();
        CHECK(epoch1 >= 1 && epoch1 <= 15);
        // Nested rt_pane_draw_begin on the same pane does not advance twice.
        const uint64_t nested_p = rt_pane_draw_begin(screen_cap);
        CHECK(pc_vr_capture_epoch_drawing() == epoch1);
        rt_pane_draw_end(nested_p);
        rt_pane_draw_end(prev_p);
        prev_p = rt_pane_draw_begin(screen_cap);
        const uint32_t epoch2 = pc_vr_capture_epoch_drawing();
        CHECK(epoch2 >= 1 && epoch2 <= 15 && epoch2 != epoch1);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21200, 1);
        CHECK(pc_vr_capture_epoch_drawing() == 0);
        rt_screen_draw_end(prev_scr);

        // 5d. Layer2D UI particle effect scope (PC_VR_SCREEN_UI_EFFECT): flat screen kind, "UIEffect" name, no pane
        // role or marker link, resets capture epoch at top level, and returns 0 when PC VR is disabled.
        CHECK(pc_vr_screen_kind(PC_VR_SCREEN_UI_EFFECT) == PC_VR_SCREEN_FLAT);
        CHECK(pc_vr_screen_name(PC_VR_SCREEN_UI_EFFECT) && !strcmp(pc_vr_screen_name(PC_VR_SCREEN_UI_EFFECT), "UIEffect"));
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000, 0);
        prev_p = rt_pane_draw_begin(screen_cap);
        CHECK(pc_vr_capture_epoch_drawing() != 0);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);
        prev_scr = rt_ui_effect_draw_begin();
        CHECK(prev_scr == 0 && pc_vr_screen_drawing() == PC_VR_SCREEN_UI_EFFECT);
        CHECK(pc_vr_capture_epoch_drawing() == 0);
        const uint32_t ui_effect_seq = helper_reports(10, 20);
        rt_marker_pane_bind(PARENT_PANE, HELPER_OUTPUT, 3);
        CHECK(ui_effect_seq && bound_to(PARENT_PANE, ui_effect_seq));
        prev_p = rt_pane_draw_begin(PARENT_PANE);
        CHECK(pc_vr_marker_drawing(PC_VR_SCREEN_UI_EFFECT) == 0);
        rt_pane_draw_end(prev_p);
        prev_p = rt_pane_draw_begin(pane_base);  // (FrameBufferUse window pane)
        CHECK(pc_vr_pane_role(PC_VR_SCREEN_UI_EFFECT) == PC_VR_PANE_NONE);
        rt_pane_draw_end(prev_p);
        fixture_pc_vr = false;
        CHECK(pc_vr_screen_drawing() == 0);
        fixture_pc_vr = true;
        rt_ui_effect_draw_end(prev_scr);
        CHECK(pc_vr_screen_drawing() == 0);

        // 5e. rt_ui_proj_texgen reads Labo's 2:1 (s, 0.5*s) scale from RootPane's m_GlbMtx even during Screen::calc
        // when draw_info + 0xf8 (ui_ctx) is NULL, handles both diagonal and Z-rotated RootPanes plus PaneBasedProjection
        // translation compensation, skips 1:1 non-stereo layouts, and skips CaptureOn / Flag_UserMatrix subtrees.
        {
            const uint64_t tg_base = HEAP_BASE + 0x2c000;
            const uint64_t material = tg_base + 0x0000;
            const uint64_t mem_cap = tg_base + 0x0100;
            const uint64_t draw_info = tg_base + 0x0200;
            const uint64_t layout = tg_base + 0x0400;
            const uint64_t root_pane = tg_base + 0x0600;
            const uint64_t cap_pane = tg_base + 0x0800;
            const uint64_t child_pane = tg_base + 0x0a00;
            memset((void *)(uintptr_t)tg_base, 0, 0x1000);
            *(uint32_t *)(uintptr_t)(material + 0x10) = 0;
            put_pointer(material + 0x18, mem_cap);
            *(uint8_t *)(uintptr_t)(mem_cap + 1) = 4;  // PaneBasedProjection
            put_pointer(draw_info + 0xc0, layout);
            // draw_info + 0xf8 stays NULL, matching Screen::calc where SetupProjectionTexGen runs.
            put_pointer(layout + 0x18, root_pane);
            const float one = 1.0f, sx = 0.92f, sy = 0.46f;
            // BOTW writes Labo's (s, 0.5*s) directly into RootPane->m_Scale (+0x48/+0x4c), propagating into m_GlbMtx.
            memcpy((void *)(uintptr_t)(root_pane + 0x48), &sx, sizeof sx);
            memcpy((void *)(uintptr_t)(root_pane + 0x4c), &sy, sizeof sy);
            memcpy((void *)(uintptr_t)(root_pane + 0x70), &sx, sizeof sx);
            memcpy((void *)(uintptr_t)(root_pane + 0x84), &sy, sizeof sy);
            put_pointer(child_pane + PANE_PARENT, root_pane);
            const float tx = 301.8f, ty = -138.9f;
            memcpy((void *)(uintptr_t)(child_pane + 0x7c), &tx, sizeof tx);
            memcpy((void *)(uintptr_t)(child_pane + 0x8c), &ty, sizeof ty);

            Cpu cpu = {0};
            cpu.x[19] = material;
            cpu.x[20] = draw_info;
            cpu.x[21] = 0;
            cpu.x[22] = child_pane + 0x70;
            const float row0_init[4] = {0.03125f, 0, 0, 0.5f - tx * 0.03125f};
            const float row1_init[4] = {0, -0.03125f, 0, 0.5f - ty * -0.03125f};
            memcpy(&cpu.v[2], row0_init, sizeof row0_init);
            memcpy(&cpu.v[1], row1_init, sizeof row1_init);
            rt_ui_proj_texgen(&cpu);
            float row0_out[4], row1_out[4];
            memcpy(row0_out, &cpu.v[2], sizeof row0_out);
            memcpy(row1_out, &cpu.v[1], sizeof row1_out);
            CHECK(fabsf(row0_out[0] - 0.03125f / sx) < 1e-6f);
            CHECK(fabsf(row1_out[1] - -0.03125f / sy) < 1e-6f);
            // Center of pane (tx, ty) still maps to UV (0.5, 0.5).
            CHECK(fabsf(row0_out[0] * tx + row0_out[3] - 0.5f) < 1e-5f);
            CHECK(fabsf(row1_out[1] * ty + row1_out[3] - 0.5f) < 1e-5f);

            // Uniform RootPane->m_Scale (1.0, 1.0) + Z-rotated Labo diag(0.92, 0.46) * R_z(cos=0.8, sin=0.6).
            *(uint8_t *)(uintptr_t)(mem_cap + 1) = 3;  // OrthoProjection
            memcpy((void *)(uintptr_t)(root_pane + 0x48), &one, sizeof one);
            memcpy((void *)(uintptr_t)(root_pane + 0x4c), &one, sizeof one);
            const float r00 = sx * 0.8f, r01 = -sx * 0.6f, r10 = sy * 0.6f, r11 = sy * 0.8f;
            memcpy((void *)(uintptr_t)(root_pane + 0x70), &r00, sizeof r00);
            memcpy((void *)(uintptr_t)(root_pane + 0x74), &r01, sizeof r01);
            memcpy((void *)(uintptr_t)(root_pane + 0x80), &r10, sizeof r10);
            memcpy((void *)(uintptr_t)(root_pane + 0x84), &r11, sizeof r11);
            memcpy(&cpu.v[2], row0_init, sizeof row0_init);
            memcpy(&cpu.v[1], row1_init, sizeof row1_init);
            rt_ui_proj_texgen(&cpu);
            memcpy(row0_out, &cpu.v[2], sizeof row0_out);
            memcpy(row1_out, &cpu.v[1], sizeof row1_out);
            CHECK(fabsf(row0_out[0] - 0.03125f / sx) < 1e-6f);
            CHECK(fabsf(row1_out[1] - -0.03125f / sy) < 1e-6f);

            // CaptureOn ancestor (e.g. Pa_Ganbari_00 stamina ring) -> no compensation.
            put_pointer(cap_pane, g_site.pcvr_pane_capture_vtable);
            put_pointer(cap_pane + PANE_PARENT, root_pane);
            put_pointer(child_pane + PANE_PARENT, cap_pane);
            memcpy(&cpu.v[2], row0_init, sizeof row0_init);
            memcpy(&cpu.v[1], row1_init, sizeof row1_init);
            rt_ui_proj_texgen(&cpu);
            memcpy(row0_out, &cpu.v[2], sizeof row0_out);
            memcpy(row1_out, &cpu.v[1], sizeof row1_out);
            CHECK(fabsf(row0_out[0] - row0_init[0]) < 1e-6f && fabsf(row1_out[1] - row1_init[1]) < 1e-6f);

            // FrameBufferUse / CaptureUse / DynamicCaptureUse target panes (PauseMenuBG_00/P_Capture_00,
            // PauseMenu_00/P_CaptureMask_00, dialog boxes) sample screen/capture buffers already in Labo's (s, 0.5*s)
            // space -> no compensation; an ordinary child pane under a FrameBufferUse parent is still compensated.
            const uint64_t screen_use_vtables[] = {
                g_site.pcvr_pane_fb_window_vtable,
                g_site.pcvr_pane_fb_picture_vtable,
                g_site.pcvr_pane_cap_use_picture_vtable,
                g_site.pcvr_pane_dyncap_use_picture_vtable,
                g_site.pcvr_pane_cap_use_window_vtable,
                g_site.pcvr_pane_dyncap_use_window_vtable,
            };
            put_pointer(child_pane + PANE_PARENT, root_pane);
            for (unsigned i = 0; i < sizeof screen_use_vtables / sizeof screen_use_vtables[0]; ++i) {
                put_pointer(child_pane, screen_use_vtables[i]);
                memcpy(&cpu.v[2], row0_init, sizeof row0_init);
                memcpy(&cpu.v[1], row1_init, sizeof row1_init);
                rt_ui_proj_texgen(&cpu);
                memcpy(row0_out, &cpu.v[2], sizeof row0_out);
                memcpy(row1_out, &cpu.v[1], sizeof row1_out);
                CHECK(memcmp(row0_out, row0_init, sizeof row0_init) == 0 &&
                      memcmp(row1_out, row1_init, sizeof row1_init) == 0);
            }
            put_pointer(child_pane, 0);
            put_pointer(cap_pane, g_site.pcvr_pane_fb_window_vtable);
            put_pointer(child_pane + PANE_PARENT, cap_pane);
            memcpy(&cpu.v[2], row0_init, sizeof row0_init);
            memcpy(&cpu.v[1], row1_init, sizeof row1_init);
            rt_ui_proj_texgen(&cpu);
            memcpy(row0_out, &cpu.v[2], sizeof row0_out);
            memcpy(row1_out, &cpu.v[1], sizeof row1_out);
            CHECK(fabsf(row0_out[0] - 0.03125f / sx) < 1e-6f);
            CHECK(fabsf(row1_out[1] - -0.03125f / sy) < 1e-6f);

            // Non-stereo 1:1 RootPane -> no compensation.
            put_pointer(child_pane + PANE_PARENT, root_pane);
            const float zero = 0.0f;
            memcpy((void *)(uintptr_t)(root_pane + 0x70), &one, sizeof one);
            memcpy((void *)(uintptr_t)(root_pane + 0x74), &zero, sizeof zero);
            memcpy((void *)(uintptr_t)(root_pane + 0x80), &zero, sizeof zero);
            memcpy((void *)(uintptr_t)(root_pane + 0x84), &one, sizeof one);
            memcpy(&cpu.v[2], row0_init, sizeof row0_init);
            memcpy(&cpu.v[1], row1_init, sizeof row1_init);
            rt_ui_proj_texgen(&cpu);
            memcpy(row0_out, &cpu.v[2], sizeof row0_out);
            memcpy(row1_out, &cpu.v[1], sizeof row1_out);
            CHECK(fabsf(row0_out[0] - row0_init[0]) < 1e-6f && fabsf(row1_out[1] - row1_init[1]) < 1e-6f);

            // Unmapped or short-mapped RootPane (mapped only to 0x60 or 0x80 before heap end) must return
            // safely without reading m_GlbMtx (+0x70..+0x87) or touching texgen rows; exact 0x90 succeeds.
            const uint64_t heap_end = HEAP_BASE + FIXTURE_HEAP_BYTES;
            const uint64_t short_roots[] = {heap_end, heap_end - 0x60, heap_end - 0x80};
            for (unsigned i = 0; i < sizeof short_roots / sizeof short_roots[0]; ++i) {
                put_pointer(layout + 0x18, short_roots[i]);
                put_pointer(child_pane + PANE_PARENT, short_roots[i]);
                memcpy(&cpu.v[2], row0_init, sizeof row0_init);
                memcpy(&cpu.v[1], row1_init, sizeof row1_init);
                rt_ui_proj_texgen(&cpu);
                memcpy(row0_out, &cpu.v[2], sizeof row0_out);
                memcpy(row1_out, &cpu.v[1], sizeof row1_out);
                CHECK(memcmp(row0_out, row0_init, sizeof row0_init) == 0 &&
                      memcmp(row1_out, row1_init, sizeof row1_init) == 0);
            }
            const uint64_t exact_root = heap_end - 0x90;
            memset((void *)(uintptr_t)exact_root, 0, 0x90);
            memcpy((void *)(uintptr_t)(exact_root + 0x48), &sx, sizeof sx);
            memcpy((void *)(uintptr_t)(exact_root + 0x4c), &sy, sizeof sy);
            memcpy((void *)(uintptr_t)(exact_root + 0x70), &sx, sizeof sx);
            memcpy((void *)(uintptr_t)(exact_root + 0x84), &sy, sizeof sy);
            put_pointer(layout + 0x18, exact_root);
            put_pointer(child_pane + PANE_PARENT, exact_root);
            memcpy(&cpu.v[2], row0_init, sizeof row0_init);
            memcpy(&cpu.v[1], row1_init, sizeof row1_init);
            rt_ui_proj_texgen(&cpu);
            memcpy(row0_out, &cpu.v[2], sizeof row0_out);
            memcpy(row1_out, &cpu.v[1], sizeof row1_out);
            CHECK(fabsf(row0_out[0] - 0.03125f / sx) < 1e-6f);
            CHECK(fabsf(row1_out[1] - -0.03125f / sy) < 1e-6f);
        }

        // 5f. rt_pc_vr_keep_paused_world keeps live 6DoF only for quick menus (mode 3); PauseMenu (1), Map/Slate (2),
        // AppHome (5), and Camera confirm (6) use D056 menu-panel, and all modes return false when VR is off.
        CHECK(!rt_pc_vr_keep_paused_world(0));
        CHECK(!rt_pc_vr_keep_paused_world(1));
        CHECK(!rt_pc_vr_keep_paused_world(2));
        CHECK(rt_pc_vr_keep_paused_world(3));
        CHECK(!rt_pc_vr_keep_paused_world(5));
        CHECK(!rt_pc_vr_keep_paused_world(6));
        fixture_pc_vr = false;
        CHECK(!rt_pc_vr_keep_paused_world(3));
        fixture_pc_vr = true;
        // 5g. pc_vr_screen_keeps_capture preserves live combined capture only for full-screen menu-panel backdrops.
        CHECK(!pc_vr_screen_keeps_capture(0));
        CHECK(!pc_vr_screen_keeps_capture(1));  // MessageDialog
        CHECK(!pc_vr_screen_keeps_capture(8));  // AppMap_00
        CHECK(pc_vr_screen_keeps_capture(9));   // PauseMenuBG_00
        CHECK(pc_vr_screen_keeps_capture(10));  // SeekPadMenuBG_00
        CHECK(!pc_vr_screen_keeps_capture(PC_VR_SCREEN_UI_EFFECT));

        // 6. All 6 full-screen fade panes across Fade (id 3), FadeDemo_00 (id 4), GameOver_00 (id 5) -> PC_VR_PANE_FADE
        const struct { uint32_t id; const char *pane_name; PcVrPaneRole want; } fade_cases[] = {
            {3, "P_Black_00", PC_VR_PANE_FADE},
            {3, "P_Black_01", PC_VR_PANE_FADE},
            {3, "P_BlackBG_00", PC_VR_PANE_FADE},
            {4, "P_Black_01", PC_VR_PANE_FADE},
            {4, "P_BlackBG_00", PC_VR_PANE_FADE},
            {5, "P_BG_00", PC_VR_PANE_FADE},
            {5, "P_Capture_00", PC_VR_PANE_NONE},
        };
        for (unsigned i = 0; i < sizeof fade_cases / sizeof fade_cases[0]; ++i) {
            p_addr += 0x200;
            put_pointer(p_addr, 0);
            memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), fade_cases[i].pane_name,
                   strlen(fade_cases[i].pane_name) + 1);
            prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000 + 0x200ull * fade_cases[i].id, fade_cases[i].id);
            prev_p = rt_pane_draw_begin(p_addr);
            CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == fade_cases[i].want);
            rt_pane_draw_end(prev_p);
            rt_screen_draw_end(prev_scr);
        }

        // 7. When the optional pane vtable sites are absent, vtable rules stay off (no stale name fallback), while
        // fades still classify.
        g_site.pcvr_pane_fb_window_vtable = 0;
        CHECK(!pane_vtables_ready());
        p_addr += 0x200;
        put_pointer(p_addr, vt_base + 0x100);
        memcpy((void *)(uintptr_t)(p_addr + PANE_ROLE_NAME), "W_SysBase_00", 13);
        prev_scr = rt_screen_draw_begin(HEAP_BASE + 0x21000, 0);
        prev_p = rt_pane_draw_begin(p_addr);
        CHECK(pc_vr_pane_role(pc_vr_screen_drawing()) == PC_VR_PANE_NONE);
        rt_pane_draw_end(prev_p);
        rt_screen_draw_end(prev_scr);
        g_site.pcvr_pane_fb_picture_vtable = g_site.pcvr_pane_capture_vtable = g_site.pcvr_pane_dyncap_vtable = 0;
        g_site.pcvr_pane_cap_use_window_vtable = g_site.pcvr_pane_cap_use_picture_vtable = 0;
        g_site.pcvr_pane_dyncap_use_window_vtable = g_site.pcvr_pane_dyncap_use_picture_vtable = 0;
        g_site.screen_mgr = 0;
    }

    printf("marker link fixture: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
