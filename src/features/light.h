#pragma once

#include "ao.h"
#include "tuning.h"

// The scene lighting's light in shade. Bounce light and sky light, each by day and at night: in the window "Sky and
// ambient light", ini [SkyAndAmbientLight]. Its use of the AO (sunlight occlusion, baked shade blend) stays in the
// AO section. At the game's values the game's own shaders run.

enum light_param
{
    LIGHT_BOUNCE_DAY,
    LIGHT_BOUNCE_NIGHT,
    LIGHT_SKY_DAY,
    LIGHT_SKY_NIGHT,
    LIGHT_DIRECTIONAL, // directional sky light: the indirect lighting's (ssil_set_dir), not a lighting value
    LIGHT_PARAMS
};
extern const param_def LIGHT_DEFS[LIGHT_PARAMS];
extern const float LIGHT_PRESET_VALUES[PRESETS][LIGHT_PARAMS];
const int LIGHT_DEFAULT_PRESET = 2; // Fidelity II

void light_register();
void light_unregister();
// The AO section's lighting values and this section's. Copies are made in the background the first time each
// variant is drawn after a change.
void light_set(const float ao[AO_PARAMS], const float values[LIGHT_PARAMS]);

// Surface reflections: 0 off, else the space-2 register the second lighting copy reads our reflection texture from.
// With gloss the copy also stores its final gloss into our UAV at space-2 u0. Only set it once the root signature is
// known to have u0.
void light_set_ssr2(uint32_t reg, bool gloss);
// Only the gloss flag. The scene hook sets it once it has seen u0 in the lighting's table. Changes nothing while the
// reflection texture is off.
void light_set_ssr2_gloss(bool gloss);
// Indirect lighting: 0 off, else the space-2 register the scene copy reads our indirect light texture from. One copy
// per variant carries whichever of the two is on. light_ssr_pipelines gives it.
void light_set_ssil(uint32_t reg);
// The indirect light's scale by day and at night (light_values::ssil_day, ssil_night). 1 and 1 leave it alone.
void light_set_ssil_scale(float day, float night);
// Specular occlusion in the reflection's copies (light_values::spec_occ). Our texture at space-2 t12 darkens the
// game's probe reflection. Changes nothing while the reflection texture is off.
void light_set_spec_occ(bool on);
// The directional sky light in the indirect light's copies (light_values::dir_occ). Our texture at space-2 t11 moves
// the normal the sky and bounce light are evaluated at. Changes nothing while the indirect light is off.
void light_set_dir_occ(bool on);
// Screen-space sun shadows: 0 off, else the space-2 register the scene copy reads our sun occlusion texture from
// (light_values::sss). One copy per variant carries it with the reflection and indirect light, whichever is on.
void light_set_sss(uint32_t reg);
// For a game lighting pipeline: its scene copy (0 while none exists), what to bind without ours (the AO copy or the
// game's own), its hash, and why it will never get a scene copy (nullptr while one can still be made). False for any
// other pipeline.
bool light_ssr_pipelines(uint64_t pipe, uint64_t *ssr, uint64_t *fallback, uint64_t *hash, const char **missing);
