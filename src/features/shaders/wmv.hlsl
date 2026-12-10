// Multi-view SSR for the water's missed rays (research-data/water_seam_rootfix.md "multi-view SSR").
// A single-center map stores one surface per direction seen from one point. So near shores and the near side of a
// bridge are lost. A reflection sees them from the water's mirror point. These passes keep a ring of past views (the
// trace's lit color in the map's units and the distance from that view's camera to each pixel's surface, half
// resolution). They march a missed ray in world space through the stored views and test it against each view's depth
// as the screen-space trace does. Fallbacks: the v3 map (already in the fill's result), then the game's probe.
//
// Binding: the scene hook's dispatch binds 7 SRVs (t0..t6) and always its camera block at t7. Every pass here uses
// t0..t6 only. Meta is an R32_FLOAT texture (4 floats an entry along x: typed UAV loads of R32_FLOAT need no optional
// capability). At the end of the trace's passes the add-on copies it into the rows buffer at element 128 (row k of the
// texture at element 128 + 16 k). The fill reads it there.
//
//   CSMVDecide   one thread at the trace draw. Clears the ring on request (P2.y), on a camera cut (the camera moved
//                more than P3.z meters since the previous frame, when that frame had a trace: a teleport, a load or a
//                cut) or when the camera is more than P3.x meters from the newest view. Views older than P3.y seconds
//                or whose color scale CB1[62].x differs from this frame's by more than the ratio P1.w count as empty.
//                Adds this view when its center direction differs from every live one by more than P1.x radians or its
//                camera by more than P1.y meters: to an empty slot, else the oldest. Always writes slot N (this frame,
//                for the ghost rule).
//   CSMVCapture  half resolution at the trace draw: per half-res texel its center-ish full-res texel (2i + 1) when it
//                holds geometry (T3.a > 0.5, T4 >= 0): color T3 x CB1[62].x, distance from the camera (0: sky or
//                water). Into slot N every frame, and into the slot CSMVDecide chose.
//   CSMVFill     trace size at the resolve, after the map's fill (its result is an input and the output is another
//                texture: no read-write of one texture). Texels the map already fills fully are copied. For every other
//                traced texel below full alpha the ray P + R s is marched (P2.w steps: a quarter linear to 2 m, the
//                rest log to 3 km) through at most P3.z live views (those whose center direction is closest to R). In a
//                view a sample behind the stored surface is a hit when the ray crossed it since the last sample or lies
//                within the thickness P1.z + P1.w x distance (a thin object between two samples). Otherwise the ray
//                passed behind it. A hit is refined (6 bisections). The nearest step with a weighted hit wins. Its
//                confidence is
//                  age      1 until P3.x seconds, falling to 0 at P3.x + P3.y
//                  angle    the stored view saw the point from a direction close to the reflection's (1 within ~37 deg,
//                           0 beyond 60 deg)
//                  quality  1 - (r - d) / thickness
//                  edge     the fade over the last 3% of that view's border
//                  ghost    0 when this frame's view (slot N) sees the point's direction and shows a surface farther
//                           than the point or none (the stored object is gone): the march goes on past it
//                  map      x (1 - the map's confidence): the views fill what the map can't
//                out = o0 + I (rgb c rest, c rest) + (fill - o0)(1 - c).
//
// Atlas (color R11G11B10_FLOAT, distance R16_FLOAT): slot k at x offset k x the half width, slots 0..N-1 the ring,
// slot N this frame. Meta entries (float4) per slot k (row k, 0..N): 0..3 the view-projection rows (world to clip),
// 4 (camera, 1 valid), 5 (center direction, color scale), 6 (time of capture in seconds, frame mod 2^20, 0, 0).
// Row N + 1 entry 0: x the ring slot written this frame (-1 none).

#include "common.hlsli"

#define CB1(i) Rows[i]
#define CB2(i) Rows[77 + (i)]
#define MV_META 128 // the rows buffer element of meta row 0, entry 0 (row stride 16)
#define MV_MAX_N 6  // the most ring slots (scene_inject.cpp MV_N <= MV_MAX_N, static_assert there)
#ifndef MV_PICK
#define MV_PICK 1   // the most views CSMVFill tests a texel (scene_inject.cpp MV_VIEWS): per-view state in registers
#endif
#define MV_FRAME_MASK 0xFFFFFu // the frame number kept mod 2^20: exact in a float
#define MV_ATLAS_MAX 16384 // the atlas' widest row (D3D12's texture limit): slots wrap to more rows past it

// Slot k's corner in the atlas: MV_ATLAS_MAX / w slots a row (scene_inject.cpp mv_atlas_size makes it so).
uint2 mv_slot(uint k, uint w, uint h)
{
    const uint cols = max(MV_ATLAS_MAX / w, 1u);
    return uint2(k % cols * w, k / cols * h);
}

// The distance atlas also holds, below the slots (from row mv_tiles_y), each slot's MV_TILE tile minimum of the stored
// distances (empty texels not counted, a tile without any: 65504), rounded down: a point nearer to the view's camera
// than its tile's minimum lies in front of every texel there (CSMVFill skips such stretches of the march).
#define MV_TILE 16 // the capture's group size too (scene_inject.cpp MV_TILE)
#define MV_SPAN 8 // samples a tile test covers (CSMVFill, P2.x & 64)
#define MV_REACH 2 // the most tiles a tile test spans per axis, less 1 (2: 3 x 3 tiles)
uint mv_tiles_y(uint n, uint w, uint h)
{
    const uint cols = max(MV_ATLAS_MAX / w, 1u);
    return (n + cols - 1) / cols * h;
}

uint2 mv_tile_at(uint k, uint2 tile, uint n, uint w, uint h)
{
    const uint tw = (w + MV_TILE - 1) / MV_TILE, th = (h + MV_TILE - 1) / MV_TILE, cols = max(MV_ATLAS_MAX / w, 1u);
    return tile + uint2(k % cols * tw, mv_tiles_y(n, w, h) + k / cols * th);
}

