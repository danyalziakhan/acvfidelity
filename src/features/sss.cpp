// Screen-space sun shadows. The shaders are in shaders/sss.hlsl and shaders/sss_list.hlsli. SSSContact and the
// dispatch list derive from Bend Studio's screen-space shadows, Apache 2.0. The notice is in sss.hlsl. Per frame,
// after the scene hook's shared passes:
//   prep (clears the contact texture, the list in one thread) -> contact (Bend, one flat grid of sss_wave_bound
//   waves) -> final (distant shadows, fades, strengths, min -> the occlusion the lighting reads at space-2 t4).
//
// The pass runs on the game's thread inside the hook's lock, under SEH. A fault is logged at the next present and
// switches the shadows off. Without the sun's constants (b0 space 3 of the lighting) the passes still run and write no
// occlusion.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <reshade.hpp>

#include "sss.h"
#include "light.h"
#include "light_patch.h"
#include "log.h"
#include "scene_inject.h"
#include "sss_bound.h"

#include "SSSContact.h"
#include "SSSFinal.h"
#include "SSSPrep.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

// key, label, tooltip, Game's value, min, max, format, integer, logarithmic, advanced (not shown)
const param_def SSS_DEFS[SSS_PARAMS] = {
    {"ContactShadows", "Contact shadows",
     "Short sun shadows where things touch and on small details the game's shadows miss.\n"
     "The game uses 0 (off).",
     0.0f, 0.0f, 1.0f, "%.2f", false, false, false},
    {"DistantShadows", "Distant shadows",
     "Sun shadows of distant trees, buildings and terrain.\n"
     "The game uses 0 (off).",
     0.0f, 0.0f, 1.0f, "%.2f", false, false, false},
    {"ContactLength", "Contact length", "How far contact shadows reach, in pixels. Longer costs more GPU time.", 60.0f, 16.0f,
     128.0f, "%.0f px", true, false, false},
    {"ContactThickness", "Contact thickness", nullptr, 0.005f, 0.0005f, 0.1f, "%.4f", false, true, true},
    {"ContactEdgeThreshold", "Contact edge threshold", nullptr, 0.02f, 0.001f, 0.5f, "%.3f", false, false, true},
    {"ContactContrast", "Contact contrast", nullptr, 4.0f, 1.0f, 16.0f, "%.1f", false, false, true},
    {"DistantStart", "Distant start",
     "Distant shadows fade in from here and are full at twice this distance.\n"
     "Nearer, the game's own shadows stay as they are.",
     30.0f, 1.0f, 500.0f, "%.0f m", false, true, false},
    {"DistantEnd", "Distant end", nullptr, 4000.0f, 50.0f, 20000.0f, "%.0f m", false, false, true},
    {"DistantReach", "Distant reach", nullptr, 0.1f, 0.01f, 1.0f, "%.3f", false, false, true},
    {"DistantReachCap", "Distant reach cap", nullptr, 80.0f, 1.0f, 500.0f, "%.0f m", false, false, true},
    {"DistantSteps", "Distant steps", nullptr, 16.0f, 4.0f, 64.0f, "%.0f", true, false, true},
    {"DistantBaseThickness", "Distant base thickness", nullptr, 1.0f, 0.05f, 50.0f, "%.2f m", false, false, true},
    {"DistantThickness", "Distant thickness",
     "How deep distant things are taken to be, per meter of their distance.\n"
     "Higher finds more shadow but also casts it behind thin things.",
     0.02f, 0.001f, 0.1f, "%.3f", false, true, false},
    {"DistantBias", "Distant bias", nullptr, 0.003f, 0.0f, 0.05f, "%.4f", false, false, true},
};

