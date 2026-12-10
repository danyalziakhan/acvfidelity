// The SSR pixel shader is recognized by its size and checksum. Only that exact build is ever changed. Some settings are
// literals already. The rest are constant buffer reads that become literals. No-ops pad them to keep the code size.
// Every place is checked against the game's code first. If one differs, the game's own pipeline stays.
//
// The game's pipeline is a graphics one. Changing a setting means making a new pipeline from its whole description.
// That description is copied when the game creates it. Copies live until the game destroys its own pipeline because
// recorded command lists may still use an older one.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

#include <reshade.hpp>

#include "log.h"
#include "pipeline_copy.h"
#include "shader_patch.h"
#include "ssr.h"
#include "ssr_angle.h"
#include "ssr_upscale_data.h"
#include "water_clarity.h"
#include "scene_inject.h"
#include "diagnostics.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <string>
#include <vector>

using namespace reshade::api;

namespace
{
const size_t SHADER_SIZE = 6924;
const uint8_t SHADER_CHECKSUM[16] = {0xe8, 0x76, 0x2b, 0x4b, 0xb9, 0xaf, 0x25, 0x06,
                                     0xa8, 0x93, 0xa8, 0x4c, 0x36, 0x05, 0x22, 0x52};

const uint32_t NOP = 0x100003a;

// An instruction whose last operand is a constant buffer value (4 tokens). The copy puts a 2-token immediate there and
// two no-ops after it. The code keeps its size.
struct site
{
    size_t at;
    uint32_t count; // tokens
    uint32_t game[9];
};
// max_sat r3.x, r3.x, CB[14].w: the least the normal is pulled toward up.
const site SMOOTHING = {0x5c8, 9, {0x9002034, 0x100012, 3, 0x10000a, 3, 0x30803a, 2, 0, 0xe}};
// mul r1.x, r1.x, CB[13].x: hit tolerance in steps' depths.
const site THICKNESS = {0xbe0, 9, {0x9000038, 0x100012, 1, 0x10000a, 1, 0x30800a, 2, 0, 0xd}};
// Ray length: the scale of the ray. Steps: the sample count (an integer) in the three places that read it.
const site LENGTH = {0xaac, 9, {0x9000038, 0x100072, 2, 0x100246, 2, 0x308ff6, 2, 0, 0xc}};
const site COUNT_ITOF = {0xba4, 7, {0x700002b, 0x100082, 0, 0x30802a, 2, 0, 0xc}};
const site COUNT_UTOF = {0xd08, 7, {0x7000056, 0x100022, 0, 0x30802a, 2, 0, 0xc}};
const site COUNT_LOOP = {0xe0c, 9, {0x9000050, 0x100042, 4, 0x10002a, 3, 0x30802a, 2, 0, 0xc}};
// mul_sat r3.y, r0.w, CB[15].x: the pixel's world size times this is how much the normal flattens with distance. More
// is flatter.
const site DISTANCE_SMOOTHING = {0x528, 9, {0x9002038, 0x100022, 3, 0x10003a, 0, 0x30800a, 2, 0, 0xf}};
// add r0.w, r0.w, CB[16].w: where the top and bottom fade starts (0.70).
const site EDGE_Y = {0x160c, 9, {0x9000000, 0x100082, 0, 0x10003a, 0, 0x30803a, 2, 0, 0x10}};
// mul r2.xyzw, r1.xyzw, CB[13].zzzz: hits on the sky (depth 0) times this.
const site SKY = {0x1948, 9, {0x9000038, 0x1000f2, 2, 0x100e46, 1, 0x308aa6, 2, 0, 0xd}};
const site *const SITES[] = {&SMOOTHING, &THICKNESS, &LENGTH, &COUNT_ITOF, &COUNT_UTOF, &COUNT_LOOP,
                             &DISTANCE_SMOOTHING, &EDGE_Y, &SKY};

// Literals already in the code: the token's offset and the game's bits.
struct literal
{
    size_t at;
    uint32_t game;
};
// mul r3.x, r3.x, l(0.01): distance in meters scales the exponent of the flattening, f^(d * this) + f with f < 1. More
// is less flattening far away.
const literal FAR_DETAIL = {0x54c + 24, 0x3c23d70a};
// lt r0.x, l(0.866020), r0.x: rays more toward the camera than this get none.
const literal RAY_CUTOFF = {0x7a0 + 16, 0x3f5db37d};
// mul r0.z, r0.z, l(0.7) in a log/exp: min(ray, 1)^this scales the tolerance of short rays. A smaller power is thicker.
const literal SHORT_THICKNESS = {0xb14 + 24, 0x3f333333};
// mul ..., l(0.5, -0.5, 0, 0.0175) in a log/exp: 1 - depth^this is the least tolerance. A larger power is thicker far
// away.
const literal FAR_THICKNESS = {0xc1c + 36, 0x3c8f5c29};
// mul r0.xy, r0.xyxx, l(1.5, 0.1): the per-pixel step jitter in steps and the steps it takes to ramp in (scaled by the
// noise).
const literal JITTER = {0xd4c + 24, 0x3fc00000};
const literal JITTER_RAMP = {0xd4c + 28, 0x3dcccccd};
// mul r0.w, r0.w, l(0.0125): the first sample is at least this far (times 128 / steps). This avoids self hits.
const literal START_OFFSET = {0xdb8 + 24, 0x3c4ccccd};
const literal *const LITERALS[] = {&FAR_DETAIL, &RAY_CUTOFF, &SHORT_THICKNESS, &FAR_THICKNESS,
                                   &JITTER, &JITTER_RAMP, &START_OFFSET};

// Whole instructions replaced. LIT marks the tokens the values go into.
struct rewrite
{
    size_t at;
    uint32_t count;
    uint32_t game[12];
    uint32_t replaced_count;
    uint32_t replaced[9];
    uint32_t slots;   // how many values go in
    uint32_t slot[3]; // the token indexes they go into
};
const uint32_t LIT = 0;
// The side fade is 1 - sat((|x| - start) * sharpness). It shares a rewrite with the top and bottom sharpness.
// mov r2.x, -CB[16].z becomes mov r2.xzw, l(-start, 0, side sharpness, top sharpness). Then
// mul_sat r1.zw, r1.zzzw, CB[16].xxxy reads r2.zzzw instead. r2.z and r2.w are free there.
const rewrite EDGE_X = {0x1630, 8, {0x8000036, 0x100012, 2, 0x8030802a, 0x41, 2, 0, 0x10},
                        8, {0x8000036, 0x1000d2, 2, 0x4002, LIT, 0, LIT, LIT}, 3, {4, 6, 7}};
const rewrite EDGE_SHARPNESS = {0x1688, 9, {0x9002038, 0x1000c2, 1, 0x100ea6, 1, 0x308406, 2, 0, 0x10},
                                7, {0x7002038, 0x1000c2, 1, 0x100ea6, 1, 0x100ea6, 2}, 0, {}};
// The output is lerp(CB[13].w, CB[14].x, water) * reflection. Both constants are 1 in the game.
// add r0.y, -CB[13].w, CB[14].x becomes mov r0.y, l(0). Then mad r0.x, r0.x, r0.y, CB[13].w adds l(intensity).
const rewrite INTENSITY_A = {0x1a7c, 12, {0xc000000, 0x100022, 0, 0x8030803a, 0x41, 2, 0, 0xd, 0x30800a, 2, 0, 0xe},
                             5, {0x5000036, 0x100022, 0, 0x4001, 0}, 0, {}};
const rewrite INTENSITY_B = {0x1aac, 11, {0xb000032, 0x100012, 0, 0x10000a, 0, 0x10001a, 0, 0x30803a, 2, 0, 0xd},
                             9, {0x9000032, 0x100012, 0, 0x10000a, 0, 0x10001a, 0, 0x4001, LIT}, 1, {8}};
const rewrite *const REWRITES[] = {&EDGE_X, &EDGE_SHARPNESS, &INTENSITY_A, &INTENSITY_B};

// The noise lookup: uv / (pixel size x 64). The pass is half resolution. 64 then puts each pixel between two
// noise texels. 128 gives every pixel a texel of its own.
const size_t AT_NOISE = 0x81c + 8 * 4; // mul r0.xy, CB2[0][9].xyxx, l(64, 64, 0, 0)
// The march keeps the first step within the hit tolerance. Refinement halves the last step a few times.
// It keeps the half where the ray crosses the surface. Before mad r0.xy, r2.xyxx, r0.xxxx, r1.yzyy.
const size_t AT_HIT = 0x130c;
const uint32_t HIT_GAME[9] = {0x9000032, 0x100032, 0, 0x100046, 2, 0x100006, 0, 0x100596, 1};
const uint32_t REFINE_START[93] = {0x8000000, 0x100012, 0x4, 0x10000A, 0x0, 0x8010000A, 0x41, 0x3, 0x7000034, 0x100012, 0x4, 0x10000A, 0x4, 0x4001, 0x0, 0x5000036, 0x100022, 0x4, 0x10000A, 0x0, 0x9000032, 0x100032, 0x6, 0x100046, 0x2, 0x100006, 0x4, 0x100596, 0x1, 0x9000000, 0x100032, 0x6, 0x100046, 0x6, 0x308AE6, 0x2, 0x0, 0x9, 0xD000048, 0x100042, 0x6, 0x100046, 0x6, 0x207C96, 0x4, 0x3, 0x206000, 0x1, 0x0, 0x4001, 0x0, 0x8000000, 0x100082, 0x6, 0x8010002A, 0xC1, 0x6, 0x4001, 0x3F800000, 0x9000032, 0x100012, 0x7, 0x10002A, 0x2, 0x10000A, 0x4, 0x10003A, 0x1, 0x8000000, 0x100012, 0x7, 0x10000A, 0x7, 0x8010003A, 0x41, 0x6, 0xA000032, 0x100012, 0x7, 0x8010002A, 0x41, 0x0, 0x10000A, 0x1, 0x10000A, 0x7, 0x7000031, 0x100042, 0x4, 0x4001, 0x0, 0x10000A, 0x7};
const uint32_t REFINE_ROUND[112] = {0x7000000, 0x100012, 0x5, 0x10000A, 0x4, 0x10001A, 0x4, 0x7000038, 0x100012, 0x5, 0x10000A, 0x5, 0x4001, 0x3F000000, 0x9000032, 0x100032, 0x6, 0x100046, 0x2, 0x100006, 0x5, 0x100596, 0x1, 0x9000000, 0x100032, 0x6, 0x100046, 0x6, 0x308AE6, 0x2, 0x0, 0x9, 0xD000048, 0x100042, 0x6, 0x100046, 0x6, 0x207C96, 0x4, 0x3, 0x206000, 0x1, 0x0, 0x4001, 0x0, 0x8000000, 0x100082, 0x6, 0x8010002A, 0xC1, 0x6, 0x4001, 0x3F800000, 0x9000032, 0x100012, 0x7, 0x10002A, 0x2, 0x10000A, 0x5, 0x10003A, 0x1, 0x8000000, 0x100012, 0x7, 0x10000A, 0x7, 0x8010003A, 0x41, 0x6, 0xA000032, 0x100012, 0x7, 0x8010002A, 0x41, 0x0, 0x10000A, 0x1, 0x10000A, 0x7, 0x7000031, 0x100022, 0x7, 0x4001, 0x0, 0x10000A, 0x7, 0x7000020, 0x100042, 0x7, 0x10001A, 0x7, 0x10002A, 0x4, 0x9000037, 0x100012, 0x4, 0x10002A, 0x7, 0x10000A, 0x5, 0x10000A, 0x4, 0x9000037, 0x100022, 0x4, 0x10002A, 0x7, 0x10001A, 0x4, 0x10000A, 0x5};
const uint32_t REFINE_END[5] = {0x5000036, 0x100012, 0x0, 0x10001A, 0x4};

// The SSR resolve (a pixel shader after the trace) blends the trace with its history. The reflection is traced
// at half resolution. So reflected edges show as 2-pixel steps. Softening blends each pixel with its 4
// neighbors. It also limits the history to the range of those 5 pixels against ghosting. Inserted after the
// history read, sample_l r2, r0.xy, T0.
const size_t RESOLVE_SIZE = 1564;
const uint8_t RESOLVE_CHECKSUM[16] = {0x2b, 0x5e, 0x55, 0x19, 0xc3, 0x90, 0x0b, 0x3d,
                                      0xe4, 0x1b, 0x61, 0xff, 0x98, 0x85, 0xfc, 0xb2};
const size_t AT_RESOLVE_TEMPS = 0x1c8; // dcl_temps 4
const size_t AT_RESOLVE_CURRENT = 0x40c; // sample_l r1.xyzw, v1.xyxx, T2[3]
const uint32_t RESOLVE_CURRENT_GAME[13] = {0xd000048, 0x1000f2, 1, 0x101046, 1, 0x207e46, 2, 3, 0x206000, 0, 0, 0x4001, 0};
const size_t AT_RESOLVE_HISTORY = 0x440; // sample_l r2.xyzw, r0.xyxx, T0[0]
const uint32_t RESOLVE_HISTORY_GAME[13] = {0xd000048, 0x1000f2, 2, 0x100046, 0, 0x207e46, 0, 0, 0x206000, 0, 0, 0x4001, 0};
const uint32_t RESOLVE_BLEND[255] = {0x500007A, 0x100032, 0x4, 0x101046, 0x1, 0x500007C, 0x1000C2, 0x4, 0x101406, 0x1, 0x5000036, 0x1000F2, 0x7, 0x100E46, 0x1, 0x5000036, 0x1000F2, 0x8, 0x100E46, 0x1, 0x5000036, 0x1000F2, 0x3, 0x100E46, 0x1, 0x5000036, 0x100032, 0x5, 0x101046, 0x1, 0x7000000, 0x100012, 0x5, 0x10000A, 0x5, 0x10000A, 0x4, 0xD000048, 0x1000F2, 0x6, 0x100046, 0x5, 0x207E46, 0x2, 0x3, 0x206000, 0x0, 0x0, 0x4001, 0x0, 0x7000033, 0x1000F2, 0x7, 0x100E46, 0x7, 0x100E46, 0x6, 0x7000034, 0x1000F2, 0x8, 0x100E46, 0x8, 0x100E46, 0x6, 0x7000000, 0x1000F2, 0x3, 0x100E46, 0x3, 0x100E46, 0x6, 0x5000036, 0x100032, 0x5, 0x101046, 0x1, 0x8000000, 0x100012, 0x5, 0x10000A, 0x5, 0x8010000A, 0x41, 0x4, 0xD000048, 0x1000F2, 0x6, 0x100046, 0x5, 0x207E46, 0x2, 0x3, 0x206000, 0x0, 0x0, 0x4001, 0x0, 0x7000033, 0x1000F2, 0x7, 0x100E46, 0x7, 0x100E46, 0x6, 0x7000034, 0x1000F2, 0x8, 0x100E46, 0x8, 0x100E46, 0x6, 0x7000000, 0x1000F2, 0x3, 0x100E46, 0x3, 0x100E46, 0x6, 0x5000036, 0x100032, 0x5, 0x101046, 0x1, 0x7000000, 0x100022, 0x5, 0x10001A, 0x5, 0x10003A, 0x4, 0xD000048, 0x1000F2, 0x6, 0x100046, 0x5, 0x207E46, 0x2, 0x3, 0x206000, 0x0, 0x0, 0x4001, 0x0, 0x7000033, 0x1000F2, 0x7, 0x100E46, 0x7, 0x100E46, 0x6, 0x7000034, 0x1000F2, 0x8, 0x100E46, 0x8, 0x100E46, 0x6, 0x7000000, 0x1000F2, 0x3, 0x100E46, 0x3, 0x100E46, 0x6, 0x5000036, 0x100032, 0x5, 0x101046, 0x1, 0x8000000, 0x100022, 0x5, 0x10001A, 0x5, 0x8010003A, 0x41, 0x4, 0xD000048, 0x1000F2, 0x6, 0x100046, 0x5, 0x207E46, 0x2, 0x3, 0x206000, 0x0, 0x0, 0x4001, 0x0, 0x7000033, 0x1000F2, 0x7, 0x100E46, 0x7, 0x100E46, 0x6, 0x7000034, 0x1000F2, 0x8, 0x100E46, 0x8, 0x100E46, 0x6, 0x7000000, 0x1000F2, 0x3, 0x100E46, 0x3, 0x100E46, 0x6, 0x7000034, 0x1000F2, 0x2, 0x100E46, 0x2, 0x100E46, 0x7, 0x7000033, 0x1000F2, 0x2, 0x100E46, 0x2, 0x100E46, 0x8, 0xA000038, 0x1000F2, 0x3, 0x100E46, 0x3, 0x4002, 0x3E4CCCCD, 0x3E4CCCCD, 0x3E4CCCCD, 0x3E4CCCCD, 0x8000000, 0x1000F2, 0x3, 0x100E46, 0x3, 0x80100E46, 0x41, 0x1, 0xC000032, 0x1000F2, 0x1, 0x100E46, 0x3, 0x4002, 0x3F000000, 0x3F000000, 0x3F000000, 0x3F000000, 0x100E46, 0x1};
const int RESOLVE_SOFT[4] = {249, 250, 251, 252};

// The full-resolution trace. When the SSR target is as wide as the render the game draws another trace
// pipeline: C9A8678E8FE3A555, or 7495F4143CFC22E9 where the water asks for adaptive steps. Both read the reflected
// color at a mip level from a cone sized by the water's roughness. The same edits go through tables generated from
// each shader. Index 0 is FB8890B0AE408321 and must equal the hand-made places above.
struct trace_variant
{
    size_t size;
    uint8_t checksum[16];
    site sites[9];       // SMOOTHING, THICKNESS, LENGTH, COUNT_ITOF, COUNT_UTOF, COUNT_LOOP, DISTANCE_SMOOTHING,
                         // EDGE_Y, SKY
    literal literals[7]; // FAR_DETAIL, RAY_CUTOFF, SHORT_THICKNESS, FAR_THICKNESS, JITTER, JITTER_RAMP, START_OFFSET
    rewrite rewrites[4]; // EDGE_X, EDGE_SHARPNESS, INTENSITY_A, INTENSITY_B
    size_t at_noise;
    size_t at_hit;
    uint32_t hit_game[9];
    const uint32_t *refine_start;
    size_t refine_start_count;
    const uint32_t *refine_round;
    size_t refine_round_count;
    const uint32_t *refine_end;
    size_t refine_end_count;
    // mul r0.w, r0.w, l(1.0) after log2 of the cone's size in pixels: the mip level's scale. 0 for none.
    size_t at_mip;
};
// Sharp in motion in the resolve (5948665FA4947B9F).
struct resolve_motion
{
    size_t size;
    uint8_t checksum[16];
    // HistoryMotion: motion_a after the history uv (s = 1 at rest, 0 in motion), motion_b after utof r0.z.
    size_t at_motion_a;
    const uint32_t *motion_a;
    size_t motion_a_count;
    size_t at_motion_b;
    const uint32_t *motion_b;
    size_t motion_b_count;
};
#include "ssr_trace_data.h"
const int TRACE_VARIANTS_COUNT = int(std::size(TRACE_VARIANTS));

// The current values, under g_lock.
float g_values[SSR_PARAMS];

// The bind event reads `game` and `active` without a lock. Everything else changes under g_lock.
struct slot
{
    std::atomic<uint64_t> game{0};
    std::atomic<uint64_t> active{0}; // 0: the game's own
    device *dev = nullptr;
    pipeline_layout layout = {0};
    stored_desc *desc = nullptr;
    std::vector<uint64_t> made;
    bool resolve = false; // the resolve pass, not the trace
    int water = -1;       // a lake water lighting shader (UPSCALE_SHADERS index)
    int lighting = -1;    // any water lighting shader (LIGHTING_NAMES index; the lake ones as in UPSCALE_SHADERS)
    int trace = -1; // TRACE_VARIANTS index
    // Water: the copy for a three-quarter target. Resolve: the copy for a full-size target (no softening). 0: none.
    std::atomic<uint64_t> active_alt{0};
    // Water: the copy for any other target size (no smooth upscale). 0: none.
    std::atomic<uint64_t> active_full{0};
    // Trace: the copy that reads our pyramid in T4's slot, swapped in by the scene hook. 0: none.
    std::atomic<uint64_t> pyramid{0};
    // The values the copies were last made from (only those the slot reads, see slot_reads). Valid after a build
    // where every copy was made.
    float built[SSR_PARAMS] = {};
    bool built_valid = false;
};
const int SLOTS = 16;
slot g_slots[SLOTS];
std::mutex g_lock;
std::atomic<bool> g_ready{false};
std::atomic<int> g_logged{0};

uint32_t bits(float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}

void patch(std::vector<uint8_t> &code, const site &where, uint32_t value)
{
    uint32_t tokens[9] = {};
    const uint32_t keep = where.count - 4; // everything before the CB operand
    memcpy(tokens, where.game, keep * 4);
    tokens[0] = (tokens[0] & ~0x7F000000u) | ((where.count - 2) << 24);
    tokens[keep] = 0x4001; // a 1-component immediate
    tokens[keep + 1] = value;
    tokens[keep + 2] = NOP;
    tokens[keep + 3] = NOP;
    memcpy(code.data() + where.at, tokens, where.count * 4);
}

// The values go into the rewrite's slots in order.
void patch(std::vector<uint8_t> &code, const rewrite &where, std::initializer_list<uint32_t> values)
{
    uint32_t tokens[12];
    for (uint32_t i = 0; i < where.count; ++i)
        tokens[i] = i < where.replaced_count ? where.replaced[i] : NOP;
    uint32_t n = 0;
    for (uint32_t value : values)
        if (n < where.slots)
            tokens[where.slot[n++]] = value;
    memcpy(code.data() + where.at, tokens, where.count * 4);
}

uint32_t read_u32(const std::vector<uint8_t> &code, size_t at)
{
    uint32_t v = 0;
    if (at + 4 <= code.size())
        memcpy(&v, code.data() + at, 4);
    return v;
}

void write_u32(std::vector<uint8_t> &code, size_t at, uint32_t v)
{
    if (at + 4 <= code.size())
        memcpy(code.data() + at, &v, 4);
}

bool differs(const float *v, int i)
{
    return v[i] != SSR_DEFS[i].game;
}

// Patches the game's SSR pixel shader for the values. False if any place differs from the known code or an
// insertion fails: the game's own pipeline then stays.
bool make_ssr_copy(std::vector<uint8_t> &code, const float *v)
{
    bool matches = true;
    for (const site *where : SITES)
        matches &= memcmp(code.data() + where->at, where->game, where->count * 4) == 0;
    for (const literal *where : LITERALS)
        matches &= memcmp(code.data() + where->at, &where->game, 4) == 0;
    for (const rewrite *where : REWRITES)
        matches &= memcmp(code.data() + where->at, where->game, where->count * 4) == 0;
    if (!matches)
        return false;
    if (differs(v, SSR_SMOOTHING))
        patch(code, SMOOTHING, bits(v[SSR_SMOOTHING]));
    if (differs(v, SSR_THICKNESS))
        patch(code, THICKNESS, bits(v[SSR_THICKNESS]));
    if (differs(v, SSR_LENGTH))
        patch(code, LENGTH, bits(v[SSR_LENGTH]));
    if (differs(v, SSR_STEPS))
    {
        // The loop takes 4 samples a pass. The count stays a multiple of 4.
        const uint32_t samples = std::max(uint32_t(v[SSR_STEPS]) / 4 * 4, 4u);
        patch(code, COUNT_ITOF, samples);
        patch(code, COUNT_UTOF, samples);
        patch(code, COUNT_LOOP, samples);
    }
    if (differs(v, SSR_DISTANCE_SMOOTHING))
        patch(code, DISTANCE_SMOOTHING, bits(v[SSR_DISTANCE_SMOOTHING]));
    if (differs(v, SSR_EDGE_Y))
        patch(code, EDGE_Y, bits(v[SSR_EDGE_Y]));
    auto set = [&](const literal &where, float value) { memcpy(code.data() + where.at, &value, 4); };
    if (differs(v, SSR_FAR_DETAIL))
        set(FAR_DETAIL, v[SSR_FAR_DETAIL]);
    if (differs(v, SSR_RAY_CUTOFF))
        set(RAY_CUTOFF, v[SSR_RAY_CUTOFF]);
    // The window shows the inverse of the power. That way higher is thicker.
    if (differs(v, SSR_SHORT_THICKNESS))
        set(SHORT_THICKNESS, 1.0f / v[SSR_SHORT_THICKNESS]);
    if (differs(v, SSR_FAR_THICKNESS))
        set(FAR_THICKNESS, v[SSR_FAR_THICKNESS]);
    if (differs(v, SSR_JITTER))
        set(JITTER, v[SSR_JITTER]);
    if (differs(v, SSR_JITTER_RAMP))
        set(JITTER_RAMP, v[SSR_JITTER_RAMP]);
    if (differs(v, SSR_START_OFFSET))
        set(START_OFFSET, v[SSR_START_OFFSET]);
    if (differs(v, SSR_EDGE_X) || differs(v, SSR_EDGE_X_SHARPNESS) || differs(v, SSR_EDGE_Y_SHARPNESS))
    {
        patch(code, EDGE_X, {bits(-v[SSR_EDGE_X]), bits(v[SSR_EDGE_X_SHARPNESS]), bits(v[SSR_EDGE_Y_SHARPNESS])});
        patch(code, EDGE_SHARPNESS, {});
    }
    if (differs(v, SSR_INTENSITY))
    {
        patch(code, INTENSITY_A, {});
        patch(code, INTENSITY_B, {bits(v[SSR_INTENSITY])});
    }
    // Insertions last, back to front: they move everything after them.
    const bool refine = v[SSR_REFINE] >= 1.0f;
    if ((refine && memcmp(code.data() + AT_HIT, HIT_GAME, sizeof(HIT_GAME)) != 0) ||
        (differs(v, SSR_NOISE) && read_u32(code, AT_NOISE) != bits(64.0f)))
        return false;
    if (differs(v, SSR_NOISE))
        for (int k = 0; k < 2; ++k)
            write_u32(code, AT_NOISE + 4 * k, bits(v[SSR_NOISE]));
    if (refine)
    {
        std::vector<uint32_t> tokens(std::begin(REFINE_START), std::end(REFINE_START));
        for (int k = 0; k < int(v[SSR_REFINE]); ++k)
            tokens.insert(tokens.end(), std::begin(REFINE_ROUND), std::end(REFINE_ROUND));
        tokens.insert(tokens.end(), std::begin(REFINE_END), std::end(REFINE_END));
        if (!dxbc_insert(code, AT_HIT, tokens.data(), uint32_t(tokens.size())))
            return false;
    }
    uint32_t sum[4];
    dxbc_checksum(code.data(), code.size(), sum);
    memcpy(code.data() + 4, sum, 16);
    return true;
}

int trace_variant_of(const shader_desc &shader)
{
    if (shader.code == nullptr)
        return -1;
    for (int i = 0; i < TRACE_VARIANTS_COUNT; ++i)
        if (shader.code_size == TRACE_VARIANTS[i].size &&
            memcmp(static_cast<const uint8_t *>(shader.code) + 4, TRACE_VARIANTS[i].checksum, 16) == 0)
            return i;
    return -1;
}

#include "ssr_skip_data.h"

// The water trace skip. Before each pass of 4 samples the copy gathers the trace's own depth (T4). When no sample
// of the next 1 (or 4) passes can hit, it skips them. Otherwise the game's pass runs unchanged. First hit wins. So
// hits, color and depth stay bit for bit the same. It is not a setting. It runs only at the maximum of 4096 steps.
// Fewer steps keep the plain loop. The level set follows the step density. The full-resolution trace (variant 1)
// has the finest texels per step. The half-resolution trace also runs at three quarters, counted as 3/4 of full.
// Where the game's loop differs from the known code the copy is made without it. False only if an insertion fails
// after the code was changed.
bool add_trace_skip(std::vector<uint8_t> &code, const float *v, int variant)
{
    const uint32_t steps = std::max(uint32_t(v[SSR_STEPS]) / 4 * 4, 4u);
    if (steps < 4096 || variant < 0 || variant >= int(std::size(TRACE_SKIP)))
        return true;
    const float density = variant == 1 ? float(steps) : float(steps) * 0.75f;
    const int set = density >= 4096.0f ? 1 : 3; // S11_44 or S12_46, the strips
    const trace_skip_site &s = TRACE_SKIP[variant];
    const trace_skip_blocks &b = s.sets[set];
    const uint32_t loop_token = 0x1000030, endif_token = 0x1000015;
    if (s.at_iadd + s.iadd_count * 4 > code.size() ||
        memcmp(code.data() + s.at_iadd, s.iadd_game, s.iadd_count * 4) != 0 ||
        memcmp(code.data() + s.at_loop, &loop_token, 4) != 0 || memcmp(code.data() + s.at_end - 4, &endif_token, 4) != 0)
    {
        dd_log(reshade::log::level::warning, "SSR: the trace loop differs from the known one. No trace skip");
        return true;
    }
    memcpy(code.data() + s.at_iadd, b.iadd, s.iadd_count * 4);
    if (!dxbc_insert(code, s.at_end, b.end, b.end_count) || !dxbc_insert(code, s.at_body, b.test, b.test_count) ||
        !dxbc_insert(code, s.at_loop, b.pre, b.pre_count) || !dxbc_set_temps(code, s.temps + 5))
        return false;
    char text[96];
    snprintf(text, sizeof(text), "SSR: trace skip %s on trace %d (%u steps)", b.name, variant, steps);
    dd_log(reshade::log::level::info, text);
    return true;
}

#include "ssr_pyr_data.h"

// Skip empty steps and Fill misses read our min/max pyramid of the trace's depth. The scene hook builds it and binds it
// in T4's slot at the trace's draw (scene::wpyr_enable). Only the pyramid copy has them. The plain copy the game's bind
// sets keeps the strip skip above. So a draw the hook can't serve runs as it does with the setting off.
bool skip_on(const float *v)
{
    return v[SSR_TRACE_SKIP] >= 0.5f;
}

// Before each span of passes the copy reads the pyramid's cells under the span's texels. When no depth in them can be
// hit, the span is skipped. Spans of 64, 16, 4 and 1 passes, or fewer levels with fewer steps. Otherwise the game's
// pass runs unchanged. First hit wins. So hits, color and depth stay bit for bit the same. Where the game's loop
// differs from the known code the copy is made without it. False only if an insertion fails after the code was
// changed.
bool add_pyramid_skip(std::vector<uint8_t> &code, const float *v, int variant)
{
    if (variant < 0 || variant >= int(std::size(TRACE_SKIP)) || variant >= int(std::size(TRACE_PYR)))
        return true;
    const uint32_t steps = std::max(uint32_t(v[SSR_STEPS]) / 4 * 4, 4u);
    const float density = variant == 1 ? float(steps) : float(steps) * 0.75f;
    const int pick = density >= 512.0f ? 0 : density >= 256.0f ? 1 : 2;
    const trace_skip_site &s = TRACE_SKIP[variant];
    const trace_skip_blocks &b = TRACE_PYR[variant].sets[pick];
    const uint32_t loop_token = 0x1000030, endif_token = 0x1000015;
    if (s.at_iadd + s.iadd_count * 4 > code.size() ||
        memcmp(code.data() + s.at_iadd, s.iadd_game, s.iadd_count * 4) != 0 ||
        memcmp(code.data() + s.at_loop, &loop_token, 4) != 0 || memcmp(code.data() + s.at_end - 4, &endif_token, 4) != 0)
    {
        dd_log(reshade::log::level::warning, "SSR: the trace loop differs from the known one. No pyramid skip");
        return true;
    }
    memcpy(code.data() + s.at_iadd, b.iadd, s.iadd_count * 4);
    if (!dxbc_insert(code, s.at_end, b.end, b.end_count) || !dxbc_insert(code, s.at_body, b.test, b.test_count) ||
        !dxbc_insert(code, s.at_loop, b.pre, b.pre_count) || !dxbc_set_temps(code, TRACE_PYR[variant].temps + 4))
        return false;
    char text[96];
    snprintf(text, sizeof(text), "SSR: pyramid skip %s on trace %d (%u steps)", b.name, variant, steps);
    dd_log(reshade::log::level::info, text);
    return true;
}

// After the game's loop, where it found no hit, the ray walks the pyramid cell by cell (texel by texel at mip 0). It
// takes the first texel it passes behind by at most 2 x the game's tolerance plus Fill misses texel spans of its own
// depth. The game's post-loop code then runs on that point. Game hits never enter it.
bool add_trace_fill(std::vector<uint8_t> &code, const float *v, int variant)
{
    if (v[SSR_TRACE_FILL] <= 0.0f || variant < 0 || variant >= int(std::size(TRACE_PYR)))
        return true;
    const trace_pyr_site &p = TRACE_PYR[variant];
    if (p.at_fill + p.fill_game_count * 4 > code.size() ||
        memcmp(code.data() + p.at_fill, p.fill_game, p.fill_game_count * 4) != 0)
    {
        dd_log(reshade::log::level::warning, "SSR: the trace's post-loop code differs from the known one. No fill");
        return true;
    }
    std::vector<uint32_t> tokens(p.fill, p.fill + p.fill_count);
    tokens[p.fill_slot] = bits(v[SSR_TRACE_FILL]);
    if (!dxbc_insert(code, p.at_fill, tokens.data(), uint32_t(tokens.size())) || !dxbc_set_temps(code, p.temps + 4))
        return false;
    char text[96];
    snprintf(text, sizeof(text), "SSR: fill %.2f texels on trace %d", double(v[SSR_TRACE_FILL]), variant);
    dd_log(reshade::log::level::info, text);
    return true;
}

#include "ssr_seam_data.h"

// The trace tail. SideExit s > 0: the x edge fade becomes sat(1 - (|ndc x| - 1) / s) of the hit's own uv. It is 1 on
// screen and falls past the edge. The game's loop already tests the edge column there through its clamp sampler. The
// color of a hit past the edge is read half a texel of the read mip inside the edge. RayEndFade e > 0: alpha x
// sat((1 - t) / e). Hit color and depth stay bit for bit. Only the fade changes. The sites are the game's own
// instructions, found in the code after every other edit. So this runs last. The parts use r<temps> and
// r<temps + 1>. Where a site is missing or found twice the copy is made without the tail.
bool seam_find(const std::vector<uint8_t> &code, const uint32_t *tokens, size_t count, size_t &at, uint32_t &temps)
{
    if (code.size() < 32 || memcmp(code.data(), "DXBC", 4) != 0)
        return false;
    uint32_t chunks = 0;
    memcpy(&chunks, code.data() + 28, 4);
    size_t stream = 0;
    for (uint32_t i = 0; i < chunks && 32 + 4 * size_t(i) + 4 <= code.size(); ++i)
    {
        uint32_t c = 0;
        memcpy(&c, code.data() + 32 + 4 * size_t(i), 4);
        if (c + 16 <= code.size() && (memcmp(code.data() + c, "SHEX", 4) == 0 || memcmp(code.data() + c, "SHDR", 4) == 0))
            stream = c + 8;
    }
    if (stream == 0)
        return false;
    uint32_t length = 0;
    memcpy(&length, code.data() + stream + 4, 4);
    const size_t end = std::min(code.size(), stream + size_t(length) * 4);
    int found = 0;
    for (size_t p = stream + 8; p + 4 <= end;)
    {
        uint32_t token = 0;
        memcpy(&token, code.data() + p, 4);
        const uint32_t op = token & 0x7FF;
        uint32_t n = (token >> 24) & 0x7F;
        if (op == 53 && p + 8 <= end)
            memcpy(&n, code.data() + p + 4, 4);
        if (n == 0)
            return false;
        if (op == 104 && p + 8 <= end)
            memcpy(&temps, code.data() + p + 4, 4);
        if (p + count * 4 <= end && memcmp(code.data() + p, tokens, count * 4) == 0)
        {
            at = p;
            ++found;
        }
        p += size_t(n) * 4;
    }
    return found == 1;
}

std::vector<uint32_t> seam_part_tokens(const seam_part &part, uint32_t sx, float ks, float ke)
{
    std::vector<uint32_t> t(part.tokens, part.tokens + part.count);
    for (size_t i = 0; i < part.sx_count; ++i)
        t[part.sx[i]] = sx;
    for (size_t i = 0; i < part.sy_count; ++i)
        t[part.sy[i]] = sx + 1;
    for (size_t i = 0; i < part.ks_count; ++i)
        t[part.ks[i]] = bits(ks);
    for (size_t i = 0; i < part.ke_count; ++i)
        t[part.ke[i]] = bits(ke);
    return t;
}

bool add_trace_tail(std::vector<uint8_t> &code, const float *v, int variant)
{
    const bool side = v[SSR_SIDE_EXIT] > 0.0f, end = v[SSR_RAY_END_FADE] > 0.0f;
    if ((!side && !end) || variant < 0 || variant >= int(std::size(TRACE_SEAM)))
        return true;
    const trace_seam_site &t = TRACE_SEAM[variant];
    size_t at_hit = 0, at_fade = 0, at_colour = 0;
    uint32_t temps = 0;
    if (!seam_find(code, t.at_hit_mad, t.hit_mad_count, at_hit, temps) ||
        !seam_find(code, t.at_fade, t.fade_count, at_fade, temps) ||
        !seam_find(code, t.at_colour, t.colour_count, at_colour, temps) || temps == 0 || !(at_hit < at_fade) ||
        !(at_fade < at_colour))
    {
        dd_log(reshade::log::level::warning, "SSR: the trace's tail differs from the known one. No side exit or ray end fade");
        return true;
    }
    const float ks = side ? 1.0f / v[SSR_SIDE_EXIT] : 0.0f, ke = end ? 1.0f / v[SSR_RAY_END_FADE] : 0.0f;
    std::vector<uint32_t> fade;
    if (side)
    {
        const std::vector<uint32_t> a = seam_part_tokens(t.side, temps, ks, ke);
        fade.insert(fade.end(), a.begin(), a.end());
    }
    if (end)
    {
        const std::vector<uint32_t> a = seam_part_tokens(t.end, temps, ks, ke);
        fade.insert(fade.end(), a.begin(), a.end());
    }
    const std::vector<uint32_t> clamp = seam_part_tokens(t.clamp, temps, ks, ke),
                                save = seam_part_tokens(t.save, temps, ks, ke);
    // Back to front: the color read, after the fade product, before the hit's position.
    if ((side && !dxbc_insert(code, at_colour, clamp.data(), clamp.size())) ||
        !dxbc_insert(code, at_fade + t.fade_count * 4, fade.data(), fade.size()) ||
        (end && !dxbc_insert(code, at_hit, save.data(), save.size())) || !dxbc_set_temps(code, temps + 2))
        return false;
    char text[112];
    snprintf(text, sizeof(text), "SSR: trace tail on trace %d (side exit %.2f, ray end fade %.2f)", variant,
             double(v[SSR_SIDE_EXIT]), double(v[SSR_RAY_END_FADE]));
    dd_log(reshade::log::level::info, text);
    return true;
}

// make_ssr_copy for any trace variant, through its tables. Index 0 gives the same bytes as make_ssr_copy, apart
// from the trace skip. `pyramid`: the copy for the scene hook's pyramid in T4's slot.
bool make_trace_copy(std::vector<uint8_t> &code, const float *v, const trace_variant &t, bool pyramid)
{
    bool matches = code.size() == t.size;
    for (const site &where : t.sites)
        matches &= where.at + where.count * 4 <= code.size() &&
                   memcmp(code.data() + where.at, where.game, where.count * 4) == 0;
    for (const literal &where : t.literals)
        matches &= where.at + 4 <= code.size() && memcmp(code.data() + where.at, &where.game, 4) == 0;
    for (const rewrite &where : t.rewrites)
        matches &= where.at + where.count * 4 <= code.size() &&
                   memcmp(code.data() + where.at, where.game, where.count * 4) == 0;
    matches &= t.at_mip == 0 || read_u32(code, t.at_mip) == bits(1.0f);
    if (!matches)
        return false;
    const site &smoothing = t.sites[0], &thickness = t.sites[1], &length = t.sites[2], &count_itof = t.sites[3],
               &count_utof = t.sites[4], &count_loop = t.sites[5], &distance = t.sites[6], &edge_y = t.sites[7];
    if (differs(v, SSR_SMOOTHING))
        patch(code, smoothing, bits(v[SSR_SMOOTHING]));
    if (differs(v, SSR_THICKNESS))
        patch(code, thickness, bits(v[SSR_THICKNESS]));
    if (differs(v, SSR_LENGTH))
        patch(code, length, bits(v[SSR_LENGTH]));
    if (differs(v, SSR_STEPS))
    {
        const uint32_t samples = std::max(uint32_t(v[SSR_STEPS]) / 4 * 4, 4u);
        patch(code, count_itof, samples);
        patch(code, count_utof, samples);
        patch(code, count_loop, samples);
    }
    if (differs(v, SSR_DISTANCE_SMOOTHING))
        patch(code, distance, bits(v[SSR_DISTANCE_SMOOTHING]));
    if (differs(v, SSR_EDGE_Y))
        patch(code, edge_y, bits(v[SSR_EDGE_Y]));
    auto set = [&](const literal &where, float value) { memcpy(code.data() + where.at, &value, 4); };
    if (differs(v, SSR_FAR_DETAIL))
        set(t.literals[0], v[SSR_FAR_DETAIL]);
    if (differs(v, SSR_RAY_CUTOFF))
        set(t.literals[1], v[SSR_RAY_CUTOFF]);
    if (differs(v, SSR_SHORT_THICKNESS))
        set(t.literals[2], 1.0f / v[SSR_SHORT_THICKNESS]);
    if (differs(v, SSR_FAR_THICKNESS))
        set(t.literals[3], v[SSR_FAR_THICKNESS]);
    if (differs(v, SSR_JITTER))
        set(t.literals[4], v[SSR_JITTER]);
    if (differs(v, SSR_JITTER_RAMP))
        set(t.literals[5], v[SSR_JITTER_RAMP]);
    if (differs(v, SSR_START_OFFSET))
        set(t.literals[6], v[SSR_START_OFFSET]);
    if (differs(v, SSR_EDGE_X) || differs(v, SSR_EDGE_X_SHARPNESS) || differs(v, SSR_EDGE_Y_SHARPNESS))
    {
        patch(code, t.rewrites[0],
              {bits(-v[SSR_EDGE_X]), bits(v[SSR_EDGE_X_SHARPNESS]), bits(v[SSR_EDGE_Y_SHARPNESS])});
        patch(code, t.rewrites[1], {});
    }
    if (differs(v, SSR_INTENSITY))
    {
        patch(code, t.rewrites[2], {});
        patch(code, t.rewrites[3], {bits(v[SSR_INTENSITY])});
    }
    if (t.at_mip != 0 && differs(v, SSR_MIP_SCALE))
        write_u32(code, t.at_mip, bits(v[SSR_MIP_SCALE]));
    // Insertions last, back to front: they move everything after them.
    const bool refine = v[SSR_REFINE] >= 1.0f;
    if ((refine && memcmp(code.data() + t.at_hit, t.hit_game, sizeof(t.hit_game)) != 0) ||
        (differs(v, SSR_NOISE) && read_u32(code, t.at_noise) != bits(64.0f)))
        return false;
    if (differs(v, SSR_NOISE))
        for (int k = 0; k < 2; ++k)
            write_u32(code, t.at_noise + 4 * k, bits(v[SSR_NOISE]));
    if (refine)
    {
        std::vector<uint32_t> tokens(t.refine_start, t.refine_start + t.refine_start_count);
        for (int k = 0; k < int(v[SSR_REFINE]); ++k)
            tokens.insert(tokens.end(), t.refine_round, t.refine_round + t.refine_round_count);
        tokens.insert(tokens.end(), t.refine_end, t.refine_end + t.refine_end_count);
        if (!dxbc_insert(code, t.at_hit, tokens.data(), uint32_t(tokens.size())))
            return false;
    }
    // The skip sits inside the loop and the fill after it. Both go before the refinement. Inserted here, back to front.
    const int variant = int(&t - TRACE_VARIANTS);
    if (pyramid ? !add_trace_fill(code, v, variant) || !add_pyramid_skip(code, v, variant)
                : !add_trace_skip(code, v, variant))
        return false;
    // The tail finds its sites in the edited code. So it goes last.
    if (!add_trace_tail(code, v, variant))
        return false;
    uint32_t sum[4];
    dxbc_checksum(code.data(), code.size(), sum);
    memcpy(code.data() + 4, sum, 16);
    return true;
}

// The values a full-resolution trace gets. Softening and Smooth upscale only hide the half-resolution 2-pixel steps.
// So they are dropped, and their passes keep the game's pipelines at full size (see on_bind_pipeline). Steps,
// Thickness, Far thickness, Jitter, Start offset and Ray length are in units of the ray. They mean the same at any
// resolution. Noise spread at 64 maps one noise texel to one trace pixel at either size. Distance smoothing reads
// the pixel's own footprint. Hit refinement halves the remaining error in ray units each round. A full-resolution
// pixel is half as wide. So it takes one round more for the same error in pixels (up to 4).
void full_res_values(const float *v, float *out)
{
    memcpy(out, v, sizeof(float) * SSR_PARAMS);
    if (v[SSR_REFINE] >= 1.0f)
        out[SSR_REFINE] = std::min(v[SSR_REFINE] + 1.0f, SSR_DEFS[SSR_REFINE].max);
    out[SSR_SOFTEN] = SSR_DEFS[SSR_SOFTEN].game;
    out[SSR_UPSCALE] = SSR_DEFS[SSR_UPSCALE].game;
}

// Three quarters (1440x900 at 1920x1200). The game keeps the half-resolution trace FB8890 there at that size.
// A pixel is 2/3 of a half-resolution one. The same error in pixels takes log2(1.5) = 0.58 more refinement rounds.
// So one more (up to 4). Everything in ray units stays. The water lighting still upscales by 4/3. So Smooth upscale
// stays with the 4/3 texel (make_upscale_copy_ratio). Softening blends with the 4 neighbors one target pixel away.
// Its reach shrinks with the texel like the steps do. So the same value gives the same relative smoothing.
void three_quarter_values(const float *v, float *out)
{
    memcpy(out, v, sizeof(float) * SSR_PARAMS);
    if (v[SSR_REFINE] >= 1.0f)
        out[SSR_REFINE] = std::min(v[SSR_REFINE] + 1.0f, SSR_DEFS[SSR_REFINE].max);
}

const char *const RESOLUTION_NAMES[3] = {"Half", "Three quarters", "Full"};
const char *const SWITCH_NAMES[2] = {"Off", "On"};
const char *const ENV_FALLBACK_NAMES[3] = {"Off", "Map", "Map + past views"};
const char *const FAR_REFLECTION_NAMES[3] = {"Off", "Ripples", "Flat"};

bool is_resolve_shader(const shader_desc &shader)
{
    return shader.code != nullptr && shader.code_size == RESOLVE_SIZE &&
           memcmp(static_cast<const uint8_t *>(shader.code) + 4, RESOLVE_CHECKSUM, 16) == 0;
}

// The resolve's sibling 4ACEA99BE9933842: the same code with other matrix rows. It gets no copies. The scene hook's
// environment fallback runs at its draws too (ssr_resolve_bound).
const uint8_t RESOLVE_SIBLING_CHECKSUM[16] = {0xfb, 0xb6, 0x6b, 0x15, 0x93, 0x9c, 0xea, 0x49,
                                              0x69, 0x68, 0x5c, 0xc1, 0x5f, 0x6a, 0xe8, 0xea};
std::atomic<uint64_t> g_siblings[4];

bool is_resolve_sibling(const shader_desc &shader)
{
    return shader.code != nullptr && shader.code_size == RESOLVE_SIZE &&
           memcmp(static_cast<const uint8_t *>(shader.code) + 4, RESOLVE_SIBLING_CHECKSUM, 16) == 0;
}

// Patches the resolve for the softening. False if any place differs from the known code.
bool make_resolve_copy(std::vector<uint8_t> &code, const float *v)
{
    if (memcmp(code.data() + AT_RESOLVE_CURRENT, RESOLVE_CURRENT_GAME, sizeof(RESOLVE_CURRENT_GAME)) != 0 ||
        memcmp(code.data() + AT_RESOLVE_HISTORY, RESOLVE_HISTORY_GAME, sizeof(RESOLVE_HISTORY_GAME)) != 0 ||
        read_u32(code, AT_RESOLVE_TEMPS) != 0x2000068 || read_u32(code, AT_RESOLVE_TEMPS + 4) != 4)
        return false;
    write_u32(code, AT_RESOLVE_TEMPS + 4, 9);
    uint32_t tokens[std::size(RESOLVE_BLEND)];
    memcpy(tokens, RESOLVE_BLEND, sizeof(tokens));
    for (int i : RESOLVE_SOFT)
        tokens[i] = bits(v[SSR_SOFTEN]);
    if (!dxbc_insert(code, AT_RESOLVE_HISTORY + sizeof(RESOLVE_HISTORY_GAME), tokens, uint32_t(std::size(tokens))))
        return false;
    uint32_t sum[4];
    dxbc_checksum(code.data(), code.size(), sum);
    memcpy(code.data() + 4, sum, 16);
    return true;
}

// The resolve with Sharp in motion: the history weight n is scaled by s = sat(1 + bound - |offset|). offset is the
// game's own history offset in target texels. At rest it moves only by the jitter change, at most 1 render pixel
// per axis: bound = sqrt(2) x target width / render width. So s is 1 at rest (the game's blend) and 0 from one texel
// of real motion on (no blend of two frames). And the softening.
bool make_resolve_copy_ex(std::vector<uint8_t> &code, const float *v)
{
    const resolve_motion &r = RESOLVE_MOTION;
    const bool motion = v[SSR_HISTORY_MOTION] >= 0.5f;
    if (motion && (code.size() != r.size || memcmp(code.data() + 4, r.checksum, 16) != 0))
        return false;
    // Back to front: motion B (after the count's conversion), the softening with its history clamp, motion A (after
    // the history uv).
    if (motion && !dxbc_insert(code, r.at_motion_b, r.motion_b, uint32_t(r.motion_b_count)))
        return false;
    if (differs(v, SSR_SOFTEN) && !make_resolve_copy(code, v))
        return false;
    if (motion && (!dxbc_insert(code, r.at_motion_a, r.motion_a, uint32_t(r.motion_a_count)) ||
                   !dxbc_set_temps(code, 15)))
        return false;
    if (motion)
    {
        uint32_t sum[4];
        dxbc_checksum(code.data(), code.size(), sum);
        memcpy(code.data() + 4, sum, 16);
    }
    return true;
}

// True when the resolve gets edits to its history read.
bool history_edits(const float *v)
{
    return v[SSR_HISTORY_MOTION] >= 0.5f;
}

// The water lighting reads the half-resolution reflection with one bilinear sample. Bilinear has a kink at
// every texel. So reflected edges show 2-pixel steps. The smooth upscale adds a B-spline read (4 bilinear taps)
// and mixes it in by the setting. The SSR texel is 2 x the shader's own 1 / full-res size (CB2[0][52].xy).
int water_shader(const shader_desc &shader)
{
    if (shader.code == nullptr)
        return -1;
    for (int i = 0; i < int(std::size(UPSCALE_SHADERS)); ++i)
        if (shader.code_size == UPSCALE_SHADERS[i].size &&
            memcmp(static_cast<const uint8_t *>(shader.code) + 4, UPSCALE_SHADERS[i].checksum, 16) == 0)
            return i;
    return -1;
}

// False if the read or dcl_temps differ from the known code.
bool make_upscale_copy(std::vector<uint8_t> &code, const float *v, int which)
{
    const upscale_shader &u = UPSCALE_SHADERS[which];
    if (code.size() != u.size || u.at + sizeof(u.site) > code.size() ||
        memcmp(code.data() + u.at, u.site, sizeof(u.site)) != 0)
        return false;
    const upscale_filter &f = u.filter[v[SSR_UPSCALE_FILTER] >= 1.5f ? 1 : 0];
    std::vector<uint32_t> post(f.post, f.post + f.post_count);
    for (int i : f.k)
        post[i] = bits(v[SSR_UPSCALE]);
    if (!dxbc_set_temps(code, u.temps + f.temps) ||
        !dxbc_insert(code, u.at + sizeof(u.site), post.data(), post.size()) ||
        !dxbc_insert(code, u.at, f.pre, f.pre_count))
        return false;
    uint32_t sum[4];
    dxbc_checksum(code.data(), code.size(), sum);
    memcpy(code.data() + 4, sum, 16);
    return true;
}

// The first instruction of every upscale's pre block is mul rA.xy, CB2[0][52].xyxx, l(2.0, 2.0, 0, 0): the SSR texel
// as a multiple of the render pixel. Tokens 8 and 9 hold the two 2.0. The ratio replaces them (4/3 at three
// quarters). Same bytes as make_upscale_copy at 2.
const int UPSCALE_RATIO_AT[2] = {8, 9};

bool make_upscale_copy_ratio(std::vector<uint8_t> &code, const float *v, int which, float ratio)
{
    const upscale_shader &u = UPSCALE_SHADERS[which];
    if (code.size() != u.size || u.at + sizeof(u.site) > code.size() ||
        memcmp(code.data() + u.at, u.site, sizeof(u.site)) != 0)
        return false;
    const upscale_filter &f = u.filter[v[SSR_UPSCALE_FILTER] >= 1.5f ? 1 : 0];
    std::vector<uint32_t> pre(f.pre, f.pre + f.pre_count);
    for (int i : UPSCALE_RATIO_AT)
    {
        if (pre.size() <= size_t(i) || pre[i] != bits(2.0f))
            return false;
        pre[i] = bits(ratio);
    }
    std::vector<uint32_t> post(f.post, f.post + f.post_count);
    for (int i : f.k)
        post[i] = bits(v[SSR_UPSCALE]);
    if (!dxbc_set_temps(code, u.temps + f.temps) ||
        !dxbc_insert(code, u.at + sizeof(u.site), post.data(), post.size()) ||
        !dxbc_insert(code, u.at, pre.data(), pre.size()))
        return false;
    uint32_t sum[4];
    dxbc_checksum(code.data(), code.size(), sum);
    memcpy(code.data() + 4, sum, 16);
    return true;
}

// A pipeline from the slot's description with this pixel shader code. 0 on failure.
uint64_t make_pipeline(slot &s, const std::vector<uint8_t> &code)
{
    const auto *ps = static_cast<const shader_desc *>(s.desc->subs[s.desc->pixel_shader].data);
    std::vector<pipeline_subobject> subs = s.desc->subs;
    shader_desc patched = *ps;
    patched.code = code.data();
    patched.code_size = code.size();
    subs[s.desc->pixel_shader].data = &patched;
    pipeline copy = {0};
    if (!s.dev->create_pipeline(s.layout, uint32_t(subs.size()), subs.data(), &copy))
        return 0;
    s.made.push_back(copy.handle);
    return copy.handle;
}

// The water lighting shaders. The lake ones are UPSCALE_SHADERS in its order. The sea ones read no reflection:
// they get Water haze only (Far reflection is fitted to the lake ones).
const char *const LIGHTING_NAMES[5] = {"C8A90B477B4C9685", "88FB8D3F40C59B14", "2626C33EBA35B10C", "C935AC531FC1966E",
                                       "EDF5F48E368761D9"};
struct sea_shader
{
    size_t size;
    uint8_t checksum[16];
};
const sea_shader SEA_SHADERS[2] = {
    {23752, {0x11, 0x64, 0xbc, 0xf4, 0x06, 0x71, 0xb7, 0x34, 0x8f, 0x1f, 0x75, 0x28, 0x88, 0xe7, 0xd1, 0x86}},
    {29252, {0x7d, 0xad, 0xcf, 0x44, 0xed, 0x59, 0x5b, 0x69, 0x30, 0x81, 0x77, 0xa0, 0x18, 0xfb, 0x97, 0x7c}},
};
static_assert(std::size(UPSCALE_SHADERS) + std::size(SEA_SHADERS) == std::size(LIGHTING_NAMES), "one name each");

// The LIGHTING_NAMES index of a water lighting shader, or -1.
int lighting_shader(const shader_desc &shader)
{
    const int lake = water_shader(shader);
    if (lake >= 0 || shader.code == nullptr)
        return lake;
    for (int i = 0; i < int(std::size(SEA_SHADERS)); ++i)
        if (shader.code_size == SEA_SHADERS[i].size &&
            memcmp(static_cast<const uint8_t *>(shader.code) + 4, SEA_SHADERS[i].checksum, 16) == 0)
            return int(std::size(UPSCALE_SHADERS)) + i;
    return -1;
}

std::atomic<bool> g_clarity_logged[std::size(LIGHTING_NAMES)];
std::atomic<bool> g_floor_logged[std::size(LIGHTING_NAMES)];

// The water lighting's copy for a target size: 0 half, 1 three quarters (the upscale's 4/3 texel), 2 any other (no
// smooth upscale). Smooth upscale goes first: it needs the game's code at its known place. Water haze follows with a
// temp above the upscale's. Then Far reflection on the lake shaders (two temps above). One copy carries all three.
// False when nothing changed: the game's own pipeline then.
bool make_lighting_copy(std::vector<uint8_t> &code, const float *v, int water, int lighting, int size)
{
    bool changed = false;
    if (water >= 0 && size < 2 && differs(v, SSR_UPSCALE))
    {
        std::vector<uint8_t> up = code;
        if (size == 0 ? make_upscale_copy(up, v, water) : make_upscale_copy_ratio(up, v, water, 4.0f / 3.0f))
        {
            code.swap(up);
            changed = true;
        }
        else if (size == 0)
            dd_log(reshade::log::level::warning, "SSR: the game's water lighting differs from the known one. No "
                                                 "smooth upscale");
    }
    if (v[SSR_WATER_HAZE] < 1.0f)
    {
        const char *why = "unknown";
        if (clarity_patch(code, 1.0f - v[SSR_WATER_HAZE], &why))
            changed = true;
        else if (lighting >= 0 && lighting < int(std::size(LIGHTING_NAMES)) &&
                 !g_clarity_logged[lighting].exchange(true))
        {
            char text[160];
            snprintf(text, sizeof(text), "SSR: Water haze left water lighting %s alone (%s)", LIGHTING_NAMES[lighting],
                     why);
            dd_log(reshade::log::level::warning, text);
        }
    }
    // Far reflection: F_env = max(F_env, Schlick(F0, c)). Far water keeps its reflection at grazing angles. c is
    // the wave normal's n.V (Ripples) or flat water's up.V (Flat). Lake shaders only, after Water haze (its 1 - F
    // reads the floored F_env).
    const int floor = int(v[SSR_FAR_REFLECTION] + 0.5f);
    if (floor > 0 && water >= 0)
    {
        const char *why = "unknown";
        if (fresnel_floor_patch(code, floor == 1, &why))
            changed = true;
        else if (lighting >= 0 && lighting < int(std::size(LIGHTING_NAMES)) && !g_floor_logged[lighting].exchange(true))
        {
            char text[160];
            snprintf(text, sizeof(text), "SSR: Far reflection left water lighting %s alone (%s)",
                     LIGHTING_NAMES[lighting], why);
            dd_log(reshade::log::level::warning, text);
        }
    }
    return changed;
}

// Under g_lock. The three copies of a water lighting shader. Without smooth upscale they are one. The slot's
// current copies stay bound until the new set is stored. False when a copy could not be made.
bool apply_lighting(slot &s, const float *v)
{
    bool ok = true;
    const auto *ps = static_cast<const shader_desc *>(s.desc->subs[s.desc->pixel_shader].data);
    const auto *bytes = static_cast<const uint8_t *>(ps->code);
    const bool upscale = s.water >= 0 && differs(v, SSR_UPSCALE);
    uint64_t made[3] = {};
    for (int size = 0; size < 3; ++size)
    {
        if (size > 0 && !upscale)
        {
            made[size] = made[0];
            continue;
        }
        std::vector<uint8_t> code(bytes, bytes + ps->code_size);
        if (!make_lighting_copy(code, v, s.water, s.lighting, size))
            continue;
        made[size] = make_pipeline(s, code);
        if (made[size] == 0)
        {
            ok = false;
            dd_log(reshade::log::level::warning, "SSR: the changed water lighting could not be made. The game's own "
                                                 "stays");
        }
    }
    s.active = made[0];
    s.active_alt = made[1];
    s.active_full = made[2];
    return ok;
}

// The environment fallback's timing (scene::wenv_life, scene::wenv_tune). No copy reads it.
bool fallback_timing(int i)
{
    return i == SSR_PAST_VIEW_LIFE || i == SSR_ENV_MEMORY || i == SSR_ENV_UPDATE || i == SSR_REPLACE_COLOR ||
           i == SSR_REPLACE_DISTANCE || i == SSR_PAST_VIEW_ANGLE || i == SSR_PAST_VIEW_DISTANCE;
}

// Whether a slot's copies read value i. The water lighting reads only its three. The trace reads none of the
// lighting's or the resolve's. Everything else counts. So an unknown use rebuilds.
bool slot_reads(const slot &s, int i)
{
    if (fallback_timing(i))
        return false;
    const bool lighting_key =
        i == SSR_UPSCALE || i == SSR_UPSCALE_FILTER || i == SSR_WATER_HAZE || i == SSR_FAR_REFLECTION;
    if (s.lighting >= 0)
        return lighting_key;
    if (s.resolve)
        return !lighting_key;
    return !lighting_key && i != SSR_SOFTEN && i != SSR_ANGLE && i != SSR_HISTORY_MOTION;
}

// Under g_lock. Makes the slot's copies for the values v. They are stored together at the end. Until then the slot's
// current ones stay bound. False when one could not be made.
bool apply_to_ex(slot &s, const float *v)
{
    if (s.lighting >= 0)
        return apply_lighting(s, v);
    bool any = false;
    for (int i = 0; i < SSR_PARAMS; ++i)
        any |= s.resolve ? i == SSR_SOFTEN && differs(v, i)
                         : i != SSR_SOFTEN && i != SSR_UPSCALE && i != SSR_UPSCALE_FILTER && i != SSR_ANGLE &&
                               i != SSR_RESOLUTION && (i != SSR_MIP_SCALE || s.trace > 0) &&
                               i != SSR_HISTORY_MOTION && i != SSR_WATER_HAZE && i != SSR_FAR_REFLECTION &&
                               i != SSR_ENV_FALLBACK && !fallback_timing(i) &&
                               differs(v, i);
    any |= s.resolve && history_edits(v);
    uint64_t active = 0, alt = 0, pyr = 0;
    auto publish = [&](bool ok) {
        s.active = active;
        s.active_alt = alt;
        s.pyramid = pyr;
        return ok;
    };
    if (!any)
        return publish(true);
    const auto *ps = static_cast<const shader_desc *>(s.desc->subs[s.desc->pixel_shader].data);
    const auto *bytes = static_cast<const uint8_t *>(ps->code);
    std::vector<uint8_t> code(bytes, bytes + ps->code_size);
    if (!(s.resolve ? make_resolve_copy_ex(code, v) : make_trace_copy(code, v, TRACE_VARIANTS[s.trace], false)))
    {
        dd_log(reshade::log::level::warning, "SSR: the game's SSR shader differs from the known one. Left alone");
        return publish(true);
    }
    active = make_pipeline(s, code);
    if (active == 0)
    {
        dd_log(reshade::log::level::warning, "SSR: the changed shader could not be made. The game's own stays");
        return publish(false);
    }
    bool ok = true;
    // The trace's pyramid copy, for the scene hook.
    if (s.trace >= 0 && skip_on(v))
    {
        std::vector<uint8_t> codep(bytes, bytes + ps->code_size);
        if (make_trace_copy(codep, v, TRACE_VARIANTS[s.trace], true))
        {
            pyr = make_pipeline(s, codep);
            ok &= pyr != 0;
        }
        if (pyr == 0)
            dd_log(reshade::log::level::warning, "SSR: the pyramid copy of the trace could not be made. The plain one "
                                                 "stays");
    }
    // The resolve's second copy, for a full-size target: no softening, only the history read's edits.
    if (s.resolve && history_edits(v))
    {
        float plain[SSR_PARAMS];
        memcpy(plain, v, sizeof(plain));
        plain[SSR_SOFTEN] = SSR_DEFS[SSR_SOFTEN].game;
        std::vector<uint8_t> codef(bytes, bytes + ps->code_size);
        if (make_resolve_copy_ex(codef, plain))
        {
            alt = make_pipeline(s, codef);
            ok &= alt != 0;
        }
    }
    return publish(ok);
}

// Under g_lock. Rebuilds the slot's copies when a value they read changed since the last good build.
void apply_to(slot &s)
{
    // The full-resolution traces get the full-resolution values. The half-resolution trace also runs at three
    // quarters. When the setting asks for that, its copy gets the three-quarter values.
    float v[SSR_PARAMS];
    if (s.trace > 0)
        full_res_values(g_values, v);
    else if (s.trace == 0 && int(g_values[SSR_RESOLUTION] + 0.5f) == 1)
        three_quarter_values(g_values, v);
    else
        memcpy(v, g_values, sizeof(v));
    // Fill misses needs the pyramid.
    if (!skip_on(v))
        v[SSR_TRACE_FILL] = SSR_DEFS[SSR_TRACE_FILL].game;
    float key[SSR_PARAMS];
    for (int i = 0; i < SSR_PARAMS; ++i)
        key[i] = slot_reads(s, i) ? v[i] : 0.0f;
    if (s.built_valid && memcmp(key, s.built, sizeof(key)) == 0)
        return;
    s.built_valid = apply_to_ex(s, v);
    memcpy(s.built, key, sizeof(key));
}

void apply_all()
{
    std::lock_guard lock(g_lock);
    for (slot &s : g_slots)
        if (s.game.load() != 0)
            apply_to(s);
    // The scene hook's pyramid route runs while the values ask for it. A trace copy made later finds it on.
    scene::wpyr_enable(skip_on(g_values));
    // The environment fallback rides on the pyramid route (its map and rays are made at the trace's draw). 1 the
    // map, 2 the map and the past views.
    const float env = skip_on(g_values) ? g_values[SSR_ENV_FALLBACK] : 0.0f;
    // The fallback's rays repeat the trace copy's: a value the copy keeps at the game's is read live there (-1).
    scene::wenv_set(env >= 0.5f ? 1.0f : 0.0f, differs(g_values, SSR_SMOOTHING) ? g_values[SSR_SMOOTHING] : -1.0f,
                    env >= 1.5f,
                    differs(g_values, SSR_DISTANCE_SMOOTHING) ? g_values[SSR_DISTANCE_SMOOTHING] : -1.0f,
                    g_values[SSR_FAR_DETAIL]);
    scene::wenv_life(g_values[SSR_ENV_MEMORY], g_values[SSR_PAST_VIEW_LIFE]);
    scene::wenv_tune(g_values[SSR_ENV_UPDATE], g_values[SSR_REPLACE_COLOR], g_values[SSR_REPLACE_DISTANCE],
                     g_values[SSR_PAST_VIEW_ANGLE], g_values[SSR_PAST_VIEW_DISTANCE]);
}

void on_init_pipeline(device *dev, pipeline_layout layout, uint32_t count, const pipeline_subobject *subobjects,
                      pipeline pipe)
{
    if (dev->get_api() != device_api::d3d12)
        return;
    bool ours = false, resolve = false;
    int lighting = -1;
    int trace = -1;
    for (uint32_t i = 0; i < count; ++i)
        if (subobjects[i].type == pipeline_subobject_type::pixel_shader && subobjects[i].data != nullptr)
        {
            const auto &shader = *static_cast<const shader_desc *>(subobjects[i].data);
            if (is_resolve_sibling(shader))
            {
                for (auto &h : g_siblings)
                {
                    uint64_t none = 0;
                    if (h.compare_exchange_strong(none, pipe.handle))
                        break;
                }
                return;
            }
            if (trace < 0)
                trace = trace_variant_of(shader);
            ours |= trace >= 0;
            resolve |= is_resolve_shader(shader);
            if (lighting < 0)
                lighting = lighting_shader(shader);
        }
    if (!ours && !resolve && lighting < 0)
        return;

    auto *desc = new stored_desc();
    if (!desc->copy(count, subobjects))
    {
        char text[128];
        snprintf(text, sizeof(text),
                 "SSR: the game's SSR pipeline has an unexpected description (sub-object type %u). Left alone",
                 desc->unknown_type);
        delete desc;
        dd_log(reshade::log::level::warning, text);
        return;
    }
    std::lock_guard lock(g_lock);
    for (slot &s : g_slots)
    {
        if (s.game.load() != 0)
            continue;
        s.dev = dev;
        s.layout = layout;
        s.desc = desc;
        s.resolve = resolve;
        s.lighting = trace < 0 && !resolve ? lighting : -1;
        s.water = s.lighting >= 0 && s.lighting < int(std::size(UPSCALE_SHADERS)) ? s.lighting : -1;
        s.trace = trace;
        s.built_valid = false;
        apply_to(s);
        s.game = pipe.handle;
        g_ready = true;
        if (g_logged.fetch_add(1) < 4)
            dd_log(reshade::log::level::info, "SSR: found the game's SSR shader");
        return;
    }
    delete desc;
    dd_log(reshade::log::level::warning, "SSR: the game made its SSR pipeline more often than expected");
}

void on_destroy_pipeline(device *dev, pipeline pipe)
{
    if (pipe.handle == 0)
        return;
    for (auto &h : g_siblings)
    {
        uint64_t mine = pipe.handle;
        h.compare_exchange_strong(mine, 0);
    }
    for (slot &s : g_slots)
    {
        if (s.game.load() != pipe.handle)
            continue;
        std::lock_guard lock(g_lock);
        s.game = 0;
        s.active = 0;
        s.active_alt = 0;
        s.active_full = 0;
        s.pyramid = 0;
        for (uint64_t handle : s.made)
            dev->destroy_pipeline({handle});
        s.made.clear();
        s.built_valid = false;
        delete s.desc;
        s.desc = nullptr;
    }
}

void on_bind_pipeline(command_list *cmd, pipeline_stage stages, pipeline pipe)
{
    if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::pixel_shader)) == 0)
        return;
    for (const slot &s : g_slots)
        if (s.game.load(std::memory_order_acquire) == pipe.handle)
        {
            // A full-size target needs no smooth upscale or softening. So the game's own resolve runs. A three-quarter
            // target takes the water copy made for its 4/3 texel. Any other size or none read yet takes the water copy
            // without smooth upscale. Smooth upscale only knows these two texels. Water haze and Far reflection need
            // none.
            const int live = ssr_res_live();
            const uint64_t active = s.lighting >= 0 ? (live == 0   ? s.active.load(std::memory_order_acquire)
                                                       : live == 1 ? s.active_alt.load(std::memory_order_acquire)
                                                                   : s.active_full.load(std::memory_order_acquire))
                                    : s.resolve && live == 2 ? s.active_alt.load(std::memory_order_acquire)
                                                             : s.active.load(std::memory_order_acquire);
            // Set on the D3D12 list directly. ReShade's bind_pipeline would also reset the primitive topology.
            if (active != 0)
                if (auto *native = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native()); native != nullptr)
                    native->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(active));
            diagnostics_bound(cmd, PASS_REFLECTIONS, active != 0);
            return;
        }
}
} // namespace

