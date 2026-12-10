#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "lod_control.h"

#include <reshade.hpp>

#include "lod.h"
#include "grass.h"
#include "lod_hook.h"
#include "lod_lists.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace
{
// The game's own category for each of ours.
const int GAME_CATEGORY[LOD_CATEGORIES] = {0, 1, 2};

// A frame this long means a load, a fast travel or a time skip.
const double LONG_FRAME = 0.2;
// How close a long frame and the game pausing its own detail must be to count as a load. In seconds.
const double LOAD_WINDOW = 1.0;
// The camera moving faster than this is a jump, not travel. In meters a second. A galloping horse is about 15.
const float CAMERA_JUMP = 1000.0f;
// The game's values stay this long after the last sign of a load.
const double HOLD = 1.0;
// How fast detail rises, in distance multiplier a second. Clutter 1.0x to 5.0x takes about 1.3 seconds.
const float RISE = 3.0f;
// Grass rises at the same rate.
const float GRASS_RISE = 3.0f;

// Fields of the game's LOD object (see lod_hook.h).
const unsigned SECOND_DISTANCE = 0x74D4;
const unsigned CAMERA_SPEED = 0x74DC;
const unsigned CAMERA_HEIGHT = 0x88;

// In the air. During a raven flight high above the ground, clutter and grass stay at AIR_CAP at most. Higher
// values there break geometry. A raven boost climbs faster than AIR_CLIMB. A horse jump or a downhill gallop climbs
// slower.
const double AIR_CLIMB = 6.0, AIR_HOLD = 30.0, AIR_HEIGHT = 50.0;
// A raven flight is a climb of AIR_CLIMB held this long. It latches the take-off height. The camera stays in the
// air for at least AIR_HOLD seconds after the last such climb and until it is back within AIR_HEIGHT of the
// take-off, however long it stays up.
const double AIR_LATCH = 3.0;
const int AIR_WINDOW = 120;
// A camera cut moves the height faster than any flight can, such as when the raven is called back.
const double CUT_SPEED = 50.0;
const double AIR_SAMPLE = 0.25;
// Detail, objects, clutter, foliage, grass. Only clutter and grass are capped. A setting at or below the cap is not
// changed.
const int CAPPED = 2 + LOD_CATEGORIES;
const bool AIR_CAPPED[CAPPED] = {false, false, true, false, true};
const float AIR_CAP = 3.0f;
// Seconds for the values to fade from the settings down to the cap when a flight starts.
const float AIR_FADE = 6.0f;
// After landing the cap holds this long. Then the values climb back over AIR_RESTORE seconds. Grass climbs over as
// many again.
const double AIR_LANDED = 10.0;
const float AIR_RESTORE = 25.0f;
const float NO_CEILING = 1000.0f;

float g_target_distance = 1.0f;
float g_target[LOD_CATEGORIES] = {1.0f, 1.0f, 1.0f};
float g_distance = 1.0f; // applied now
float g_applied[LOD_CATEGORIES] = {1.0f, 1.0f, 1.0f};
float g_written = 1.0f; // the factor in the game's code
float g_target_grass = 1.0f;
float g_grass = 1.0f;     // applied now
bool g_grass_found = true; // last result, for one log line per change
bool g_started = false;
bool g_hooked = false;
bool g_paused = true;
bool g_frozen = false; // the game paused its own detail outside a load: values held
double g_hold_until = 0.0;
double g_last = 0.0;
double g_long_at = -1.0;         // a long frame not yet known to be a load
double g_game_paused_at = -100.0; // the last frame the game paused its own detail
// When the applied values started moving toward new targets, or 0 while they match them.
double g_rise_started = 0.0;

// The most each value may be now: detail, the three categories, grass.
float g_ceiling[CAPPED] = {NO_CEILING, NO_CEILING, NO_CEILING, NO_CEILING, NO_CEILING};
struct height_sample
{
    double t;
    float height;
    bool ok;
};
// Four seconds of samples.
const int SAMPLES = 16;
height_sample g_samples[SAMPLES] = {};
int g_sample_count = 0, g_sample_at = 0;
double g_next_sample = 0.0;
// The lowest camera height of each of the last AIR_WINDOW seconds.
float g_low[AIR_WINDOW] = {};
int g_low_count = 0, g_low_at = 0;
double g_low_second = -1.0;
double g_air_until = -1.0, g_climb_since = -1.0, g_landed = -1.0;
bool g_latched = false, g_air = false, g_air_logged = false;
float g_takeoff = 0.0f;

double now_seconds()
{
    static LARGE_INTEGER frequency = {};
    if (frequency.QuadPart == 0)
        QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return double(counter.QuadPart) / double(frequency.QuadPart);
}

// Toward a target. Down to the game's values at once, up at the rise rate.
float approach(float current, float target, float step)
{
    if (target <= current)
        return target;
    return std::min(target, current + step);
}

void air_reset()
{
    g_sample_count = 0;
    g_low_count = 0;
    g_low_second = -1.0;
    g_air_until = -1.0;
    g_climb_since = -1.0;
    g_latched = false;
    g_air = false;
    // The ceilings stay. They hold AIR_LANDED seconds and climb back as after a landing.
}

float lowest_height()
{
    float lowest = g_low[g_low_at];
    for (int i = 1; i < g_low_count; ++i)
        lowest = std::min(lowest, g_low[(g_low_at - i + AIR_WINDOW) % AIR_WINDOW]);
    return lowest;
}

// One height read: whether the camera is in the air.
void air_sample(double now)
{
    height_sample s = {now, 0.0f, false};
    s.ok = lod_hook_read(CAMERA_HEIGHT, s.height) && std::isfinite(s.height);
    g_samples[g_sample_at] = s;
    g_sample_at = (g_sample_at + 1) % SAMPLES;
    g_sample_count = std::min(g_sample_count + 1, SAMPLES);
    if (!s.ok)
        return;
    const double second = std::floor(now);
    if (second != g_low_second)
    {
        g_low_second = second;
        g_low_at = (g_low_at + 1) % AIR_WINDOW;
        g_low_count = std::min(g_low_count + 1, AIR_WINDOW);
        g_low[g_low_at] = s.height;
    }
    else
        g_low[g_low_at] = std::min(g_low[g_low_at], s.height);
    // The newest sample at least `age` seconds old, or null.
    const auto older = [&](double age) -> const height_sample * {
        for (int i = 1; i < g_sample_count; ++i)
        {
            const height_sample &p = g_samples[(g_sample_at - 1 - i + 2 * SAMPLES) % SAMPLES];
            if (now - p.t >= age)
                return &p;
        }
        return nullptr;
    };
    if (const height_sample *p = older(1.0);
        p != nullptr && p->ok && std::fabs(s.height - p->height) / (now - p->t) >= CUT_SPEED)
    {
        // A camera cut. A flight is over and the heights start again.
        air_reset();
        return;
    }
    // The climb over three seconds. The camera swinging around Eivor while riding goes up 8 m/s for a second and
    // back down. A raven boost keeps rising.
    if (const height_sample *p = older(3.0); p != nullptr && p->ok)
    {
        const double climb = (s.height - p->height) / (now - p->t);
        if (climb >= AIR_CLIMB)
        {
            g_air_until = now + AIR_HOLD;
            if (g_climb_since < 0.0)
                g_climb_since = now;
            if (!g_latched && now - g_climb_since >= AIR_LATCH && g_low_count > 0)
            {
                g_latched = true;
                g_takeoff = lowest_height();
            }
        }
        else
            g_climb_since = -1.0;
    }
    if (g_latched && s.height - g_takeoff < AIR_HEIGHT && now >= g_air_until)
        g_latched = false;
    g_air = g_latched;
}

// Once a frame outside loads, the map and menus. In the air clutter and grass fade down to the cap and stay there.
// After landing they climb back to the settings.
void air_frame(double now, double frame, const float applied[CAPPED], const float target[CAPPED])
{
    if (!g_hooked)
        return;
    const float dt = float(std::min(frame, 0.1));
    if (now >= g_next_sample)
    {
        g_next_sample = now + AIR_SAMPLE;
        air_sample(now);
    }
    if (g_air)
    {
        g_landed = -1.0;
        for (int k = 0; k < CAPPED; ++k)
        {
            if (!AIR_CAPPED[k])
                continue;
            const float cap = std::min(AIR_CAP, std::max(target[k], 1.0f));
            const float now_k = std::min(g_ceiling[k], std::max(applied[k], 1.0f));
            g_ceiling[k] = now_k > cap ? std::max(cap, now_k - std::max(target[k] - cap, 0.05f) / AIR_FADE * dt) : now_k;
        }
    }
    else
    {
        bool limited = false;
        for (int k = 0; k < CAPPED; ++k)
            limited |= g_ceiling[k] < NO_CEILING;
        if (limited && g_landed < 0.0)
            g_landed = now;
        if (limited && now - g_landed >= AIR_LANDED)
        {
            // Clutter first. Grass last: it adds the most new objects.
            bool others = false;
            for (int k = 0; k < CAPPED - 1; ++k)
                if (g_ceiling[k] < NO_CEILING)
                {
                    others = true;
                    g_ceiling[k] += std::max(target[k] - 1.0f, 0.05f) / AIR_RESTORE * dt;
                    if (g_ceiling[k] >= target[k])
                        g_ceiling[k] = NO_CEILING;
                }
            const int grass = CAPPED - 1;
            if (!others && g_ceiling[grass] < NO_CEILING)
            {
                g_ceiling[grass] += std::max(target[grass] - 1.0f, 0.05f) / AIR_RESTORE * dt;
                if (g_ceiling[grass] >= target[grass])
                    g_ceiling[grass] = NO_CEILING;
            }
        }
    }
    if (g_air != g_air_logged)
    {
        g_air_logged = g_air;
        dd_log(reshade::log::level::info, g_air ? "LOD: raven flight. Clutter and grass at 3.0 at most"
                                                : "LOD: the raven flight is over. Clutter and grass climb back after 10 s");
    }
}

#ifdef ACVF_DEBUG
#define LOAD_NOTE(text) dd_log(reshade::log::level::info, text)
#else
#define LOAD_NOTE(text) ((void)0)
#endif
// A long frame alone is a stall, not a load: the raven high over dense land stalls without loading anything. It
// counts as a load when the game pauses its own detail within LOAD_WINDOW of it. The game does that during loads.
const char *load_sign(double now, double frame, float speed, bool game_paused)
{
    if (g_hooked && speed > CAMERA_JUMP)
        return "a camera jump";
    if (game_paused)
        g_game_paused_at = now;
    if (frame > LONG_FRAME)
    {
        if (!g_hooked || now - g_game_paused_at <= LOAD_WINDOW)
            return "a long frame";
        g_long_at = now;
        LOAD_NOTE("LOD: a long frame without a load sign, waiting");
        return nullptr;
    }
    if (g_long_at >= 0.0)
    {
        if (game_paused)
        {
            g_long_at = -1.0;
            return "a long frame";
        }
        if (now - g_long_at > LOAD_WINDOW)
        {
            g_long_at = -1.0;
            LOAD_NOTE("LOD: the long frame was a stall. Detail kept");
        }
    }
    return nullptr;
}
} // namespace

