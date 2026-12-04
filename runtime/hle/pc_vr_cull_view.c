// PC VR: the head's view over both eyes for the game's visibility decisions, always in PC VR (a fix, not an option;
// docs/evidence/pc-vr-camera-consumers-2026-11-17.md in the project's records).
//
// The game decides what is on screen from its own camera: its visibility test, and its actor level-of-detail manager,
// which stops calculating actors outside its view volumes. Head look turns only the two eye cameras, so those
// decisions follow a view the head does not turn and that is narrower than the headset's: far enemies stand frozen
// in the headset's view, effects are missing at its edges. The game's own Labo mode makes the visibility view the
// goggles' view; this module does the same for the headset. Each frame the frame record publishes the two eye cameras
// and their fields of view; from them one view that holds both eyes' frusta is kept (pc_vr_cull_view_math.h). Where
// the game takes the camera's matrix and its field of view for a visibility view, two patches ask here and get the
// head view's instead, for the eyes' base camera only.
//
// The last published view is held when a frame has none (D101): a load or a menu keeps what the head last saw.
//
// The grass takes the same view (rt_pc_vr_cull_grass_volume, rt_pc_vr_cull_grass_matrix). The game works out one grass
// region for both eye layers, from the layer record that calculates it, the left eye's: the grass view object's update
// hands the grass that record's culling volume, view matrix and projection matrix, so grass is made inside the left
// eye's frustum only and the right eye's outer edge has none. For the record of a layer whose camera is the eyes' base
// camera, the three patches get the head view's instead: its view matrix, a perspective projection with its field of
// view (a copy of the layer's own, so the class and the near and far planes stay the game's), and a view volume the
// game's own code builds from the two, as the grass slot's builder does for a camera of its own.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include "../game_sites.h"
#include "../hle.h"
#include "../pc_vr.h"
#include "pc_vr_cull_view.h"
#include "pc_vr_cull_view_math.h"
#include "pc_vr_stereo.h"

// The view and its counts change only under the lock; the patches look at cull_ready first, without it.
static pthread_mutex_t cull_lock = PTHREAD_MUTEX_INITIALIZER;
static PcVrCullView cull_view;
static uint64_t cull_base_camera;
static _Atomic bool cull_ready;
// The game boot the view belongs to: a reset drops the view and every thread's guest copy of its matrix.
static _Atomic uint64_t cull_boot = 1;
static uint64_t cull_published, cull_refused, cull_matrix_given, cull_fov_given;
// This thread's guest copy of the matrix: the game reads the matrix through a guest pointer during its own call.
static _Thread_local struct { uint64_t boot, address; } cull_matrix_copy;

void pc_vr_cull_view_publish(uint64_t base_camera, const PcVrCamera eyes[2],
                             const float fov_left_right_up_down[2][4]) {
    PcVrCullView built;
    const bool ok = pc_vr_cull_view_build(eyes, fov_left_right_up_down, &built);
    pthread_mutex_lock(&cull_lock);
    if (ok) {
        cull_view = built;
        cull_base_camera = base_camera;
        ++cull_published;
        atomic_store_explicit(&cull_ready, true, memory_order_release);
    } else ++cull_refused;
    // The first view, then one line every 1800 views (about a minute at 30 FPS) with what the patches took meanwhile.
    if (ok && (cull_published == 1 || cull_published % 1800 == 0)) {
        LOG("[pc-vr-cull-view] views=%llu refused=%llu fovy_deg=%.2f aspect=%.4f matrix_given=%llu fov_given=%llu\n",
            (unsigned long long)cull_published, (unsigned long long)cull_refused, built.fovy * 57.29578f,
            built.aspect, (unsigned long long)cull_matrix_given, (unsigned long long)cull_fov_given);
        cull_matrix_given = cull_fov_given = 0;
    }
    pthread_mutex_unlock(&cull_lock);
}

void pc_vr_cull_view_clear(void) {
    atomic_store_explicit(&cull_ready, false, memory_order_release);
}

bool pc_vr_cull_view_latest(float matrix_out[12], float *fovy_out, float *aspect_out) {
    if (!atomic_load_explicit(&cull_ready, memory_order_acquire)) return false;
    bool ready = false;
    pthread_mutex_lock(&cull_lock);
    if (atomic_load_explicit(&cull_ready, memory_order_relaxed)) {
        if (matrix_out) memcpy(matrix_out, cull_view.matrix, sizeof cull_view.matrix);
        if (fovy_out) *fovy_out = cull_view.fovy;
        if (aspect_out) *aspect_out = cull_view.aspect;
        ready = true;
    }
    pthread_mutex_unlock(&cull_lock);
    return ready;
}

