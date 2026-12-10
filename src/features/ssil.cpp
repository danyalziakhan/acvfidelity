// Screen-space indirect light. The shaders are in shaders/ssil.hlsl. The passes, per frame, after the scene hook's
// shared ones:
//   trace (bitmask slices over linear depth, color from last frame's capture at newly occluded sectors)
//   -> our own temporal accumulation (no history clamp) -> a-trous passes -> final (upsample, strength)
//   -> the texture the patched lighting reads at space-2 t15.
// With specular occlusion the trace also sums how much of the reflection lobe its bitmask finds open
//   -> running means (SSILSpec) -> full size -> the texture the patched lighting reads at space-2 t12. It darkens the
//   game's probe reflection by the occluded share (light_patch.h light_values::spec_occ).
// With the directional sky light the trace also sums the open directions' moments (SSILTraceDir) -> their running
//   mean -> an offset per full pixel (SSILDir) -> the texture the patched lighting reads at space-2 t11. The lighting
//   evaluates its sky and bounce light at the normal plus that offset (light_patch.h light_values::dir_occ).
//
// No double count. The game's AO multiplies the probe bounce and sky light. So they are already gone in the occluded
// part of the hemisphere. Our light comes only from the sectors the trace finds occluded. It refills that part and
// adds nothing where our visibility is 1. Our visibility replaces the game's screen AO in the game's own occlusion of
// its bounce light (light_patch.h).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <reshade.hpp>

#include "ssil.h"
#include "light.h"
#include "light_patch.h"
#include "log.h"
#include "scene_inject.h"

#include "SSILFinal.h"
#include "SSILSpec.h"
#include "SSILSpatial.h"
#include "SSILTemporal.h"
#include "SSILTrace.h"
#include "SSILTraceDir.h"
#include "SSILDir.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// key, label, tooltip, Game's value, min, max, format, integer, logarithmic, advanced (not shown)
const param_def SSIL_DEFS[SSIL_PARAMS] = {
    {"StrengthDay", "Strength (day)",
     "How strongly nearby surfaces light each other by day. The game uses 0 (off).\n"
     "It fades to the night value at dusk like the sky light. It also takes over the game's screen-space AO\n"
     "in shade.",
     0.0f, 0.0f, 10.0f, "%.2f", false, false, false},
    {"StrengthNight", "Strength (night)",
     "How strongly nearby surfaces light each other at night. The game uses 0 (off).",
     0.0f, 0.0f, 10.0f, "%.2f", false, false, false},
    // The thickness follows the ambient occlusion section: one visibility for the whole hemisphere.
    {"Radius", "Radius", "How far a surface may be to light a spot. Larger costs more GPU time.", 2.0f, 0.25f,
     8.0f, "%.2f m", false, false, false},
    {"Steps", "Steps", "Samples along each direction. More gives steadier light and costs more GPU time.", 12.0f, 2.0f, 64.0f, "%.0f", true,
     false, false},
    {"Directions", "Directions", "Directions each pixel searches. More gives steadier light and costs more GPU time.", 2.0f,
     1.0f, 8.0f, "%.0f", true, false, false},
    {"Scale", "Resolution", nullptr, 0.5f, 0.5f, 1.0f, "%.2f", false, false, true},
    {"History", "History length", nullptr, 16.0f, 1.0f, 64.0f, "%.0f", true, false, true},
    {"Cap", "Brightness cap", nullptr, 32.0f, 0.1f, 1000.0f, "%.1f", false, false, true},
    {"Blend", "History blend", nullptr, 0.05f, 0.01f, 1.0f, "%.2f", false, false, true},
    {"Falloff", "Falloff start", nullptr, 1.0f, 0.0f, 1.0f, "%.2f", false, false, true},
    {"Spread", "Step spread", nullptr, 1.4f, 1.0f, 3.0f, "%.2f", false, false, true},
    {"Facing", "Back-face band", nullptr, 0.1f, 0.0f, 1.0f, "%.2f", false, false, true},
    {"Passes", "Blur passes", nullptr, 2.0f, 0.0f, 3.0f, "%.0f", true, false, true},
    {"MaxPixels", "Max radius",
     "How far each pixel searches on screen, up close. More finds nearby objects that block light. Shade gets"
     " darker near them. It costs a little more GPU time.",
     256.0f, 16.0f, 1024.0f, "%.0f px", false, false, false},
    {"DepthTolerance", "Blur depth tolerance", nullptr, 0.02f, 0.005f, 0.2f, "%.3f", false, false, true},
    {"NormalPower", "Blur normal power", nullptr, 8.0f, 1.0f, 64.0f, "%.0f", false, false, true},
};

