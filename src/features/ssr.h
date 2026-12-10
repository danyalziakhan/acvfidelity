#pragma once

#include "tuning.h"

// Screen-space reflections. The game's SSR is a half-resolution full-screen pass for water and flat surfaces. Every
// value below is a literal in a copy of its pixel shader. The copy is bound whenever the game binds its own pipeline.
// At the game's values the game's own pipeline runs. Higher always means more of what the name says.

enum ssr_param
{
    SSR_SMOOTHING,
    SSR_THICKNESS,
    SSR_LENGTH,
    SSR_STEPS,
    SSR_DISTANCE_SMOOTHING,
    SSR_FAR_DETAIL,
    SSR_RAY_CUTOFF,
    SSR_SHORT_THICKNESS,
    SSR_FAR_THICKNESS,
    SSR_JITTER,
    SSR_JITTER_RAMP,
    SSR_START_OFFSET,
    SSR_EDGE_Y,
    SSR_EDGE_X,
    SSR_EDGE_X_SHARPNESS,
    SSR_EDGE_Y_SHARPNESS,
    SSR_INTENSITY,
    SSR_NOISE,
    SSR_SOFTEN,
    SSR_REFINE,
    SSR_UPSCALE,
    SSR_UPSCALE_FILTER,
    SSR_ANGLE,
    SSR_RESOLUTION,
    SSR_MIP_SCALE,
    SSR_HISTORY_MOTION,
    SSR_TRACE_SKIP, // the water trace skips spans of steps our depth pyramid proves empty (scene::wpyr_enable)
    SSR_TRACE_FILL, // rays the steps miss walk the pyramid and take the first surface they pass behind
    SSR_WATER_HAZE, // the water lighting's body term times 1 - (1 - haze) x F_env (water_clarity.cpp)
    // Water seams and rims. Side exit and Ray end fade are hidden and stay at the game's 0 in every preset.
    SSR_SIDE_EXIT,    // hits past the left / right edge shown with a falling confidence (reach, 0 off)
    SSR_RAY_END_FADE, // alpha fades over the last share of the ray (0 off)
    SSR_ENV_FALLBACK, // misses take a map of what the screen showed (strength, 0 off). Needs Skip empty steps.
    SSR_FAR_REFLECTION, // the lake copies' Fresnel floor: 0 off, 1 the wave normal's n.V, 2 flat water's up.V
                        // (water_clarity.cpp fresnel_floor_patch)
    SSR_PAST_VIEW_LIFE, // seconds a past view counts: a third at full weight, the rest fading (scene::wenv_life)
    SSR_ENV_MEMORY,     // seconds: the half life of the map's directions off screen
    // The fallback's other timing (scene::wenv_tune). Like the two above they are no shader values.
    SSR_ENV_UPDATE,         // share of a new on-screen value blended into the map each frame
    SSR_REPLACE_COLOR,      // a relative color change (L1) above this replaces instead of blending (0 off)
    SSR_REPLACE_DISTANCE,   // the same for a relative distance change (0 off)
    SSR_PAST_VIEW_ANGLE,    // degrees the camera turns before a new past view is kept
    SSR_PAST_VIEW_DISTANCE, // meters the camera moves before a new past view is kept
    SSR_PARAMS
};
extern const param_def SSR_DEFS[SSR_PARAMS];
// The window's order, in groups: look (where reflections show), tracing, image, then the environment fallback: the
// switch, how long it remembers, how it updates and how often it keeps a past view. The settings not shown in the
// window sit before the fallback group and are skipped there.
const int SSR_ORDER[SSR_PARAMS] = {
    SSR_SMOOTHING,     SSR_INTENSITY,      SSR_WATER_HAZE,    SSR_FAR_REFLECTION, SSR_EDGE_Y,   SSR_EDGE_X,
    SSR_EDGE_Y_SHARPNESS, SSR_EDGE_X_SHARPNESS, SSR_ANGLE,                                     // look
    SSR_STEPS,         SSR_REFINE,         SSR_THICKNESS,     SSR_FAR_THICKNESS, SSR_JITTER, SSR_NOISE, // tracing
    SSR_TRACE_SKIP,    SSR_TRACE_FILL,
    SSR_RESOLUTION,    SSR_HISTORY_MOTION, SSR_UPSCALE,       SSR_SOFTEN,                         // image
    SSR_UPSCALE_FILTER, SSR_LENGTH,        SSR_DISTANCE_SMOOTHING, SSR_FAR_DETAIL, SSR_RAY_CUTOFF,
    SSR_SHORT_THICKNESS, SSR_JITTER_RAMP,  SSR_START_OFFSET,
    SSR_MIP_SCALE,     SSR_SIDE_EXIT,      SSR_RAY_END_FADE,                                       // not shown
    SSR_ENV_FALLBACK,  SSR_ENV_MEMORY,     SSR_PAST_VIEW_LIFE, SSR_ENV_UPDATE, SSR_REPLACE_COLOR,     // fallback
    SSR_REPLACE_DISTANCE, SSR_PAST_VIEW_ANGLE, SSR_PAST_VIEW_DISTANCE};
extern const float SSR_PRESET_VALUES[PRESETS][SSR_PARAMS];
const int SSR_DEFAULT_PRESET = 2; // Fidelity II

void ssr_register();
void ssr_unregister();
// Called at start and from the overlay. Makes the copy right away.
void ssr_set(const float values[SSR_PARAMS]);
// True once the game created its SSR pipeline.
bool ssr_ready();
// The window's text for a setting's value (Half / Three quarters / Full, Off / On), or nullptr for the plain number.
const char *ssr_value_name(const param_def &def, float value);
// Why a setting is grayed out, or nullptr when it applies.
const char *ssr_inactive_note(int param, const float values[SSR_PARAMS]);
// The copy of a water trace pipeline that reads our pyramid in T4's slot, or 0. The game's bind sets the plain copy
// (`plain`, 0 for the game's own). The scene hook swaps in the pyramid copy at the draw once the pyramid is built and
// bound. It keeps the plain one when it can't.
uint64_t ssr_trace_pyramid(uint64_t game_pipeline, uint64_t *plain);
// For a water resolve pipeline of the game (or its sibling): the pipeline its bind sets, our copy or the game's own.
// 0 for any other pipeline.
uint64_t ssr_resolve_bound(uint64_t game_pipeline);
