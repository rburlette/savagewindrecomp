"""PC VR per-instruction patches (registered into tools/patches.py)."""
import struct

from game_sites import sext


def _word(gen, address):
    return struct.unpack_from('<I', gen.nso.image, address - gen.base)[0]


def _hud_point(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); extern void rt_hud_point(Cpu *, uint64_t, uint64_t); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); rt_hud_point(c, c->x[19], c->sp + 0x14); }}'
            f'  /* {address:#x}: bl (HUD world-to-screen helper: the Labo adjustment) */')


def _screen_draw(gen, address):
    assert _word(gen, address) == 0xd63f0100, hex(_word(gen, address))  # blr x8
    return ('{ extern uint32_t rt_screen_draw_begin(uint64_t, uint32_t); extern void rt_screen_draw_end(uint32_t); '
            'uint32_t prev = rt_screen_draw_begin(c->x[0], (uint32_t)c->x[22]); '
            f'c->pc = c->x[8]; c->x[30] = {address + 4:#x}ull; rt_dispatch(c); rt_screen_draw_end(prev); }}'
            f'  /* {address:#x}: blr x8 (the UI screen manager draws a screen) */')


def _ui_effect_draw(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); extern uint32_t rt_ui_effect_draw_begin(void); '
            f'extern void rt_ui_effect_draw_end(uint32_t); uint32_t previous = rt_ui_effect_draw_begin(); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); rt_ui_effect_draw_end(previous); }}'
            f'  /* {address:#x}: bl (Layer2D UI particle effects) */')


def _pane_draw(gen, address):
    assert _word(gen, address) == 0xd63f0100, hex(_word(gen, address))  # blr x8
    return ('{ extern uint64_t rt_pane_draw_begin(uint64_t); extern void rt_pane_draw_end(uint64_t); '
            'uint64_t prev = rt_pane_draw_begin(c->x[0]); '
            f'c->pc = c->x[8]; c->x[30] = {address + 4:#x}ull; rt_dispatch(c); rt_pane_draw_end(prev); }}'
            f'  /* {address:#x}: blr x8 (a UI pane draws itself) */')


def _balloon_point(gen, address):
    assert _word(gen, address) == 0xbd003100, hex(_word(gen, address))  # str s0, [x8, #0x30]
    return ('{ extern void rt_balloon_point(Cpu *); ST32(c->x[8] + 0x30, (uint32_t)c->v[0]); rt_balloon_point(c); }'
            f'  /* {address:#x}: str s0, [x8, #0x30] (a speech balloon pane x) */')


def _marker_store(site_number):
    def patch(gen, address):
        word = _word(gen, address)
        assert word & 0xfffffc1f == 0xb900381f, hex(word)  # str wzr, [xP, #0x38]
        pane = (word >> 5) & 0x1f
        assert pane != 31, hex(word)
        load = _word(gen, address - 4)
        assert load & 0xffc07fff == 0x2d4007e0, hex(load)  # ldp s0, s1, [sp, #N]
        offset = sext((load >> 15) & 0x7f, 7) * 4
        assert offset >= 0, hex(load)
        call = _word(gen, address - 8)
        assert call >> 26 == 0x25, hex(call)  # bl (the helper)
        helper = address - 8 + sext(call & 0x3ffffff, 26) * 4
        report = gen.sites.get('pcvr_hud_point')
        assert report is None or 0 <= report - helper < 0x100, f'{helper:#x} is not the HUD helper'
        return ('{ extern void rt_marker_pane_bind(uint64_t, uint64_t, uint32_t); '
                f'ST32(c->x[{pane}] + 0x38, 0); '
                f'rt_marker_pane_bind(c->x[{pane}], c->sp + {offset:#x}, {site_number}); }}'
                f"  /* {address:#x}: str wzr, [x{pane}, #0x38] (a world marker pane at the HUD helper's result, store "
                f'{site_number}) */')
    return patch


