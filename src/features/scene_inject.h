#pragma once

// The scene hook. It runs our compute passes inside the game's frame and feeds their results to the scene
// lighting. The surface reflections (ssr2.cpp) and the indirect lighting (ssil.cpp) use it.
//
// - It has its own shader-visible CBV/SRV/UAV heap. The game's heap is at the device limit of 1000000
//   descriptors and the game writes all of it as a ring. Our passes and every scene-lighting draw that reads our
//   textures run with our heap set, beside the game's sampler heap. For such a draw every view table of the
//   lighting is copied into our heap, once a frame per game table. Before any other GPU work on that list the
//   game's heaps and tables are set back.
// - Right before the first scene-lighting draw of a frame it runs the shared passes and then every registered
//   pass on the game's command list. The G-buffer is final there. Our root signature and pipelines are set with native
//   calls. The game's compute root state and pipeline are set back afterward.
// - Shared passes: the camera block, linear depth at full and half resolution, decoded normals with roughness,
//   the forward-depth pyramid and the lit color capture.
// - Lit color capture: when the lighting's render target is replaced on that list after scene-lighting draws or
//   the list is closed, the target is copied to an RGBA16F texture with mips. It holds exposed units.
// - At every scene-lighting draw with a patched copy ready, the copied space-2 table holds our textures at t14
//   (slot 0) and t15 (slot 1) and the patched lighting pipeline is bound. If anything is missing, the game's own
//   pipeline or the AO copy stays bound with the game's heaps. The reason is logged once.

#include <d3d12.h>