// The coarse level: the minimum of MV_COARSE x MV_COARSE tiles (MV_TILE x MV_COARSE texels a side). A coarse tile
// without any stored surface (all sky or water) holds 65504. It sits in the tile rows to the right of the fine tiles.
// The atlas is w wide a slot. The fine tiles take w / MV_TILE of it and the coarse w / (MV_TILE MV_COARSE).
#define MV_COARSE 4
uint2 mv_coarse_at(uint k, uint2 tile, uint n, uint w, uint h)
{
    const uint tw = (w + MV_TILE - 1) / MV_TILE, ct = MV_TILE * MV_COARSE, cw = (w + ct - 1) / ct, chh = (h + ct - 1) / ct,
               cols = max(MV_ATLAS_MAX / w, 1u);
    return tile + uint2(min(n, cols) * tw + k % cols * cw, mv_tiles_y(n, w, h) + k / cols * chh);
}

StructuredBuffer<float4> Rows : register(t2);   // the trace's CB1 rows 0..76, CB2 rows 0..16; [96] state; [128..] meta

float3 unproject_abs(float2 uv, float device)
{
    const float4 ndc = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, abs(device) * CB2(12).x + CB2(12).y, 1.0);
    const float4 p = float4(dot(ndc, CB1(73)), dot(ndc, CB1(74)), dot(ndc, CB1(75)), dot(ndc, CB1(76)));
    return p.xyz / p.w;
}

// The direction of the view's center (ndc 0, 0), from the inverse view-projection.
float3 center_direction()
{
    const float4 n = float4(0.0, 0.0, 0.5, 1.0);
    const float4 p = float4(dot(n, CB1(73)), dot(n, CB1(74)), dot(n, CB1(75)), dot(n, CB1(76)));
    return normalize(p.xyz / p.w - CB1(2).xyz);
}

// ---------------------------------------------------------------- decide (1 thread) and capture (half resolution)

Texture2D<float4> SceneColor : register(t0);   // the trace's T3 (s4 t2)
Texture2D<float> TraceDepth : register(t1);     // the trace's T4 (s4 t3)
RWTexture2D<float> MetaRW : register(u0);       // R32_FLOAT, 32 x (N + 2)
RWTexture2D<float3> AtlasColorRW : register(u1); // R11G11B10_FLOAT
RWTexture2D<float> AtlasDistRW : register(u2);

float4 meta_get(uint e, uint k)
{
    return float4(MetaRW[uint2(e * 4, k)], MetaRW[uint2(e * 4 + 1, k)], MetaRW[uint2(e * 4 + 2, k)],
                  MetaRW[uint2(e * 4 + 3, k)]);
}

void meta_set(uint e, uint k, float4 v)
{
    MetaRW[uint2(e * 4, k)] = v.x;
    MetaRW[uint2(e * 4 + 1, k)] = v.y;
    MetaRW[uint2(e * 4 + 2, k)] = v.z;
    MetaRW[uint2(e * 4 + 3, k)] = v.w;
}

void write_slot(uint k, float3 C, float3 dir, float now)
{
    [unroll] for (uint r = 0; r < 4; ++r)
        meta_set(r, k, CB2(r));
    meta_set(4, k, float4(C, 1.0));
    meta_set(5, k, float4(dir, CB1(62).x));
    meta_set(6, k, float4(now, float(P2.x & MV_FRAME_MASK), 0.0, 0.0));
}

// P0.x the ring size N. P1.x angle (radians), P1.y meters, P1.z this frame's time (s), P1.w the largest color scale
// ratio a view keeps. P2.x frame number, P2.y 1 = clear the ring. P3.x the distance from the newest view that clears
// the ring (m), P3.y the age at which a view is dropped (s), P3.z the camera move since the last frame that counts as a
// cut when that frame had a trace too (m).
[RootSignature(ROOT_SIGNATURE)]
[numthreads(1, 1, 1)]
void CSMVDecide(uint3 id : SV_DispatchThreadID)
{
    const uint N = P0.x;
    const float3 C = CB1(2).xyz;
    const float3 dir = center_direction();
    const float scale = CB1(62).x;
    // The newest view's camera and last frame's camera (slot N).
    float newest = -1.0;
    float3 newest_cam = C;
    for (uint a = 0; a < N; ++a)
    {
        const float4 cam = meta_get(4, a);
        const float t = meta_get(6, a).x;
        if (cam.w > 0.0 && t > newest)
        {
            newest = t;
            newest_cam = cam.xyz;
        }
    }
    // A cut: the camera moved more than P3.z since the LAST FRAME. Decide runs only on frames with a water trace. So
    // slot N may be several frames old (water off screen for a moment while riding). Only a jump between consecutive
    // frames counts. Longer gaps fall to the newest-view distance (P3.x).
    const float4 last = meta_get(4, N);
    const bool consecutive = uint(meta_get(6, N).y) == ((P2.x - 1u) & MV_FRAME_MASK);
    const bool cut = last.w > 0.0 && consecutive && length(C - last.xyz) > P3.z;
    const bool clear = P2.y != 0 || cut || (newest >= 0.0 && length(C - newest_cam) > P3.x);
    int empty = -1, oldest = -1;
    float oldest_time = 3.4e38;
    bool similar = false;
    for (uint k = 0; k < N; ++k)
    {
        float4 cam = meta_get(4, k);
        const float4 d = meta_get(5, k);
        const float t = meta_get(6, k).x;
        const float ratio = cam.w > 0.0 ? scale / max(d.w, 1e-6) : 1.0;
        if (clear || (cam.w > 0.0 && (ratio > P1.w || ratio < 1.0 / P1.w || P1.z - t > P3.y)))
        {
            cam.w = 0.0;
            meta_set(4, k, float4(cam.xyz, 0.0));
        }
        if (cam.w <= 0.0)
        {
            if (empty < 0)
                empty = int(k);
            continue;
        }
        similar = similar || (dot(dir, d.xyz) > cos(P1.x) && length(C - cam.xyz) < P1.y);
        if (t < oldest_time)
        {
            oldest_time = t;
            oldest = int(k);
        }
    }
    const int slot = similar ? -1 : empty >= 0 ? empty : oldest;
    if (slot >= 0)
        write_slot(uint(slot), C, dir, P1.z);
    write_slot(N, C, dir, P1.z);
    meta_set(0, N + 1, float4(float(slot), 0.0, 0.0, 0.0));
}

