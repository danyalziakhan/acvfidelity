#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// The game's scene lighting is a family of full-screen pixel shaders, one per tile class, 528 of them. They are patched
// by pattern, not by offset. Only a shader that passes every check is changed.

struct light_values
{
    float blend = 0.0f;     // baked shade blend, the game's 0
    float sun = 0.0f;       // sunlight occlusion, the game's 0
    float sun_power = 3.0f; // the AO's power in sunlight occlusion
    float bounce = 1.0f;    // bounce light by day, the game's 1
    // Bounce light at night, the game's 1. Equal to bounce: bounce applies as before. Otherwise the scale is
    // n + w (d - n), w the sky light's day weight (saved into pr.temps + 14, as for ssil_day). A path that reads no
    // sky light before the bounce gets d.
    float bounce_night = 1.0f;
    float sky = 1.0f;       // sky light by day, the game's 1
    float sky_night = 1.0f; // sky light at night, the game's 1
    float contact = 1.0f;   // the game's 1
    // Surface reflections: the space-2 register of our reflection texture, 0 for none. The probe reflection becomes
    // X + c (S / E - X) right after its CB2[0][88].w scale.
    uint32_t ssr2 = 0;
    // With ssr2: the variant also stores its final gloss and 1 into our UAV at space-2 u0, at the pixel. That gloss is
    // the value its probe uses after every class, snow and puddle path. Pixels no patched variant draws stay 0.
    bool ssr2_gloss = false;
    // Indirect lighting: the space-2 register of our indirect light texture, 0 for none. Right after the ambient
    // multiply (occlusion x ambient irradiance) the ambient becomes X - n_occ + n_occ min(M, V) / min(M, A) + rgb / E,
    // (rgb, a) read from that texture. n_occ is the game's bounce after its occlusion, copied where the game adds it.
    // The game's occlusion is min(M, A) (M the multi-bounce material AO, A the screen AO), times a class factor in
    // some variants. The ratio keeps that factor. Our visibility V = a - 1 takes the place of A. Where that min is not
    // found the ambient gets rgb / E only. a = 0 where we have nothing. That keeps X. The ambient gain after the site
    // does not scale ours (see gain_edits).
    uint32_t ssil = 0;
    // With ssil: where the game lifts its AO toward 1 (A' = w (1 - A) + A, the puddle lift), V takes the same lift,
    // V' = w (1 - V) + V, before the ratio. w is saved at the game's lift into pr.temps + 13.
    bool ssil_wet = false;
    // With ssil: our light times n + w (d - n), w the sky light's day weight at the pixel (saved into pr.temps + 14
    // where the sky light is read). 1 and 1 leave the patch as it was. A path that reads no sky light gets d.
    float ssil_day = 1.0f, ssil_night = 1.0f;
    // Specular occlusion, with ssr2: the game's probe reflection P is multiplied by f = sat(1 - x) before our blend.
    // x comes from our texture at space-2 t12. It is the share of the reflection lobe the indirect lighting's bitmask
    // finds occluded, times strength, and 0 where none. P' = P f + c (S / E - P f). Only darkens.
    bool spec_occ = false;
    // Directional sky light, with ssil: the ambient's SH (the probe bounce and the sky light) is evaluated at the
    // normal + xyz of our texture at space-2 t11 (strength x the offset toward the open directions, 0 where none).
    // The normal is put back before the ambient site. A variant whose SH block can't take it keeps its normal.
    bool dir_occ = false;
    // Screen-space sun shadows: the space-2 register of our sun occlusion texture, 0 for none. At the sun shadow site
    // (min with CB0[0][99].x) the shadow S becomes min(S, sat(1 - o)), o = x of that texture at the pixel. A null view
    // (o = 0) changes nothing.
    uint32_t sss = 0;
};