const param_def SSR_DEFS[SSR_PARAMS] = {
    {"Smoothing", "Smoothing", "Calms the water before it reflects. Higher flickers less\n"
     "but shows fewer ripples. The game uses 0.70.",
     0.70f, 0.5f, 1, "%.2f", false, false, false},
    {"Thickness", "Thickness", "Fills small gaps in reflections. Lower looks more natural\n"
     "with many steps. The game uses 2.0.",
     2, 1, 8, "%.1f", false, false, false},
    {"RayLength", "Ray length", "How far reflection rays reach. A longer ray needs more steps\n"
     "for the same detail. The game uses 1.6.",
     1.6f, 0.4f, 32, "%.1f", false, true, true},
    {"Steps", "Steps", "How finely each reflection is traced. More gives sharper reflections\n"
     "of thin things like reeds and posts. The game uses 128.",
     128, 128, 4096, "%.0f", true, true, false},
    {"DistanceSmoothing", "Distance smoothing", "How much the water flattens with distance. Higher is calmer\n"
     "and steadier far away. The game uses 0.05.",
     0.05f, 0.005f, 0.5f, "%.3f", false, true, true},
    {"FarDetail", "Far ripple detail", "Higher keeps more ripple detail in far water by flattening it less.\n"
     "The game uses 0.010.",
     0.01f, 0.001f, 0.1f, "%.3f", false, true, true},
    {"RayCutoff", "Ray cutoff", "Rays bouncing back toward the camera get no reflection. Higher lets\n"
     "more of them through. The game uses 0.866.",
     0.86602f, 0.5f, 1, "%.3f", false, false, true},
    {"ShortThickness", "Short ray thickness", "Thickness for short rays, near what they reflect. Higher fills\n"
     "more holes there. The game uses 1.43.",
     1.0f / 0.7f, 1, 3.3f, "%.2f", false, false, true},
    {"FarThickness", "Far thickness", "Lower finds reflections on far water instead of ending early.\n"
     "Fewer steps need more of it. The game uses 0.018.",
     0.0175f, 0.002f, 0.1f, "%.3f", false, true, false},
    {"Jitter", "Jitter", "Hides banding in reflections. Fewer steps need more of it.\n"
     "The game uses 1.50.",
     1.5f, 0, 4, "%.2f", false, false, false},
    {"JitterRamp", "Jitter ramp", "How many steps the jitter takes to come in fully. Higher brings it\n"
     "in more gradually. The game uses 0.10.",
     0.1f, 0.01f, 1, "%.2f", false, true, true},
    {"StartOffset", "Start offset", "How far from the surface the first sample is. Higher avoids\n"
     "self-reflection specks but misses contact. The game uses 0.0125.",
     0.0125f, 0.001f, 0.1f, "%.4f", false, true, true},
    {"EdgeReachTopBottom", "Edge reach, top and bottom", "How close to the top and bottom of the screen reflections reach\n"
     "before fading. Higher shows more of tall things in the water. The game uses 0.70.",
     0.70f, 0.7f, 1, "%.2f", false, false, false},
    {"EdgeReachSides", "Edge reach, sides", "How close to the sides of the screen reflections reach before fading.\n"
     "Higher keeps them closer to the edges. The game uses 0.95.",
     0.95f, 0.5f, 1, "%.2f", false, false, false},
    {"EdgeSharpnessSides", "Edge sharpness, sides", "How quickly reflections fade at the sides of the screen.\n"
     "Higher is a shorter and harder fade. The game uses 20.",
     20, 1, 100, "%.0f", false, true, false},
    {"EdgeSharpnessTopBottom", "Edge sharpness, top and bottom", "How quickly reflections fade at the top and bottom\n"
     "of the screen. Higher is a shorter and harder fade. The game uses 3.3.",
     3.3333f, 0.5f, 50, "%.1f", false, true, false},
    {"Intensity", "Intensity", "Brightness of the reflections. The game uses 1.00.",
     1, 0, 1.5f, "%.2f", false, false, false},
    {"NoiseTexels", "Noise spread", "How finely the ray start noise spreads over the pixels.\n"
     "128 makes the grain finer. The game uses 64.",
     64, 64, 128, "%.0f", true, false, false},
    {"Softening", "Softening", "Blends each reflection pixel with its neighbors to hide the blocky look.\n"
     "Not used at full resolution. The game uses 0.",
     0, 0, 1, "%.2f", false, false, false},
    {"Refinement", "Hit refinement", "Extra depth checks to find the exact point a ray hits. The game uses 0.",
     0, 0, 4, "%.0f", true, false, false},
    {"SmoothUpscale", "Smooth upscale", "Reads the reflection with a smooth filter that removes its steps.\n"
     "Not used at full resolution. The game uses 0.",
     0, 0, 1, "%.2f", false, false, false},
    {"UpscaleFilter", "Upscale filter", "The smooth upscale's filter. 1 is soft (4 reads).\n"
     "2 is sharp (13 reads) with a little more detail. Bright reflections at night can show steps.",
     1, 1, 2, "%.0f", true, false, true},
    {"ReflectionAngle", "Reflection angle", "How steeply the camera can look down before reflections fade out.\n"
     "The game fades them from 25 to 35 degrees.",
     35, 35, 80, "%.0f deg", false, false, false},
    {"Resolution", "Resolution", "Three quarters and Full give sharper reflections and cost more.\n"
     "The game uses Half.",
     0, 0, 2, "%.0f", true, false, false},
    {"RoughnessBlur", "Roughness blur", "At full resolution the game blurs reflections by the water's roughness\n"
     "and their distance. Lower is sharper. 0 is none. The game uses 1.00.",
     1, 0, 1.5f, "%.2f", false, false, true},
    {"SharpInMotion", "Sharp in motion", "Keeps reflections from trailing during camera motion. In motion each frame\n"
     "shows only its own reflection. The game has it off.",
     0, 0, 1, "%.0f", true, false, false},
    {"SkipEmptySteps", "Skip empty steps", "Skips reflection steps that cannot hit anything. The image stays the same.\n"
     "It saves the most with many steps. The game has it off.",
     0, 0, 1, "%.0f", true, false, false},
    {"FillMisses", "Fill misses", "Rays the steps miss search again for the first surface they pass behind.\n"
     "The value is the thickness in reflection pixels. The game uses 0.",
     0, 0, 4, "%.2f", false, false, false},
    {"WaterHaze", "Water haze", "How much light glows from inside the water. Lower removes the milky look\n"
     "on far water. The game uses 1.",
     1, 0, 1, "%.2f", false, false, false},
    {"SideExit", "Side exit", "Rays that leave the screen at the left or right keep testing the edge.\n"
     "Their hits fade out this far past it, in screen half widths. 0 is the game's.",
     0, 0, 1, "%.2f", false, false, true},
    {"RayEndFade", "Ray end fade", "Reflections fade out over this last share of the ray. 0 is the game's.",
     0, 0, 0.5f, "%.2f", false, false, true},
    {"EnvironmentFallback", "Environment fallback", "Fills water reflections that leave the screen.\n"
     "Map uses what the camera saw before. Map + past views also searches\n"
     "earlier views of the scene. This fills near shores and bridges. The game uses Off.",
     0, 0, 2, "%.0f", true, false, false},
    {"FarReflection", "Far reflection", "Keeps far water reflecting at low angles. The game lets it fade there.\n"
     "Ripples keeps each ripple's own shine. Flat treats the water as flat. The game uses Off.",
     0, 0, 2, "%.0f", true, false, false},
    {"PastViewLifetime", "Past view lifetime", "How long a past view is used, in seconds. It fades out over the last\n"
     "two thirds. Shorter forgets moved things sooner.",
     45, 10, 300, "%.0f s", true, false, false},
    {"EnvironmentMemory", "Environment memory", "How long the fallback remembers what is out of view, in seconds.\n"
     "Its confidence in what it saw there halves over this time.",
     60, 10, 900, "%.0f s", true, false, false},
    {"EnvironmentUpdate", "Environment update", "How much of what the screen shows now goes into the fallback each frame.\n"
     "Higher clears old content faster. Lower is steadier on rippling water.",
     0.5f, 0.05f, 1, "%.2f", false, false, false},
    {"ReplaceThresholdColor", "Replace threshold, color", "How much a spot's color must change for the new view to replace\n"
     "the stored one at once instead of blending in. Lower clears moving things faster. 0 turns it off.",
     0.5f, 0, 2, "%.2f", false, false, false},
    {"ReplaceThresholdDistance", "Replace threshold, distance", "How much a spot's distance must change for the new view to\n"
     "replace the stored one at once. Lower clears moving things faster. 0 turns it off.",
     0.25f, 0, 1, "%.2f", false, false, false},
    {"PastViewSpacingAngle", "Past view spacing, angle", "How far the camera turns before a new past view is kept.\n"
     "Lower keeps newer views. The 6 kept views then cover less of the surroundings.",
     10, 1, 90, "%.0f deg", true, false, false},
    {"PastViewSpacingDistance", "Past view spacing, distance", "How far the camera moves before a new past view is kept.\n"
     "Lower keeps newer views. The 6 kept views then cover less of the surroundings.",
     1, 0.1f, 10, "%.1f m", false, false, false},
};