void lod_control_set(float distance, const float categories[LOD_CATEGORIES], float grass)
{
    g_target_distance = distance;
    g_target_grass = grass;
    for (int k = 0; k < LOD_CATEGORIES; ++k)
        g_target[k] = categories[k];
}

namespace
{
void update_values(double now, double frame);
void write_values();
} // namespace

void lod_control_frame()
{
    if (!lod_found() && !lod_find())
        return;
    const double now = now_seconds();
    if (!g_started)
    {
        g_started = true;
        g_hooked = lod_hook_install();
        dd_log(g_hooked ? reshade::log::level::info : reshade::log::level::warning,
               g_hooked ? "LOD: per-category distances active" : lod_hook_status());
        g_last = now;
        g_hold_until = now + HOLD; // the game is usually still loading
    }
    const double frame = now - g_last;
    g_last = now;

    float second = -1.0f, speed = 0.0f;
    if (g_hooked)
    {
        lod_hook_read(SECOND_DISTANCE, second);
        lod_hook_read(CAMERA_SPEED, speed);
    }
    // The game zeroes its second distance in the map, in menus and during loads. In the map and menus the values
    // stay where they are. Dropping them there makes detail rise again on return. That shows as pop-in. A load gets
    // the game's own values.
    const bool game_paused = g_hooked && second == 0.0f;
    const char *load = load_sign(now, frame, speed, game_paused);
    if (const char *sign = load)
    {
        g_hold_until = now + HOLD;
        if (!g_paused)
        {
            g_paused = true;
            air_reset();
            char text[128];
            snprintf(text, sizeof(text), "LOD: %s, back to the game's own detail for now", sign);
            dd_log(reshade::log::level::info, text);
        }
    }
    // Detail above the game's waits until the pass capacity is decided (lod_lists.h): the game's own until then.
    else if (g_paused && (game_paused || !lod_lists_pass_ready()))
        g_hold_until = now + HOLD;
    else if (g_paused && now >= g_hold_until)
    {
        g_paused = false;
        dd_log(reshade::log::level::info, "LOD: loading over. Detail rising back to the settings");
    }
    if (game_paused != g_frozen)
    {
        g_frozen = game_paused;
        // The map's opening camera is high above the world. Its heights don't count.
        air_reset();
        if (!g_paused)
            dd_log(reshade::log::level::info, g_frozen ? "LOD: the game paused its own detail (map or menu). "
                                                         "Values held as they are"
                                                       : "LOD: the game's own detail resumed");
    }
    if (!g_paused && !g_frozen)
    {
        const float applied[CAPPED] = {g_distance, g_applied[0], g_applied[1], g_applied[2], g_grass};
        const float target[CAPPED] = {g_target_distance, g_target[0], g_target[1], g_target[2], g_target_grass};
        air_frame(now, frame, applied, target);
    }
    // Held as they are while the game pauses its detail outside a load. They are still written below.
    bool update = !g_frozen || g_paused;
    if (update)
        update_values(now, frame);
    write_values();
    // The object records' own memory follows the settings, not the applied values. A load drops the applied values
    // to the game's for about a second. Following them would free and make again the 12 buffers at every load.
    bool above = g_distance > 1.0f || g_grass > 1.0f || g_target_distance > 1.0f || g_target_grass > 1.0f;
    for (int k = 0; k < LOD_CATEGORIES; ++k)
        above |= g_applied[k] > 1.0f || g_target[k] > 1.0f;
    lod_lists_own_memory(above);
}

