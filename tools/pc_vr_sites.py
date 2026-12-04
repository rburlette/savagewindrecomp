"""PC VR game sites, optional groups, and known 1.9.0 addresses (registered into tools/game_sites.py)."""


def register(Site, SITES, OPTIONAL_GROUPS, OPTIONAL, KNOWN):
    SITES.extend([
        # PC VR (runtime/pc_vr.c, runtime/hle/pc_vr_stereo.c, pc_vr_camera_update.c, pc_vr_motion_contract.c),
        # one optional group: without all of them PC VR stays off.
        Site('pcvr_matrix_builder', 'code', '2d470801 2d480c00 1e232020 2d491404 1e240440 1e250400 54000000/ff00001f '
             '1e233823', 0),
        Site('pcvr_eye_caller', 'code', 'f9010ed8 14000000/fc000000 3600001a/fff8001f 79401308 910d22d9 7906a2c8 3cc0c300 '
             '3d803140', 0),
        Site('pcvr_proj_builder', 'code', 'bd409800 1e2c1003 52b7f008 2d558801 1e202800 2d569404 b900043f f800c03f', 0),
        Site('pcvr_proj_device', 'code', '3dc00042 51000468 7100111f 3d800022 3dc00444 3d800424 3dc00840 3d800820', 0),
        Site('pcvr_proj_build_caller', 'code', '52802008 79001268 f9400268 91013261 91003262 b9408e63 aa1303e0 f9403108', 0),
        Site('pcvr_proj_device_caller', 'code', '3900267f f9400bf3 a8c27bfd d65f03c0 39402668 35000008/ff00001f '
             '14000000/fc000000', 0),
        Site('pcvr_proj_root_return', 'code', '910006e8 92407d17 6b08027f 54000001/ff00001f b944ca88 34000008/ff00001f '
             'b9403297 34000017/ff00001f', 0),
        Site('pcvr_proj_sibling_return', 'code', '14000000/fc000000 f94102d7 910f22e0 f941e6e8 f9400d08 d63f0100 f94102c8 '
             '90000009/9f00001f', 0),
        Site('pcvr_render_begin', 'code', 'a9be7bfd f9000bf3 910003fd f9400008 f9402433 b9400021 f9403d08 d63f0100', 0),
        Site('pcvr_render_end', 'code', 'f9400008 b9400021 f9403d02 d61f0040 a9bd7bfd f9000bf5 a9024ff4 910003fd f9400008 '
             'aa0103f4', 0),
        Site('pcvr_render_begin_caller', 'code', '52810408 9b2856c9 b9800928 34000008/ff00001f f9400935 d37df116 f9400288 '
             'aa1403e0', 0),
        Site('labo_set_vr', 'code', '52800028 390c0001 390c0408 d65f03c0', 0),
        Site('labo_end_vr_call', 'code', 'd65f03c0 94000000/fc000000 94000000/fc000000 a8c17bfd 14000000/fc000000', 2),
        Site('labo_enable_rec_call', 'code', 'd65f03c0 94000000/fc000000 94000000/fc000000 a8c17bfd 14000000/fc000000', 3),
        Site('labo_vr_notify_1', 'code', 'a9bd7bfd a90157f6 a9024ff4 910003fd 90000008/9f00001f 2a1f03f5 '
             'f9400108/ffc003ff 12000013 f9400116 b9402ac8 6b15011f f9401ac9 1a9f82a8 f8685934 94000000/fc000000 '
             'b4000014/ff00001f f9400288 aa0003e1 aa1403e0 f9400908 d63f0100 36000000/fff8001f 710076bf', 0),
        Site('labo_vr_notify_2', 'code', 'a9bd7bfd a90157f6 a9024ff4 910003fd 90000008/9f00001f 2a1f03f5 '
             'f9400108/ffc003ff 12000013 f9400116 b9402ac8 6b15011f f9401ac9 1a9f82a8 f8685934 94000000/fc000000 '
             'b4000014/ff00001f f9400288 aa0003e1 aa1403e0 f9400908 d63f0100 36000000/fff8001f f9400288', 0),
        Site('labo_sensor_ret', 'code', '7100041f b9000280 5400000b/ff00001f 2d4607e0 f9000e7f 2d470fe2 b900227f 2d434bf1', 0),
        Site('labo_track_start_ret', 'code', '394002a8 121f1914 f941c260 71000a9f 1a9f17e1 94000000/fc000000 71000a9f '
             '54000001/ff00001f', 0),
        Site('pcvr_cam_update_0', 'code', 'd104c3ff 6d0a3bef 6d0b33ed 6d0c2beb 6d0d23e9 a90e7bfd a90f67fc a9105ff8 '
             'a91157f6 a9124ff4 910383fd 91008015', 0),
        Site('pcvr_cam_update_1', 'code', 'd104c3ff 6d093bef f90073fc 6d0a33ed 6d0b2beb 6d0c23e9 a90d7bfd a90f67fa', 0),
        Site('pcvr_cam_update_2', 'code', 'd10203ff 6d032beb 6d0423e9 a9057bfd a90657f6 a9074ff4 910143fd aa0003f3', 0),
        Site('pcvr_cam_update_3', 'code', 'd10343ff 6d043bef 6d0533ed 6d062beb 6d0723e9 a9087bfd a90967fa a90a5ff8 '
             'a90b57f6 a90c4ff4 910203fd 91008015 aa0003f3 aa1503e0 94000000/fc000000 b4000000/ff00001f aa0003f4 '
             '94000000/fc000000 b5000000/ff00001f 6d4723e9 6d462beb 6d4533ed 6d443bef a94c4ff4 a94b57f6 a94a5ff8 a94967fa '
             'a9487bfd 910343ff d65f03c0 bd486280 aa0003f6 910093e0 bd486e81 9100c3e1 1e213800 bd486682 bd487283 bd486a84 '
             'bd487685 1e233841 2d0607e0 1e253880 bd003be0 94000000/fc000000 f84243e8 910043e0 a90123ff b9402fe8 b90023e8 '
             '94000000/fc000000 94000000/fc000000 1e20400a', 0),
        Site('pcvr_cam_update_4', 'code', 'd10343ff 6d043bef 6d0533ed 6d062beb 6d0723e9 a9087bfd a90967fa a90a5ff8 '
             'a90b57f6 a90c4ff4 910203fd 91008015 aa0003f3 aa1503e0 94000000/fc000000 b4000000/ff00001f aa0003f4 '
             '94000000/fc000000 b5000000/ff00001f 6d4723e9 6d462beb 6d4533ed 6d443bef a94c4ff4 a94b57f6 a94a5ff8 a94967fa '
             'a9487bfd 910343ff d65f03c0 bd486280 aa0003f6 910093e0 bd486e81 9100c3e1 1e213800 bd486682 bd487283 bd486a84 '
             'bd487685 1e233841 2d0607e0 1e253880 bd003be0 94000000/fc000000 f84243e8 910043e0 a90123ff b9402fe8 b90023e8 '
             '94000000/fc000000 94000000/fc000000 1e204009', 0),
        Site('pcvr_cam_update_5', 'code', 'd10243ff 6d023bef 6d0333ed 6d042beb 6d0523e9 a9067bfd a90757f6 a9084ff4 '
             '910183fd 91008015', 0),
        Site('pcvr_cam_update_6', 'code', 'd10243ff fd0013ec 6d032beb 6d0423e9 a9057bfd a9065ff8 a90757f6 a9084ff4 '
             '910143fd 91008015', 0),
        Site('pcvr_cam_update_7', 'code', 'd102c3ff fd002bea 6d0623e9 a9077bfd a9085ff8 a90957f6 a90a4ff4 9101c3fd '
             'aa0003f3', 0),
        Site('pcvr_actor_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000268 91152109 9115c10a 91166108 '
             'f9042268 52a7f008', 1),
        Site('pcvr_eye_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000268 b9400ac8 f94002c9 f9001e69 b9004268 '
             'f94002a8', 1),
        Site('pcvr_proj_vtable', 'ref', '90000009/9f00001f 91000129/ffc003ff f80b401f b9400108 f9000009 bd009400 b9008c08 '
             'd2906bc8', 1),
        Site('pcvr_base_vtable', 'ref', '90000009/9f00001f 91000129/ffc003ff b9004268 52a7f008 f9000269 f8054268 aa1303e8 '
             '9100e129', 1),
        Site('labo_manager_slot', 'ref', '90000008/9f00001f 52829989 f9400108/ffc003ff f9400108 f941bd08 f9400d08 '
             '8b090108 885f7d09', 2),
        # PC VR's UI pane subclass vtables (runtime/pc_vr_hud.c): the eight nn::ui2d subclasses BOTW's pane factory creates
        # for FrameBufferUse, CaptureOn, DynamicCaptureOn, CaptureUseName and DynamicCaptureUseName.
        Site('pcvr_pane_fb_window_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000288 92800008 f900ae88 '
             '90000008/9f00001f 91000108/ffc003ff b901629f 91004108 a914a29f 94000000/fc000000 aa0003f5 52803400 52800102 '
             'aa1503e1 94000000/fc000000 aa0003f6 94000000/fc000000 f900a696 aa1603e0 aa1503e1 f9401263', 1),
        Site('pcvr_pane_fb_picture_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000288 92800008 f9009688 '
             '90000008/9f00001f 91000108/ffc003ff b901329f', 1),
        Site('pcvr_pane_capture_vtable', 'ref', '90000009/9f00001f 91000129/ffc003ff f9000289 92800009 9104c280 a90e7e9f '
             '91004108 b901029f', 1),
        Site('pcvr_pane_dyncap_vtable', 'ref', '90000009/9f00001f 91000129/ffc003ff f9417508 9103828a f9000289 92800009 '
             '9104a280 3903c29f a90e2a8a 91004108 a90ffe9f b9011a9f f900929f a910a688 94000000/fc000000 91064280 '
             '94000000/fc000000 f9401261', 1),
        Site('pcvr_pane_cap_use_picture_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000288 f9408668 f9008688 '
             '39444268 39044288 a9414ff4 a8c27bfd d65f03c0 f9008401 39044002 d65f03c0 f9408408', 1),
        Site('pcvr_pane_dyncap_use_picture_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000288 f9408668 f9008688 '
             '39444268 39044288 a9414ff4 a8c27bfd d65f03c0 f9008401 39044002 d65f03c0 a9bd7bfd', 1),
        Site('pcvr_pane_cap_use_window_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000288 f9409e68 f9009e88 '
             '39450268 39050288 a9414ff4 a8c27bfd d65f03c0 f9009c01 39050002 d65f03c0 f9409c08', 1),
        Site('pcvr_pane_dyncap_use_window_vtable', 'ref', '90000008/9f00001f 91000108/ffc003ff f9000288 f9409e68 f9009e88 '
             '39450268 39050288 a9414ff4 a8c27bfd d65f03c0 f9009c01 39050002 d65f03c0 a9bd7bfd', 1),
        # PC VR's cutscene letterbox removal (tools/pc_vr_patches.py _cutscene_letterbox)
        Site('pcvr_cutscene_letterbox', 'code', '34000015/ff00001f 1e212841 bd02d661 1e202020 1e204001 5400000c/ff00001f '
             '14000000/fc000000 1e202048', 0),
        # PC VR's live paused-world rendering (tools/pc_vr_patches.py _pause_hide_world, _menu_res_scale)
        Site('pcvr_pause_hide_world', 'code', '94000000/fc000000 f94122a8 b27e0108 f90122a8 14000000/fc000000 2a1f03f4 '
             '14000000/fc000000 b9423aa8', 0),
        Site('pcvr_pause_menu_hide_world', 'code', 'a9414ff4 52800020 2a1f03e1 a8c27bfd 14000000/fc000000', 4),
        Site('pcvr_apphome_hide_world', 'code', '34000008/ff00001f 52800020 2a1f03e1 14000000/fc000000 d65f03c0', 3),
        Site('pcvr_camera_confirm_hide_world', 'code', '94000000/fc000000 f9409668 f9400bf3 f9401d08 b9403909 321f0129 '
             'b9003909 a8c27bfd', 0),
        Site('pcvr_menu_res_scale', 'code', 'b9428408 7200005f 12810009 1282000a 1a891149 5281000a 5282000b 1a8a116a', 0),
        Site('pcvr_menu_letterbox', 'code', '394b3268 2f00e401 394c0a69 2a090108 a95757f6 f940b3fc a9557bfd 7100011f '
             '1e211c00 bd02d260', 9),
        # PC VR's world-tied HUD (tools/pc_vr_patches.py _hud_point; runtime/pc_vr_hud.c)
        Site('pcvr_hud_point', 'code', 'f941c100 94000000/fc000000 fd4013e8 a9454ff4 a94457f6 a9437bfd 910183ff d65f03c0', 1),
        # PC VR's eye masks from the headset (tools/pc_vr_patches.py _lens_draw; runtime/nvn/vulkan/vr_lens_mask.h)
        Site('pcvr_lens_draw', 'code', '38696909 9121610a 9111e108 7100013f 9a8a0100 b9400c02 94000000/fc000000 6d5223e9',
             6),
        Site('pcvr_lens_depth_draw', 'code', 'f94002a8 aa1303e1 52800023 b948c502 9122e100 94000000/fc000000 17ffffca '
             'a9be7bfd', 5),
        # PC VR's HUD by screen, 2D UI effects, panes, balloons, and marker stores
        Site('pcvr_screen_draw', 'code', 'd63f0100 910006e8 110006d6 92407d17 6b0802bf 54000001/ff00001f a9444ff4 f9400bf9', 0),
        Site('pcvr_ui_effect_draw', 'code', '94000000/fc000000 9101a320 94000000/fc000000 910003e0 94000000/fc000000 '
             '9104c3e0 94000000/fc000000 d102e3a0', 0),
        Site('pcvr_pane_draw', 'code', 'f94002a8 aa1503e0 aa1403e1 aa1303e2 f9405908 d63f0100 394162a8 39416aa9', 5),
        Site('pcvr_pane_child_draw', 'code', 'f85f8ea8 aa1403e1 aa1503e0 aa1303e2 f9405508 d63f0100 f9400ab5 eb1602bf', 5),
        Site('pcvr_balloon_point', 'code', 'f9400a68 aa1403e0 bd003100 39416109 bd003508 b900391f 321c0129 39016109', 2),
        Site('pcvr_marker_store_1', 'code', 'b9003abf 394162a8 321c0108 bd0036a1 bd0032a0 390162a8 f9400368 '
             '14000000/fc000000', 0),
        Site('pcvr_marker_store_2', 'code', 'b9003a9f 39416288 3200e108 2d060680 39016288 14000000/fc000000 aa1f03e0 '
             'f94007e9', 0),
        Site('pcvr_marker_store_3', 'code', 'b9003a9f 39416288 321c0108 2d060680 39016288 aa1303e0 94000000/fc000000 '
             '14000000/fc000000 f95f6e68', 0),
        Site('pcvr_marker_store_4', 'code', 'b9003a9f 39416288 321c0108 2d060680 39016288 aa1303e0 94000000/fc000000 '
             '14000000/fc000000 2f00e400', 0),
        Site('pcvr_marker_store_5', 'code', 'b9003abf 394162a8 321c0108 2d0606a0 390162a8 f95f6e68 f9401108 f9400d08', 0),
        Site('pcvr_marker_store_6', 'code', 'b9003a9f 39416288 321c0108 bd003681 bd003280 39016288 f95f6e68 f9401108', 0),
        Site('pcvr_marker_store_7', 'code', 'b9003adf 394162c8 321c0108 2d0606c0 390162c8 14000000/fc000000 '
             '34000016/ff00001f 14000000/fc000000', 0),
        Site('pcvr_marker_store_8', 'code', 'b9003a9f 39416288 321c0108 bd003681 bd003280 39016288 f95f9a68 f9401108', 0),
        Site('pcvr_marker_component_call', 'code', '94000000/fc000000 f960de88 2d7e87a0 bc5fc3a2 2d451103 1e240826 '
             '1f001860 2d460d01', 0),
        Site('pcvr_marker_wheel_follow', 'code', '2a1f03f9 52801ff6 14000000/fc000000', 0),
        Site('pcvr_marker_wheel_flat', 'code', '52800039 aa1803f7 0f056682 bc442ee0 1e283801 1e222020 5400000b/ff00001f '
             '0f016682', 0),
        Site('pcvr_ui_parallax', 'code', 'bd040400 f9410400 b5000000/ff00001f d65f03c0', 0),
        Site('pcvr_layer_final_draw', 'code', '94000000/fc000000 52a85408 f941c2c0 aa1503e1 1e270100 aa1403e2 aa1803e3 '
             'aa1303e4', 0),
        Site('pcvr_layer_placement_draw', 'code', '94000000/fc000000 aa1803fa b400001a/ff00001f 90000008/9f00001f aa1a03e1 '
             'f9400108/ffc003ff f9400100 94000000/fc000000', 0),
        Site('pcvr_display_lens_draw', 'code', 'd63f0100 910023e8 9101a100 94000000/fc000000 910023e0 94000000/fc000000 '
             '910603e0 94000000/fc000000', 0),
        Site('pcvr_display_copy_draw', 'code', '910563e2 94000000/fc000000 14000000/fc000000', 1),
        Site('pcvr_rune_test', 'code', '94000000/fc000000 2d7d07a0 2d0227ea 910023e3 aa1503e0 2a1f03e2 2a1f03e4 52800025', 0),
        Site('pcvr_rune_test_draw', 'code', '94000000/fc000000 aa1303e0 aa1403e1 2a1f03e2 94000000/fc000000 14000000/fc000000',
             0),
        # PC VR's head view for visibility, grass, and model LOD (runtime/hle/pc_vr_cull_view.c; 1.9.0 only)
        Site('pcvr_labo_fov', 'code', '6dbd23e9 a9017bfd a9024ff4 910043fd 1e204028 1e2c1001 aa0203f3 aa0103f4 1e210800 '
             '1e210909 94000000/fc000000 1e280800 1e291800 94000000/fc000000 1e202800', 0),
        Site('pcvr_lod_cull_matrix', 'code', 'f94002a0 94000000/fc000000 b4000000/ff00001f aa1403e2 91002014 aa0003f5 '
             '910e43e0 aa1403e1 94000000/fc000000 90000008/9f00001f d10013a1 f9400108/ffc003ff bd44bbe0 d10023a2 bd44bfe1 '
             'f9400108/ffc003ff f9400100/ffc003ff 94000000/fc000000', 4),
        Site('pcvr_lod_cull_fov', 'code', 'f94002a0 94000000/fc000000 b4000000/ff00001f aa1403e2 91002014 aa0003f5 '
             '910e43e0 aa1403e1 94000000/fc000000 90000008/9f00001f d10013a1 f9400108/ffc003ff bd44bbe0 d10023a2 bd44bfe1 '
             'f9400108/ffc003ff f9400100/ffc003ff 94000000/fc000000', 17),
        Site('pcvr_vis_cull_fov', 'code', '2f00e400 14000000/fc000000 d10243ff fd002bea 6d0623e9 a9077bfd a9084ff4 9101c3fd '
             '90000008/9f00001f 1e20402a 1e204008 bd407400 bd400101/ffc003ff 1e212000 5400000a/ff00001f 90000008/9f00001f '
             'aa0003f4 1e204049 f9400108/ffc003ff aa0103f3 f9400100/ffc003ff 94000000/fc000000 f9400008 f9400108/ffc003ff '
             'd63f0100 90000008/9f00001f 1e204001 d10053a1 f9400108/ffc003ff bd407680 d10063a2 f9400108/ffc003ff '
             'f9400100/ffc003ff 94000000/fc000000 910023e0 94000000/fc000000 2d7d03a1 1e204142 1e204123 91002281', 33),
        Site('pcvr_vis_cull_matrix', 'code', '2f00e400 14000000/fc000000 d10243ff fd002bea 6d0623e9 a9077bfd a9084ff4 '
             '9101c3fd 90000008/9f00001f 1e20402a 1e204008 bd407400 bd400101/ffc003ff 1e212000 5400000a/ff00001f '
             '90000008/9f00001f aa0003f4 1e204049 f9400108/ffc003ff aa0103f3 f9400100/ffc003ff 94000000/fc000000 f9400008 '
             'f9400108/ffc003ff d63f0100 90000008/9f00001f 1e204001 d10053a1 f9400108/ffc003ff bd407680 d10063a2 '
             'f9400108/ffc003ff f9400100/ffc003ff 94000000/fc000000 910023e0 94000000/fc000000 2d7d03a1 1e204142 1e204123 '
             '91002281', 39),
        Site('pcvr_vis2_cull_fov', 'code', '2d4d8801 14000000/fc000000 d10243ff fd002bea 6d0623e9 a9077bfd a9084ff4 9101c3fd '
             '90000008/9f00001f 1e20402a 1e204008 bd407400 bd400101/ffc003ff 1e212000 5400000a/ff00001f 90000008/9f00001f '
             'aa0003f4 1e204049 f9400108/ffc003ff aa0103f3 f9400100/ffc003ff 94000000/fc000000 f9400008 f9400108/ffc003ff '
             'd63f0100 90000008/9f00001f 1e204001 d10053a1 f9400108/ffc003ff bd407680 d10063a2 f9400108/ffc003ff '
             'f9400100/ffc003ff 94000000/fc000000 910023e0 94000000/fc000000 2d7d03a1 1e204142 1e204123 91002281', 33),
        Site('pcvr_vis2_cull_matrix', 'code', '2d4d8801 14000000/fc000000 d10243ff fd002bea 6d0623e9 a9077bfd a9084ff4 '
             '9101c3fd 90000008/9f00001f 1e20402a 1e204008 bd407400 bd400101/ffc003ff 1e212000 5400000a/ff00001f '
             '90000008/9f00001f aa0003f4 1e204049 f9400108/ffc003ff aa0103f3 f9400100/ffc003ff 94000000/fc000000 f9400008 '
             'f9400108/ffc003ff d63f0100 90000008/9f00001f 1e204001 d10053a1 f9400108/ffc003ff bd407680 d10063a2 '
             'f9400108/ffc003ff f9400100/ffc003ff 94000000/fc000000 910023e0 94000000/fc000000 2d7d03a1 1e204142 1e204123 '
             '91002281', 39),
        Site('pcvr_grass_volume', 'code', '39066128 39402688 8b080e68 f9400d08 f9000128 bd403d00 1e202000', 3),
        Site('pcvr_grass_projection', 'code', '3500001a/ff00001f f9430a68 9b385789 3dc00100 3d800920 3dc00500', 1),
        Site('pcvr_grass_view', 'code', '3dc00d00 3d801520 f9430668 3dc00100 3d801920 3dc00500', 2),
        Site('pcvr_volume_view', 'call', '52806a08 910022a1 9b28633b 9100f377 aa1703e0 94000000/fc000000 aa1703e0 aa1603e1 '
             '94000000/fc000000 3cc3c360', 5),
        Site('pcvr_volume_projection', 'call', '52806a08 910022a1 9b28633b 9100f377 aa1703e0 94000000/fc000000 aa1703e0 '
             'aa1603e1 94000000/fc000000 3cc3c360', 8),
        Site('pcvr_volume_copy', 'call', '52806a08 aa0303e1 9b286336 aa0303f5 9100f2c0 94000000/fc000000 3dc002a0 910c62c8 '
             '3d800100', 5),
        Site('pcvr_model_detail_depth', 'code', '7100082a 5400022b bd401801 bd400042 1e222821 1e202020', 2),
        # PC VR's head-follow listener and per-sound Steam Audio HRTF (runtime/hle/pc_vr_listener.c, pc_vr_sound_hrtf.c)
        Site('pcvr_listener_poser', 'code', 'd10403ff fd004bea f9005ffb 6d09a3e9 a90afbfd a90c67fa a90d5ff8 a90e57f6 '
             'a90f4ff4 9102a3fd 9102c017 aa0003f4 aa0203f5 aa1703e0 aa0103f3 94000000/fc000000 bd40de80 1e202008 '
             '5400000c/ff00001f', 0),
        Site('pcvr_sound_3d_update', 'code', 'd101c3ff a9027bfd f9001bf9 a9045ff8 a90557f6 a9064ff4 910083fd 91054014 '
             'aa0003f6 2a0203f3 aa1403e0 aa0103f5 94000000/fc000000', 0),
        Site('pcvr_sound_emitter_sector', 'code', 'fc1d0fe8 a9017bfd a9024ff4 910043fd 2d400420 1e210822 bd400821 1f000800 '
             '1f010028 bd420800 1e202100 5400000b/ff00001f', 0),
        Site('pcvr_sound_panner', 'code', 'fc1b0fe8 a900fbfd f9000ff9 a9025ff8 a90357f6 a9044ff4 910023fd 1e204008 2a0103f4 '
             'aa0003f3 2a1f03f5 90000008/9f00001f 91000108/ffc003ff a9027d1f a9017d1f a9007d1f 37f80001/fff8001f', 0),
        Site('pcvr_sound_3d_update_call', 'code', 'eb1702bf 54000001/ff00001f 14000000/fc000000 aa1303e0 aa1503e1 2a1403e2 '
             '94000000/fc000000 52800028 f9403e69 910043e1', 6),
        Site('pcvr_sound_emitter_sector_call', 'code', 'b94072c8 d10033a1 910023e2 f9403ec9 6b13011f 1a9f8268 9b392500 '
             '94000000/fc000000 f9400718 eb17031f', 7),
        Site('pcvr_sound_panner_call', 'code', '34000008/ff00001f 1e204008 2a1f03f4 1e204100 aa1303e0 2a1403e1 '
             '94000000/fc000000 79419668 11000694 6b08029f', 6),
        Site('pcvr_audio_system', 'got', 'a9be7bfd f9000bf3 910003fd 90000008/9f00001f f9400108/ffc003ff 08dffd08 '
             '36000008/fff8001f 90000000/9f00001f f9400000/ffc003ff f9400bf3 a8c27bfd d65f03c0', 8),
        Site('pcvr_sound_client_vtable', 'got', 'f900fe93 90000008/9f00001f 91078289 f9400108/ffc003ff 9108268a b9020e9f '
             'a91e2689 91084280 91000108/ffc003ff', 3),
        # PC VR's midpoint-centered sphere-fitted sun shadow cascades & radial caster culling (runtime/hle/pc_vr_shadow.c)
        Site('pcvr_shadow_prepare', 'code', 'b9424008 aa0003f3 7100051f b9437809 1a9fc508 6b09011f 1a89b117 7100053f', 0),
        Site('pcvr_shadow_cascade_cull', 'code', '94000000/fc000000 92b01008 92b01009 fd4023ea f2efefe8 f2ffefe9 '
             'f94037f9 b2087bea', 0),
        Site('pcvr_shadow_cascade_aabb', 'code', '94000000/fc000000 bd4003e4 bd400fe2 1e222080 5400000c/ff00001f '
             'bd4007e6 bd4013e5 1e2520c0', 0),
        Site('pcvr_shadow_ubo_layer_1', 'code', '1a9f8129 9baa2138 b9424308 91090317 910e0316 910c8315 7100051f '
             '5400000b/ff00001f', 0),
        Site('pcvr_shadow_ubo_layer_2', 'code', '1a9f82e9 9ba82928 bd43f901 910de11a 910e011b 910c8117 5e21d821 '
             '1e211801', 0),
        Site('pcvr_shadow_caster_size', 'code', 'b944800a 2a0103e8 2a0303e9 aa0203e1 6b08015f f940040a 1a9f810b '
             '2a2403e8 37000008/fff8001f bd599941 1e202020 5400000d/ff00001f 32000108 37080008/fff8001f bd59b941 '
             '1e202020 5400000d/ff00001f 321f0108 93407d6b 37100008/fff8001f bd59d941 1e202020 5400000d/ff00001f '
             '321e0108 f942440c 37180008/fff8001f bd59f941 1e202020 5400000d/ff00001f 321d0108 52825b0a 9b2a316a '
             'a95ead44', 0),
        # PC VR's grass/foliage distance-tan decoupling (runtime/hle/pc_vr_cull_view.c)
        Site('pcvr_grass_tan_1', 'code', 'bd417349 aa1a03e0 94000000/fc000000 1e202120 a91ceffa 90000008/9f00001f '
             '1e20cd20 bd024360', 0),
        Site('pcvr_grass_tan_2', 'code', 'bd4172e9 aa1703e0 94000000/fc000000 1e202120 90000008/9f00001f 1e20cd20 '
             'bd000700 f9400108/ffc003ff', 0),
        Site('pcvr_grass_tan_3', 'code', 'bd417000 bd424d01 1e216800 d65f03c0', 0),
        Site('pcvr_grass_tan_4', 'code', '1e20ce72 1e202028 1e310a31 1f134671 1e300a14 1e21c230 bd424111 1e312a91', 0),
        # PC VR's dynamic light screen-size threshold compensation (runtime/hle/pc_vr_cull_view.c)
        Site('pcvr_light_scope_call', 'code', '94000000/fc000000 f941d660 b4000000/ff00001f 1e204100 aa1403e1 '
             '94000000/fc000000 39402288 39426b89', 0),
        Site('pcvr_light_scope_proj', 'code', 'f90033f6 910163f6 aa1503e0 910062c1 94000000/fc000000 f94033e0 '
             '94000000/fc000000 ad400801', 0),
        Site('pcvr_light_size_threshold', 'code', 'bd4de500 d65f03c0', 0),
        # PC VR's Labo Pro-HUD unlock (tools/pc_vr_patches.py _labo_pro_hud):
        # respects Options -> HUD Mode (Normal vs Pro) instead of forcing Pro HUD in Labo VR.
        Site('pcvr_labo_pro_hud', 'code',
             'a9bf7bfd 910003fd 2a1f03e0 94000000/fc000000 36000080 52800020 a8c17bfd d65f03c0 '
             '90000008/9f00001f 91000108/ffc003ff f9400108 f941c100 a8c17bfd 14000000/fc000000', 13),
        # PC VR's Labo UI projection texcoord fix (tools/pc_vr_patches.py _ui_proj_texgen; runtime/pc_vr_hud.c):
        # nn::ui2d::Material::SetupProjectionTexGen non-inverted path (OrthoProjection and PaneBasedProjection
        # with AdjustProjectionSrt == false) leaks Labo's (0.92, 0.46) root scale into UV projection matrices.
        Site('pcvr_ui_proj_texgen', 'code',
             '6e040642 1f0404a4 4ea01c01 6e0c0621 6e1c0462 3dc00103/ffc003ff 6e1c0481 ad441686 71000abf 3dc02a84', 7),
    ])

    groups = [
        ('pcvr_matrix_builder', 'pcvr_eye_caller', 'pcvr_proj_builder',
         'pcvr_proj_device', 'pcvr_proj_build_caller', 'pcvr_proj_device_caller', 'pcvr_proj_root_return',
         'pcvr_proj_sibling_return', 'pcvr_render_begin', 'pcvr_render_end', 'pcvr_render_begin_caller', 'labo_set_vr', 'labo_end_vr_call',
         'labo_enable_rec_call', 'labo_vr_notify_1', 'labo_vr_notify_2', 'labo_sensor_ret', 'labo_track_start_ret',
         'pcvr_cam_update_0', 'pcvr_cam_update_1', 'pcvr_cam_update_2', 'pcvr_cam_update_3', 'pcvr_cam_update_4',
         'pcvr_cam_update_5', 'pcvr_cam_update_6', 'pcvr_cam_update_7', 'pcvr_actor_vtable', 'pcvr_eye_vtable',
         'pcvr_proj_vtable', 'pcvr_base_vtable', 'labo_manager_slot'),
        ('pcvr_pane_fb_window_vtable', 'pcvr_pane_fb_picture_vtable', 'pcvr_pane_capture_vtable',
         'pcvr_pane_dyncap_vtable', 'pcvr_pane_cap_use_picture_vtable', 'pcvr_pane_dyncap_use_picture_vtable',
         'pcvr_pane_cap_use_window_vtable', 'pcvr_pane_dyncap_use_window_vtable'),
        ('pcvr_cutscene_letterbox',),
        ('pcvr_pause_hide_world', 'pcvr_pause_menu_hide_world', 'pcvr_apphome_hide_world',
         'pcvr_camera_confirm_hide_world', 'pcvr_menu_res_scale', 'pcvr_menu_letterbox'),
        ('pcvr_hud_point',),
        ('pcvr_lens_draw', 'pcvr_lens_depth_draw'),
        ('pcvr_screen_draw', 'pcvr_pane_draw', 'pcvr_pane_child_draw'),
        ('pcvr_ui_effect_draw',),
        ('pcvr_balloon_point',),
        ('pcvr_marker_store_1', 'pcvr_marker_store_2', 'pcvr_marker_store_3', 'pcvr_marker_store_4',
         'pcvr_marker_store_5', 'pcvr_marker_store_6', 'pcvr_marker_store_7', 'pcvr_marker_store_8',
         'pcvr_marker_component_call', 'pcvr_marker_wheel_follow', 'pcvr_marker_wheel_flat'),
        ('pcvr_rune_test', 'pcvr_rune_test_draw'),
        ('pcvr_labo_fov', 'pcvr_lod_cull_matrix', 'pcvr_lod_cull_fov', 'pcvr_vis_cull_fov', 'pcvr_vis_cull_matrix',
         'pcvr_vis2_cull_fov', 'pcvr_vis2_cull_matrix'),
        ('pcvr_grass_volume', 'pcvr_grass_projection', 'pcvr_grass_view', 'pcvr_volume_view', 'pcvr_volume_projection',
         'pcvr_volume_copy'),
        ('pcvr_model_detail_depth',),
        ('pcvr_listener_poser',),
        ('pcvr_sound_3d_update', 'pcvr_sound_emitter_sector', 'pcvr_sound_panner', 'pcvr_sound_3d_update_call',
         'pcvr_sound_emitter_sector_call', 'pcvr_sound_panner_call', 'pcvr_audio_system',
         'pcvr_sound_client_vtable'),
        ('pcvr_ui_parallax',),
        ('pcvr_layer_final_draw', 'pcvr_layer_placement_draw', 'pcvr_display_lens_draw', 'pcvr_display_copy_draw'),
        ('pcvr_shadow_prepare', 'pcvr_shadow_cascade_cull', 'pcvr_shadow_cascade_aabb',
         'pcvr_shadow_ubo_layer_1', 'pcvr_shadow_ubo_layer_2', 'pcvr_shadow_caster_size'),
        ('pcvr_grass_tan_1', 'pcvr_grass_tan_2', 'pcvr_grass_tan_3', 'pcvr_grass_tan_4'),
        ('pcvr_light_scope_call', 'pcvr_light_scope_proj', 'pcvr_light_size_threshold'),
        ('pcvr_labo_pro_hud',),
        ('pcvr_ui_proj_texgen',),
    ]
    OPTIONAL_GROUPS.extend(groups)
    for group in groups:
        OPTIONAL.update(group)

    KNOWN['1.9.0'].update({
        'pcvr_matrix_builder': 0x7000eb2d5c,
        'pcvr_eye_caller': 0x7000eef800,
        'pcvr_proj_builder': 0x7000eb4a44,
        'pcvr_proj_device': 0x7000eb4684,
        'pcvr_proj_build_caller': 0x7000eb4494,
        'pcvr_proj_device_caller': 0x7000eb44b8,
        'pcvr_proj_root_return': 0x7000ef1d40,
        'pcvr_proj_sibling_return': 0x7000eef428,
        'pcvr_render_begin': 0x7000f747b4,
        'pcvr_render_end': 0x7000f7480c,
        'pcvr_render_begin_caller': 0x7000ef0310,
        'labo_set_vr': 0x7001260e20,
        'labo_end_vr_call': 0x7001260ee8,
        'labo_enable_rec_call': 0x7001260eec,
        'labo_vr_notify_1': 0x7000e8a360,
        'labo_vr_notify_2': 0x7000e8a410,
        'labo_sensor_ret': 0x7001260f68,
        'labo_track_start_ret': 0x7001266254,
        'pcvr_cam_update_0': 0x7000bf4e74,
        'pcvr_cam_update_1': 0x7000c1ce84,
        'pcvr_cam_update_2': 0x7000bf8858,
        'pcvr_cam_update_3': 0x7000c1a30c,
        'pcvr_cam_update_4': 0x7000c21ee8,
        'pcvr_cam_update_5': 0x7000c245b8,
        'pcvr_cam_update_6': 0x7000c0e290,
        'pcvr_cam_update_7': 0x7000c14218,
        'pcvr_actor_vtable': 0x7001cc64b0,
        'pcvr_eye_vtable': 0x7001d05158,
        'pcvr_proj_vtable': 0x7001d05380,
        'pcvr_base_vtable': 0x7001d1eee0,
        'labo_manager_slot': 0x7001d66c98,
        'pcvr_pane_fb_window_vtable': 0x7001d0e228,
        'pcvr_pane_fb_picture_vtable': 0x7001d0e110,
        'pcvr_pane_capture_vtable': 0x7001d0cec8,
        'pcvr_pane_dyncap_vtable': 0x7001d0d7a8,
        'pcvr_pane_cap_use_picture_vtable': 0x7001d0db60,
        'pcvr_pane_dyncap_use_picture_vtable': 0x7001d0da68,
        'pcvr_pane_cap_use_window_vtable': 0x7001d0dd48,
        'pcvr_pane_dyncap_use_window_vtable': 0x7001d0dc58,
        'pcvr_cutscene_letterbox': 0x700125f138,
        'pcvr_pause_hide_world': 0x7000e6840c,
        'pcvr_pause_menu_hide_world': 0x7000e664d8,
        'pcvr_apphome_hide_world': 0x7000ded48c,
        'pcvr_camera_confirm_hide_world': 0x7000dda648,
        'pcvr_menu_res_scale': 0x700126be24,
        'pcvr_menu_letterbox': 0x700125f198,
        'pcvr_hud_point': 0x7000e1dec0,
        'pcvr_lens_draw': 0x700125a8d0,
        'pcvr_lens_depth_draw': 0x7001261298,
        'pcvr_screen_draw': 0x7000f714c0,
        'pcvr_ui_effect_draw': 0x7001234d50,
        'pcvr_pane_draw': 0x7000027d80,
        'pcvr_pane_child_draw': 0x7000027dc8,
        'pcvr_balloon_point': 0x70013f0a50,
        'pcvr_marker_store_1': 0x7000e1ba70,
        'pcvr_marker_store_2': 0x7000e1c1c0,
        'pcvr_marker_store_3': 0x7000e1cdb4,
        'pcvr_marker_store_4': 0x7000e1ce0c,
        'pcvr_marker_store_5': 0x7000e1ce48,
        'pcvr_marker_store_6': 0x7000e1ceec,
        'pcvr_marker_store_7': 0x7000e1d430,
        'pcvr_marker_store_8': 0x7000e1d6a4,
        'pcvr_marker_component_call': 0x7000e1ad88,
        'pcvr_marker_wheel_follow': 0x7000e1b288,
        'pcvr_marker_wheel_flat': 0x7000e1aeb4,
        'pcvr_rune_test': 0x700126f798,
        'pcvr_rune_test_draw': 0x700126acbc,
        'pcvr_labo_fov': 0x700126138c,
        'pcvr_lod_cull_matrix': 0x70010bb2a0,
        'pcvr_lod_cull_fov': 0x70010bb2d4,
        'pcvr_vis_cull_fov': 0x70010ec5c0,
        'pcvr_vis_cull_matrix': 0x70010ec5d8,
        'pcvr_vis2_cull_fov': 0x70010ec6a0,
        'pcvr_vis2_cull_matrix': 0x70010ec6b8,
        'pcvr_grass_volume': 0x70014906f4,
        'pcvr_grass_projection': 0x70014907a0,
        'pcvr_grass_view': 0x70014907c8,
        'pcvr_volume_view': 0x7000f8f780,
        'pcvr_volume_projection': 0x7000f90cf4,
        'pcvr_volume_copy': 0x700101a468,
        'pcvr_model_detail_depth': 0x70010575e0,
        'pcvr_listener_poser': 0x700138a278,
        'pcvr_sound_3d_update': 0x7000f2fb0c,
        'pcvr_sound_emitter_sector': 0x7000f30da4,
        'pcvr_sound_panner': 0x7000f03808,
        'pcvr_sound_3d_update_call': 0x7000f2f800,
        'pcvr_sound_emitter_sector_call': 0x7000f2fb94,
        'pcvr_sound_panner_call': 0x7000f024f8,
        'pcvr_audio_system': 0x7001db38e8,
        'pcvr_sound_client_vtable': 0x7001b7e2d8,
        'pcvr_ui_parallax': 0x7000eeee50,
        'pcvr_layer_final_draw': 0x700126c080,
        'pcvr_layer_placement_draw': 0x7000fec358,
        'pcvr_display_lens_draw': 0x7000ec4ed0,
        'pcvr_display_copy_draw': 0x7000ec4f2c,
        'pcvr_shadow_prepare': 0x7001041ec4,
        'pcvr_shadow_cascade_cull': 0x70010437c8,
        'pcvr_shadow_cascade_aabb': 0x70010438c4,
        'pcvr_shadow_ubo_layer_1': 0x7001035d14,
        'pcvr_shadow_ubo_layer_2': 0x7001035e10,
        'pcvr_shadow_caster_size': 0x70010350e0,
        'pcvr_grass_tan_1': 0x70013a85b4,
        'pcvr_grass_tan_2': 0x70013baa44,
        'pcvr_grass_tan_3': 0x7001495e20,
        'pcvr_grass_tan_4': 0x70013ad930,
        'pcvr_light_scope_call': 0x7001268a54,
        'pcvr_light_scope_proj': 0x7001238f2c,
        'pcvr_light_size_threshold': 0x700123cbac,
        'pcvr_labo_pro_hud': 0x7000e89be4,
        'pcvr_ui_proj_texgen': 0x700002e02c,
    })