def _marker_component_call(site_number):
    def patch(gen, address):
        word = _word(gen, address)
        assert word >> 26 == 0x25, hex(word)  # bl
        target = address + sext(word & 0x3ffffff, 26) * 4
        assert _word(gen, target) == 0xf9400408, hex(_word(gen, target))  # ldr x8, [x0, #8]
        assert _word(gen, target + 8) == 0xf9400d08, hex(_word(gen, target + 8))  # ldr x8, [x8, #0x18]
        return (f'{{ extern void f_{target:x}(Cpu *); '
                'extern void rt_marker_component_bind(uint64_t, uint64_t, uint32_t); '
                f'rt_marker_component_bind(c->x[0], c->x[1], {site_number}); c->x[30] = {address + 4:#x}ull; '
                f'f_{target:x}(c); }}'
                f"  /* {address:#x}: bl (a world marker component set at the HUD helper's result, store "
                f'{site_number}) */')
    return patch


def _marker_wheel_flag(site_number, follows):
    def patch(gen, address):
        if follows:
            assert _word(gen, address) == 0x2a1f03f9, hex(_word(gen, address))  # mov w25, wzr
            return ('{ extern void rt_marker_component_bind(uint64_t, uint64_t, uint32_t); '
                    f'c->x[25] = 0; rt_marker_component_bind(c->x[20], c->sp + 0x18, {site_number}); }}'
                    f'  /* {address:#x}: mov w25, wzr (a wheel-like piece follows Link, store {site_number}) */')
        assert _word(gen, address) == 0x52800039, hex(_word(gen, address))  # mov w25, #1
        return ('{ extern void rt_marker_component_release(uint64_t, uint32_t); '
                f'c->x[25] = 1; rt_marker_component_release(c->x[20], {site_number}); }}'
                f'  /* {address:#x}: mov w25, #1 (a wheel-like piece at a fixed HUD place, store {site_number}) */')
    return patch


def _lens_draw(hidden, what, flag_register=None):
    def patch(gen, address):
        word = _word(gen, address)
        assert word >> 26 == 0x25, hex(word)  # bl
        target = address + sext(word & 0x3ffffff, 26) * 4
        if flag_register is not None:
            assert _word(gen, address - 24) & ~0x1f == 0x38696900 and _word(gen, address - 24) & 0x1f == flag_register
        tagged = f'(uint32_t)c->x[{flag_register}] != 0' if flag_register is not None else '1'
        return (f'{{ extern void f_{target:x}(Cpu *); extern uint32_t rt_lens_draw_begin(uint32_t); '
                f'extern void rt_layer_draw_end(uint32_t); const int tagged = {tagged}; '
                f'const uint32_t prev = tagged ? rt_lens_draw_begin({hidden}) : 0; '
                f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); if (tagged) rt_layer_draw_end(prev); }}'
                f'  /* {address:#x}: bl ({what}) */')
    return patch


def _ui_parallax(gen, address):
    assert _word(gen, address) == 0xbd040400, hex(_word(gen, address))  # str s0, [x0, #0x404]
    return ('{ extern uint32_t rt_ui_parallax(uint32_t); ST32(c->x[0] + 0x404, rt_ui_parallax((uint32_t)c->v[0])); }'
            f'  /* {address:#x}: str s0, [x0, #0x404] (the UI screen parallax of a view) */')


def _rune_test(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); extern void rt_rune_test(uint64_t, uint64_t); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); rt_rune_test(LD64(c->x[21] + 0x10), c->x[29] - 0x18); }}'
            f'  /* {address:#x}: bl (rune target test: the Labo adjustment of its screen position) */')


def _rune_test_draw(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); extern uint32_t rt_rune_test_draw_begin(void); '
            f'extern void rt_layer_draw_end(uint32_t); const uint32_t prev = rt_rune_test_draw_begin(); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); rt_layer_draw_end(prev); }}'
            f'  /* {address:#x}: bl (the rune target test\'s draw) */')


def _cutscene_letterbox(gen, address):
    word = _word(gen, address)
    assert word & 0xff00001f == 0x34000015, hex(word)  # cbz w21, ramp_down
    assert _word(gen, address + 4) == 0x1e212841, hex(_word(gen, address + 4))  # fadd s1, s2, s1
    assert _word(gen, address + 8) == 0xbd02d661, hex(_word(gen, address + 8))  # str s1, [x19, #0x2d4]
    target = gen.lift(address).target
    return ('{ extern _Bool pc_vr_enabled(void); '
            f'if (pc_vr_enabled() || !(uint32_t)c->x[21]) goto L_{target:x}; }}'
            f'  /* {address:#x}: cbz w21 (Labo cutscene letterbox ramp-up gate) */')