// The presets change only tested values. Smoothing stays at the game's 0.70 (higher looked less real and showed the
// fallback seam more). More steps give sharper thin reflections. Thickness is counted in steps. So it is already
// tighter with more steps. It falls from the game's 2.0 to 1.0. Below 1.0 a surface crossed between two steps can be
// missed. Jitter falls as the steps rise. Edge reach top and bottom 0.85 with sharpness 1.5 in every Fidelity preset:
// a wide crossfade into the environment fallback instead of a cut at the screen edge. Far thickness 0.010 finds far
// reflections instead of the plain fallback. Lower adds noise in reflections of trees. Sharp in motion keeps the
// history only at rest. Skip empty steps and Fill misses are on in every Fidelity preset. Environment fallback is Map
// at I and II and Map + past views at III. Past view lifetime 45 s (15 full, 30 fading) and Environment memory 60 s
// clear moved things sooner than the 90 s and 300 s of 0.9.3. Environment update, the replace thresholds and the past
// view spacing are the values the fallback was tested with. Game never runs the fallback and keeps the game's loop.
// Water haze 0 is the physical 1 - F. It cuts the veil on far and mid water and keeps the contrast. Far reflection is
// Ripples in every Fidelity preset: far water keeps its reflection and each ripple its own n.V.
const float SSR_PRESET_VALUES[PRESETS][SSR_PARAMS] = {
    {0.70f, 2, 1.6f, 128, 0.05f, 0.01f, 0.86602f, 1.0f / 0.7f, 0.0175f, 1.5f, 0.1f, 0.0125f, 0.70f, 0.95f, 20,
     3.3333f, 1, 64, 0, 0, 0, 1, 35, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 45, 60, 0.5f, 0.5f, 0.25f, 10, 1},
    {0.70f, 1.6f, 1.6f, 512, 0.05f, 0.01f, 0.86602f, 1.0f / 0.7f, 0.010f, 1.25f, 0.1f, 0.0125f, 0.85f, 0.95f, 20,
     1.5f, 1, 128, 0.17f, 2, 0.33f, 1, 43, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1, 45, 60, 0.5f, 0.5f, 0.25f, 10, 1},
    {0.70f, 1.3f, 1.6f, 1024, 0.05f, 0.01f, 0.86602f, 1.0f / 0.7f, 0.010f, 1.0f, 0.1f, 0.0125f, 0.85f, 0.95f, 20,
     1.5f, 1, 128, 0.33f, 3, 0.67f, 1, 52, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1, 45, 60, 0.5f, 0.5f, 0.25f, 10, 1},
    {0.70f, 1, 1.6f, 4096, 0.05f, 0.01f, 0.86602f, 1.0f / 0.7f, 0.010f, 0.5f, 0.1f, 0.0125f, 0.85f, 0.95f, 20,
     1.5f, 1, 128, 0.5f, 4, 1.0f, 1, 60, 2, 1, 1, 1, 1, 0, 0, 0, 2, 1, 45, 60, 0.5f, 0.5f, 0.25f, 10, 1},
};