// Game is the game's own ambient (strength 0 by day and at night).
const float SSIL_PRESET_VALUES[PRESETS][SSIL_PARAMS] = {
    {0.0f, 0.0f, 2.0f, 12, 2, 0.5f, 16, 32, 0.05f, 1.0f, 1.4f, 0.1f, 2, 256, 0.02f, 8},
    {2.8f, 3.6f, 2.0f, 16, 2, 0.5f, 16, 32, 0.05f, 1.0f, 1.4f, 0.1f, 2, 256, 0.02f, 8},
    {2.3f, 3.0f, 3.0f, 32, 2, 0.5f, 16, 32, 0.05f, 1.0f, 1.4f, 0.1f, 2, 256, 0.02f, 8},
    {2.0f, 2.6f, 4.0f, 48, 2, 0.5f, 16, 32, 0.05f, 1.0f, 1.4f, 0.1f, 2, 256, 0.02f, 8},
};

namespace
{
const uint32_t FLAG_FIRST = 1, FLAG_HALF = 524288, FLAG_SPEC = 33554432;
// The loop gain bound of shaders/ssil.hlsl SSILFinal: our light fed back through the capture is at most this share
// of what was read, per frame. It keeps the light read back below 1 / (1 - g) = 4 times what the scene sends alone.
const float LOOP_GAIN = 0.75f;

float g_values[SSIL_PARAMS];
ssil_ao g_ao;
bool g_on = false;
bool g_started = false;
// The histories start again at the next frame after IL was off. The lobe sums' history starts again when
// specular occlusion comes back on (spec_ran: it ran last frame).
bool g_restart = false;
bool g_spec_ran = false;

scene::texture g_trace, g_history[2], g_length[2], g_ping[2], g_output;
// Specular occlusion: this frame's lobe sums, their running means, the lighting's t12 texture.
scene::texture g_spec_trace, g_spec_history[2], g_spec_output;
float g_spec = 0.0f;       // its strength (0 off)
bool g_spec_live = false;  // the copies carry it (light_set_spec_occ)
// Directional sky light: this frame's (P, Q), their running mean and its length, the lighting's t11 texture.
scene::texture g_dir_trace, g_dir_history[2], g_dir_length[2], g_dir_output;
float g_dir = 0.0f;       // its strength (0 off)
bool g_dir_live = false;  // the copies carry it (light_set_dir_occ)
bool g_dir_ran = false;   // it ran last frame (its history starts again when it comes back on)

// The copies carry the specular occlusion while it runs.
void spec_apply()
{
    const bool live = g_on && g_spec > 0.0f;
    if (live == g_spec_live)
        return;
    g_spec_live = live;
    scene::set_output(2, live ? &g_spec_output : nullptr);
    light_set_spec_occ(live);
}

// The copies carry the directional sky light while it runs.
void dir_apply()
{
    const bool live = g_on && g_dir > 0.0f;
    if (live == g_dir_live)
        return;
    g_dir_live = live;
    scene::set_output(4, live ? &g_dir_output : nullptr);
    light_set_dir_occ(live);
}

uint32_t f2u(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

float v(int i)
{
    return g_values[i];
}

void pass(const scene::frame &f, const scene::shared_set &s)
{
    if (!g_on)
        return;
    const bool half = v(SSIL_SCALE) < 0.75f;
    const uint32_t tw = half ? std::max(f.width / 2, 1u) : f.width, th = half ? std::max(f.height / 2, 1u) : f.height;
    const uint32_t depth_mip = half ? 1 : 0;
    bool fresh = false;
    fresh |= scene::make_texture(g_trace, DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
    for (int i = 0; i < 2; ++i)
    {
        fresh |= scene::make_texture(g_history[i], DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
        fresh |= scene::make_texture(g_length[i], DXGI_FORMAT_R16_FLOAT, tw, th, 1, false);
        scene::make_texture(g_ping[i], DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
    }
    scene::make_texture(g_output, DXGI_FORMAT_R16G16B16A16_FLOAT, f.width, f.height, 1, true);
    scene::set_output(1, &g_output);
    const bool spec = g_spec > 0.0f;
    if (spec)
    {
        fresh |= scene::make_texture(g_spec_trace, DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
        for (int i = 0; i < 2; ++i)
            fresh |= scene::make_texture(g_spec_history[i], DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
        scene::make_texture(g_spec_output, DXGI_FORMAT_R16G16B16A16_FLOAT, f.width, f.height, 1, true);
    }
    const bool dir = g_dir > 0.0f;
    if (dir)
    {
        fresh |= scene::make_texture(g_dir_trace, DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
        for (int i = 0; i < 2; ++i)
        {
            fresh |= scene::make_texture(g_dir_history[i], DXGI_FORMAT_R16G16B16A16_FLOAT, tw, th, 1, false);
            fresh |= scene::make_texture(g_dir_length[i], DXGI_FORMAT_R16_FLOAT, tw, th, 1, false);
        }
        scene::make_texture(g_dir_output, DXGI_FORMAT_R16G16B16A16_FLOAT, f.width, f.height, 1, true);
    }

    scene::frame fr = f;
    if (fresh || g_restart)
        fr.flags |= FLAG_FIRST;
    g_restart = false;
    // The lobe sums' history is stale when specular occlusion comes back on.
    const uint32_t spec_first = spec && !g_spec_ran ? FLAG_FIRST : 0;
    g_spec_ran = spec;
    const uint32_t dir_first = dir && !g_dir_ran ? FLAG_FIRST : 0;
    g_dir_ran = dir;
    using scene::view;
    const uint32_t slices = uint32_t(v(SSIL_SLICES)), steps = uint32_t(v(SSIL_STEPS));
    // Foliage thickness: the share in P2.z (0 off), with the G-buffer albedo at t5.
    const bool foliage = g_ao.foliage < 1.0f && scene::has_input(scene::INPUT_ALBEDO);
    uint32_t c[16] = {tw, th, f.width, f.height, f2u(v(SSIL_RADIUS)), f2u(g_ao.thickness), f2u(v(SSIL_FALLOFF)),
                      f2u(v(SSIL_SPREAD)), uint32_t(fr.run), fr.flags | (spec ? FLAG_SPEC : 0),
                      foliage ? f2u(g_ao.foliage) : 0u,
                      slices | steps << 16 | depth_mip << 24, f2u(v(SSIL_CAP)), f2u(v(SSIL_FACING)),
                      f2u(v(SSIL_MAX_PIXELS)), f2u(g_ao.per_distance)};
    const uint32_t gx = (tw + 7) / 8, gy = (th + 7) / 8;
    ID3D12PipelineState *const trace = dir ? scene::pipeline(SSILTraceDir, sizeof(SSILTraceDir))
                                           : scene::pipeline(SSILTrace, sizeof(SSILTrace));
    scene::dispatch(fr, trace,
                    {view::of(*s.depth_now), view::of(*s.normals), view::of(*s.capture), view::of(*s.motion), view(),
                     foliage ? view::from(scene::INPUT_ALBEDO) : view()},
                    {view::of(g_trace, 0), view(), view(), dir ? view::of(g_dir_trace, 0) : view(), view(),
                     spec ? view::of(g_spec_trace, 0) : view()},
                    c, gx, gy);
    if (dir)
    {
        // The running mean of (P, Q) and its length (shaders/ssil.hlsl SSILDir, P2.w 0).
        uint32_t a[16] = {tw, th, f.width, f.height, 0, f2u(v(SSIL_HISTORY)), 0, 0, uint32_t(fr.run),
                          fr.flags | dir_first, depth_mip, 0};
        scene::dispatch(fr, scene::pipeline(SSILDir, sizeof(SSILDir)),
                        {view::of(g_dir_trace), view::of(*s.depth_now), view(), view::of(*s.motion),
                         view::of(g_dir_history[(fr.run + 1) & 1]), view::of(g_dir_length[(fr.run + 1) & 1]),
                         view::of(*s.depth_before)},
                        {view::of(g_dir_history[fr.run & 1], 0), view(), view::of(g_dir_length[fr.run & 1], 0)}, a,
                        gx, gy);
    }
    if (spec)
    {
        // The lobe sums' running means (shaders/ssil.hlsl SSILSpec, P2.w 0).
        uint32_t a[16] = {tw, th, f.width, f.height, 0, f2u(v(SSIL_HISTORY)), 0, 0, uint32_t(fr.run),
                          fr.flags | spec_first, depth_mip, 0};
        scene::dispatch(fr, scene::pipeline(SSILSpec, sizeof(SSILSpec)),
                        {view::of(g_spec_trace), view::of(*s.depth_now), view(), view::of(*s.motion),
                         view::of(g_spec_history[(fr.run + 1) & 1]), view(), view::of(*s.depth_before)},
                        {view::of(g_spec_history[fr.run & 1], 0)}, a, gx, gy);
    }

    // Our own accumulation without a history clamp (shaders/ssil.hlsl SSILTemporal). A clamp to this frame's
    // neighbors pulls sparse bright history to 0.
    scene::texture &now = g_history[fr.run & 1], &before = g_history[(fr.run + 1) & 1];
    scene::texture &len_now = g_length[fr.run & 1], &len_before = g_length[(fr.run + 1) & 1];
    {
        uint32_t t[16] = {tw, th, f.width, f.height, f2u(v(SSIL_BLEND)), f2u(v(SSIL_HISTORY)), 0, 0, uint32_t(fr.run),
                          fr.flags, depth_mip};
        scene::dispatch(fr, scene::pipeline(SSILTemporal, sizeof(SSILTemporal)),
                        {view::of(g_trace), view::of(*s.depth_now), view(), view::of(*s.motion), view::of(before),
                         view::of(len_before), view::of(*s.depth_before)},
                        {view::of(now, 0), view(), view::of(len_now, 0)}, t, gx, gy);
    }

    scene::texture *src = &now;
    for (int i = 0; i < int(v(SSIL_PASSES)); ++i)
    {
        scene::texture &dst = g_ping[i & 1];
        uint32_t p[16] = {tw, th, f.width, f.height, f2u(float(1 << i)), f2u(v(SSIL_DEPTH_TOLERANCE)),
                          f2u(v(SSIL_NORMAL_POWER)), 0, uint32_t(fr.run), fr.flags, depth_mip};
        scene::dispatch(fr, scene::pipeline(SSILSpatial, sizeof(SSILSpatial)),
                        {view::of(*src), view::of(*s.depth_now), view::of(*s.normals)}, {view::of(dst, 0)}, p, gx, gy);
        src = &dst;
    }

    // The larger strength. The lighting scales it to the day and night values (ssil_set).
    const float strength = std::max(v(SSIL_STRENGTH), v(SSIL_STRENGTH_NIGHT));
    uint32_t u[16] = {f.width, f.height, tw, th, f2u(strength), 0, 0, 0, uint32_t(fr.run),
                      fr.flags | (half ? FLAG_HALF : 0), 0, 0, f2u(LOOP_GAIN), f2u(g_ao.min_visibility)};
    scene::dispatch(fr, scene::pipeline(SSILFinal, sizeof(SSILFinal)),
                    {view::of(*src), view::of(*s.depth_now), view::of(*s.normals), view::from(scene::INPUT_ALBEDO)},
                    {view::of(g_output, 0)}, u,
                    (f.width + 7) / 8, (f.height + 7) / 8);
    if (spec)
    {
        // The lighting's t12 texture (SSILSpec, P2.w 1).
        uint32_t k[16] = {f.width, f.height, tw, th, f2u(g_spec), 0, 0, 0, uint32_t(fr.run),
                          fr.flags | (half ? FLAG_HALF : 0), 0, 1};
        scene::dispatch(fr, scene::pipeline(SSILSpec, sizeof(SSILSpec)),
                        {view::of(g_spec_history[fr.run & 1]), view::of(*s.depth_now), view::of(*s.normals)},
                        {view::of(g_spec_output, 0)}, k, (f.width + 7) / 8, (f.height + 7) / 8);
    }
    if (dir)
    {
        // The lighting's t11 texture (SSILDir, P2.w 1).
        uint32_t k[16] = {f.width, f.height, tw, th, f2u(g_dir), 0, 0, 0, uint32_t(fr.run),
                          fr.flags | (half ? FLAG_HALF : 0), 0, 1};
        scene::dispatch(fr, scene::pipeline(SSILDir, sizeof(SSILDir)),
                        {view::of(g_dir_history[fr.run & 1]), view::of(*s.depth_now), view::of(*s.normals)},
                        {view::of(g_dir_output, 0)}, k, (f.width + 7) / 8, (f.height + 7) / 8);
    }
}

void turn(bool on)
{
    if (on == g_on)
        return;
    g_on = on;
    g_restart = on;
    g_spec_ran = false;
    g_dir_ran = false;
    scene::set_output(1, on ? &g_output : nullptr);
    light_set_ssil(on ? LIGHT_SSIL_REGISTER : 0);
    spec_apply();
    dir_apply();
    scene::enable_for(scene::USER_SSIL, on);
    dd_log(reshade::log::level::info, on ? "Indirect lighting: on" : "Indirect lighting: off");
}

// Textures of a pass that has been off a while go (scene::drop_texture). Its next run starts without history anyway.
scene::idle_count g_idle_all, g_idle_spec, g_idle_dir;
void idle(uint64_t)
{
    if (g_idle_all.step(!g_on))
        for (scene::texture *t : {&g_trace, &g_history[0], &g_history[1], &g_length[0], &g_length[1], &g_ping[0],
                                  &g_ping[1], &g_output})
            scene::drop_texture(*t);
    if (g_idle_spec.step(!g_on || g_spec <= 0.0f))
        for (scene::texture *t : {&g_spec_trace, &g_spec_history[0], &g_spec_history[1], &g_spec_output})
            scene::drop_texture(*t);
    if (g_idle_dir.step(!g_on || g_dir <= 0.0f))
        for (scene::texture *t : {&g_dir_trace, &g_dir_history[0], &g_dir_history[1], &g_dir_length[0],
                                  &g_dir_length[1], &g_dir_output})
            scene::drop_texture(*t);
}
} // namespace

void ssil_set(const float values[SSIL_PARAMS], const ssil_ao &ao)
{
    for (int i = 0; i < SSIL_PARAMS; ++i)
    {
        g_values[i] = std::clamp(values[i], SSIL_DEFS[i].min, SSIL_DEFS[i].max);
        if (SSIL_DEFS[i].integer)
            g_values[i] = std::round(g_values[i]);
    }
    g_values[SSIL_SCALE] = g_values[SSIL_SCALE] < 0.75f ? 0.5f : 1.0f;
    g_ao.thickness = std::clamp(ao.thickness, 0.01f, 2.0f);
    g_ao.per_distance = std::clamp(ao.per_distance, 0.0f, 4.0f);
    g_ao.foliage = std::clamp(ao.foliage, 0.1f, 1.0f);
    g_ao.min_visibility = std::clamp(ao.min_visibility, 0.0f, 1.0f);
    // The final pass writes ours at the larger strength. The lighting scales it by day / max and night / max, blended
    // with the sky light's own day weight. Equal strengths leave the lighting's copy as it was.
    const float day = g_values[SSIL_STRENGTH], night = g_values[SSIL_STRENGTH_NIGHT], top = std::max(day, night);
    light_set_ssil_scale(top > 0.0f ? day / top : 1.0f, top > 0.0f ? night / top : 1.0f);
    if (g_started)
        turn(top > 0.0f);
}

void ssil_set_spec(float strength)
{
    g_spec = std::clamp(strength, 0.0f, 1.0f);
    if (g_started)
        spec_apply();
}

void ssil_set_dir(float strength)
{
    g_dir = std::clamp(strength, 0.0f, 1.0f);
    if (g_started)
        dir_apply();
}

void ssil_start()
{
    g_started = true;
    turn(g_values[SSIL_STRENGTH] > 0.0f || g_values[SSIL_STRENGTH_NIGHT] > 0.0f);
    spec_apply();
    dir_apply();
}

void ssil_register()
{
    scene::add_pass(pass);
    scene::add_idle(idle);
}
