// Addresses in the game's main module that the runtime reads or writes. They differ between game versions:
// tools/game_sites.py finds them for the version the game code was generated from, and the game library carries them
// (runtime/gamelib.h, the generated layout.c). g_site holds them once the library is loaded (gamelib_load).
#pragma once
#include <stdint.h>

// name (as in tools/game_sites.py) and what is there
#define GAME_SITES(X)                                                                                                  \
    X(opt_table)               /* the Options screen's option table: u32 count, +8 entries, +0x10 rows, +0x18 order */ \
    X(opt_store)               /* stores a row of the Options screen in its flag (x0: the row; runtime/game_flags.c) */\
    X(opt_two_redraw)          /* optional all-or-nothing dual-row spike gate */                                      \
    X(opt_two_text)            /* native Options message-to-layout text setter */                                    \
    X(opt_two_help)            /* native row description update */                                                   \
    X(opt_two_pane_calc)       /* verified local transform/dirty-bit contract */                                      \
    X(equip_set_open) \
    X(equip_set_layout_equip) \
    X(equip_set_layout_remove) \
    X(equip_set_text_equip) \
    X(equip_set_text_remove) \
    X(equip_set_choose) \
    X(equip_set_answer) \
    X(inventory_preview_owner) \
    X(inventory_equip_preview) \
    X(pouch_equip_armor) \
    X(armor_series) \
    X(screen_mgr)              /* ScreenMgr *: +0x28 screen count, +0x30 screen pointers by id */                      \
    X(beast_focus_axes)                                                                                                \
    X(beast_focus_linear)                                                                                              \
    X(beast_confirm_axes)                                                                                              \
    X(beast_confirm_linear)                                                                                            \
    X(beast_clamp_pitch)                                                                                               \
    X(beast_wrap_yaw)                                                                                                  \
    X(beast_world)                                                                                                     \
    X(opt_screen_rows)         /* field: the Options screen's row count, +8 its rows (1.8.2 +0x3698, 1.9.0 +0x36b0) */ \
    X(msg_lookup) \
    X(title_options_state)     /* field: the title menu's active button screen (0x6a: Options; 1.8.2 +0x363c) */       \
    X(dialog_answer)           /* the two-button dialog's answer (u32) */                                              \
    X(pause_state)             /* u32: 0 playing, 2 in the pause menu or the map */                                    \
    X(event_mgr)               /* ksys::evt::Manager *: its active event at +0x1d2b8 */                                \
    X(controller_step)         /* float: the controllers' hold counter step (1) */                                     \
    X(frame_loop_interval_ret) /* the frame loop's return address from setting the present interval */                \
    X(title_version_format)    /* "Ver.%s": the title screen's version line */                                         \
    X(player_info)             /* uking::act::PlayerInfo * (test tools) */                                              \
    X(actor_create)            /* the actor creation request (runtime/items.c: reward chests) */                          \
    X(actor_creator)           /* where the actor creator's address is */                                               \
    X(actor_create_heap)       /* where the object is whose +0x28 is the heap actors are made on */                      \
    X(inst_params_vt)          /* the instance parameters' class (its vtable is 0x10 in) */                               \
    X(inst_params_init)        /* their setup (the object +0x10) */                                                       \
    X(inst_params_add)         /* a raw parameter: (params + 0x10, value, name, size, type) */                            \
    X(inst_params_add_string)  /* a string parameter: (params + 0x10, value, name), both sead::SafeString */             \
    X(byml_get_string)         /* al::ByamlIter::tryGetStringByKey (draw_distance.c: Potato keeps enemies) */         \
    X(byml_sstr_vt)            /* sead::SafeString's class (its vtable is 0x10 in) */                                   \
    X(silent_link)             /* the noise setter: (object, channel, value) (runtime/assists.c) */                \
    X(hero_soul_wind)          /* Revali's Gale: the game's "can this be used" check (assists.c rt_hero_soul) */        \
    X(hero_soul_electric)      /* Urbosa's Fury: likewise */                                                             \
    X(hero_soul_fire)          /* Daruk's Protection: likewise */                                                        \
    X(hero_soul_water)         /* Mipha's Grace: likewise */                                                             \
    X(world_mgr)               /* ksys::world::Manager * (test tools, weather.c)*/                                                \
    X(weather_forecast_rotate) /* WeatherJob's daily forecast rotation (weather.c) */                                  \
    X(place_count_read)        /* the map marker update's count read (Cheats > Map, patches.py) */                        \
    X(place_travel)            /* the marker's travel bit (Cheats > Map, patches.py) */                                     \
    X(place_icon)              /* the tower marker's colour decision (Cheats > Map, patches.py) */                          \
    X(main_data)               /* main's .data (then .bss, up to main_end) */                                           \
    X(main_end)

