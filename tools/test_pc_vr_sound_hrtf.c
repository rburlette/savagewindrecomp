// Asset-free stateful checks of PC VR's per-sound binaural rendering (runtime/hle/pc_vr_sound_hrtf.c):
// open-addressed hash probing and non-eviction of active sounds, 20-degree point/spread hysteresis,
// point-source HRTF tail draining on stop and mode switch, startup field-tail gating, skipped-sink clearing,
// soft-clipping and NaN sanitization, hitch survival, and reboot resets.
// Synthetic guest objects and mock Steam Audio callbacks only; no phonon.dll or game data is opened.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "test_pc_vr_rt_log.h"

#include "../runtime/hle/pc_vr_sound_hrtf.c"
#include "../runtime/hle/labo_guest_memory.c"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "sound HRTF stateful check failed line %d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

GameSites g_site;
Settings g_settings = {.audio_output = AUDIO_OUT_HEADPHONES_3D};

bool pc_vr_enabled(void) { return true; }
const PcVrConfig *pc_vr_config(void) {
    static const PcVrConfig config = {.enabled = true, .settings.sound_hrtf = true};
    return &config;
}
uint64_t plat_guest_access_generation(void) { return 1; }

// ------------------------------------------------------------------ synthetic guest arena in [GUEST_LO, GUEST_HI)
static uint8_t *arena_base;
static uint64_t arena_guest;
static size_t arena_used;
#define ARENA_BYTES (1024u * 1024u)