def _pause_hide_world(mode_expr, tail, mov_offset, what):
    def patch(gen, address):
        word = _word(gen, address)
        assert _word(gen, address - mov_offset) == 0x52800020, hex(_word(gen, address - mov_offset))  # mov w0, #1
        assert _word(gen, address - mov_offset + 4) == 0x2a1f03e1, hex(_word(gen, address - mov_offset + 4))  # mov w1, wzr
        assert word >> 26 == (0x05 if tail else 0x25), hex(word)  # b (tail) or bl
        target = address + sext(word & 0x3ffffff, 26) * 4
        if tail:
            return (f'{{ extern _Bool rt_pc_vr_keep_paused_world(uint32_t); '
                    f'if (!rt_pc_vr_keep_paused_world({mode_expr})) {{ '
                    f'extern void f_{target:x}(Cpu *); f_{target:x}(c); }} return; }}'
                    f'  /* {address:#x}: b {target:#x} ({what}) */')
        return (f'{{ extern _Bool rt_pc_vr_keep_paused_world(uint32_t); '
                f'if (!rt_pc_vr_keep_paused_world({mode_expr})) {{ '
                f'extern void f_{target:x}(Cpu *); c->x[30] = {address + 4:#x}ull; f_{target:x}(c); }} }}'
                f'  /* {address:#x}: bl {target:#x} ({what}) */')
    return patch


def _menu_res_scale(gen, address):
    assert _word(gen, address) == 0xb9428408, hex(_word(gen, address))  # ldr w8, [x0, #0x284]
    assert _word(gen, address + 4) == 0x7200005f, hex(_word(gen, address + 4))  # tst w2, #1
    return ('{ extern _Bool pc_vr_enabled(void); if (pc_vr_enabled() && (c->x[1] & 1u)) return; '
            'c->x[8] = LD32(c->x[0] + 0x284); }'
            f'  /* {address:#x}: ldr w8, [x0, #0x284] (skip ShopBG/PauseMenuBG dynamic resolution shrink in PC VR) */')


def _menu_letterbox(gen, address):
    assert _word(gen, address - 4) == 0x1e211c00, hex(_word(gen, address - 4))  # fcsel s0, s0, s1, ne
    assert _word(gen, address) == 0xbd02d260, hex(_word(gen, address))  # str s0, [x19, #0x2d0]
    return ('{ extern _Bool pc_vr_enabled(void); '
            'ST32(c->x[19] + 0x2d0, pc_vr_enabled() ? 0u : (uint32_t)c->v[0]); }'
            f'  /* {address:#x}: str s0, [x19, #0x2d0] (skip Labo black 16:9 menu frame in PC VR) */')


def _cull_matrix(camera, dest):
    def patch(gen, address):
        assert _word(gen, address) == 0x91002000 | camera << 5 | dest, hex(_word(gen, address))
        return ('{ extern uint64_t rt_pc_vr_cull_matrix(uint64_t); '
                f'c->x[{dest}] = rt_pc_vr_cull_matrix(c->x[{camera}]); }}'
                f'  /* {address:#x}: add x{dest}, x{camera}, #8 (a visibility view: its camera\'s matrix) */')
    return patch


def _cull_fov(camera):
    def patch(gen, address):
        word = _word(gen, address)
        assert word >> 26 == 0x25, hex(word)  # bl
        target = address + sext(word & 0x3ffffff, 26) * 4
        assert target == gen.sites.get('pcvr_labo_fov'), f'{target:#x} is not Labo\'s change of the field of view'
        return (f'{{ extern void f_{target:x}(Cpu *); extern void rt_pc_vr_cull_fov(uint64_t, uint64_t, uint64_t); '
                'const uint64_t fovy_address = c->x[1], aspect_address = c->x[2]; '
                f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); '
                f'rt_pc_vr_cull_fov(c->x[{camera}], fovy_address, aspect_address); }}'
                f'  /* {address:#x}: bl (a visibility view: Labo\'s change of its field of view) */')
    return patch