uint64_t rt_pc_vr_cull_matrix(uint64_t camera) {
    if (!atomic_load_explicit(&cull_ready, memory_order_acquire)) return camera + 8;
    float matrix[12];
    bool given = false;
    pthread_mutex_lock(&cull_lock);
    if (atomic_load_explicit(&cull_ready, memory_order_relaxed) && camera == cull_base_camera) {
        memcpy(matrix, cull_view.matrix, sizeof matrix);
        ++cull_matrix_given;
        given = true;
    }
    pthread_mutex_unlock(&cull_lock);
    if (!given) return camera + 8;
    const uint64_t boot = atomic_load_explicit(&cull_boot, memory_order_acquire);
    if (cull_matrix_copy.boot != boot) {
        cull_matrix_copy.address = (uint64_t)(uintptr_t)hle_alloc(sizeof cull_view.matrix);
        cull_matrix_copy.boot = boot;
    }
    memcpy((void *)(uintptr_t)cull_matrix_copy.address, matrix, sizeof matrix);
    return cull_matrix_copy.address;
}

void rt_pc_vr_cull_fov(uint64_t camera, uint64_t fovy_address, uint64_t aspect_address) {
    if (!atomic_load_explicit(&cull_ready, memory_order_acquire)) return;
    float fovy = 0, aspect = 0;
    bool given = false;
    pthread_mutex_lock(&cull_lock);
    if (atomic_load_explicit(&cull_ready, memory_order_relaxed) && camera == cull_base_camera) {
        fovy = cull_view.fovy;
        aspect = cull_view.aspect;
        ++cull_fov_given;
        given = true;
    }
    pthread_mutex_unlock(&cull_lock);
    if (!given) return;
    memcpy((void *)(uintptr_t)fovy_address, &fovy, sizeof fovy);
    memcpy((void *)(uintptr_t)aspect_address, &aspect, sizeof aspect);
}

// The game structures the grass patches read (1.9.0): the grass view object's renderer, the renderer's layer entries
// by the record's layer id (the record's first u16), the entry's render layer, the layer's camera and projection.
#define GRASS_VIEW_RENDERER 0xf0
#define RENDERER_LAYER_COUNT 0x108  // (u32)
#define RENDERER_LAYERS 0x110
#define RENDERER_LAYER_SIZE 0xe18
#define RENDERER_LAYER_OBJECT 0x3b8
#define LAYER_CAMERA 0x80
#define LAYER_PROJECTION 0x220
// A perspective projection: its two dirty flags (the logical matrix, then the device one), the logical matrix, and
// from fovy on its seven parameters (fovy, its half angle's sine, cosine and tangent, aspect, the centre's offset).
#define PROJECTION_SIZE 0xbc
#define PROJECTION_DIRTY 0x8
#define PROJECTION_MATRIX 0xc
#define PROJECTION_FOVY 0xa0
#define CAMERA_FOVY 0x74
#define DEFAULT_BASE_FOVY 0.87266463f
// Slight reach trim below 1.0x flat-TV distance (~20.3 m blades / ~102.4 m quads vs. 23.9 / 120.5 m;
// still >2.1x farther than raw VR FOV's 9.4 / 47.1 m) to keep wide stereo grass draws in the 90 Hz CPU budget.
#define PC_VR_GRASS_REACH_SCALE 0.85f
#define VOLUME_SIZE 0x2c2
// One guest buffer: the view matrix, the projection and the volume. Four slots, claimed in turn under grass_lock and
// filled outside the lock so guest_call() never runs while holding a host mutex.
#define GRASS_BUFFER_SLOTS 4
#define GRASS_BUFFER_VIEW 0x0
#define GRASS_BUFFER_PROJECTION 0x40
#define GRASS_BUFFER_VOLUME 0x100
#define GRASS_BUFFER_SIZE 0x400