static void arena_init(void) {
#ifdef _WIN32
    for (uint64_t candidate = GUEST_LO + 0x20000000ull; candidate < GUEST_HI - ARENA_BYTES; candidate += 0x01000000ull) {
        void *mapped = VirtualAlloc((void *)(uintptr_t)candidate, ARENA_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (mapped) {
            arena_base = mapped;
            arena_guest = (uint64_t)(uintptr_t)mapped;
            arena_used = 0;
            return;
        }
    }
    fprintf(stderr, "unable to allocate guest arena in [GUEST_LO, GUEST_HI)\n");
    exit(1);
#else
    fprintf(stderr, "stateful sound HRTF fixture requires Windows guest memory guards\n");
    exit(0);
#endif
}

static void arena_clear(void) {
    memset(arena_base, 0, ARENA_BYTES);
    arena_used = 0;
}

static uint64_t arena_alloc(size_t bytes) {
    const size_t aligned = (bytes + 15u) & ~(size_t)15u;
    CHECK(arena_used + aligned <= ARENA_BYTES);
    const uint64_t address = arena_guest + arena_used;
    arena_used += aligned;
    return address;
}

static void write_u64(uint64_t address, uint64_t value) { memcpy((void *)(uintptr_t)address, &value, sizeof value); }
static void write_u32(uint64_t address, uint32_t value) { memcpy((void *)(uintptr_t)address, &value, sizeof value); }
static void write_i32(uint64_t address, int32_t value) { memcpy((void *)(uintptr_t)address, &value, sizeof value); }
static void write_i16(uint64_t address, int16_t value) { memcpy((void *)(uintptr_t)address, &value, sizeof value); }
static void write_f32(uint64_t address, float value) { memcpy((void *)(uintptr_t)address, &value, sizeof value); }

// ------------------------------------------------------------------ mock Steam Audio callbacks
struct SteamAudioOpaque {
    unsigned id;
    int remaining_tail_frames;
};

static struct SteamAudioOpaque mock_effects[EFFECT_SLOTS];
static struct SteamAudioOpaque mock_field_decoder_obj = {.id = 9999};
static unsigned mock_effect_allocs, mock_binaural_resets, mock_binaural_applies, mock_binaural_tails;
static unsigned mock_field_resets, mock_field_applies;
static float mock_binaural_gain = 1.0f;
static float mock_tail_value = 0.05f;
static int mock_tail_frames_on_apply = 0;
static bool mock_emit_nan = false;

static int mock_binaural_create(IplHandle context, IplAudioSettings *audio, IplBinauralSettings *settings,
                                IplHandle *out) {
    (void)context; (void)audio; (void)settings;
    CHECK(mock_effect_allocs < EFFECT_SLOTS);
    struct SteamAudioOpaque *effect = &mock_effects[mock_effect_allocs++];
    effect->id = mock_effect_allocs;
    effect->remaining_tail_frames = 0;
    *out = effect;
    return 0;
}

static void mock_binaural_reset(IplHandle handle) {
    ++mock_binaural_resets;
    handle->remaining_tail_frames = 0;
}

static int mock_binaural_apply(IplHandle handle, IplBinauralParams *params, IplAudioBuffer *in, IplAudioBuffer *out) {
    (void)params;
    ++mock_binaural_applies;
    for (int sample = 0; sample < in->samples; ++sample) {
        const float value = mock_emit_nan ? NAN : in->data[0][sample] * mock_binaural_gain;
        out->data[0][sample] = value;
        out->data[1][sample] = value;
    }
    handle->remaining_tail_frames = mock_tail_frames_on_apply;
    return handle->remaining_tail_frames > 0 ? IPL_AUDIOEFFECTSTATE_TAILREMAINING : IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
}

static int mock_binaural_get_tail(IplHandle handle, IplAudioBuffer *out) {
    ++mock_binaural_tails;
    for (int sample = 0; sample < out->samples; ++sample) {
        out->data[0][sample] = mock_tail_value;
        out->data[1][sample] = mock_tail_value;
    }
    if (handle->remaining_tail_frames > 0) --handle->remaining_tail_frames;
    return handle->remaining_tail_frames > 0 ? IPL_AUDIOEFFECTSTATE_TAILREMAINING : IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
}

static void mock_field_reset(IplHandle handle) {
    (void)handle;
    ++mock_field_resets;
}

static int mock_field_apply(IplHandle handle, IplFieldParams *params, IplAudioBuffer *in, IplAudioBuffer *out) {
    (void)handle; (void)params;
    ++mock_field_applies;
    for (int sample = 0; sample < in->samples; ++sample) {
        out->data[0][sample] = in->data[0][sample];
        out->data[1][sample] = in->data[0][sample];
    }
    return IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
}

static void mock_steam_setup(void) {
    memset(&steam, 0, sizeof steam);
    memset(mock_effects, 0, sizeof mock_effects);
    mock_effect_allocs = mock_binaural_resets = mock_binaural_applies = mock_binaural_tails = 0;
    mock_field_resets = mock_field_applies = 0;
    mock_binaural_gain = 1.0f;
    mock_tail_value = 0.05f;
    mock_tail_frames_on_apply = 0;
    mock_emit_nan = false;
    steam.context = &mock_field_decoder_obj;
    steam.hrtf = &mock_field_decoder_obj;
    steam.binaural_create = mock_binaural_create;
    steam.binaural_reset = mock_binaural_reset;
    steam.binaural_apply = mock_binaural_apply;
    steam.binaural_get_tail = mock_binaural_get_tail;
    steam.field_decoder = &mock_field_decoder_obj;
    steam.field_reset = mock_field_reset;
    steam.field_apply = mock_field_apply;
    g_site.pcvr_sound_client_vtable = GUEST_LO + 0x1000ull;
    g_settings.audio_output = AUDIO_OUT_HEADPHONES_3D;
    atomic_store(&sound_active, true);
    atomic_store(&render_frame, 10);
    pc_vr_sound_hrtf_reset();
    // Clear counts incremented by reset itself so each test starts from zero.
    mock_binaural_resets = mock_field_resets = 0;
}

// ------------------------------------------------------------------ synthetic sound / processor builders
typedef struct {
    uint64_t sound, component, block, client;
    uint32_t node;
} MockSound;

static MockSound make_sound(uint32_t node, bool positional) {
    MockSound created = {.node = node};
    created.client = arena_alloc(0x300);
    write_u64(created.client, CLIENT_VTABLE);
    const uint64_t cell = arena_alloc(0x10);
    write_u64(cell, created.client);
    const uint64_t voice = arena_alloc(0x60);
    write_u64(voice + VOICE_CLIENT_CELL, cell);
    const uint64_t holder = arena_alloc(0x20);
    write_u64(holder + HOLDER_VOICE, voice);
    created.sound = arena_alloc(0x120);
    write_u64(created.sound + SOUND_VOICE_HOLDER, holder);
    if (positional) {
        created.block = arena_alloc(0x240);
        write_f32(created.block + BLOCK_RANGE_SQUARED, 10000.0f);
        created.component = arena_alloc(0x90);
        write_u64(created.component + COMPONENT_BLOCKS, created.block);
        write_u64(created.sound + SOUND_3D_COMPONENT, created.component);
    }
    return created;
}

static void publish_emitters(const MockSound *sound, const float (*positions)[3], unsigned count) {
    if (sound->component) {
        rt_pc_vr_sound_3d_begin(sound->component, 0);
        for (unsigned index = 0; index < count; ++index) {
            const uint64_t position_addr = arena_alloc(16);
            memcpy((void *)(uintptr_t)position_addr, positions[index], 3 * sizeof(float));
            rt_pc_vr_sound_emitter(sound->block, position_addr, position_addr);
        }
        rt_pc_vr_sound_3d_end(sound->component);
    }
    rt_pc_vr_sound_panned(sound->sound);
}

typedef struct {
    uint64_t processor, command, buffers;
} MockProcessor;

static MockProcessor make_processor(const MockSound *sound, float direct_volume, int32_t sample_value) {
    const uint64_t system = arena_alloc(0x700);
    const uint64_t voice_table = arena_alloc(0x40);
    const uint64_t engine_voice = arena_alloc(0x100);
    const uint64_t voice_info = arena_alloc(0x40);
    const uint64_t voice_set = arena_alloc(0x200);
    const uint64_t record = arena_alloc(0x20);
    write_u32(voice_info + VOICE_INFO_NODE, sound->node);
    write_u64(engine_voice + ENGINE_VOICE_RENDERER, voice_info);
    write_u64(engine_voice + ENGINE_VOICE_SET, voice_set);
    write_u64(voice_set + SET_RECORD, record);
    write_u64(record + RECORD_CLIENT_LINK, sound->client + CLIENT_RECORD_LINK);
    write_u64(voice_table, engine_voice);
    write_u64(system + SYSTEM_VOICES, voice_table);
    write_u32(system + SYSTEM_VOICE_COUNT, 1);
    g_site.pcvr_audio_system = system;

    const uint64_t buffers = arena_alloc(FRAME_SAMPLES * sizeof(int32_t) * 2);
    for (unsigned sample = 0; sample < FRAME_SAMPLES; ++sample)
        write_i32(buffers + sample * sizeof(int32_t), sample_value);

    const uint64_t command = arena_alloc(0x200);
    ((uint8_t *)(uintptr_t)command)[COMMAND_FLAGS] = 1;
    ((uint8_t *)(uintptr_t)command)[COMMAND_ID] = COMMAND_MIX_RAMP_GROUPED;
    write_i16(command + COMMAND_SIZE, 0x180);
    write_u32(command + COMMAND_NODE, sound->node);
    write_u32(command + GROUPED_COUNT, PC_VR_SOUND_DIRECT_ENTRIES);
    for (unsigned entry = 0; entry < PC_VR_SOUND_DIRECT_ENTRIES; ++entry) {
        write_i16(command + GROUPED_INPUTS + entry * sizeof(int16_t), 0);
        write_f32(command + GROUPED_PREVIOUS + entry * sizeof(float), entry == 0 ? direct_volume : 0.0f);
        write_f32(command + GROUPED_CURRENT + entry * sizeof(float), entry == 0 ? direct_volume : 0.0f);
    }

    const uint64_t processor = arena_alloc(0x80);
    write_u64(processor + PROCESSOR_COMMAND, command);
    write_u32(processor + PROCESSOR_INDEX, 0);
    write_u32(processor + PROCESSOR_COUNT, 1);
    write_i32(processor + PROCESSOR_SAMPLES, FRAME_SAMPLES);
    write_u64(processor + PROCESSOR_BUFFERS, buffers);
    return (MockProcessor){.processor = processor, .command = command, .buffers = buffers};
}

// Advances processor->index to processor->count, as CommandListProcessor::Process does.
static void mock_guest_process(Cpu *cpu) {
    const uint64_t processor = cpu->x[0];
    uint32_t target = 0;
    read_u32(processor + PROCESSOR_COUNT, &target);
    write_u32(processor + PROCESSOR_INDEX, target);
}

// ------------------------------------------------------------------ tests
static void test_probing_and_non_eviction(void) {
    arena_clear();
    mock_steam_setup();
    // Craft 20 distinct clients that all hash to the exact same primary bucket in client_directions[512].
    const unsigned target_bucket = 77;
    uint64_t colliding_clients[20];
    unsigned found = 0;
    for (uint64_t key = 0x7001000000ull; found < 20; key += 16) {
        if (slot_of(key, CLIENT_SLOTS) == target_bucket) colliding_clients[found++] = key;
    }
    const uint64_t frame = atomic_load(&render_frame);
    pthread_mutex_lock(&sound_lock);
    for (unsigned index = 0; index < 20; ++index) {
        ClientDirection *slot = client_direction_slot(colliding_clients[index], true);
        CHECK(slot != NULL);
        slot->client = colliding_clients[index];
        slot->frame = frame + index;
        slot->place = (SoundPlace){.heard = true, .direction = {0, 0, -1}};
    }
    // Every colliding client must coexist in the 32-slot probe window with zero evictions.
    for (unsigned index = 0; index < 20; ++index) {
        const ClientDirection *slot = client_direction_slot(colliding_clients[index], false);
        CHECK(slot != NULL && slot->client == colliding_clients[index] && slot->place.heard);
    }
    // Non-positional/unheard sounds (create == false) must never allocate or evict active entries.
    for (uint64_t key = 0x7002000000ull, seen = 0; seen < 40; key += 16) {
        if (slot_of(key, CLIENT_SLOTS) != target_bucket) continue;
        CHECK(client_direction_slot(key, false) == NULL);
        ++seen;
    }
    for (unsigned index = 0; index < 20; ++index) {
        const ClientDirection *slot = client_direction_slot(colliding_clients[index], false);
        CHECK(slot != NULL && slot->client == colliding_clients[index] && slot->place.heard);
    }
    pthread_mutex_unlock(&sound_lock);

    // An out-of-range panner update for an already-tracked client invalidates it, while an unheard unknown client
    // allocates nothing.
    MockSound active = make_sound(10, true);
    const float ahead[1][3] = {{0, 0, -5}};
    publish_emitters(&active, ahead, 1);
    pthread_mutex_lock(&sound_lock);
    const ClientDirection *tracked = client_direction_slot(active.client, false);
    CHECK(tracked != NULL && tracked->place.heard);
    pthread_mutex_unlock(&sound_lock);

    const float too_far[1][3] = {{500, 0, 0}};
    publish_emitters(&active, too_far, 1);
    pthread_mutex_lock(&sound_lock);
    tracked = client_direction_slot(active.client, false);
    CHECK(tracked == NULL);
    pthread_mutex_unlock(&sound_lock);

    MockSound flat_music = make_sound(11, false);
    publish_emitters(&flat_music, ahead, 0);
    pthread_mutex_lock(&sound_lock);
    CHECK(client_direction_slot(flat_music.client, false) == NULL);
    pthread_mutex_unlock(&sound_lock);
}

static void test_hysteresis(void) {
    arena_clear();
    mock_steam_setup();
    MockSound river = make_sound(20, true);
    const double degrees_to_radians = 3.14159265358979323846 / 180.0;

    // Starting as point: 20 degrees apart stays point (< 22 degree enter threshold).
    const float pair_20[2][3] = {
        {0, 0, -10},
        {(float)(10.0 * sin(20.0 * degrees_to_radians)), 0, (float)(-10.0 * cos(20.0 * degrees_to_radians))}
    };
    publish_emitters(&river, pair_20, 2);
    pthread_mutex_lock(&sound_lock);
    const ClientDirection *entry = client_direction_slot(river.client, false);
    CHECK(entry && entry->place.heard && !entry->place.spread);
    pthread_mutex_unlock(&sound_lock);

    // Widening to 23 degrees crosses the enter threshold into spread.
    const float pair_23[2][3] = {
        {0, 0, -10},
        {(float)(10.0 * sin(23.0 * degrees_to_radians)), 0, (float)(-10.0 * cos(23.0 * degrees_to_radians))}
    };
    publish_emitters(&river, pair_23, 2);
    pthread_mutex_lock(&sound_lock);
    entry = client_direction_slot(river.client, false);
    CHECK(entry && entry->place.heard && entry->place.spread);
    pthread_mutex_unlock(&sound_lock);

    // Narrowing back to 20 degrees stays spread (> 18 degree exit threshold — no boundary pumping).
    publish_emitters(&river, pair_20, 2);
    pthread_mutex_lock(&sound_lock);
    entry = client_direction_slot(river.client, false);
    CHECK(entry && entry->place.heard && entry->place.spread);
    pthread_mutex_unlock(&sound_lock);

    // Narrowing to 17 degrees crosses the exit threshold back to point.
    const float pair_17[2][3] = {
        {0, 0, -10},
        {(float)(10.0 * sin(17.0 * degrees_to_radians)), 0, (float)(-10.0 * cos(17.0 * degrees_to_radians))}
    };
    publish_emitters(&river, pair_17, 2);
    pthread_mutex_lock(&sound_lock);
    entry = client_direction_slot(river.client, false);
    CHECK(entry && entry->place.heard && !entry->place.spread);
    pthread_mutex_unlock(&sound_lock);
}

static void test_startup_gate_and_point_tail_drain(void) {
    arena_clear();
    mock_steam_setup();
    float out[FRAME_SAMPLES * 2] = {0};

    // Startup frames before any spread sound must not run field_decoder on silence.
    for (unsigned step = 0; step < 10; ++step) pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_field_applies == 0 && mock_binaural_tails == 0);

    // Play one point sound whose mock effect reports 2 frames of tail remaining.
    mock_tail_frames_on_apply = 2;
    mock_tail_value = 0.125f;
    MockSound chime = make_sound(30, true);
    const float ahead[1][3] = {{0, 0, -5}};
    publish_emitters(&chime, ahead, 1);
    MockProcessor proc = make_processor(&chime, 0.5f, 16384);
    Cpu cpu = {0};
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);

    // Direct entries must be zeroed in guest memory after HRTF takes over.
    float cleared_current = -1.0f;
    labo_guest_copy(proc.command + GROUPED_CURRENT, &cleared_current, sizeof cleared_current, false);
    CHECK(cleared_current == 0.0f && mock_binaural_applies == 1);

    // Frame 0 mix: active point frame runs binaural_apply (not get_tail yet).
    memset(out, 0, sizeof out);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 0 && fabsf(out[0] - audio_soft_clip(0.25f)) < 1e-5f);

    // Voice stops (no process call next two frames): mix drains exactly 2 tail frames, then stops.
    memset(out, 0, sizeof out);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 1 && fabsf(out[0] - audio_soft_clip(0.125f)) < 1e-5f);

    memset(out, 0, sizeof out);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 2 && fabsf(out[0] - audio_soft_clip(0.125f)) < 1e-5f);

    memset(out, 0, sizeof out);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 2 && out[0] == 0.0f);

    // Point-to-spread transition: point tail must still drain on the pure-spread frame after crossfade.
    mock_binaural_tails = 0;
    mock_tail_frames_on_apply = 1;
    publish_emitters(&chime, ahead, 1);
    proc = make_processor(&chime, 0.5f, 16384);
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 0);

    // Switch to spread (crossfade frame runs both render_point(1->0) and render_field(0->1)).
    const float wide[2][3] = {{10, 0, 0}, {-10, 0, 0}};
    publish_emitters(&chime, wide, 2);
    proc = make_processor(&chime, 0.5f, 16384);
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 0 && mock_field_applies == 1);

    // Next frame is pure spread (last_frame advances, point_frame does not): point tail drains here.
    publish_emitters(&chime, wide, 2);
    proc = make_processor(&chime, 0.5f, 16384);
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(mock_binaural_tails == 1 && mock_field_applies == 2);
}

