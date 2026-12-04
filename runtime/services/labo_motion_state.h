// Original AM VR lifecycle state, shared with the SevenSix sample adapter.
#pragma once
#include <stdbool.h>

// True only between ICommonStateGetter BeginVrMode and EndVrMode when PC VR owns the lifecycle.
bool labo_motion_active(void);
void labo_motion_set_active(bool active);
// Acquire the AM state lock only while VR is active. A true return keeps the
// lock held until labo_motion_sample_release(), so EndVrMode waits for a copy.
// Do not call guest SDK code or reenter another AM state function while held.
bool labo_motion_sample_acquire(void);
void labo_motion_sample_release(void);
