#pragma once

// Screen-space sun shadows: contact shadows (Bend Studio's screen-space shadows) and distant shadows (a march toward
// the sun with reach and thickness growing with distance). Runs on the scene hook (scene_inject.h). Both only darken
// the sun's direct light. The patched lighting takes min(its sun shadow, ours) (light_patch.cpp sun_ss, space-2 t4).
// Ambient light is untouched. In the window "Screen-space shadows", ini [ScreenSpaceShadows]. On while either
// strength is above 0.

#include "tuning.h"

enum sss_param
{
    SSS_CONTACT,
    SSS_DISTANT,
    SSS_CONTACT_LENGTH,
    SSS_CONTACT_THICKNESS,
    SSS_CONTACT_EDGE,
    SSS_CONTACT_CONTRAST,
    SSS_DISTANT_START,
    SSS_DISTANT_END,
    SSS_DISTANT_REACH,
    SSS_DISTANT_REACH_CAP,
    SSS_DISTANT_STEPS,
    SSS_DISTANT_BASE_THICKNESS,
    SSS_DISTANT_THICKNESS, // per meter of distance
    SSS_DISTANT_BIAS,
    SSS_PARAMS
};
extern const param_def SSS_DEFS[SSS_PARAMS];
extern const float SSS_PRESET_VALUES[PRESETS][SSS_PARAMS];
const int SSS_DEFAULT_PRESET = 2; // Fidelity II, like every section
// The window's order: contact shadows and their length, then distant shadows, their start and thickness. The rest is
// hidden.
const int SSS_ORDER[SSS_PARAMS] = {SSS_CONTACT, SSS_CONTACT_LENGTH, SSS_DISTANT, SSS_DISTANT_START,
                                   SSS_DISTANT_THICKNESS, SSS_CONTACT_THICKNESS, SSS_CONTACT_EDGE, SSS_CONTACT_CONTRAST,
                                   SSS_DISTANT_END, SSS_DISTANT_REACH, SSS_DISTANT_REACH_CAP, SSS_DISTANT_STEPS,
                                   SSS_DISTANT_BASE_THICKNESS, SSS_DISTANT_BIAS};

// Applies the values: on while a strength is above 0. Before sss_start it only stores them.
void sss_set(const float values[SSS_PARAMS]);
// Once the game has drawn a while: the values from then on take effect.
void sss_start();
void sss_register(); // at load, after scene::register_events
void sss_present();  // once a frame: a fault in the pass switches the shadows off
// Why a setting is grayed out because its effect is off, or nullptr when it applies.
const char *sss_inactive_note(int param, const float values[SSS_PARAMS]);