// PC VR's sites (tools/game_sites.py: one optional group): all of them, or all 0 and PC VR stays off (pc_vr_main_
// compatible). Code addresses unless marked; "ret" / "caller": the return address after a call.
#define GAME_SITES_PC_VR(X)                                                                                            \
    X(pcvr_matrix_builder)      /* the camera matrix builder (head look composes the eye views into it) */            \
    X(pcvr_eye_caller)          /* its call for a Labo eye camera (ret) */                                             \
    X(pcvr_proj_builder)        /* the projection builder */                                                           \
    X(pcvr_proj_device)         /* the projection's device transform */                                                \
    X(pcvr_proj_build_caller)   /* the projection update's call to the builder (ret) */                                \
    X(pcvr_proj_device_caller)  /* its call to the device transform (ret) */                                           \
    X(pcvr_proj_root_return)    /* the render tree's root traversal (ret) */                                           \
    X(pcvr_proj_sibling_return) /* a sibling layer's traversal (ret) */                                                \
    X(pcvr_render_begin)        /* a render layer's begin */                                                           \
    X(pcvr_render_end)          /* a render layer's end */                                                             \
    X(pcvr_render_begin_caller) /* the layer loop's call to begin (ret) */                                             \
    X(labo_set_vr)              /* the Labo VR object's switch: (vr, on) */                                            \
    X(labo_end_vr_call)         /* the transition's EndVrMode call (redirected to BeginVrMode) */                      \
    X(labo_enable_rec_call)     /* its EnableRecording call (redirected to the SevenSix timestamp reset) */            \
    X(labo_vr_notify_1)         /* the first manager the Options screen notifies after the switch */                  \
    X(labo_vr_notify_2)         /* the second one */                                                                   \
    X(labo_sensor_ret)          /* the Labo sensor read's return address */                                            \
    X(labo_track_start_ret)     /* tracking start's StopSevenSixAxisSensor call (ret) */                               \
    X(pcvr_cam_update_0)        /* the eight camera types' update entries (runtime/hle/pc_vr_camera_update.c) */       \
    X(pcvr_cam_update_1) X(pcvr_cam_update_2) X(pcvr_cam_update_3) X(pcvr_cam_update_4)                                \
    X(pcvr_cam_update_5) X(pcvr_cam_update_6) X(pcvr_cam_update_7)                                                     \
    X(pcvr_actor_vtable)        /* data: the camera controller actor's vtable */                                       \
    X(pcvr_eye_vtable)          /* data: the eye camera's vtable */                                                    \
    X(pcvr_proj_vtable)         /* data: the projection's vtable */                                                    \
    X(pcvr_base_vtable)         /* data: the base camera's vtable */                                                   \
    X(labo_manager_slot)        /* data: the Labo manager's singleton slot (manager +0x380: the VR object) */

// PC VR optional sites (individually zero when their optional feature group was not found).
#define GAME_SITES_PC_VR_OPTIONAL(X) \
    X(pcvr_volume_view)       /* a view volume set from a view matrix (runtime/hle/pc_vr_cull_view.c) */ \
    X(pcvr_volume_projection) /* a view volume set from a projection */ \
    X(pcvr_volume_copy)       /* a view volume copied */ \
    X(pcvr_listener_poser)    /* the sound listener poser's calc (runtime/hle/pc_vr_listener.c) */ \
    X(pcvr_sound_3d_update)   /* a sound's 3D component per listener (runtime/hle/pc_vr_sound_hrtf.c) */ \
    X(pcvr_sound_emitter_sector) /* an emitter's listener-frame positions into the listener's block */ \
    X(pcvr_sound_panner)      /* a sound's panner (x0 the sound) */ \
    X(pcvr_audio_system)      /* data: the engine's audio system (+0x610 its voices, +0x618 their count) */ \
    X(pcvr_sound_client_vtable) /* data: the client sound object's vtable symbol (objects hold it + 0x10) */ \
    X(pcvr_pane_fb_window_vtable) /* data: nn::ui2d FrameBufferUse window pane subclass vtable (runtime/pc_vr_hud.c) */ \
    X(pcvr_pane_fb_picture_vtable) /* data: FrameBufferUse picture pane subclass vtable */ \
    X(pcvr_pane_capture_vtable) /* data: CaptureOn container pane subclass vtable */ \
    X(pcvr_pane_dyncap_vtable) /* data: DynamicCaptureOn container pane subclass vtable */ \
    X(pcvr_pane_cap_use_picture_vtable) /* data: CaptureUseName picture pane subclass vtable */ \
    X(pcvr_pane_dyncap_use_picture_vtable) /* data: DynamicCaptureUseName picture pane subclass vtable */ \
    X(pcvr_pane_cap_use_window_vtable) /* data: CaptureUseName window pane subclass vtable */ \
    X(pcvr_pane_dyncap_use_window_vtable) /* data: DynamicCaptureUseName window pane subclass vtable */