// Game is off, with contact length 60 px, distant start 30 m and distant thickness 0.02. Fidelity I-III use contact
// length 32, 60 and 128 px, distant shadows from 60 m and distant thickness 0.01. The other values are the same in
// all four.
const float SSS_PRESET_VALUES[PRESETS][SSS_PARAMS] = {
    {0.0f, 0.0f, 60, 0.005f, 0.02f, 4.0f, 30.0f, 4000.0f, 0.1f, 80.0f, 16, 1.0f, 0.02f, 0.003f},
    {1.0f, 1.0f, 32, 0.005f, 0.02f, 4.0f, 60.0f, 4000.0f, 0.1f, 80.0f, 16, 1.0f, 0.015f, 0.003f},
    {1.0f, 1.0f, 60, 0.005f, 0.02f, 4.0f, 60.0f, 4000.0f, 0.1f, 80.0f, 16, 1.0f, 0.015f, 0.003f},
    {1.0f, 1.0f, 128, 0.005f, 0.02f, 4.0f, 60.0f, 4000.0f, 0.1f, 80.0f, 16, 1.0f, 0.015f, 0.003f},
};

namespace
{
// shaders/sss.hlsl
const uint32_t FLAG_LIGHT = 1, FLAG_CONTACT = 2, FLAG_FAR = 4, FLAG_JITTER = 16, FLAG_MASK = 4096;
const uint32_t LIST_TEXELS = 84;
// Contact shadows from the camera on, fading out over the last fifth before 400 m.
const float CONTACT_START = 0.0f, CONTACT_END = 400.0f;

float g_values[SSS_PARAMS];
bool g_on = false;
bool g_started = false;

scene::texture g_list, g_contact, g_occlusion;
std::atomic<DWORD> g_fault{0};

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

ID3D12PipelineState *shader(const void *code, size_t size)
{
    return scene::pipeline(code, size);
}

void pass_body(const scene::frame &f, const scene::shared_set &s)
{
    if (f.list == nullptr || f.width == 0 || f.height == 0 || f.width > 16384 || f.height > 16384)
        return;
    const uint32_t w = f.width, h = f.height;
    scene::make_texture(g_list, DXGI_FORMAT_R32_UINT, LIST_TEXELS, 1, 1, false);
    scene::make_texture(g_contact, DXGI_FORMAT_R32_UINT, w, h, 1, false);
    scene::make_texture(g_occlusion, DXGI_FORMAT_R8_UNORM, w, h, 1, true);
    if (g_list.res == nullptr || g_contact.res == nullptr || g_occlusion.res == nullptr)
        return;
    const bool light = scene::has_light_constants();
    const uint32_t flags = (light ? FLAG_LIGHT : 0) | (v(SSS_CONTACT) > 0.0f ? FLAG_CONTACT : 0) |
                           (v(SSS_DISTANT) > 0.0f ? FLAG_FAR : 0) | FLAG_JITTER |
                           (scene::has_input(scene::INPUT_AO) ? FLAG_MASK : 0);
    const uint32_t bound = uint32_t(sss_wave_bound(int(w), int(h)));
    using scene::view;
    {
        uint32_t k[16] = {w, h, bound, 0, f2u(v(SSS_CONTACT)), f2u(v(SSS_DISTANT)), 0, 0, uint32_t(f.run), flags, 0, 0,
                          f2u(CONTACT_START), f2u(CONTACT_END)};
        scene::dispatch(f, shader(SSSPrep, sizeof(SSSPrep)), {}, {view::of(g_list, 0), view::of(g_contact, 0)}, k,
                        (w + 7) / 8, (h + 7) / 8);
    }
    if ((flags & FLAG_CONTACT) != 0 && light)
    {
        const uint32_t samples = uint32_t(std::clamp(v(SSS_CONTACT_LENGTH), 16.0f, 128.0f)) & ~3u;
        uint32_t k[16] = {w, h, bound, samples, f2u(v(SSS_CONTACT_THICKNESS)), f2u(v(SSS_CONTACT_EDGE)),
                          f2u(v(SSS_CONTACT_CONTRAST)), 0, uint32_t(f.run), flags, 0, 0, f2u(CONTACT_START),
                          f2u(CONTACT_END)};
        scene::dispatch(f, shader(SSSContact, sizeof(SSSContact)),
                        {view::of(*s.pyramid, 0), view(), view::of(*s.depth_now), view(), view(), view::of(g_list),
                         view::from(scene::INPUT_AO)},
                        {view::of(g_contact, 0)}, k, 64, bound);
    }
    {
        uint32_t k[16] = {w,
                          h,
                          0,
                          f2u(v(SSS_DISTANT_END)),
                          f2u(v(SSS_DISTANT_REACH)),
                          f2u(v(SSS_DISTANT_REACH_CAP)),
                          f2u(v(SSS_DISTANT_BASE_THICKNESS)),
                          f2u(v(SSS_DISTANT_THICKNESS)),
                          uint32_t(f.run),
                          flags,
                          uint32_t(v(SSS_DISTANT_STEPS)),
                          0,
                          f2u(v(SSS_DISTANT_START)),
                          f2u(v(SSS_DISTANT_BIAS)),
                          0,
                          0};
        scene::dispatch(f, shader(SSSFinal, sizeof(SSSFinal)),
                        {view::of(g_contact), view::of(*s.normals), view::of(*s.depth_now), view(), view(),
                         view::of(g_list), view::from(scene::INPUT_AO)},
                        {view::of(g_occlusion, 0)}, k, (w + 7) / 8, (h + 7) / 8);
    }
}

int fault_filter(DWORD code)
{
    g_fault = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

void pass_guarded(const scene::frame &f, const scene::shared_set &s)
{
    __try
    {
        pass_body(f, s);
    }
    __except (fault_filter(GetExceptionCode()))
    {
    }
}

void pass(const scene::frame &f, const scene::shared_set &s)
{
    if (!g_on || g_fault.load() != 0)
        return;
    pass_guarded(f, s);
}

void turn(bool on)
{
    if (on == g_on)
        return;
    g_on = on;
    scene::set_output(3, on ? &g_occlusion : nullptr);
    light_set_sss(on ? LIGHT_SSS_REGISTER : 0);
    scene::enable_for(scene::USER_SSS, on);
    dd_log(reshade::log::level::info, on ? "Screen-space shadows: on" : "Screen-space shadows: off");
}

// Textures of a pass that has been off a while go (scene::drop_texture). They hold no history.
scene::idle_count g_idle_all;
void idle(uint64_t)
{
    if (g_idle_all.step(!g_on))
        for (scene::texture *t : {&g_list, &g_contact, &g_occlusion})
            scene::drop_texture(*t);
}

bool wanted()
{
    return g_fault.load() == 0 && (v(SSS_CONTACT) > 0.0f || v(SSS_DISTANT) > 0.0f);
}
} // namespace

const char *sss_inactive_note(int param, const float values[SSS_PARAMS])
{
    if (param == SSS_CONTACT_LENGTH && values[SSS_CONTACT] <= 0.0f)
        return "Needs Contact shadows above 0.";
    if ((param == SSS_DISTANT_START || param == SSS_DISTANT_THICKNESS) && values[SSS_DISTANT] <= 0.0f)
        return "Needs Distant shadows above 0.";
    return nullptr;
}

void sss_set(const float values[SSS_PARAMS])
{
    for (int i = 0; i < SSS_PARAMS; ++i)
    {
        g_values[i] = std::clamp(values[i], SSS_DEFS[i].min, SSS_DEFS[i].max);
        if (SSS_DEFS[i].integer)
            g_values[i] = std::round(g_values[i]);
    }
    if (g_started)
        turn(wanted());
}

void sss_start()
{
    g_started = true;
    turn(wanted());
}

void sss_register()
{
    scene::add_pass(pass);
    scene::add_idle(idle);
}

void sss_present()
{
    if (!g_on)
        return;
    if (const DWORD code = g_fault.load(); code != 0)
    {
        char text[160];
        snprintf(text, sizeof(text), "Screen-space shadows: exception 0x%08lX in the pass. Turned them off",
                 static_cast<unsigned long>(code));
        dd_log(reshade::log::level::error, text);
        turn(false);
    }
}