def _ldr_x(dest, base, offset):
    return 0xf9400000 | offset // 8 << 10 | base << 5 | dest


def _grass_volume(gen, address):
    assert _word(gen, address) == _ldr_x(8, 8, 0x18), hex(_word(gen, address))
    return ('{ extern uint64_t rt_pc_vr_cull_grass_volume(Cpu *, uint64_t, uint64_t, uint64_t); '
            'c->x[8] = rt_pc_vr_cull_grass_volume(c, LD64(c->x[8] + 0x18), c->x[19], c->x[20]); }'
            f'  /* {address:#x}: ldr x8, [x8, #0x18] (the grass\'s culling volume, from its layer record) */')


def _grass_matrix(which, offset, what):
    def patch(gen, address):
        assert _word(gen, address) == _ldr_x(8, 19, offset), hex(_word(gen, address))
        return ('{ extern uint64_t rt_pc_vr_cull_grass_matrix(uint64_t, unsigned, uint64_t); '
                f'c->x[8] = rt_pc_vr_cull_grass_matrix(c->x[19], {which}, LD64(c->x[19] + {offset:#x})); }}'
                f'  /* {address:#x}: ldr x8, [x19, #{offset:#x}] (the grass\'s {what}, from its layer record) */')
    return patch


def _model_detail_depth(gen, address):
    assert _word(gen, address) == 0xbd401801, hex(_word(gen, address))  # ldr s1, [x0, #0x18]
    return ('{ extern float rt_pc_vr_model_depth(uint64_t, uint64_t, float); '
            'union { uint32_t u; float f; } depth = { .u = LD32(c->x[0] + 0x18) }; '
            'depth.f = rt_pc_vr_model_depth(c->x[3], c->x[4], depth.f); c->v[1] = depth.u; }'
            f'  /* {address:#x}: ldr s1, [x0, #0x18] (a model\'s depth for its level of detail: its distance for an '
            'eye) */')


def _sound_call(target_site, before, after, what):
    def patch(gen, address):
        word = _word(gen, address)
        assert word >> 26 == 0x25, hex(word)  # bl
        target = address + sext(word & 0x3ffffff, 26) * 4
        assert target == gen.sites.get(target_site), f'{target:#x} is not {target_site}'
        return (f'{{ extern void f_{target:x}(Cpu *); {before} c->x[30] = {address + 4:#x}ull; f_{target:x}(c); '
                f'{after} }}  /* {address:#x}: bl ({what}) */')
    return patch


def _layer_draw(kind, what):
    def patch(gen, address):
        word = _word(gen, address)
        hooks = ('extern uint32_t rt_layer_draw_begin(uint32_t); extern void rt_layer_draw_end(uint32_t); '
                 f'uint32_t prev = rt_layer_draw_begin({kind}); ')
        if word == 0xd63f0100:  # blr x8
            return ('{ ' + hooks + f'c->pc = c->x[8]; c->x[30] = {address + 4:#x}ull; rt_dispatch(c); '
                    'rt_layer_draw_end(prev); }' + f'  /* {address:#x}: blr x8 ({what}) */')
        assert word >> 26 == 0x25, hex(word)  # bl
        target = address + sext(word & 0x3ffffff, 26) * 4
        return (f'{{ extern void f_{target:x}(Cpu *); ' + hooks + f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); '
                'rt_layer_draw_end(prev); }' + f'  /* {address:#x}: bl ({what}) */')
    return patch


def _shadow_prepare(gen, address):
    assert _word(gen, address) == 0xb9424008, hex(_word(gen, address))  # ldr w8, [x0, #0x240]
    return ('{ extern void rt_pc_vr_shadow_prepare(uint64_t, uint64_t); '
            'rt_pc_vr_shadow_prepare(c->x[0], c->x[1]); c->x[8] = LD32(c->x[0] + 0x240); }'
            f'  /* {address:#x}: ldr w8, [x0, #0x240] (PC VR sun shadow cascade prepare) */')


def _shadow_cascade_cull(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); extern void rt_pc_vr_shadow_cascade_cull(uint64_t); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); rt_pc_vr_shadow_cascade_cull(c->x[19]); }}'
            f'  /* {address:#x}: bl (PC VR sphere-extruded sun shadow cascade culling planes) */')