void ssr_register()
{
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
}

void ssr_unregister()
{
    ssr_res_restore();
    reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
}

void ssr_set(const float values[SSR_PARAMS])
{
    {
        std::lock_guard lock(g_lock);
        bool same = true;
        for (int i = 0; i < SSR_PARAMS; ++i)
        {
            const float v = std::clamp(values[i], SSR_DEFS[i].min, SSR_DEFS[i].max);
            same &= g_values[i] == v;
            g_values[i] = v;
        }
        ssr_angle_set(g_values[SSR_ANGLE]);
        ssr_res_set(int(g_values[SSR_RESOLUTION] + 0.5f));
        static bool first = true;
        if (same && !first)
            return;
        first = false;
    }
    apply_all();
}

bool ssr_ready()
{
    return g_ready.load();
}

const char *ssr_value_name(const param_def &def, float value)
{
    const int i = int(value + 0.5f);
    if (&def == &SSR_DEFS[SSR_RESOLUTION])
        return i >= 0 && i < 3 ? RESOLUTION_NAMES[i] : nullptr;
    if (&def == &SSR_DEFS[SSR_ENV_FALLBACK])
        return i >= 0 && i < 3 ? ENV_FALLBACK_NAMES[i] : nullptr;
    if (&def == &SSR_DEFS[SSR_FAR_REFLECTION])
        return i >= 0 && i < 3 ? FAR_REFLECTION_NAMES[i] : nullptr;
    const bool on_off = &def == &SSR_DEFS[SSR_HISTORY_MOTION] || &def == &SSR_DEFS[SSR_TRACE_SKIP];
    return on_off && i >= 0 && i < 2 ? SWITCH_NAMES[i] : nullptr;
}

