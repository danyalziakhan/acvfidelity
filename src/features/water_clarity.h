#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Clarity in the water lighting shaders. The game adds the light from inside the water at full strength. Real water
// passes it through the surface with 1 - F. The copy multiplies that body term by 1 - strength x F_env before the foam
// blend. F_env is the game's own rough-surface Fresnel.

// Edits the code for a strength above 0 and redoes the checksum. On any unexpected layout the code stays as it was.
// Then false is returned and `why` names the reason.
bool clarity_patch(std::vector<uint8_t> &code, float strength, const char **why);

// The sky probe's distance ramp in the same shaders. The probe's intensity rises with distance by a ramp weight from
// CB3[38]. The copy multiplies that weight by `weight`: 1 is the game's ramp, 0 none. Edits the code for a weight in
// [0, 1) and redoes the checksum. On any unexpected layout the code stays. Then false is returned and `why` names the
// reason. Only the offline checks use it.
bool skyhaze_patch(std::vector<uint8_t> &code, float weight, const char **why);

// Fresnel floor in the same shaders: F_env = max(F_env, Schlick(F0, c)) right after the game's F_env. With ripples c
// is the game's own n . V of the wave normal, else up . V from the pixel's world position and the camera (flat
// water). Run after clarity_patch so Clarity's 1 - F uses it.
// On any unexpected layout the code stays, false is returned and `why` names the reason.
bool fresnel_floor_patch(std::vector<uint8_t> &code, bool ripples, const char **why);