// P0.x the ring size N, P0.yz the view size, P0.w its divisor f of the trace size (2 half, 1 full, 0 counts as 2).
// Groups of MV_TILE x MV_TILE: one tile minimum each.
groupshared uint g_tile_min, g_coarse_min;

// The stored distance of view texel xy (0: sky or water) and its color.
float capture_dist(uint2 xy, uint f, out float3 color)
{
    uint cw, ch, dw, dh;
    SceneColor.GetDimensions(cw, ch);
    TraceDepth.GetDimensions(dw, dh);
    // One full-res texel a half-res texel (2i + 1): unbiased in coverage. The nearest of the 2 x 2 would dilate thin
    // objects and foliage and let rays that pass beside them hit (WARP proof d: 19% against 8% of behind-misses).
    // The fill looks a point up at the texel whose sample is nearest (mv_texel).
    const uint2 p = min(xy * f + (f - 1), uint2(dw, dh) - 1);
    const float s = TraceDepth.Load(int3(p, 0));
    const float2 uv = (float2(p) + 0.5) / float2(dw, dh);
    const float4 c = SceneColor.Load(int3(uint2(uv * float2(cw, ch)), 0));
    const bool geo = c.w > 0.5 && s >= 0.0;
    color = geo ? c.rgb * CB1(62).x : 0.0;
    return geo ? length(unproject_abs(uv, s) - CB1(2).xyz) : 0.0;
}

// A minimum rounded down below every R16 value stored from the distances it covers (the store may round either way).
float tile_value(uint m_bits)
{
    const float m = asfloat(m_bits) * (1.0 - 1.0 / 512.0);
    uint h = f32tof16(m);
    if (f16tof32(h) > m && h > 0)
        --h;
    return f16tof32(h);
}

void capture_texel(uint3 id, uint N, uint f)
{
    const int slot = int(MetaRW[uint2(0, N + 1)]);
    float3 color;
    const float dist = capture_dist(id.xy, f, color);
    if (dist > 0.0)
        InterlockedMin(g_tile_min, asuint(dist));
    const uint2 at = id.xy + mv_slot(N, P0.y, P0.z);
    AtlasColorRW[at] = color;
    AtlasDistRW[at] = dist;
    if (slot >= 0)
    {
        const uint2 as = id.xy + mv_slot(uint(slot), P0.y, P0.z);
        AtlasColorRW[as] = color;
        AtlasDistRW[as] = dist;
    }
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(MV_TILE, MV_TILE, 1)]
void CSMVCapture(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const uint N = P0.x, f = P0.w == 1u ? 1u : 2u;
    // The first group of each MV_COARSE x MV_COARSE block of groups also finds the block's minimum (from the inputs:
    // groups can't see each other's results).
    const bool coarse = all(gid.xy % MV_COARSE == 0u);
    if (gi == 0)
    {
        g_tile_min = asuint(65504.0);
        g_coarse_min = asuint(65504.0);
    }
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < P0.yz))
        capture_texel(id, N, f);
    if (coarse)
    {
        float m = 65504.0;
        [loop] for (uint b = 0; b < MV_COARSE * MV_COARSE; ++b)
        {
            const uint2 xy = id.xy + uint2(b % MV_COARSE, b / MV_COARSE) * MV_TILE;
            if (all(xy < P0.yz))
            {
                float3 unused;
                const float d = capture_dist(xy, f, unused);
                if (d > 0.0)
                    m = min(m, d);
            }
        }
        InterlockedMin(g_coarse_min, asuint(m));
    }
    GroupMemoryBarrierWithGroupSync();
    // The tile's minimum. One group a tile.
    if (gi == 0 && all(gid.xy * MV_TILE < P0.yz))
    {
        const float t = tile_value(g_tile_min);
        const int slot = int(MetaRW[uint2(0, N + 1)]);
        AtlasDistRW[mv_tile_at(N, gid.xy, N + 1, P0.y, P0.z)] = t;
        if (slot >= 0)
            AtlasDistRW[mv_tile_at(uint(slot), gid.xy, N + 1, P0.y, P0.z)] = t;
        if (coarse)
        {
            const float c = tile_value(g_coarse_min);
            const uint2 ct = gid.xy / MV_COARSE;
            AtlasDistRW[mv_coarse_at(N, ct, N + 1, P0.y, P0.z)] = c;
            if (slot >= 0)
                AtlasDistRW[mv_coarse_at(uint(slot), ct, N + 1, P0.y, P0.z)] = c;
        }
    }
}

// ---------------------------------------------------------------- fill (trace size, at the resolve)

Texture2D<float4> TraceColor : register(t0);   // the trace's o0 (the resolve's s4 t3)
Texture2D<float4> FillIn : register(t1);        // the fill's result (map and behind fill)
Texture2D<float4> AtlasColor : register(t3);
Texture2D<float> AtlasDist : register(t4);
Texture2D<float4> RayInfo : register(t5);       // xyz R, w distance from the camera (0: not traced)
Texture2D<float> RayIntensity : register(t6);
RWTexture2D<float4> FillOut : register(u0);     // what the resolve reads
RWTexture2D<uint> SourceClass : register(u1);   // P2.x & 2: class 12 where a stored view supplies the color
RWTexture2D<uint> FillCounters : register(u2);  // P2.y != 0: [23 + band] texels the views supplied (bands as wbf.hlsl)
RWTexture2D<float4> MVDebug : register(u3);     // P2.x & 4 (tests): (ray s, view + 1, confidence, atlas y x 16384 + x)

