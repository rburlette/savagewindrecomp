// The two long-lived renderer threads. Other elevated threads keep their usual placement.
#pragma once
#include "../platform.h"

typedef enum { PC_VR_OTHER, PC_VR_TRANSLATOR, PC_VR_RECORDER } PcVrThreadRole;

#ifdef _WIN32
void pc_vr_elevate_thread(PcVrThreadRole role);
#else
static inline void pc_vr_elevate_thread(PcVrThreadRole role) {
    (void)role;
    plat_thread_elevate();
}
#endif
