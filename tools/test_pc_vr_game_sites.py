"""Asset-free unit tests for PC VR game-site patches (tools/pc_vr_patches.py)."""
import os
import struct
import sys
from types import SimpleNamespace

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import patches

BASE = 0x7000000000
NOP = 0xd503201f


def bl(fr, to):
    return 0x94000000 | (((to - fr) // 4) & 0x3ffffff)


def b_tail(fr, to):
    return 0x14000000 | (((to - fr) // 4) & 0x3ffffff)


def main():
    checks = 0

    def check(cond, msg):
        nonlocal checks
        checks += 1
        if not cond:
            sys.exit(f'FAIL: {msg}')

    for load, store, report, accepted in [(0x2d4607e0, 0xb9003a9f, 0xe0, True),
                                          (0x2d460500, 0xb9003a9f, 0xe0, False),
                                          (0x2d4607e0, 0xb9003bff, 0xe0, False),
                                          (0x2d4607e0, 0xb9003a9f, 0x100, False)]:
        code_words = struct.pack('<3I', bl(BASE, BASE + 0x100), load, store)
        g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=code_words),
                            sites={'pcvr_hud_point': BASE + 0x100 + report})
        try:
            code = patches.PATCHES['pcvr_marker_store_3'](g, BASE + 8)
            check(accepted and 'ST32(c->x[20] + 0x38, 0);' in code and
                  'rt_marker_pane_bind(c->x[20], c->sp + 0x30, 3);' in code,
                  f'marker store {load:#x} {store:#x}: {code}')
        except AssertionError:
            check(not accepted, f'marker store {load:#x} {store:#x} (report {report:#x} after the call): refused')

    for second_load, accepted in [(0xf9400d08, True), (0xf9401108, False)]:
        code_words = struct.pack('<4I', bl(BASE, BASE + 4), 0xf9400408, 0xb4000108, second_load)
        g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=code_words))
        try:
            code = patches.PATCHES['pcvr_marker_component_call'](g, BASE)
            check(accepted and f'rt_marker_component_bind(c->x[0], c->x[1], 9); c->x[30] = {BASE + 4:#x}ull; '
                  f'f_{BASE + 4:x}(c);' in code, f'marker component call: {code}')
        except AssertionError:
            check(not accepted, f'marker component call to a function loading {second_load:#x}: refused')

    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<2I', 0x2a1f03f9, 0x52800039)))
    check('c->x[25] = 0; rt_marker_component_bind(c->x[20], c->sp + 0x18, 10);' in
          patches.PATCHES['pcvr_marker_wheel_follow'](g, BASE), 'marker wheel follows: the flag, then the bind')
    check('c->x[25] = 1; rt_marker_component_release(c->x[20], 11);' in
          patches.PATCHES['pcvr_marker_wheel_flat'](g, BASE + 4), 'marker wheel flat: the flag, then the release')

    letterbox_words = [0x340000f5, 0x1e212841, 0xbd02d661]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<3I', *letterbox_words)),
                        lift=lambda _: SimpleNamespace(target=BASE + 0x1c))
    code = patches.PATCHES['pcvr_cutscene_letterbox'](g, BASE)
    check(f'if (pc_vr_enabled() || !(uint32_t)c->x[21]) goto L_{BASE + 0x1c:x};' in code,
          f'cutscene letterbox patch: {code}')
    for bad_index in range(3):
        bad = list(letterbox_words)
        bad[bad_index] = NOP
        g.nso.image = struct.pack('<3I', *bad)
        try:
            patches.PATCHES['pcvr_cutscene_letterbox'](g, BASE)
            check(False, f'cutscene letterbox: mismatched word {bad_index} accepted')
        except AssertionError:
            check(True, f'cutscene letterbox: mismatched word {bad_index} refused')

    pause_bl_words = [0x52800020, 0x2a1f03e1, bl(BASE + 8, BASE + 0x20)]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<3I', *pause_bl_words)))
    code = patches.PATCHES['pcvr_pause_hide_world'](g, BASE + 8)
    check(f'if (!rt_pc_vr_keep_paused_world(LD32(c->x[21] + 0x234))) {{ extern void f_{BASE + 0x20:x}(Cpu *); '
          f'c->x[30] = {BASE + 12:#x}ull; f_{BASE + 0x20:x}(c); }}' in code, f'pause hide world bl: {code}')
    pause_tail_words = [0x52800020, 0x2a1f03e1, 0xa8c27bfd, b_tail(BASE + 12, BASE + 0x20)]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<4I', *pause_tail_words)))
    code = patches.PATCHES['pcvr_pause_menu_hide_world'](g, BASE + 12)
    check(f'if (!rt_pc_vr_keep_paused_world(1u)) {{ extern void f_{BASE + 0x20:x}(Cpu *); f_{BASE + 0x20:x}(c); }} '
          'return;' in code, f'pause menu hide world tail: {code}')
    apphome_tail_words = [0x52800020, 0x2a1f03e1, b_tail(BASE + 8, BASE + 0x20)]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<3I', *apphome_tail_words)))
    code = patches.PATCHES['pcvr_apphome_hide_world'](g, BASE + 8)
    check(f'if (!rt_pc_vr_keep_paused_world(5u)) {{ extern void f_{BASE + 0x20:x}(Cpu *); f_{BASE + 0x20:x}(c); }} '
          'return;' in code, f'apphome hide world tail: {code}')
    res_words = [0xb9428408, 0x7200005f]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<2I', *res_words)))
    code = patches.PATCHES['pcvr_menu_res_scale'](g, BASE)
    check('if (pc_vr_enabled() && (c->x[1] & 1u)) return; c->x[8] = LD32(c->x[0] + 0x284);' in code,
          f'menu res scale: {code}')
    menu_box_words = [0x1e211c00, 0xbd02d260]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<2I', *menu_box_words)))
    code = patches.PATCHES['pcvr_menu_letterbox'](g, BASE + 4)
    check('ST32(c->x[19] + 0x2d0, pc_vr_enabled() ? 0u : (uint32_t)c->v[0]);' in code,
          f'menu letterbox: {code}')
    labo_hud_words = [0xf941c100, 0xa8c17bfd, b_tail(BASE + 8, BASE + 0x40)]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<3I', *labo_hud_words)))
    code = patches.PATCHES['pcvr_labo_pro_hud'](g, BASE + 8)
    check(f'if (pc_vr_enabled()) {{ c->x[0] = 0; return; }} extern void f_{BASE + 0x40:x}(Cpu *); '
          f'f_{BASE + 0x40:x}(c); return;' in code, f'labo pro hud: {code}')
    for site_name, words, at in (
        ('pcvr_pause_hide_world', pause_bl_words, 8),
        ('pcvr_pause_menu_hide_world', pause_tail_words, 12),
        ('pcvr_menu_res_scale', res_words, 0),
        ('pcvr_menu_letterbox', menu_box_words, 4),
        ('pcvr_labo_pro_hud', labo_hud_words, 8),
    ):
        for bad_index in range(len(words)):
            if site_name == 'pcvr_pause_menu_hide_world' and bad_index == 2:
                continue
            bad = list(words)
            bad[bad_index] = NOP
            g.nso.image = struct.pack(f'<{len(bad)}I', *bad)
            try:
                patches.PATCHES[site_name](g, BASE + at)
                check(False, f'{site_name}: mismatched word {bad_index} accepted')
            except AssertionError:
                check(True, f'{site_name}: mismatched word {bad_index} refused')

    for site_name, word, snippet in (
        ('pcvr_shadow_prepare', 0xb9424008, 'rt_pc_vr_shadow_prepare(c->x[0], c->x[1]);'),
        ('pcvr_shadow_cascade_cull', bl(BASE, BASE + 0x40), 'rt_pc_vr_shadow_cascade_cull(c->x[19]);'),
        ('pcvr_shadow_cascade_aabb', bl(BASE, BASE + 0x40),
         'rt_pc_vr_shadow_cascade_aabb(c->x[20], c->sp, c->sp + 0x40, (uint32_t)c->x[22]);'),
        ('pcvr_shadow_ubo_layer_1', 0x1a9f8129, 'rt_pc_vr_shadow_ubo_layer(c->x[19], (uint32_t)c->x[9]);'),
        ('pcvr_shadow_ubo_layer_2', 0x1a9f82e9, 'rt_pc_vr_shadow_ubo_layer(c->x[19], (uint32_t)c->x[23]);'),
        ('pcvr_shadow_caster_size', 0xb944800a,
         'rt_pc_vr_shadow_caster_size(c->x[0], (uint32_t)c->x[1], c->x[2], size.f);'),
        ('pcvr_grass_tan_1', 0xbd417349, 'rt_pc_vr_grass_distance_tan(c->x[26] + 0x3c, half_tan.f);'),
        ('pcvr_grass_tan_2', 0xbd4172e9, 'rt_pc_vr_grass_distance_tan(c->x[23] + 0x3c, half_tan.f);'),
        ('pcvr_grass_tan_3', 0xbd417000, 'rt_pc_vr_grass_distance_tan(c->x[0] + 0x3c, half_tan.f);'),
        ('pcvr_grass_tan_4', 0x1e20ce72, 'rt_pc_vr_grass_distance_tan(c->x[2], half_tan.f);'),
        ('pcvr_light_scope_call', bl(BASE, BASE + 0x40), 'rt_pc_vr_light_scope_end();'),
        ('pcvr_light_scope_proj', 0xf90033f6, 'rt_pc_vr_light_scope_begin(c->x[22]);'),
        ('pcvr_light_size_threshold', 0xbd4de500, 'rt_pc_vr_light_size_threshold(threshold.f);'),
        ('pcvr_ui_proj_texgen', 0xad441686, 'rt_ui_proj_texgen(c);'),
    ):
        g.nso.image = struct.pack('<I', word)
        code = patches.PATCHES[site_name](g, BASE)
        check(snippet in code, f'{site_name}: {code}')
        g.nso.image = struct.pack('<I', NOP)
        try:
            patches.PATCHES[site_name](g, BASE)
            check(False, f'{site_name}: mismatched word accepted')
        except AssertionError:
            check(True, f'{site_name}: mismatched word refused')
    print(f'ok: {checks} pc-vr checks')


if __name__ == '__main__':
    main()