groupshared uint g_mv_counts[4];

float4 meta(uint e, uint k)
{
    return Rows[MV_META + k * 16 + e];
}

// The atlas texel of view k at uv. Half resolution (f 2): the texel whose sample (full-res texel 2i + 1, center
// 2i + 1.5) lies nearest: i = floor((uv x full size - 0.5) / 2). Full resolution (f 1): the texel under uv.
uint2 mv_texel_in(float2 uv, uint hw, uint hh, uint f)
{
    const float2 full = float2(hw, hh) * float(f);
    const float2 fi = f == 1u ? floor(uv * full) : floor((uv * full - 0.5) * 0.5);
    return uint2(clamp(fi, 0.0, float2(hw - 1, hh - 1)));
}

// mv_texel_in before its floor and clamp.
float2 mv_texel_coord(float2 uv, uint hw, uint hh, uint f)
{
    const float2 full = float2(hw, hh) * float(f);
    return f == 1u ? uv * full : (uv * full - 0.5) * 0.5;
}

// Whether the segment ca..cb (texel coordinates as mv_texel_coord) can meet tile t of size ts texels (last: the last
// tile per axis). The texel clamp maps everything beyond the border into the border tiles: those reach to infinity.
// Points on the segment are projections of the stretch's samples up to rounding: the tile grows by a quarter texel.
bool mv_segment_touches(float2 ca, float2 cb, uint2 t, uint2 last, float ts)
{
    const float2 lo = float2(t.x == 0u ? -1e30 : float(t.x) * ts - 0.25, t.y == 0u ? -1e30 : float(t.y) * ts - 0.25);
    const float2 hi = float2(t.x >= last.x ? 1e30 : float(t.x + 1u) * ts + 0.25,
                             t.y >= last.y ? 1e30 : float(t.y + 1u) * ts + 0.25);
    const float2 d = cb - ca;
    float a = 0.0, b = 1.0;
    [unroll] for (uint q = 0; q < 2; ++q)
    {
        if (abs(d[q]) < 1e-20)
        {
            if (ca[q] < lo[q] || ca[q] > hi[q])
                b = -1.0;
        }
        else
        {
            const float u0 = (lo[q] - ca[q]) / d[q], u1 = (hi[q] - ca[q]) / d[q];
            a = max(a, min(u0, u1));
            b = min(b, max(u0, u1));
        }
    }
    return a <= b;
}

uint2 mv_texel(uint k, float2 uv, uint hw, uint hh, uint f)
{
    return mv_texel_in(uv, hw, hh, f) + mv_slot(k, hw, hh);
}

// A view's view-projection rows and camera (meta entries 0..4), loaded once a texel.
struct mv_rows
{
    float4 r0, r1, r2, r3, cam;
};

mv_rows mv_rows_of(uint k)
{
    mv_rows m;
    m.r0 = meta(0, k);
    m.r1 = meta(1, k);
    m.r2 = meta(2, k);
    m.r3 = meta(3, k);
    m.cam = meta(4, k);
    return m;
}

float2 mv_uv_r(mv_rows m, float3 X)
{
    const float4 x4 = float4(X, 1.0);
    const float4 clip = float4(dot(x4, m.r0), dot(x4, m.r1), dot(x4, m.r2), dot(x4, m.r3));
    return float2(clip.x / max(clip.w, 1e-6) * 0.5 + 0.5, 0.5 - clip.y / max(clip.w, 1e-6) * 0.5);
}

// View k's uv of the world point X (inside its frustum).
float2 mv_uv(uint k, float3 X)
{
    const float4 x4 = float4(X, 1.0);
    const float4 clip = float4(dot(x4, meta(0, k)), dot(x4, meta(1, k)), dot(x4, meta(2, k)), dot(x4, meta(3, k)));
    return float2(clip.x / max(clip.w, 1e-6) * 0.5 + 0.5, 0.5 - clip.y / max(clip.w, 1e-6) * 0.5);
}

// View k's frustum interval along P + R s (s >= 0), exact: clip space is affine in s. hi < lo: never inside.
void mv_interval(uint k, float3 P, float3 R, out float lo, out float hi)
{
    const float4 a = float4(dot(float4(P, 1.0), meta(0, k)), dot(float4(P, 1.0), meta(1, k)),
                            dot(float4(P, 1.0), meta(2, k)), dot(float4(P, 1.0), meta(3, k)));
    const float4 b = float4(dot(R, meta(0, k).xyz), dot(R, meta(1, k).xyz), dot(R, meta(2, k).xyz),
                            dot(R, meta(3, k).xyz));
    // g(s) = g0 + g1 s >= 0: w > 0, w + x, w - x, w + y, w - y
    const float g0[5] = {a.w - 1e-6, a.w + a.x, a.w - a.x, a.w + a.y, a.w - a.y};
    const float g1[5] = {b.w, b.w + b.x, b.w - b.x, b.w + b.y, b.w - b.y};
    lo = 0.0;
    hi = 3.4e38;
    [unroll] for (uint q = 0; q < 5; ++q)
    {
        if (g1[q] > 0.0)
            lo = max(lo, -g0[q] / g1[q]);
        else if (g1[q] < 0.0)
            hi = min(hi, -g0[q] / g1[q]);
        else if (g0[q] < 0.0)
            hi = -1.0;
    }
}

float mv_step_calc(uint i, uint steps, uint nl)
{
    return i < nl ? 2.0 * float(i + 1) / float(nl) : 2.0 * pow(3000.0 / 2.0, float(i - nl + 1) / float(steps - nl));
}

