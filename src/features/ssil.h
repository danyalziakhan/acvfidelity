#pragma once

// Screen-space indirect light: one diffuse bounce from a visibility bitmask. Runs on the scene hook
// (scene_inject.h). Our visibility takes the place of the game's screen AO in its own occlusion of the ambient, and
// our bounce is added. In the window "Indirect lighting", ini [IndirectLighting]. On while Strength > 0.

#include "tuning.h"

enum ssil_param
{
    SSIL_STRENGTH,
    SSIL_RADIUS,
    SSIL_STEPS,
    SSIL_SLICES,
    SSIL_SCALE,
    SSIL_HISTORY,
    SSIL_CAP,
    SSIL_BLEND,
    SSIL_FALLOFF,
    SSIL_SPREAD,
    SSIL_FACING,
    SSIL_PASSES,
    SSIL_MAX_PIXELS,
    SSIL_DEPTH_TOLERANCE,
    SSIL_NORMAL_POWER,
    SSIL_PARAMS
};
extern const param_def SSIL_DEFS[SSIL_PARAMS];
extern const float SSIL_PRESET_VALUES[PRESETS][SSIL_PARAMS];
const int SSIL_DEFAULT_PRESET = 2; // Fidelity II, like every section

// The AO section's values the visibility shares with the AO, so both count the same occluders: the bitmask
// thickness (m), its cap per distance k (0 off) and Min visibility (0 off). The AO's Far occluder fade is not passed.
// In the indirect light it takes bounce light away and cuts no darkening.
struct ssil_ao
{
    float thickness = 0.35f;
    float per_distance = 0.0f;
    float min_visibility = 0.0f;
    float foliage = 1.0f; // foliage occluders count as this share of the thickness, 1 off
};
// Applies the values: on while Strength > 0 and the add-on is on. Before ssil_start it only stores them.
// The window's order: Strength, then Directions before Steps as in the ambient occlusion section. The rest is hidden.
const int SSIL_ORDER[SSIL_PARAMS] = {SSIL_STRENGTH, SSIL_RADIUS, SSIL_SLICES, SSIL_STEPS, SSIL_SCALE, SSIL_HISTORY,
                                     SSIL_CAP, SSIL_BLEND, SSIL_FALLOFF, SSIL_SPREAD, SSIL_FACING, SSIL_PASSES,
                                     SSIL_MAX_PIXELS, SSIL_DEPTH_TOLERANCE, SSIL_NORMAL_POWER};
void ssil_set(const float values[SSIL_PARAMS], const ssil_ao &ao);
// Specular occlusion strength from the Surfaces section, 0 off. The game's reflection is darkened by the share of its
// lobe our bitmask finds occluded, times this. Runs while the indirect lighting runs.
void ssil_set_spec(float strength);
// Once the game has drawn a while: the values from then on take effect.
void ssil_start();
void ssil_register(); // at load, after scene::register_events