// Smooth upscale and Softening only act below full resolution. Fill misses and Environment fallback need the depth
// pyramid route (Skip empty steps).
const char *ssr_inactive_note(int param, const float values[SSR_PARAMS])
{
    const bool full = values[SSR_RESOLUTION] >= 1.5f;
    if (full && (param == SSR_UPSCALE || param == SSR_SOFTEN))
        return "Used below full resolution.";
    if ((param == SSR_TRACE_FILL || param == SSR_ENV_FALLBACK) && !skip_on(values))
        return "Needs Skip empty steps.";
    const float env = skip_on(values) ? values[SSR_ENV_FALLBACK] : 0.0f;
    const bool views = param == SSR_PAST_VIEW_LIFE || param == SSR_PAST_VIEW_ANGLE || param == SSR_PAST_VIEW_DISTANCE;
    if (fallback_timing(param) && !views && env < 0.5f)
        return "Needs Environment fallback.";
    if (views && env < 1.5f)
        return "Needs Environment fallback Map + past views.";
    return nullptr;
}

uint64_t ssr_trace_pyramid(uint64_t game_pipeline, uint64_t *plain)
{
    if (game_pipeline == 0)
        return 0;
    for (const slot &s : g_slots)
        if (s.game.load(std::memory_order_acquire) == game_pipeline)
        {
            const uint64_t p = s.pyramid.load(std::memory_order_acquire);
            if (plain != nullptr)
                *plain = s.active.load(std::memory_order_acquire);
            return p;
        }
    return 0;
}

uint64_t ssr_resolve_bound(uint64_t game_pipeline)
{
    if (game_pipeline == 0)
        return 0;
    for (const auto &h : g_siblings)
        if (h.load(std::memory_order_acquire) == game_pipeline)
            return game_pipeline;
    for (const slot &s : g_slots)
        if (s.resolve && s.game.load(std::memory_order_acquire) == game_pipeline)
        {
            const uint64_t a = ssr_res_live() == 2 ? s.active_alt.load(std::memory_order_acquire)
                                                   : s.active.load(std::memory_order_acquire);
            return a != 0 ? a : game_pipeline;
        }
    return 0;
}
