// PC VR: the head's view over both eyes for the game's visibility decisions (pc_vr_cull_view.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../cpu.h"
#include "pc_vr_stereo_math.h"

// The frame's two eye cameras (by runtime eye: 0 left, 1 right) and their fields of view, as stereo setup wrote
// them for the eye layers that copy `base_camera` (pc_vr_stereo.c, at the root eye call).
void pc_vr_cull_view_publish(uint64_t base_camera, const PcVrCamera eyes[2],
                             const float fov_left_right_up_down[2][4]);

// Suspends the head culling view (e.g. Labo flat 16:9 Camera Rune / Scope viewfinder) so visibility,
// actor LOD, and grass follow the game's native zoomed camera until stereo resumes.
void pc_vr_cull_view_clear(void);

// Copies the latest published symmetric head culling view (3x4 view matrix, vertical FOV in radians,
// width/height aspect). Returns false until a head view has been published.
bool pc_vr_cull_view_latest(float matrix_out[12], float *fovy_out, float *aspect_out);

// The game patches (tools/patches.py _cull_matrix, _cull_fov). `camera` is the camera the game builds its visibility
// view from. The matrix to build it from: the head view's when the feature is on, a view has been published and the
// camera is the eyes' base camera; otherwise the camera's own (camera + 8).
uint64_t rt_pc_vr_cull_matrix(uint64_t camera);
// After Labo's change of the field of view: under the same conditions the head view's fovy and aspect replace the
// pair at the two guest addresses.
void rt_pc_vr_cull_fov(uint64_t camera, uint64_t fovy_address, uint64_t aspect_address);

// The grass patches (tools/patches.py _grass_volume, _grass_matrix), in the grass view object's update: `eye_volume`
// is the culling volume the layer record holds. When the feature is on, a view has been published and the record's
// layer has the eyes' base camera for its camera, a volume of the head view built by the game's own code (with `cpu`,
// whose registers are kept); otherwise `eye_volume`.
uint64_t rt_pc_vr_cull_grass_volume(Cpu *cpu, uint64_t eye_volume, uint64_t layer_record, uint64_t grass_view);
// The record's view matrix (`projection` 0) or projection matrix (1) for the grass: the head view's when the volume
// just given to the same record on this thread was; otherwise `record_matrix`.
uint64_t rt_pc_vr_cull_grass_matrix(uint64_t layer_record, unsigned projection, uint64_t record_matrix);

// The model patch (tools/patches.py _model_detail_depth), where the game picks a model's level of detail from how far
// it is: `volume` the layer's culling volume, `sphere` the model's bounding sphere (its centre), `depth` the sphere's
// depth along the view axis (negative in front). For an eye's volume, minus the sphere's distance from the point
// between the two eyes times the play setting MODEL_DISTANCE: a turn of the head does not change it and both eyes
// share it. For any other volume, and with the setting at 0, the game's own depth.
float rt_pc_vr_model_depth(uint64_t volume, uint64_t sphere, float depth);

// Grass & terrain foliage distance-tan decoupling (tools/pc_vr_patches.py _grass_tan_* and runtime/draw_distance.c):
// returns the base camera's tan(fovy/2) when `volume`'s 3x4 view matrix matches a recent VR head grass volume so
// grass reach matches flat-TV distance while lateral culling keeps the full headset FOV width.
float rt_pc_vr_grass_distance_tan(uint64_t volume, float volume_tan);

// Dynamic light screen-size threshold scope (tools/pc_vr_patches.py _light_scope_*, _light_size_threshold):
// scales BOTW's 0.007f light fade-in threshold by `base_fovy / eye_fovy` while updating an eye layer's lights.
void rt_pc_vr_light_scope_begin(uint64_t projection);
void rt_pc_vr_light_scope_end(void);
float rt_pc_vr_light_size_threshold(float native_threshold);