namespace
{
void update_values(double now, double frame)
{
    const bool low = g_paused;
    const float step = RISE * float(std::min(frame, 0.1));
    // The settings, capped in the air. The ceilings move gradually. So the values follow gradually.
    const float target_distance = std::max(1.0f, std::min(g_target_distance, g_ceiling[0]));
    float target[LOD_CATEGORIES];
    for (int k = 0; k < LOD_CATEGORIES; ++k)
        target[k] = std::max(1.0f, std::min(g_target[k], g_ceiling[1 + k]));
    const float target_grass = std::max(1.0f, std::min(g_target_grass, g_ceiling[CAPPED - 1]));
    g_distance = approach(g_distance, low ? 1.0f : target_distance, step);
    for (int k = 0; k < LOD_CATEGORIES; ++k)
        g_applied[k] = approach(g_applied[k], low ? 1.0f : target[k], step);

    bool others = std::fabs(g_distance - target_distance) < 0.001f;
    for (int k = 0; k < LOD_CATEGORIES; ++k)
        others &= std::fabs(g_applied[k] - target[k]) < 0.001f;
    // Grass goes back to 1.0 at once for a load. Otherwise it rises at GRASS_RISE and drops at once.
    if (low)
        g_grass = 1.0f;
    else
        g_grass = approach(g_grass, target_grass, GRASS_RISE * float(std::min(frame, 0.1)));

    // One log line per climb, when the applied values reach the settings.
    const bool reached = others && std::fabs(g_grass - target_grass) < 0.001f;
    if (low || reached)
    {
        if (!low && g_rise_started != 0.0)
        {
            char text[160];
            snprintf(text, sizeof(text),
                     "LOD: settings reached in %.1f s (detail %.2fx, objects %.2fx, clutter %.2fx, foliage %.2fx, "
                     "grass %.2fx)",
                     now - g_rise_started, g_distance, g_applied[LOD_OBJECTS], g_applied[LOD_CLUTTER],
                     g_applied[LOD_FOLIAGE], g_grass);
            dd_log(reshade::log::level::info, text);
        }
        g_rise_started = 0.0;
    }
    else if (g_rise_started == 0.0)
        g_rise_started = now;
}

void write_values()
{
    const float factor = 1.0f / g_distance;
    if (std::fabs(factor - g_written) > 0.002f || (factor == 1.0f && g_written != 1.0f))
    {
        lod_write(factor);
        g_written = factor;
    }
    if (g_hooked)
    {
        for (int k = 0; k < LOD_CATEGORIES; ++k)
            lod_hook_set(GAME_CATEGORY[k], 1.0f / g_applied[k]);
        const bool found = grass_apply(lod_hook_object(), g_grass);
        if (found != g_grass_found)
        {
            g_grass_found = found;
            dd_log(found ? reshade::log::level::info : reshade::log::level::warning,
                   found ? "Grass distance: streaming grids found"
                         : "Grass distance: the streaming grids were not found or looked different. The game's own "
                           "range stays");
        }
    }
}
} // namespace


bool lod_control_paused()
{
    return g_paused;
}


bool lod_control_categories()
{
    return g_hooked;
}

bool lod_control_grass()
{
    return g_grass_found;
}


void lod_control_shutdown()
{
    if (lod_found() && g_written != 1.0f)
        lod_write(1.0f);
    lod_hook_remove();
}