static pthread_mutex_t grass_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t grass_buffers, grass_buffers_boot;
static unsigned grass_next;
static _Atomic uint64_t grass_built;
// Recent VR grass volume 3x4 view matrices (2-slot history for 1-frame worker lag) paired with the base camera
// tan(base_fovy/2), guarded by a lock-free C11 seqlock (updated under grass_lock) for deterministic matching.
typedef struct {
    _Atomic uint32_t valid;
    _Atomic uint32_t matrix_bits[12];
    _Atomic uint32_t base_tan_bits;
} GrassCullEntry;
static _Atomic uint32_t grass_history_seq;
static GrassCullEntry grass_history[2];
// What this thread last gave for a record: the two matrices follow the volume in the same update.
static _Thread_local struct { uint64_t boot, record, view, projection_matrix; } grass_given;
// Per-thread dynamic light screen-size threshold multiplier (1.0 outside VR eye-layer light updates).
static _Thread_local float thread_light_size_scale = 1.0f;

static uint32_t float_to_bits(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static float bits_to_float(uint32_t bits) {
    float value = 0.0f;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static void grass_history_push_locked(const float matrix[12], float base_half_tan) {
    const uint32_t seq = atomic_load_explicit(&grass_history_seq, memory_order_relaxed);
    atomic_store_explicit(&grass_history_seq, seq + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&grass_history[1].valid,
                          atomic_load_explicit(&grass_history[0].valid, memory_order_relaxed), memory_order_relaxed);
    atomic_store_explicit(&grass_history[1].base_tan_bits,
                          atomic_load_explicit(&grass_history[0].base_tan_bits, memory_order_relaxed),
                          memory_order_relaxed);
    for (unsigned i = 0; i < 12u; ++i)
        atomic_store_explicit(&grass_history[1].matrix_bits[i],
                              atomic_load_explicit(&grass_history[0].matrix_bits[i], memory_order_relaxed),
                              memory_order_relaxed);
    for (unsigned i = 0; i < 12u; ++i)
        atomic_store_explicit(&grass_history[0].matrix_bits[i], float_to_bits(matrix[i]), memory_order_relaxed);
    atomic_store_explicit(&grass_history[0].base_tan_bits, float_to_bits(base_half_tan), memory_order_relaxed);
    atomic_store_explicit(&grass_history[0].valid, 1u, memory_order_relaxed);
    atomic_store_explicit(&grass_history_seq, seq + 2u, memory_order_release);
}

static void grass_history_clear_locked(void) {
    const uint32_t seq = atomic_load_explicit(&grass_history_seq, memory_order_relaxed);
    atomic_store_explicit(&grass_history_seq, seq + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (unsigned slot = 0; slot < 2u; ++slot) {
        atomic_store_explicit(&grass_history[slot].valid, 0u, memory_order_relaxed);
        atomic_store_explicit(&grass_history[slot].base_tan_bits, 0u, memory_order_relaxed);
    }
    atomic_store_explicit(&grass_history_seq, seq + 2u, memory_order_release);
}

uint64_t rt_pc_vr_cull_grass_volume(Cpu *cpu, uint64_t eye_volume, uint64_t layer_record, uint64_t grass_view) {
    grass_given.record = 0;
    if (!atomic_load_explicit(&cull_ready, memory_order_acquire) || !g_site.pcvr_volume_copy || !eye_volume)
        return eye_volume;
    const uint64_t renderer = LD64(grass_view + GRASS_VIEW_RENDERER);
    const uint32_t layer_id = renderer ? LD16(layer_record) : 0;
    if (!renderer || layer_id >= LD32(renderer + RENDERER_LAYER_COUNT)) return eye_volume;
    const uint64_t layers = LD64(renderer + RENDERER_LAYERS);
    if (!layers) return eye_volume;
    const uint64_t layer = LD64(layers + (uint64_t)layer_id * RENDERER_LAYER_SIZE + RENDERER_LAYER_OBJECT);
    const uint64_t camera = layer ? LD64(layer + LAYER_CAMERA) : 0;
    const uint64_t layer_projection = layer ? LD64(layer + LAYER_PROJECTION) : 0;
    // (another layer of the base camera may carry another kind of projection: its parameters are not these)
    if (!layer_projection || LD64(layer_projection) != g_site.pcvr_proj_vtable) return eye_volume;
    PcVrCullView view;
    bool given = false;
    pthread_mutex_lock(&cull_lock);
    if (atomic_load_explicit(&cull_ready, memory_order_relaxed) && camera == cull_base_camera) {
        view = cull_view;
        given = true;
    }
    pthread_mutex_unlock(&cull_lock);
    if (!given) return eye_volume;

    const uint64_t boot = atomic_load_explicit(&cull_boot, memory_order_acquire);
    float base_fovy = DEFAULT_BASE_FOVY;
    float read_fovy = 0.0f;
    memcpy(&read_fovy, (const void *)(uintptr_t)(camera + CAMERA_FOVY), sizeof read_fovy);
    if (isfinite(read_fovy) && read_fovy >= 0.1f && read_fovy <= 2.5f) base_fovy = read_fovy;
    const float base_half_tan = tanf(0.5f * base_fovy);
    pthread_mutex_lock(&grass_lock);
    if (grass_buffers_boot != boot) {
        grass_buffers = (uint64_t)(uintptr_t)hle_alloc(GRASS_BUFFER_SLOTS * GRASS_BUFFER_SIZE);
        grass_buffers_boot = boot;
        grass_next = 0;
    }
    const uint64_t buffer = grass_buffers + (uint64_t)grass_next * GRASS_BUFFER_SIZE;
    grass_next = (grass_next + 1) % GRASS_BUFFER_SLOTS;
    grass_history_push_locked(view.matrix, base_half_tan);
    pthread_mutex_unlock(&grass_lock);

    const uint64_t view_matrix = buffer + GRASS_BUFFER_VIEW, projection = buffer + GRASS_BUFFER_PROJECTION;
    const uint64_t volume = buffer + GRASS_BUFFER_VOLUME;
    memcpy((void *)(uintptr_t)view_matrix, view.matrix, sizeof view.matrix);
    memcpy((void *)(uintptr_t)projection, (const void *)(uintptr_t)layer_projection, PROJECTION_SIZE);
    const double half_fovy = 0.5 * view.fovy;
    const float cull_half_tan = (float)tan(half_fovy);
    const float parameters[7] = {view.fovy, (float)sin(half_fovy), (float)cos(half_fovy), cull_half_tan,
                                 view.aspect, 0, 0};
    memcpy((void *)(uintptr_t)(projection + PROJECTION_FOVY), parameters, sizeof parameters);
    // Both matrices built again from them, by the game's own builder when the volume asks for the logical one.
    const uint8_t dirty[2] = {1, 1};
    memcpy((void *)(uintptr_t)(projection + PROJECTION_DIRTY), dirty, sizeof dirty);
    // The volume: the eye's copied whole (every field the game's), then set from the head view's matrix and projection.
    const Cpu saved = *cpu;
    cpu->x[0] = volume, cpu->x[1] = eye_volume;
    guest_call(cpu, g_site.pcvr_volume_copy);
    cpu->x[0] = volume, cpu->x[1] = view_matrix;
    guest_call(cpu, g_site.pcvr_volume_view);
    cpu->x[0] = volume, cpu->x[1] = projection;
    guest_call(cpu, g_site.pcvr_volume_projection);
    *cpu = saved;
    // The first, then one line every 1800 (about a minute at 30 FPS).
    const uint64_t built = atomic_fetch_add_explicit(&grass_built, 1, memory_order_relaxed) + 1;
    if (built == 1 || built % 1800 == 0)
        LOG("[pc-vr-cull-view] grass regions=%llu fovy_deg=%.2f aspect=%.4f\n", (unsigned long long)built,
            view.fovy * 57.29578f, view.aspect);
    grass_given.boot = boot, grass_given.record = layer_record;
    grass_given.view = view_matrix, grass_given.projection_matrix = projection + PROJECTION_MATRIX;
    return volume;
}

uint64_t rt_pc_vr_cull_grass_matrix(uint64_t layer_record, unsigned projection, uint64_t record_matrix) {
    if (!grass_given.record || grass_given.record != layer_record ||
        grass_given.boot != atomic_load_explicit(&cull_boot, memory_order_acquire))
        return record_matrix;
    return projection ? grass_given.projection_matrix : grass_given.view;
}

// A model's level of detail by its distance (tools/patches.py _model_detail_depth). The game picks a model's level
// from the depth of its bounding sphere along the view's axis: the finest until the depth passes the model's own
// change-over distance, coarser beyond. The depth is the distance times the cosine of the angle from the view's
// centre, so a thing has its greatest depth where the view points straight at it: in the headset a distant hill just
// past its change-over distance is the coarse model when looked at and the detailed one a few degrees to the side
// (the user's captures of 2026-11-18). For an eye's volume the depth gives way to the distance from the point
// between the two rendered eyes. The game's volume builder copies the camera's 3x4 view to the start of the volume.
//
// The distance is taken times the play setting MODEL_DISTANCE (runtime/pc_vr_config.h). The distance itself is never
// less than the depth, so on its own it lands every such model on the coarse side: on Link a third of the models the
// game's measure showed detailed went a level coarser, and the hill was the coarse model at every turn (the user,
// 2026-11-18: "always the lower quality model"). The game's change-over distances belong to its own measure, which
// over a view is shorter than the distance; the setting's factor stands in for that. At 0 the game's depth is kept.
//
// Apply this only to perspective volumes whose view matches a rendered eye (works for both asymmetric and symmetric FOVs).
#define VOLUME_PERSPECTIVE 0x2c0  // (u8)

float rt_pc_vr_model_depth(uint64_t volume, uint64_t sphere, float depth) {
    const PcVrConfig *config = pc_vr_config();
    const float factor = (float)config->settings.model_distance;
    if (!config->enabled || factor == 0 || !LD8(volume + VOLUME_PERSPECTIVE)) return depth;
    float midpoint[3], centre[3];
    if (!pc_vr_stereo_view_midpoint((const float *)(uintptr_t)volume, midpoint)) return depth;
    memcpy(centre, (const void *)(uintptr_t)sphere, sizeof centre);
    float distance_squared = 0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        const float delta = centre[axis] - midpoint[axis];
        distance_squared += delta * delta;
    }
    return distance_squared > 0 ? -sqrtf(distance_squared) * factor : depth;
}

float rt_pc_vr_grass_distance_tan(uint64_t volume, float volume_tan) {
    if (!volume || !atomic_load_explicit(&cull_ready, memory_order_acquire)) return volume_tan;
    uint32_t candidate[12];
    memcpy(candidate, (const void *)(uintptr_t)volume, sizeof candidate);
    for (;;) {
        const uint32_t seq0 = atomic_load_explicit(&grass_history_seq, memory_order_acquire);
        if (seq0 & 1u) continue;
        uint32_t matched_base_bits = 0;
        for (unsigned slot = 0; slot < 2u; ++slot) {
            if (!atomic_load_explicit(&grass_history[slot].valid, memory_order_relaxed)) continue;
            bool match = true;
            for (unsigned i = 0; i < 12u; ++i) {
                if (atomic_load_explicit(&grass_history[slot].matrix_bits[i], memory_order_relaxed) != candidate[i]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                matched_base_bits = atomic_load_explicit(&grass_history[slot].base_tan_bits, memory_order_relaxed);
                break;
            }
        }
        atomic_thread_fence(memory_order_acquire);
        const uint32_t seq1 = atomic_load_explicit(&grass_history_seq, memory_order_relaxed);
        if (seq0 != seq1) continue;
        if (!matched_base_bits) return volume_tan;
        const float target_tan = bits_to_float(matched_base_bits) / PC_VR_GRASS_REACH_SCALE;
        return (target_tan > 0.0f && target_tan < volume_tan) ? target_tan : volume_tan;
    }
}

float pc_vr_grass_distance_tan(uint64_t volume, float volume_tan) {
    return rt_pc_vr_grass_distance_tan(volume, volume_tan);
}

void rt_pc_vr_light_scope_begin(uint64_t projection) {
    float scale = 1.0f;
    thread_light_size_scale = pc_vr_stereo_eye_projection_scale(projection, &scale) ? scale : 1.0f;
}

void rt_pc_vr_light_scope_end(void) {
    thread_light_size_scale = 1.0f;
}

float rt_pc_vr_light_size_threshold(float native_threshold) {
    return native_threshold * thread_light_size_scale;
}

RT_ON_RESET(pc_vr_cull_view_reset) {
    pthread_mutex_lock(&cull_lock);
    atomic_store_explicit(&cull_ready, false, memory_order_release);
    atomic_fetch_add_explicit(&cull_boot, 1, memory_order_release);
    cull_base_camera = 0;
    cull_published = cull_refused = cull_matrix_given = cull_fov_given = 0;
    pthread_mutex_unlock(&cull_lock);
    pthread_mutex_lock(&grass_lock);
    grass_buffers = grass_buffers_boot = 0;
    grass_next = 0;
    atomic_store_explicit(&grass_built, 0, memory_order_relaxed);
    grass_history_clear_locked();
    pthread_mutex_unlock(&grass_lock);
}