def _shadow_cascade_aabb(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); '
            'extern void rt_pc_vr_shadow_cascade_aabb(uint64_t, uint64_t, uint64_t, uint32_t); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); '
            'rt_pc_vr_shadow_cascade_aabb(c->x[20], c->sp, c->sp + 0x40, (uint32_t)c->x[22]); }'
            f'  /* {address:#x}: bl (PC VR sphere-centered sun shadow light-clip AABB) */')


def _shadow_ubo_layer(expected_word, layer_reg):
    def patch(gen, address):
        assert _word(gen, address) == expected_word, hex(_word(gen, address))
        return ('{ extern uint32_t rt_pc_vr_shadow_ubo_layer(uint64_t, uint32_t); '
                f'const uint32_t layer = rt_pc_vr_shadow_ubo_layer(c->x[19], (uint32_t)c->x[{layer_reg}]); '
                'c->x[9] = layer < LD32(c->x[19] + 0x480) ? layer : 0u; }'
                f'  /* {address:#x}: csel w9, w{layer_reg}, wzr, hi (PC VR stereo shadow UBO redirect) */')
    return patch


def _shadow_caster_size(gen, address):
    assert _word(gen, address) == 0xb944800a, hex(_word(gen, address))  # ldr w10, [x0, #0x480]
    return ('{ extern float rt_pc_vr_shadow_caster_size(uint64_t, uint32_t, uint64_t, float); '
            'union { uint32_t u; float f; } size = { .u = (uint32_t)c->v[0] }; '
            'size.f = rt_pc_vr_shadow_caster_size(c->x[0], (uint32_t)c->x[1], c->x[2], size.f); '
            'c->v[0] = size.u; c->x[10] = LD32(c->x[0] + 0x480); }'
            f'  /* {address:#x}: ldr w10, [x0, #0x480] (PC VR radial TV-FOV shadow caster culling) */')


def _grass_tan_load(expected_word, base_reg, dest_vreg):
    def patch(gen, address):
        assert _word(gen, address) == expected_word, hex(_word(gen, address))
        return ('{ extern float rt_pc_vr_grass_distance_tan(uint64_t, float); '
                f'union {{ uint32_t u; float f; }} half_tan = {{ .u = LD32(c->x[{base_reg}] + 0x170) }}; '
                f'half_tan.f = rt_pc_vr_grass_distance_tan(c->x[{base_reg}] + 0x3c, half_tan.f); '
                f'c->v[{dest_vreg}] = half_tan.u; }}'
                f'  /* {address:#x}: ldr s{dest_vreg}, [x{base_reg}, #0x170] (PC VR grass distance tan) */')
    return patch


def _grass_tan_select(gen, address):
    assert _word(gen, address) == 0x1e20ce72, hex(_word(gen, address))  # fcsel s18, s19, s0, gt
    return ('{ extern float rt_pc_vr_grass_distance_tan(uint64_t, float); '
            'union { uint32_t u; float f; } half_tan = { .u = (uint32_t)c->v[19] }; '
            'union { uint32_t u; float f; } min_tan = { .u = (uint32_t)c->v[0] }; '
            'half_tan.f = rt_pc_vr_grass_distance_tan(c->x[2], half_tan.f); '
            'c->v[18] = half_tan.f > min_tan.f ? half_tan.u : min_tan.u; }'
            f'  /* {address:#x}: fcsel s18, s19, s0, gt (PC VR grass reach tan decoupled from lateral width) */')


def _light_scope_call(gen, address):
    word = _word(gen, address)
    assert word >> 26 == 0x25, hex(word)  # bl
    target = address + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{target:x}(Cpu *); extern void rt_pc_vr_light_scope_end(void); '
            f'c->x[30] = {address + 4:#x}ull; f_{target:x}(c); rt_pc_vr_light_scope_end(); }}'
            f'  /* {address:#x}: bl (PC VR dynamic light layer update scope cleanup) */')


