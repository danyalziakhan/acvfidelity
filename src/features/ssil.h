#pragma once

// Screen-space indirect light: one diffuse bounce from a visibility bitmask. Runs on the scene hook
// (scene_inject.h). Our visibility takes the place of the game's screen AO in its own occlusion of the ambient.
// Our bounce is added. In the window "Indirect lighting", ini [IndirectLighting]. On while either strength is above 0.

#include "tuning.h"

enum ssil_param
{
    SSIL_STRENGTH,       // by day
    SSIL_STRENGTH_NIGHT, // at night, faded as the sky light is (light_patch.h light_values::ssil_day)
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

// The AO section's values the visibility shares with the AO. Both then count the same occluders: the bitmask
// thickness (m), its cap per distance k (0 off) and Min visibility (0 off). The AO's Far occluder fade is not passed.
// In the indirect light it takes bounce light away and cuts no darkening.
struct ssil_ao
{
    float thickness = 0.35f;
    float per_distance = 0.0f;
    float min_visibility = 0.0f;
    float foliage = 1.0f; // foliage occluders count as this share of the thickness, 1 off
};
// Applies the values: on while either strength is above 0 and the add-on is on. Before ssil_start it only stores them.
// The window's order: the strengths, then Directions before Steps as in the ambient occlusion section. The rest is
// hidden.
const int SSIL_ORDER[SSIL_PARAMS] = {SSIL_STRENGTH, SSIL_STRENGTH_NIGHT, SSIL_RADIUS, SSIL_SLICES, SSIL_STEPS,
                                     SSIL_SCALE, SSIL_HISTORY, SSIL_CAP, SSIL_BLEND, SSIL_FALLOFF, SSIL_SPREAD,
                                     SSIL_FACING, SSIL_PASSES, SSIL_MAX_PIXELS, SSIL_DEPTH_TOLERANCE,
                                     SSIL_NORMAL_POWER};
void ssil_set(const float values[SSIL_PARAMS], const ssil_ao &ao);
// Specular occlusion strength from the Surfaces section, 0 off. The game's reflection is darkened by the share of its
// lobe our bitmask finds occluded, times this. Runs while the indirect lighting runs.
void ssil_set_spec(float strength);
// Directional sky light from the Sky and ambient light section, 0 off. The lighting evaluates its sky and bounce
// light at the normal moved toward the open directions our bitmask finds (light_values::dir_occ), by this share of
// the way. Runs while the indirect lighting runs. At 0 nothing of it runs and the lighting copies are as without it.
void ssil_set_dir(float strength);
// Once the game has drawn a while: the values from then on take effect.
void ssil_start();
void ssil_register(); // at load, after scene::register_events