static void test_soft_clip_nan_skipped_sink_hitch_and_reset(void) {
    arena_clear();
    mock_steam_setup();
    MockSound loud = make_sound(40, true);
    const float ahead[1][3] = {{0, 0, -5}};
    publish_emitters(&loud, ahead, 1);

    // Skipped DeviceSink: two process() calls without mix() must not double-accumulate into bus.
    MockProcessor proc = make_processor(&loud, 0.4f, 16384);
    Cpu cpu = {0};
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    proc = make_processor(&loud, 0.4f, 16384);
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    float out[FRAME_SAMPLES * 2] = {0};
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(fabsf(out[0] - audio_soft_clip(0.2f)) < 1e-5f);

    // Soft-clipping clamps huge gain smoothly below 1.0 instead of hard clipping, and sanitizes NaN.
    mock_binaural_gain = 40.0f;
    proc = make_processor(&loud, 1.0f, 32768);
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    memset(out, 0, sizeof out);
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    CHECK(isfinite(out[0]) && out[0] > 0.9f && out[0] < 1.0f);

    mock_emit_nan = true;
    proc = make_processor(&loud, 1.0f, 32768);
    cpu.x[0] = proc.processor;
    pc_vr_sound_hrtf_process(&cpu, mock_guest_process);
    for (unsigned i = 0; i < FRAME_SAMPLES * 2; ++i) out[i] = 0.25f;
    pc_vr_sound_hrtf_mix(out, FRAME_SAMPLES, 2);
    // Non-finite HRTF bus must be dropped without zeroing the game's dry music/UI mix.
    CHECK(isfinite(out[0]) && fabsf(out[0] - audio_soft_clip(0.25f)) < 1e-5f);
    mock_emit_nan = false;
    mock_binaural_gain = 1.0f;

    // 70 non-positional music/ambient voices preceding a 3D positional voice must not crowd out the 3D stop.
    {
        enum { FLAT_COUNT = 70, TOTAL_VOICES = FLAT_COUNT + 1 };
        const uint64_t table = arena_alloc(TOTAL_VOICES * 8u);
        const uint64_t commands = arena_alloc(TOTAL_VOICES * 0x180u);
        MockSound flat_sounds[FLAT_COUNT];
        for (unsigned i = 0; i < FLAT_COUNT; ++i) {
            flat_sounds[i] = make_sound(1000u + i, false);
            const uint64_t info = arena_alloc(0x30);
            write_u32(info + VOICE_INFO_NODE, flat_sounds[i].node);
            const uint64_t record = arena_alloc(0x20);
            write_u64(record + RECORD_CLIENT_LINK, flat_sounds[i].client + CLIENT_RECORD_LINK);
            const uint64_t set = arena_alloc(0x10);
            write_u64(set + SET_RECORD, record);
            const uint64_t voice = arena_alloc(0x200);
            write_u64(voice + ENGINE_VOICE_SET, set);
            write_u64(voice + ENGINE_VOICE_RENDERER, info);
            write_u64(table + 8ull * i, voice);
            const uint64_t cmd = commands + 0x180ull * i;
            ((uint8_t *)(uintptr_t)cmd)[COMMAND_FLAGS] = 1;
            ((uint8_t *)(uintptr_t)cmd)[COMMAND_ID] = COMMAND_MIX_RAMP_GROUPED;
            write_i16(cmd + COMMAND_SIZE, 0x180);
            write_u32(cmd + COMMAND_NODE, flat_sounds[i].node);
        }
        MockSound late_3d = make_sound(2000u, true);
        publish_emitters(&late_3d, ahead, 1);
        const uint64_t info = arena_alloc(0x30);
        write_u32(info + VOICE_INFO_NODE, late_3d.node);
        const uint64_t record = arena_alloc(0x20);
        write_u64(record + RECORD_CLIENT_LINK, late_3d.client + CLIENT_RECORD_LINK);
        const uint64_t set = arena_alloc(0x10);
        write_u64(set + SET_RECORD, record);
        const uint64_t voice = arena_alloc(0x200);
        write_u64(voice + ENGINE_VOICE_SET, set);
        write_u64(voice + ENGINE_VOICE_RENDERER, info);
        write_u64(table + 8ull * FLAT_COUNT, voice);
        const uint64_t cmd = commands + 0x180ull * FLAT_COUNT;
        ((uint8_t *)(uintptr_t)cmd)[COMMAND_FLAGS] = 1;
        ((uint8_t *)(uintptr_t)cmd)[COMMAND_ID] = COMMAND_MIX_RAMP_GROUPED;
        write_i16(cmd + COMMAND_SIZE, 0x180);
        write_u32(cmd + COMMAND_NODE, late_3d.node);

        const uint64_t system = arena_alloc(0x100);
        write_u64(system + SYSTEM_VOICES, table);
        write_u32(system + SYSTEM_VOICE_COUNT, TOTAL_VOICES);
        g_site.pcvr_audio_system = system;

        const uint64_t crowded = arena_alloc(0x80);
        write_u64(crowded + PROCESSOR_COMMAND, commands);
        write_u32(crowded + PROCESSOR_INDEX, 0);
        write_u32(crowded + PROCESSOR_COUNT, TOTAL_VOICES);
        CHECK(find_stops(crowded, atomic_load(&render_frame)) == 1 && stops[0].client == late_3d.client);
    }

    // Direction survives a 150-frame (750 ms) hitch without snapping off, and expires past DIRECTION_FRAMES (200).
    publish_emitters(&loud, ahead, 1);
    const uint64_t published_frame = atomic_load(&render_frame);
    atomic_store(&render_frame, published_frame + 150);
    proc = make_processor(&loud, 0.5f, 16384);
    CHECK(find_stops(proc.processor, atomic_load(&render_frame)) == 1);
    atomic_store(&render_frame, published_frame + DIRECTION_FRAMES + 1);
    CHECK(find_stops(proc.processor, atomic_load(&render_frame)) == 0);

    // Reset clears all tables, resets effects and field decoder, and makes allocated VoiceEffect slots immediately free.
    const unsigned allocs_before = mock_effect_allocs;
    mock_binaural_resets = mock_field_resets = 0;
    pc_vr_sound_hrtf_reset();
    CHECK(mock_binaural_resets >= 1 && mock_field_resets == 1 && !field_active && !bus_used);
    VoiceEffect *reused = voice_state(99, 0, 0x7001234560ull, atomic_load(&render_frame));
    CHECK(reused != NULL && reused == &voice_effects[0] && reused->effect != NULL);
    CHECK(mock_effect_allocs == allocs_before);
    // Pre-allocation fills every voice effect slot up front so rendering triggers zero runtime allocations.
    memset(voice_effects, 0, sizeof voice_effects);
    mock_steam_setup();
    voice_effects_preallocate();
    CHECK(mock_effect_allocs == EFFECT_SLOTS);
    for (unsigned i = 0; i < EFFECT_SLOTS; ++i) CHECK(voice_effects[i].effect != NULL);
    VoiceEffect *pre = voice_state(123, 0, 0x7002222220ull, atomic_load(&render_frame));
    CHECK(pre != NULL && voice_ensure_effect(pre) && mock_effect_allocs == EFFECT_SLOTS);
}

int main(void) {
    arena_init();
    test_probing_and_non_eviction();
    test_hysteresis();
    test_startup_gate_and_point_tail_drain();
    test_soft_clip_nan_skipped_sink_hitch_and_reset();
    printf("PC VR sound HRTF stateful fixture: %u checks passed\n", checks);
    return 0;
}