// Optional helpers are zero when their complete feature group was not found.
#define GAME_SITES_OPTIONAL(X) \
    X(korok_radar_begin) \
    X(korok_panel_focus) \
    X(korok_panel_select) \
    X(korok_panel_set_text) \
    X(korok_panel_messages) \
    X(korok_slate_state) \
    X(korok_radar_update) \
    X(korok_search) \
    X(korok_search_npc) \
    X(korok_search_linked) \
    X(native_history_tick) \
    X(native_history_focus) \
    X(native_history_mode) \
    X(native_history_open) \
    X(native_history_pick) \
    X(native_history_button) \
    X(pc_cursor_activate) \
    X(native_history_accept) \
    X(history_pause_poll) \
    X(history_title_update) \
    X(history_slot_info) \
    X(history_save_manager) \
    X(history_dialog_row) \
    X(history_dialog_slot) \
    X(history_dialog_done) \
    X(history_dialog_confirmed) \
    X(ui_control_layer)       /* a UI screen's input layer (runtime/menu_wrap.c) */ \
    X(pouch_lock)             /* native recursive inventory mutex */ \
    X(pouch_unlock)           \
    X(pouch_item_remove)      /* remove one unequipped item by actor name */ \
    X(stamp_icon)             /* a marker gets an icon of the map screen, or none (marker, icon) */ \
    X(stamp_add)              /* a marker of the save goes on the map (map, icon, position) */ \
    X(autosave_request)       /* the save manager's autosave request (manager, 0, 1) */ \
    X(save_mgr)               /* the global holding the save manager */ \
    X(pouch_page_count)       /* entries on an inventory page */ \
    X(pouch_page_item)        /* PouchItem * at a page and slot */ \
    X(pouch_item_type)        /* equipment category from an actor name */ \
    X(pouch_sort)             /* native category sort */ \
    X(quick_sort_event)       /* native event restriction */ \
    X(quick_sort_player_busy) /* native player-state restriction */ \
    X(quick_sort_modal)       /* another modal screen is open */ \
    X(quick_sort_refill)      /* rebuild the quick selector's item list */ \
    X(quick_sort_mapping)     /* rebuild visible slot mapping */ \
    X(quick_sort_cursor)      /* move the native cursor */ \
    X(quick_sort_labels)      /* update selected item labels */ \
    X(player_drop_forbidden) \
    X(actor_info_lookup) \
    X(actor_info_has_tag) \
    X(pouch_discard) \
    X(player_equipment) \
    X(pouch_default_name) \
    X(player_schedule_equip) \
    X(pouch_equipped_snapshot) \
    X(actor_index_assign) \
    X(actor_index_resolve) \
    X(actor_index_release) \
    X(actor_link_release) \
    X(actor_link_alive) \
    X(pouch_cleanup) \
    X(player_actor) \
    X(quick_drop_trash_prohibited) \
    X(quick_drop_actor_method) \
    X(actor_info) \
    X(horse_cam_lr)           /* CameraHorse's return address after calling the camera stick input */ \
    X(actor_link_assign) \
    X(actor_link_copy) \
    X(pouch_can_receive) \
    X(replace_ai_child_matches) \
    X(replace_anim_advance) \
    X(replace_card_close) \
    X(replace_card_manager_slot) \
    X(replace_card_prepare) \
    X(replace_chest_closed_wait_name) \
    X(replace_component_update) \
    X(replace_draw_info_reset) \
    X(replace_fill_call) \
    X(replace_game_picture_vtable) \
    X(replace_interaction_manager_slot) \
    X(replace_interaction_target) \
    X(replace_item_popup) \
    X(replace_layout_calculate) \
    X(replace_pickup_call_a) \
    X(replace_pickup_call_b) \
    X(replace_pickup_call_c) \
    X(replace_pickup_status) \
    X(replace_picture_vtable_base) \
    X(replace_popup) \
    X(replace_pouch_manager_slot) \
    X(replace_safe_string_vtable_slot) \
    X(replace_string_assign) \
    X(replace_target_gate) \
    X(replace_toast_start) \
    X(replace_toast_vtable) \
    X(replace_weapon_modifier)

typedef struct {
#define GAME_SITE_FIELD(n) uint64_t n;
    GAME_SITES(GAME_SITE_FIELD)
    GAME_SITES_PC_VR(GAME_SITE_FIELD)
    GAME_SITES_PC_VR_OPTIONAL(GAME_SITE_FIELD)
    GAME_SITES_OPTIONAL(GAME_SITE_FIELD)
#undef GAME_SITE_FIELD
} GameSites;

#ifdef __cplusplus
extern "C" {
#endif

extern GameSites g_site;
// The game version the loaded game code is for ("1.8.2"; "" before gamelib_load).
extern const char *g_game_version;

#ifdef __cplusplus
}
#endif