// The march's distances, computed once a group (MV_STEP_TABLE = the group size): the same function. So the same bits.
#define MV_STEP_TABLE 64
groupshared float g_step[MV_STEP_TABLE];
static bool g_step_table = false;

float mv_step(uint i, uint steps, uint nl)
{
    return g_step_table ? g_step[i] : mv_step_calc(i, steps, nl);
}

// The first sample index from i on whose s is above t (steps when none).
uint mv_first_after(float t, uint i, uint steps, uint nl)
{
    int j = t < 2.0 ? int(floor(t * float(nl) / 2.0))
                    : int(nl) + int(floor(log(t / 2.0) / log(1500.0) * float(steps - nl)));
    j = clamp(j, int(i), int(steps));
    [loop] for (uint a = 0; a < 3 && j > int(i) && mv_step(uint(j - 1), steps, nl) > t; ++a)
        --j;
    [loop] for (uint b = 0; b < 3 && j < int(steps) && mv_step(uint(j), steps, nl) <= t; ++b)
        ++j;
    // exactness: a guess off by more than the fix-ups allow falls back to no jump
    const bool off = (j > int(i) && mv_step(uint(j - 1), steps, nl) > t) ||
                     (j < int(steps) && mv_step(uint(j), steps, nl) <= t);
    return off ? i : uint(j);
}

// mv_probe with view k's rows m in registers.
uint mv_probe_r(uint k, mv_rows m, float3 X, uint hw, uint hh, uint f, out float r, out float d, out uint2 at,
                out float2 uv)
{
    r = 0.0;
    d = 0.0;
    at = 0;
    uint result = 0;
    const float4 x4 = float4(X, 1.0);
    const float4 clip = float4(dot(x4, m.r0), dot(x4, m.r1), dot(x4, m.r2), dot(x4, m.r3));
    uv = float2(clip.x / max(clip.w, 1e-6) * 0.5 + 0.5, 0.5 - clip.y / max(clip.w, 1e-6) * 0.5);
    if (m.cam.w > 0.0 && clip.w > 1e-6 && all(uv >= 0.0) && all(uv < 1.0))
    {
        at = mv_texel(k, uv, hw, hh, f);
        d = AtlasDist.Load(int3(at, 0));
        r = length(X - m.cam.xyz);
        result = d > 0.0 ? 1u : 2u;
    }
    return result;
}

// Stored view k (0..N) at the world point X: 0 outside it, 2 inside with nothing stored there (sky or water: the
// point is in front of it), else 1 with the point's distance from that view's camera (r), the stored surface distance
// (d) and the stored texel (at).
uint mv_probe(uint k, float3 X, uint hw, uint hh, uint f, out float r, out float d, out uint2 at, out float2 uv)
{
    r = 0.0;
    d = 0.0;
    at = 0;
    uint result = 0;
    const float4 cam = meta(4, k);
    const float4 x4 = float4(X, 1.0);
    const float4 clip = float4(dot(x4, meta(0, k)), dot(x4, meta(1, k)), dot(x4, meta(2, k)), dot(x4, meta(3, k)));
    uv = float2(clip.x / max(clip.w, 1e-6) * 0.5 + 0.5, 0.5 - clip.y / max(clip.w, 1e-6) * 0.5);
    if (cam.w > 0.0 && clip.w > 1e-6 && all(uv >= 0.0) && all(uv < 1.0))
    {
        at = mv_texel(k, uv, hw, hh, f);
        d = AtlasDist.Load(int3(at, 0));
        r = length(X - cam.xyz);
        result = d > 0.0 ? 1u : 2u;
    }
    return result;
}

