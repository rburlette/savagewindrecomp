// PC VR's Labo VR lifecycle state (AM ICommonStateGetter BeginVrMode / EndVrMode / IsVrMode),
// shared with the SevenSix motion sample adapter (runtime/hle/pc_vr_motion_contract.c).
#include "labo_motion_state.h"

#include <pthread.h>

#include "../hle.h"
#include "../pc_vr.h"

static pthread_mutex_t labo_motion_lock = PTHREAD_MUTEX_INITIALIZER;
static bool labo_motion_vr_active;
static unsigned labo_motion_transitions_logged;

RT_ON_RESET(labo_motion_reset) {
    pthread_mutex_lock(&labo_motion_lock);
    labo_motion_vr_active = false;
    labo_motion_transitions_logged = 0;
    pthread_mutex_unlock(&labo_motion_lock);
}

bool labo_motion_active(void) {
    pthread_mutex_lock(&labo_motion_lock);
    const bool active = pc_vr_enabled() && labo_motion_vr_active;
    pthread_mutex_unlock(&labo_motion_lock);
    return active;
}

bool labo_motion_sample_acquire(void) {
    pthread_mutex_lock(&labo_motion_lock);
    if (pc_vr_enabled() && labo_motion_vr_active) return true;
    pthread_mutex_unlock(&labo_motion_lock);
    return false;
}

void labo_motion_sample_release(void) {
    pthread_mutex_unlock(&labo_motion_lock);
}

void labo_motion_set_active(bool active) {
    pthread_mutex_lock(&labo_motion_lock);
    if (pc_vr_enabled() && labo_motion_vr_active != active) {
        labo_motion_vr_active = active;
        if (labo_motion_transitions_logged < 16)
            LOG("[am] Labo VR lifecycle %s\n", active ? "begin" : "end");
        else if (labo_motion_transitions_logged == 16)
            LOG("[am] Labo VR lifecycle transition log limit reached\n");
        if (labo_motion_transitions_logged <= 16) ++labo_motion_transitions_logged;
    }
    pthread_mutex_unlock(&labo_motion_lock);
}