def _light_scope_proj(gen, address):
    assert _word(gen, address) == 0xf90033f6, hex(_word(gen, address))  # str x22, [sp, #0x60]
    return ('{ extern void rt_pc_vr_light_scope_begin(uint64_t); '
            'ST64(c->sp + 0x60, c->x[22]); rt_pc_vr_light_scope_begin(c->x[22]); }'
            f'  /* {address:#x}: str x22, [sp, #0x60] (PC VR dynamic light projection scope) */')


def _light_size_threshold(gen, address):
    assert _word(gen, address) == 0xbd4de500, hex(_word(gen, address))  # ldr s0, [x8, #0xde4]
    return ('{ extern float rt_pc_vr_light_size_threshold(float); '
            'union { uint32_t u; float f; } threshold = { .u = LD32(c->x[8] + 0xde4) }; '
            'threshold.f = rt_pc_vr_light_size_threshold(threshold.f); c->v[0] = threshold.u; }'
            f'  /* {address:#x}: ldr s0, [x8, #0xde4] (PC VR dynamic light FOV threshold) */')


def _labo_pro_hud(gen, address):
    word = _word(gen, address)
    assert _word(gen, address - 8) == 0xf941c100, hex(_word(gen, address - 8))  # ldr x0, [x8, #0x380]
    assert _word(gen, address - 4) == 0xa8c17bfd, hex(_word(gen, address - 4))  # ldp x29, x30, [sp], #0x10
    assert word >> 26 == 0x05, hex(word)  # b (tail call to IsVrMode)
    target = address + sext(word & 0x3ffffff, 26) * 4
    return ('{ extern _Bool pc_vr_enabled(void); '
            'if (pc_vr_enabled()) { c->x[0] = 0; return; } '
            f'extern void f_{target:x}(Cpu *); f_{target:x}(c); return; }}'
            f'  /* {address:#x}: b {target:#x} (skip Labo forced Pro HUD in PC VR; keep HUD Mode option) */')


def _ui_proj_texgen(gen, address):
    assert _word(gen, address) == 0xad441686, hex(_word(gen, address))  # ldp q6, q5, [x20, #0x80]
    return ('{ extern void rt_ui_proj_texgen(Cpu *); rt_ui_proj_texgen(c); '
            'memcpy(&c->v[6], (const void *)(uintptr_t)(c->x[20] + 0x80), 16); '
            'memcpy(&c->v[5], (const void *)(uintptr_t)(c->x[20] + 0x90), 16); }'
            f'  /* {address:#x}: ldp q6, q5, [x20, #0x80] (compensate Labo 2:1 root UI scale in projection texgen) */')