// P0.xy trace size, P0.z the ring size N, P0.w the half width. P1.x the half height, P1.y this frame's time (s),
// P1.z thickness (m), P1.w thickness per meter. P2.x & 1 the stored color in this frame's scale, & 2 write the class,
// & 4 write the test output MVDebug (& 8 instead the work: probes, bisection probes, ghost checks, steps), & 16 stop
// once the ray left every picked view, & 32 the frustum intervals (samples outside every view cost no reads), & 64
// (with 32) the tile minimums (stretches in front of a view's stored surfaces cost no reads). P2.y count, P2.z the
// views' divisor of the trace size (1 full, else half), P2.w march steps. P3.x full-weight age (s), P3.y the fade after
// it (s), P3.z the most views tested a texel (1..MV_MAX_N), P3.w texels whose map confidence is at least this are
// copied (0: 0.999).
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void CSMVFill(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    const bool count = P2.y != 0;
    if (count && gi < 4)
        g_mv_counts[gi] = 0;
    const uint steps_all = max(P2.w, 4u);
    g_step_table = steps_all <= MV_STEP_TABLE;
    if (g_step_table)
        g_step[gi] = mv_step_calc(min(gi, steps_all - 1), steps_all, steps_all / 4);
    if (count || g_step_table)
        GroupMemoryBarrierWithGroupSync();
    bool from_view = false;
    if (all(id.xy < P0.xy))
    {
        const float4 filled = FillIn.Load(int3(id.xy, 0));
        float4 result = filled;
        const uint N = P0.z, hw = P0.w, hh = uint(P1.x), f = P2.z == 1u ? 1u : 2u;
        const float4 c = TraceColor.Load(int3(id.xy, 0));
        const float4 ray = RayInfo.Load(int3(id.xy, 0));
        const float I = RayIntensity.Load(int3(id.xy, 0));
        const float4 base = max(c, 0.0);
        const float rest = I > 0.0 ? 1.0 - base.w / I : 0.0;
        const float map_conf = rest > 0.0 ? saturate((filled.w - base.w) / max(I * rest, 1e-6)) : 1.0;
        float4 dbg = 0.0;
        const float skip = P3.w > 0.0 ? P3.w : 0.999;
        uint4 work = 0; // P2.x & 8 (tests): probes at the steps, bisection probes, ghost checks, steps
        // P2.x & 128 (tests): the first skipped sample mv_probe finds not in front (s, r, d, tile min)
        float4 bad = 0.0;
        if (ray.w > 0.0 && I > 0.0 && c.w < I && map_conf < skip)
        {
            // The water point P = C + V x the stored distance, as the map's fill finds it.
            const float2 uvp = (float2(id.xy) + 0.5) / float2(P0.xy);
            const float4 n0 = float4(uvp.x * 2.0 - 1.0, 1.0 - uvp.y * 2.0, 0.25, 1.0);
            const float4 n1 = float4(n0.xy, 0.75, 1.0);
            const float4 a0 = float4(dot(n0, CB1(73)), dot(n0, CB1(74)), dot(n0, CB1(75)), dot(n0, CB1(76)));
            const float4 a1 = float4(dot(n1, CB1(73)), dot(n1, CB1(74)), dot(n1, CB1(75)), dot(n1, CB1(76)));
            const float3 C = CB1(2).xyz;
            float3 V = a0.xyz / a0.w - C;
            const float3 V1 = a1.xyz / a1.w - C;
            V = normalize(dot(V, V) > dot(V1, V1) ? V : V1);
            const float3 P = C + V * ray.w;
            const float3 R = normalize(ray.xyz);
            // At most P3.z live views (age weight > 0) a texel: those whose center direction is closest to the ray's,
            // or (P2.x & 1024) those that see the longest part of the ray up to 3 km, measured in the march's log
            // spacing (views that never see it are not picked: they could not add anything).
            const bool by_interval = (P2.x & 1024u) != 0;
            uint pick[MV_PICK];
            float score[MV_PICK];
            [unroll] for (uint z0 = 0; z0 < MV_PICK; ++z0)
            {
                pick[z0] = 0u;
                score[z0] = -2.0;
            }
            const uint maxv = clamp(uint(P3.z), 1u, MV_PICK);
            [loop] for (uint q = 0; q < min(N, MV_MAX_N); ++q)
            {
                const float age = P1.y - meta(6, q).x;
                if (meta(4, q).w <= 0.0 || age >= P3.x + P3.y)
                    continue;
                float sc = dot(R, meta(5, q).xyz);
                if (by_interval)
                {
                    float ilo, ihi;
                    mv_interval(q, P, R, ilo, ihi);
                    ihi = min(ihi, 3000.0);
                    if (ihi <= ilo)
                        continue;
                    sc = log2((ihi + 2.0) / (ilo + 2.0));
                }
                uint id_ = q;
                [unroll] for (uint z = 0; z < MV_PICK; ++z)
                    if (sc > score[z])
                    {
                        const float ts = score[z];
                        const uint ti = pick[z];
                        score[z] = sc;
                        pick[z] = id_;
                        sc = ts;
                        id_ = ti;
                    }
            }
            uint nv = 0;
            [unroll] for (uint z2 = 0; z2 < MV_PICK; ++z2)
                nv += score[z2] > -2.0 && z2 < maxv ? 1u : 0u;
            const uint steps = max(P2.w, 4u);
            const uint nl = steps / 4;
            const float s1 = 3000.0;
            // bit v: the picked view v's previous sample lay in front of its stored surface. The ray starts at a water
            // point this frame sees. So every view starts in front: a surface within the first step (the base of a
            // post standing in the water) is found from s = 0.
            uint front = 0xFFFFFFFFu;
            // bit v: the ray has been inside view v's frustum (P2.x & 16: and has left it since). A frustum is convex:
            // a ray is inside it over one interval only. So a view the ray left never sees it again. All left: done.
            const bool exits = (P2.x & 16u) != 0;
            uint entered = 0, left = 0;
            const uint all_views = (1u << nv) - 1u;
            // P2.x & 32: each picked view's frustum interval of the ray, exact (clip space is affine in s): samples
            // outside it are outside the view (as mv_probe would find, without its reads). Past the last one the march
            // ends. Widened by 0.1% + 1 mm against rounding: mv_probe still decides at the borders.
            const bool cull = (P2.x & 32u) != 0;
            float lo_s[MV_PICK], hi_s[MV_PICK], in_lo[MV_PICK], in_hi[MV_PICK];
            // P2.x & 64 (with & 32): stretches of MV_SPAN samples whose points all lie nearer to a view's camera than
            // the minimum of the MV_TILE tiles their texels fall in (at most MV_REACH + 1 per axis) are in front of
            // that view's stored surfaces, as mv_probe would find: no reads. in_lo / in_hi: the frustum interval
            // narrowed by the same margin (every sample inside is inside the view).
            const bool tiles = cull && (P2.x & 64u) != 0;
            float skip_to[MV_PICK], retry_at[MV_PICK], skip_min[MV_PICK];
            mv_rows vrow[MV_PICK];
            float last_s = 0.0;
            [unroll] for (uint z3 = 0; z3 < MV_PICK; ++z3)
            {
                lo_s[z3] = 0.0;
                hi_s[z3] = 3.4e38;
                in_lo[z3] = 3.4e38;
                in_hi[z3] = -1.0;
                skip_to[z3] = -1.0;
                skip_min[z3] = 0.0;
                retry_at[z3] = -1.0;
                vrow[z3] = mv_rows_of(pick[z3]);
                if (z3 < nv)
                {
                    const uint k = pick[z3];
                    float lo, hi;
                    mv_interval(k, P, R, lo, hi);
                    lo_s[z3] = lo - (0.001 * abs(lo) + 0.001);
                    hi_s[z3] = hi + (0.001 * abs(hi) + 0.001);
                    in_lo[z3] = lo + (0.001 * abs(lo) + 0.001);
                    in_hi[z3] = hi - (0.001 * abs(hi) + 0.001);
                    if (hi >= lo)
                        last_s = max(last_s, hi_s[z3]);
                    else
                        hi_s[z3] = -1.0; // never inside
                }
            }
            float prev_s = 0.0;
            bool done = false;
            float3 rgb = 0.0;
            float conf = 0.0;
            [loop] for (uint i = 0; i < steps && !done; ++i)
            {
                float s = mv_step(i, steps, nl);
                if (cull && s > last_s)
                    break; // past every view's interval: no later sample is inside one
                // P2.x & 512 with tiles: jump to the first sample some view needs. Views wait for their frustum
                // interval or the end of a stretch in front (whose samples set its front bit). The rest carry.
                if (tiles && (P2.x & 512u) != 0)
                {
                    uint jn = steps;
                    [unroll] for (uint v = 0; v < MV_PICK; ++v)
                    {
                        if (v >= nv || jn <= i || (left >> v & 1u) != 0 || s > hi_s[v])
                            continue; // done with this view
                        const float t = s < lo_s[v] ? lo_s[v] : s <= skip_to[v] ? skip_to[v] : -1.0;
                        jn = t < 0.0 ? i : min(jn, mv_first_after(t, i, steps, nl));
                    }
                    if (jn > i)
                    {
                        if (jn >= steps)
                            break;
                        [unroll] for (uint v = 0; v < MV_PICK; ++v)
                            if (v < nv && s <= skip_to[v])
                            {
                                front |= 1u << v;
                                entered |= 1u << v;
                            }
                        i = jn;
                        s = mv_step(i, steps, nl);
                        prev_s = mv_step(i - 1, steps, nl);
                    }
                }
                ++work.w;
                uint now_front = 0;
                [unroll] for (uint v = 0; v < MV_PICK; ++v)
                {
                    if (v >= nv || (left >> v & 1u) != 0)
                        continue;
                    if (cull && (s < lo_s[v] || s > hi_s[v]))
                    {
                        now_front |= front & (1u << v); // outside this view (as probe 0)
                        continue;
                    }
                    const uint k = pick[v];
                    const mv_rows m = vrow[v];
                    if (tiles)
                    {
                        bool ahead = s <= skip_to[v];
                        if (!ahead && s > retry_at[v])
                        {
                            uint j = min(i + MV_SPAN - 1, steps - 1);
                            if (mv_step(j, steps, nl) > in_hi[v])
                            {
                                // the stretch ends at the last sample inside the view (the rest is outside it)
                                const uint e = mv_first_after(in_hi[v], i, steps, nl);
                                j = e > i ? e - 1 : i;
                            }
                            const float sb = mv_step(j, steps, nl);
                            retry_at[v] = sb;
                            if (j > i && s >= in_lo[v] && sb <= in_hi[v])
                            {
                                const float2 ua = mv_uv_r(m, P + R * s), ub = mv_uv_r(m, P + R * sb);
                                // Both ends well inside the view (uv in [1e-4, 1 - 1e-4]): the view shrunk so is
                                // convex. So every sample between is inside it too, as mv_probe finds (the interval
                                // alone can be off by rounding where a frustum side runs nearly along the ray).
                                const bool inside = all(min(ua, ub) > 1e-4) && all(max(ua, ub) < 1.0 - 1e-4);
                                const uint2 ta = mv_texel_in(ua, hw, hh, f) / MV_TILE,
                                            tb = mv_texel_in(ub, hw, hh, f) / MV_TILE;
                                // The fine tiles when the stretch's texels span at most MV_REACH + 1 per axis, else the
                                // coarse ones (MV_COARSE fine tiles a side: long stretches over the sky).
                                const bool fine = all(max(ta, tb) - min(ta, tb) <= MV_REACH);
                                const uint sc = fine ? 1u : MV_COARSE;
                                const uint2 t0 = min(ta, tb) / sc, t1 = max(ta, tb) / sc;
                                if (inside && all(t1 - t0 <= MV_REACH))
                                {
                                    // r is convex along the ray: its largest value on [s, sb] is at an end.
                                    const float3 Q = P - m.cam.xyz;
                                    const float rmax = max(length(Q + R * s), length(Q + R * sb)) * 1.0001;
                                    const float2 ca = mv_texel_coord(ua, hw, hh, f), cb = mv_texel_coord(ub, hw, hh, f);
                                    const uint2 last = (uint2(hw, hh) - 1) / (MV_TILE * sc);
                                    float tmin = 65504.0;
                                    bool ok = true;
                                    [unroll] for (uint ty = 0; ty <= MV_REACH; ++ty)
                                        [unroll] for (uint tx = 0; tx <= MV_REACH; ++tx)
                                        {
                                            const uint2 t = t0 + uint2(tx, ty);
                                            // only the box's tiles the stretch's texels can fall in. Stop at the first
                                            // one the stretch is not in front of.
                                            if (ok && all(t <= t1) && mv_segment_touches(ca, cb, t, last, float(MV_TILE * sc)))
                                            {
                                                const uint2 tat = sc == 1u ? mv_tile_at(k, t, N + 1, hw, hh)
                                                                           : mv_coarse_at(k, t, N + 1, hw, hh);
                                                const float tv = AtlasDist.Load(int3(tat, 0));
                                                ++work.x;
                                                tmin = min(tmin, tv);
                                                ok = rmax < tv;
                                            }
                                        }
                                    if (ok)
                                    {
                                        skip_to[v] = sb;
                                        skip_min[v] = tmin;
                                        ahead = true;
                                    }
                                }
                            }
                        }
                        if (ahead && (P2.x & 128u) != 0 && bad.w == 0.0)
                        {
                            float rc, dc;
                            uint2 ac;
                            float2 uc;
                            if (mv_probe_r(k, m, P + R * s, hw, hh, f, rc, dc, ac, uc) != 2 && !(rc < dc))
                                bad = float4(s, rc, dc, skip_min[v]);
                        }
                        if (ahead)
                        {
                            now_front |= 1u << v; // in front of every stored surface there (as mv_probe: no hit)
                            entered |= 1u << v;
                            continue;
                        }
                    }
                    float r, d;
                    uint2 at;
                    float2 uv;
                    const uint probe = mv_probe_r(k, m, P + R * s, hw, hh, f, r, d, at, uv);
                    ++work.x;
                    if (probe == 0)
                    {
                        now_front |= front & (1u << v); // outside this view: its last state carries
                        if (exits && (entered >> v & 1u) != 0)
                            left |= 1u << v;
                        continue;
                    }
                    entered |= 1u << v;
                    if (probe == 2 || r < d)
                    {
                        now_front |= 1u << v;
                        continue;
                    }
                    // Behind view k's stored surface: a hit when the ray crossed it since the last sample (it was in
                    // front) or now lies within the thickness behind it. Otherwise the ray passed behind it
                    // (cheap test first, before any refinement).
                    if ((front >> v & 1u) == 0 && r - d > P1.z + P1.w * d)
                        continue;
                    float lo = prev_s, hi = s;
                    [loop] for (uint b = 0; b < 6; ++b)
                    {
                        const float mid = 0.5 * (lo + hi);
                        float rm, dm;
                        uint2 am;
                        float2 um;
                        ++work.y;
                        if (mv_probe_r(k, m, P + R * mid, hw, hh, f, rm, dm, am, um) == 1 && rm >= dm)
                            hi = mid;
                        else
                            lo = mid;
                    }
                    float rh, dh;
                    uint2 ah;
                    float2 uh;
                    if (mv_probe_r(k, m, P + R * hi, hw, hh, f, rh, dh, ah, uh) != 1)
                        continue;
                    const float thick = P1.z + P1.w * dh;
                    if (rh - dh > thick)
                        continue; // the ray passed behind the stored surface: not this view's hit
                    const float3 H = P + R * hi;
                    const float4 cam = m.cam;
                    const float age = P1.y - meta(6, k).x;
                    const float w_age = saturate(1.0 - (age - P3.x) / max(P3.y, 1e-3));
                    const float w_angle = saturate((dot(normalize(H - cam.xyz), normalize(H - P)) - 0.5) / 0.4);
                    const float w_quality = saturate(1.0 - max(rh - dh, 0.0) / thick);
                    const float2 e = min(uh, 1.0 - uh);
                    const float w_edge = saturate(min(e.x, e.y) / 0.03);
                    // Ghost: this frame's view (slot N) sees H's direction and shows a surface farther than H, or none.
                    float ghost = 0.0;
                    ++work.z;
                    const float4 camn = meta(4, N);
                    const float4 x4 = float4(H, 1.0);
                    const float4 clipn = float4(dot(x4, meta(0, N)), dot(x4, meta(1, N)), dot(x4, meta(2, N)),
                                                dot(x4, meta(3, N)));
                    const float2 uvn = float2(clipn.x / max(clipn.w, 1e-6) * 0.5 + 0.5,
                                              0.5 - clipn.y / max(clipn.w, 1e-6) * 0.5);
                    if (camn.w > 0.0 && clipn.w > 1e-6 && all(uvn >= 0.0) && all(uvn < 1.0))
                    {
                        const float dnow = AtlasDist.Load(int3(mv_texel(N, uvn, hw, hh, f), 0));
                        const float rnow = length(H - camn.xyz);
                        ghost = dnow <= 0.0 || dnow > rnow + P1.z + P1.w * rnow ? 1.0 : 0.0;
                    }
                    // A surface that is gone does not stop the march. Neither does a hit of zero weight (at a view's
                    // border, seen at more than 60 deg): the other views, then the next steps, go on. A hit with
                    // weight ends it after this step's views.
                    if (ghost > 0.5)
                        continue;
                    const float cv = w_age * w_angle * w_quality * w_edge * (1.0 - map_conf);
                    if (cv <= 0.0)
                        continue;
                    done = true;
                    if (dbg.y == 0.0 || cv > conf)
                        dbg = float4(hi, float(k + 1), cv, float(ah.y * 16384u + ah.x));
                    if (cv > conf)
                    {
                        conf = cv;
                        rgb = AtlasColor.Load(int3(ah, 0)).rgb;
                        if ((P2.x & 1u) != 0)
                            rgb *= CB1(62).x / max(meta(5, k).w, 1e-6);
                    }
                }
                front = now_front;
                prev_s = s;
                if (exits && left == all_views)
                    break;
            }
            if (conf > 0.0)
            {
                // The map's part as the map's fill wrote it, over its band-softened reflection (wenvfill.hlsl).
                float3 avg;
                const float4 soft = band_ssr(TraceColor, int2(id.xy), int2(P0.xy), base, I, avg);
                const float gain = any(avg > 0.0) ? band_gain(avg, rgb, 1.0 - rest) : 1.0;
                const float4 map_part = filled.w > base.w ? filled - soft : 0.0;
                result = soft + I * float4(rgb * (gain * conf * rest), conf * rest) + map_part * (1.0 - conf);
                from_view = true;
            }
        }
        FillOut[id.xy] = result;
        if ((P2.x & 2u) != 0 && from_view)
            SourceClass[id.xy] = 12u;
        if ((P2.x & 4u) != 0)
            MVDebug[id.xy] = (P2.x & 128u) != 0 ? bad : (P2.x & 8u) != 0 ? float4(work) : dbg;
    }
    if (count)
    {
        if (from_view)
        {
            InterlockedAdd(g_mv_counts[0], 1u);
            if (id.x * 10 < P0.x)
                InterlockedAdd(g_mv_counts[1], 1u);
            if (id.x * 10 >= P0.x * 9)
                InterlockedAdd(g_mv_counts[2], 1u);
            if (id.y * 10 < P0.y)
                InterlockedAdd(g_mv_counts[3], 1u);
        }
        GroupMemoryBarrierWithGroupSync();
        if (gi < 4 && g_mv_counts[gi] != 0)
            InterlockedAdd(FillCounters[uint2(23 + gi, 0)], g_mv_counts[gi]);
    }
}
