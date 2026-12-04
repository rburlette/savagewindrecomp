// PC VR: midpoint-centered sphere-fitted sun shadow cascades, right-eye DepthShadow[0] UBO
// redirect, and radial TV-FOV shadow caster culling (pc_vr_shadow.c).
#pragma once
#include <stdint.h>

// Entry of DepthShadow cascade builder (f_7001041ea8): scales inner split distances idempotently
// and switches sun eye cascades to fit_mode = 2 (fixed world up-axis + texel-snapped ortho).
void rt_pc_vr_shadow_prepare(uint64_t depth_shadow, uint64_t view_matrix);

// Right after cascade frustum-plane builder (f_70010441e4 in f_70010435c4): replaces culling planes
// with the 5 sphere-extruded planes around the eye midpoint and sets cascade bounding diameter.
void rt_pc_vr_shadow_cascade_cull(uint64_t cascade);

// Right after frustum clip-AABB projection (f_70010481ac in f_700104384c): centers the XY light-clip
// box on the eye midpoint sphere and unions Z with surviving casters (when fit_mode == 2).
void rt_pc_vr_shadow_cascade_aabb(uint64_t cascade, uint64_t aabb_address,
                                  uint64_t light_proj_address, uint32_t fit_mode);

// In shadow UBO upload (f_7001035910): redirects the secondary stereo eye layer to the primary
// eye's DepthShadow[0], matching f_700103617c so both eyes sample the exact same cascade matrices.
uint32_t rt_pc_vr_shadow_ubo_layer(uint64_t shadow_manager, uint32_t layer_index);

// Entry of sphere shadow caster cascade test (f_70010350e0): evaluates caster screen size with the
// base camera's TV FOV and radial distance from the eye midpoint on stereo eye layers.
float rt_pc_vr_shadow_caster_size(uint64_t shadow_manager, uint32_t layer_index,
                                  uint64_t sphere_address, float native_size);