// What a shader supports. With `failed` set nothing is patched.
struct light_support
{
    const char *failed = nullptr;
    int min_sites = 0;
    bool sun_light = false;            // false: the variant has no sun light at all
    int sun_path = 0;                  // 1: after the shadow, NdotL and AO; 2: at the sun color; 3: without NdotL
    const char *sun_missing = nullptr; // why sunlight occlusion can't go in, when there is sun light
    bool bounce = false, sky = false, contact = false;
    uint32_t ao_register = 0;
    char ao_component = 0;
    const char *ssr2_missing = nullptr; // why the reflection patch can't go in (checked with register 14)
    const char *ssil_missing = nullptr; // why the indirect light patch can't go in (checked with register 15)
    bool ssr2_in = false, ssil_in = false; // what light_patch put in
    bool bounce_copy_in = false;   // the bounce term is copied where the game adds it
    bool bounce_rewritten = false; // the ambient register is written again between that add and the site
    uint32_t bounce_reg = 0;       // the register the bounce add writes (one operand of the ambient mul)
    const char *bounce_missing = nullptr; // why the bounce copy is not in
    bool material_min_in = false;  // the occlusion min (M, screen AO) found for the combine
    long wet_at = -1;              // the game's AO lift mad (A' = w (1 - A) + A), -1 none
    int wet_op = 0;                // its operand holding w (1 or 2), 0 when 1 - A is not found
    bool wet_in = false;           // light_values::ssil_wet is in
    bool sky_w_in = false;         // the sky light edit also saves its weight w for our day and night scale
    bool ssil_sky_in = false;      // light_values::ssil_day and ssil_night are in
    bool bounce_night_in = false;  // light_values::bounce_night is in (bounce and bounce_night differ)
    // Planning state of the sky light's day weight w: its start value is in. The sky light sites before this
    // index save it (sky_w_in: every site does).
    bool sky_w_start = false;
    size_t sky_w_upto = 0;
    bool gain_in = false;          // ours is kept out of the ambient gain after the site
    bool spec_occ_in = false;      // the specular occlusion multiply at the reflection edit
    bool dir_occ_in = false;       // light_values::dir_occ is in
    const char *dir_occ_missing = nullptr; // why it is not in (with ssil and dir_occ)
    const char *sss_missing = nullptr; // why the screen-space sun shadow can't go in (checked with its register)
    bool sss_in = false;               // light_values::sss is in
};

// Space-2 t14 is inside the lighting's space-2 table (t0..t21) and declared by none of the 541 known variants.
const uint32_t LIGHT_SSR2_REGISTER = 14;
// Indirect lighting: declared by none of the 541 known variants either.
const uint32_t LIGHT_SSIL_REGISTER = 15;
// Specular occlusion: space-2 t12, inside the table, declared by none of the 528 variants (they declare t1, t2, t3, t5,
// t13, t17..t21 of space 2).
const uint32_t LIGHT_SPEC_OCC_REGISTER = 12;
// Directional sky light: space-2 t11, inside the table, declared by none of the 528 variants.
const uint32_t LIGHT_DIR_OCC_REGISTER = 11;
// Space-2 u0: the lighting's root signature has it in the space-2 table. No variant declares a UAV.
const uint32_t LIGHT_SSR2_GLOSS_UAV = 0;
// light_support::ssr2_missing for a variant with no probe reflection at all (nothing to replace).
const char *const LIGHT_SSR2_NO_PROBE = "no reflection to replace";
// Space-2 t4: our screen-space sun occlusion (light_values::sss). Inside the table, declared by no variant.
const uint32_t LIGHT_SSS_REGISTER = 4;
// light_support::sss_missing for a variant with no sun light at all (nothing to shadow, not a seam).
const char *const LIGHT_SSS_NO_SUN = "no sun shadow site (min with CB0[0][99].x): no sun light";

// Both hallmark literals of the lighting's multi-bounce AO curve are present.
bool light_is_candidate(const uint8_t *code, size_t size);
bool light_changes(const light_values &v);
light_support light_check(const uint8_t *code, size_t size);
// The patched copy, checksum included. False when a check fails.
bool light_patch(const uint8_t *code, size_t size, const light_values &v, std::vector<uint8_t> &out);
// What light_patch puts in with these values (the flags of light_support), without building the code.
light_support light_check_with(const uint8_t *code, size_t size, const light_values &v);