PATCHES = {
    'pcvr_hud_point': _hud_point,
    'pcvr_screen_draw': _screen_draw,
    'pcvr_ui_effect_draw': _ui_effect_draw,
    'pcvr_pane_draw': _pane_draw,
    'pcvr_pane_child_draw': _pane_draw,
    'pcvr_balloon_point': _balloon_point,
    'pcvr_marker_store_1': _marker_store(1),
    'pcvr_marker_store_2': _marker_store(2),
    'pcvr_marker_store_3': _marker_store(3),
    'pcvr_marker_store_4': _marker_store(4),
    'pcvr_marker_store_5': _marker_store(5),
    'pcvr_marker_store_6': _marker_store(6),
    'pcvr_marker_store_7': _marker_store(7),
    'pcvr_marker_store_8': _marker_store(8),
    'pcvr_marker_component_call': _marker_component_call(9),
    'pcvr_marker_wheel_follow': _marker_wheel_flag(10, True),
    'pcvr_marker_wheel_flat': _marker_wheel_flag(11, False),
    'pcvr_rune_test': _rune_test,
    'pcvr_rune_test_draw': _rune_test_draw,
    'pcvr_cutscene_letterbox': _cutscene_letterbox,
    'pcvr_pause_hide_world': _pause_hide_world('LD32(c->x[21] + 0x234)', False, 8,
                                               'UIManager pause: keep 3D world layer 1 visible in PC VR'),
    'pcvr_pause_menu_hide_world': _pause_hide_world('1u', True, 12,
                                                    'UIManager PauseMenu: keep 3D world layer 1 visible in PC VR'),
    'pcvr_apphome_hide_world': _pause_hide_world('5u', True, 8,
                                                 'AppHome_00: keep 3D world layer 1 visible in PC VR'),
    'pcvr_camera_confirm_hide_world': _pause_hide_world('6u', False, 8,
                                                        'Camera photo confirm: keep 3D world layer 1 visible in PC VR'),
    'pcvr_menu_res_scale': _menu_res_scale,
    'pcvr_menu_letterbox': _menu_letterbox,
    'pcvr_lod_cull_matrix': _cull_matrix(0, 20),
    'pcvr_lod_cull_fov': _cull_fov(21),
    'pcvr_vis_cull_fov': _cull_fov(20),
    'pcvr_vis_cull_matrix': _cull_matrix(20, 1),
    'pcvr_vis2_cull_fov': _cull_fov(20),
    'pcvr_vis2_cull_matrix': _cull_matrix(20, 1),
    'pcvr_grass_volume': _grass_volume,
    'pcvr_grass_projection': _grass_matrix(1, 0x610, 'projection matrix'),
    'pcvr_grass_view': _grass_matrix(0, 0x608, 'view matrix'),
    'pcvr_model_detail_depth': _model_detail_depth,
    'pcvr_sound_3d_update_call': _sound_call(
        'pcvr_sound_3d_update',
        'extern void rt_pc_vr_sound_3d_begin(uint64_t, uint32_t); extern void rt_pc_vr_sound_3d_end(uint64_t); '
        'const uint64_t component = c->x[0]; rt_pc_vr_sound_3d_begin(component, (uint32_t)c->x[2]);',
        'rt_pc_vr_sound_3d_end(component);', "a sound's 3D component for a listener"),
    'pcvr_sound_emitter_sector_call': _sound_call(
        'pcvr_sound_emitter_sector',
        'extern void rt_pc_vr_sound_emitter(uint64_t, uint64_t, uint64_t); '
        'rt_pc_vr_sound_emitter(c->x[0], c->x[1], c->x[2]);',
        '', "an emitter's positions in the listener's frames"),
    'pcvr_sound_panner_call': _sound_call(
        'pcvr_sound_panner',
        'extern void rt_pc_vr_sound_panned(uint64_t); const uint64_t sound = c->x[0];',
        'rt_pc_vr_sound_panned(sound);', "a sound's panner"),
    'pcvr_ui_parallax': _ui_parallax,
    'pcvr_lens_draw': _lens_draw(0, "the eye scenes' screen-quad draw: Labo's lens polygon", flag_register=9),
    'pcvr_lens_depth_draw': _lens_draw(1, "Labo's depth mask: the area outside its lens"),
    'pcvr_layer_final_draw': _layer_draw(1, "a render layer's finished image"),
    'pcvr_layer_placement_draw': _layer_draw(2, "a render layer's image placed in the final image"),
    'pcvr_display_lens_draw': _layer_draw(3, "the final image to the display: Labo's lens pass"),
    'pcvr_display_copy_draw': _layer_draw(3, 'the final image to the display: the plain copy'),
    'pcvr_shadow_prepare': _shadow_prepare,
    'pcvr_shadow_cascade_cull': _shadow_cascade_cull,
    'pcvr_shadow_cascade_aabb': _shadow_cascade_aabb,
    'pcvr_shadow_ubo_layer_1': _shadow_ubo_layer(0x1a9f8129, 9),
    'pcvr_shadow_ubo_layer_2': _shadow_ubo_layer(0x1a9f82e9, 23),
    'pcvr_shadow_caster_size': _shadow_caster_size,
    'pcvr_grass_tan_1': _grass_tan_load(0xbd417349, 26, 9),
    'pcvr_grass_tan_2': _grass_tan_load(0xbd4172e9, 23, 9),
    'pcvr_grass_tan_3': _grass_tan_load(0xbd417000, 0, 0),
    'pcvr_grass_tan_4': _grass_tan_select,
    'pcvr_light_scope_call': _light_scope_call,
    'pcvr_light_scope_proj': _light_scope_proj,
    'pcvr_light_size_threshold': _light_size_threshold,
    'pcvr_labo_pro_hud': _labo_pro_hud,
    'pcvr_ui_proj_texgen': _ui_proj_texgen,
}