#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace scene
{
// Our textures. All live in one canonical state between batches (see dispatch).
struct texture
{
    ID3D12Resource *res = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0, mips = 1;
    bool output = false; // read by the lighting's pixel shaders too
    bool uav_home = false; // written by the lighting's pixel shaders (its canonical state is unordered access)
    bool buffer = false;   // a structured buffer of `width` float4 rows, not a texture (SRV only)
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
};

// The game's inputs a pass can bind.
enum input : uint32_t
{
    INPUT_DEPTH,    // s1 t10
    INPUT_NORMAL,   // s1 t7
    INPUT_MATERIAL, // s1 t8
    INPUT_ALBEDO,   // s1 t6
    INPUT_EXPOSURE, // s1 t0, structured, stride 4
    INPUT_MOTION,   // the game's packed motion vectors, found at its AO history pass (space-4 t4 there)
    INPUT_AO,       // s2 t3: the game's sun shadow mask the lighting reads, when it has the G-buffer's size
    INPUT_COUNT
};

// One slot of a pass's SRV table (t0..t6; t7 is always the camera block) or UAV table (u0..u7).
struct view
{
    enum kind_t : uint8_t
    {
        none,
        ours,
        game,
        camera
    } kind = none;
    texture *tex = nullptr;
    int mip = -1; // SRV: -1 every mip. UAV: the mip written (or read and written).
    input in = INPUT_DEPTH;

    static view of(texture &t, int mip = -1)
    {
        view v;
        v.kind = ours;
        v.tex = &t;
        v.mip = mip;
        return v;
    }
    static view from(input i)
    {
        view v;
        v.kind = game;
        v.in = i;
        return v;
    }
    static view cam()
    {
        view v;
        v.kind = camera;
        return v;
    }
};

// The frame as the passes see it.
struct frame
{
    ID3D12GraphicsCommandList *list = nullptr;
    uint64_t run = 0;           // how many frames the passes ran so far (history parity)
    uint32_t width = 0, height = 0; // G-buffer
    uint32_t flags = 0;         // FLAG_* of shaders/common.hlsli
    uint32_t pyramid_mips = 1;
};

// Shared textures, valid inside a pass.
struct shared_set
{
    texture *depth_now, *depth_before; // linear depth (m), mip 0 full, mip 1 half (plain)
    texture *normals;                  // world normal, w roughness, -1 sky
    texture *pyramid;                  // forward depth, nearest per texel, every mip
    texture *capture;                  // last frame's lit color, exposed units, mips
    texture *motion;                   // uv offset to the previous frame, previous = uv - offset. The game's
                                       // motion vectors where found, else the camera's.
    texture *lighting_export;          // RGBA16F gloss export, written by the patched lighting last frame at
                                       // space-2 u0. Bind it as a UAV, its home state.
};


// Each user switches the hook on and off for itself. It runs while any user has it on.
// USER_AO: the AO's foliage thickness (ao.cpp). While the AO has a foliage copy, the hook takes the G-buffer's albedo
// at the lighting for the AO pass of the next frame and binds it there.
const uint32_t USER_SSR2 = 0, USER_SSIL = 1, USER_SSS = 2, USER_AO = 3, USERS = 4;

// Registered once by a user of the hook. Called once a frame after the shared passes, on the game's list.
typedef void (*pass_fn)(const frame &f, const shared_set &s);
void add_pass(pass_fn fn);
// Slot 0 is space-2 t14 of the lighting, slot 1 t15, slot 2 t12, slot 3 t4 (screen-space shadow occlusion), slot 4
// t11 (the directional sky light). Slots 2 to 4 only where the table reaches them. nullptr binds a null view.
void set_output(uint32_t slot, texture *t);
// True when the sun's constants were found at this frame's run and bound to our passes at b2. They are the
// lighting's b0 space 3: [0].xyz direction toward the light in world axes, [1].xyz color. Otherwise b2 holds our
// camera block.
bool has_light_constants();
// True when this frame's run found the game input i. A pass may bind it either way: a missing one is a null view.
bool has_input(input i);

// (Re)creates a texture when its size or format changes. True when it was made new (no history in it).
bool make_texture(texture &t, DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t mips, bool output);
// Releases t once the GPU is done with it (retire.h). make_texture makes it again. Only from an idle_fn, for a
// texture no list has used for DROP_AFTER presents.
void drop_texture(texture &t);
// Called from present() once a frame, before the releases.
typedef void (*idle_fn)(uint64_t presents);
void add_idle(idle_fn fn);
// Presents a texture's user is off before the texture goes. Settings change on the present thread. So no list
// recorded later than that still uses it.
const uint32_t DROP_AFTER = 8;
struct idle_count
{
    uint32_t n = 0;
    // True from the DROP_AFTER-th idle present in a row on.
    bool step(bool idle)
    {
        n = idle ? (n < DROP_AFTER ? n + 1 : n) : 0;
        return n >= DROP_AFTER;
    }
};
// Our pipeline for embedded DXBC (cached by address).
ID3D12PipelineState *pipeline(const void *code, size_t size);
// Records one dispatch: transitions, a fresh pair of tables in our heap, root constants (16 values), the game's
// view constants on b1. Our textures go back to their canonical state when the batch ends. False when nothing was
// recorded: no pipeline, the frame's slice of our heap is full or the hook is off after an error.
bool dispatch(const frame &f, ID3D12PipelineState *pso, std::initializer_list<view> srvs,
              std::initializer_list<view> uavs, const uint32_t constants[16], uint32_t groups_x, uint32_t groups_y);
// The shared temporal accumulation (scene.hlsl CSTemporal) at a pass size that matches linear depth mip
// `depth_mip`: signal + history -> new history and history length.
void temporal(const frame &f, const shared_set &s, texture &signal, texture &history_before, texture &history_now,
              texture &length_before, texture &length_now, uint32_t depth_mip, float min_blend, float max_length);

// The add-on side.
void register_events(); // at load: the heap hook needs init_device
void unregister_events();
void present(); // once a frame
void enable(bool on);   // off by default. Same as enable_for(USER_SSR2, on).
void enable_for(uint32_t user, bool on);
bool enabled();
// The water trace's depth pyramid for Skip empty steps and Fill misses. At every draw of a water trace that has a
// pyramid copy (ssr_trace_pyramid), on the game's list right before the draw: our min/max pyramid of the trace's
// depth (s4 t3) is built. The trace's view tables are copied into our heap with the pyramid in that slot. Then the
// pyramid copy is bound. Any missing piece keeps the plain copy with the game's heaps. The reason is logged once.
// Independent of enable_for.
void wpyr_enable(bool on);
// The water's environment fallback. Strength 0 is off. While on, at every water trace draw the pyramid route serves:
// a map of what the screen showed around the camera is updated from the trace's scene color (once a frame) and the
// trace's rays are written. At the water resolve, misses and faded edges of our copy of the trace's color take that
// map along their ray. The resolve reads our copy. Smoothing is the trace's own (the Smoothing setting). Any
// missing piece keeps the game's bindings. The reason is logged once. Views: the past views too (wmv.hlsl): a ring of
// earlier views of the scene the misses are marched through after the map.
// distance_smoothing: the copy's (-1: the game's live value, as smoothing). far_detail: the copy's Far ripple detail.
void wenv_set(float strength, float smoothing, bool views, float distance_smoothing, float far_detail);
// Two hidden keys of [ScreenSpaceReflectionsWater] for the fallback: TuneRecenter (meters from the anchor that
// re-center the map, 0: only a still camera) and TuneGap (seconds without water that restart it). Defaults 0 and 10.
struct water_tune_key
{
    const char *key;
    float def, min, max;
};
const int WATER_TUNE_COUNT = 2;
extern const water_tune_key WATER_TUNE_KEYS[WATER_TUNE_COUNT];
void water_tune_set(int i, float value);
// Environment memory (the map's half life off screen) and Past view lifetime (a third at full weight, then the fade)
// in seconds.
void wenv_life(float memory, float view_life);
// Environment update, the replace thresholds (relative color L1 and distance, 0 off) and the past view spacing
// (degrees, meters).
void wenv_tune(float update, float replace_color, float replace_distance, float view_angle, float view_distance);
} // namespace scene
