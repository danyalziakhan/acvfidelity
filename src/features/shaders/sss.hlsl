// Screen-space sun shadows. Two effects that only darken the sun's direct light. They are combined into one occlusion
// texture.
// The patched scene lighting reads it at space-2 t4. In light_patch.cpp sun_ss the sun shadow S becomes min(S, 1 - o).
// The passes, once a frame:
//   SSSPrep     clears the contact texture to lit. Its first thread builds Bend's dispatch list from the sun direction
//               and the camera (sss_list.hlsli) and stores the values SSSFinal needs
//   SSSContact  Bend's screen-space shadows (wavefronts toward the light's screen position), the contact shadows
//   SSSFinal    per pixel: distant shadows, then fades, strengths and the min of the two -> occlusion. Distant shadows
//               march toward the sun through linear depth, with reach and thickness growing with distance, from a
//               start distance on
//
// SSSContact is derived from Bend Studio's screen-space shadows, bend_sss_gpu.h, WriteScreenSpaceShadow() and
// ComputeWavefrontExtents():
//
// Copyright 2023 Sony Interactive Entertainment.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// Changes from the original in SSSContact:
// - Compiled with FXC (cs_5_1). The early-out uses a groupshared flag in place of wave intrinsics. It skips sky and
//   far pixels and pixels whose result SSSFinal fades to nothing.
// - The sample count is a runtime value, a multiple of 4 from 16 to 128. The averaging into four values runs four
//   samples at a time and gives the same values as the original's i & 3.
// - The dispatch is one flat grid. Its groups find their dispatch in the GPU-built list (sss_list.hlsli).
// - Depth is read with Load at the same integer pixel the original's point sampler reads with the half-pixel offset
//   and the manual uv offset. Outside the screen it reads the far value, the original's border color.
// - Depth is our forward depth: 0 near, 1 far, sky exactly 1. So FarDepthValue = 1 and NearDepthValue = 0.
// - The depth thickness scale is kept above zero.
// - Reads past the first are made only by groups that shade. The loop stops once the result is certain to be 0.
// - The write is bounds checked. Neighboring waves can write one pixel twice. The lighter value is kept.

#include "common.hlsli"
#include "sss_list.hlsli"

#define FLAG_LIGHT 1u          // the sun constants are bound at b2 (scene::has_light_constants)
#define FLAG_CONTACT 2u        // contact shadows on
#define FLAG_FAR 4u            // distant shadows on
#define FLAG_JITTER 16u        // per-pixel, per-frame start offset of the march
#define FLAG_MASK 4096u        // the game's sun shadow mask (s2 t3) is bound at t6: skip where it is 0

// The list texture (R32_UINT, one row of LIST_TEXELS).
#define LIST_LIGHT 0     // 4 floats: Bend's LightCoordinate, z as forward depth
#define LIST_COUNT 4     // dispatches
#define LIST_TOTAL 5     // waves of all dispatches together
#define LIST_STATE 6     // 1 when the light is valid
#define LIST_DISPATCH 16 // 8 x 8: wave count y, wave count z, offset x, offset y, first wave
#define LIST_FINAL 80    // 4 floats for SSSFinal: contact strength, distant strength, contact start, contact end
#define LIST_TEXELS 84

#define WAVE 64
#define HARD_SHADOW_SAMPLES 4
#define FADE_OUT_SAMPLES 8
#define MAX_READS 4 // SAMPLE_COUNT 128 / 64 + 2

StructuredBuffer<float4> Cam : register(t7);

// The unit sun direction from b2 in xyz, w 1 when it is valid (else 0 and xyz = 0, 0, 1).
float4 sun_direction()
{
    const float3 l = LightRows[0].xyz;
    const float len = length(l);
    const bool valid = (P2.y & FLAG_LIGHT) != 0 && abs(len - 1.0) < 0.05;
    return valid ? float4(l / len, 1.0) : float4(0.0, 0.0, 1.0, 0.0);
}

Texture2D<float4> Normals : register(t1);    // world normal, w roughness
Texture2D<float> LinearDepth : register(t2); // meters from the camera, 1e6 sky
Texture2D<uint> List : register(t5);

float list_float(uint k)
{
    return asfloat(List.Load(int3(k, 0, 0)));
}

// ---------------------------------------------------------------- prep
// P0.xy size, P0.z the bound (rows of the flat grid). P1.x contact strength, .y distant strength. P2.y flags.
// P3.x contact start (m, full at twice; 0 from the camera), .y contact end (m, fading over its last fifth).
// u0 the list, u1 the contact texture.
//
// The contact texture is R32_UINT: 0 is not written and reads lit. Else it holds 1 + the 8-bit value of the shadow.

RWTexture2D<uint> ListOut : register(u0);
RWTexture2D<uint> ContactClear : register(u1);

void write_list()
{
    for (uint k = 0; k < LIST_FINAL; ++k)
        ListOut[uint2(k, 0)] = 0;
    const float4 sun = sun_direction();
    const float3 l = sun.xyz;
    const bool valid = sun.w > 0.5;
    const bool reversed = Cam[CAM_INFO].x > 0.5;
    const float4 c = mul(rows(Cam, CAM_VP), float4(l, 0.0));
    const SSSDispatchList list = sss_build_list(c.x, c.y, c.z, c.w, int(P0.x), int(P0.y), WAVE);
    ListOut[uint2(LIST_LIGHT + 0, 0)] = asuint(list.light[0]);
    ListOut[uint2(LIST_LIGHT + 1, 0)] = asuint(list.light[1]);
    ListOut[uint2(LIST_LIGHT + 2, 0)] = asuint(c.w == 0.0 ? 1.0 : forward_depth(list.light[2], reversed));
    ListOut[uint2(LIST_LIGHT + 3, 0)] = asuint(list.light[3]);
    uint total = 0;
    for (int i = 0; i < 8; ++i)
    {
        if (i >= list.count)
            break;
        const uint waves = uint(max(list.waves[i][0], 0) * max(list.waves[i][1], 0));
        ListOut[uint2(LIST_DISPATCH + i * 8 + 0, 0)] = uint(list.waves[i][0]);
        ListOut[uint2(LIST_DISPATCH + i * 8 + 1, 0)] = uint(list.waves[i][1]);
        ListOut[uint2(LIST_DISPATCH + i * 8 + 2, 0)] = asuint(list.waves[i][2]);
        ListOut[uint2(LIST_DISPATCH + i * 8 + 3, 0)] = asuint(list.waves[i][3]);
        ListOut[uint2(LIST_DISPATCH + i * 8 + 4, 0)] = total;
        total += waves;
    }
    ListOut[uint2(LIST_COUNT, 0)] = valid ? uint(list.count) : 0u;
    ListOut[uint2(LIST_TOTAL, 0)] = total;
    ListOut[uint2(LIST_STATE, 0)] = valid ? 1u : 0u;
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSSPrep(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy == 0))
    {
        write_list();
        ListOut[uint2(LIST_FINAL + 0, 0)] = asuint(P1.x);
        ListOut[uint2(LIST_FINAL + 1, 0)] = asuint(P1.y);
        ListOut[uint2(LIST_FINAL + 2, 0)] = asuint(P3.x);
        ListOut[uint2(LIST_FINAL + 3, 0)] = asuint(P3.y);
    }
    if (all(id.xy < P0.xy))
        ContactClear[id.xy] = 0u;
}

// The lighting takes its sun visibility S = min(mask.y, mask.x) of the game's shadow mask (s2 t3, an integer load at
// the pixel) before min(S, ours). Where mask.x is 0, S is 0 whatever our occlusion is. So both passes skip it.

Texture2D<float4> GameMask : register(t6); // read only with FLAG_MASK

bool game_shadowed(int2 p)
{
    return (P2.y & FLAG_MASK) != 0 && GameMask.Load(int3(p, 0)).x == 0.0;
}

// ---------------------------------------------------------------- contact shadows (Bend)
// P0.xy size, P0.z the bound, P0.w samples (a multiple of 4, 16..128). P1.x SurfaceThickness, .y BilinearThreshold,
// .z ShadowContrast. P2.y flags. P3.xy contact start and end. t0 forward depth (the shared pyramid, mip 0),
// t2 linear depth, t5 the list. u0 the contact texture.

Texture2D<float> Pyramid : register(t0);
RWTexture2D<uint> ContactOut : register(u0);

groupshared float DepthData[MAX_READS * WAVE];
groupshared uint LdsAlive;

float contact_depth(int2 p)
{
    // Outside the screen: FarDepthValue, the original's border color.
    const bool inside = all(p >= 0) && all(p < int2(P0.xy));
    const float d = Pyramid.Load(int3(clamp(p, 0, int2(P0.xy) - 1), 0));
    return inside ? d : 1.0;
}

// SSSFinal never uses the contact value here. Off the screen nothing is written. dist >= end gives
// far_w = saturate((end - dist) / (0.2 end)) = 0 and dist <= start gives near_w = 0 exactly. Then SSSFinal's
// contact = 1 - strength x 0 x (1 - c) = 1 for every c. Where the game's own mask is 0 the lighting's sun visibility
// is 0 whatever we add (game_shadowed).
bool contact_unused(int2 p)
{
    const bool outside = any(p < 0) || any(p >= int2(P0.xy));
    const int2 q = clamp(p, 0, int2(P0.xy) - 1);
    const float dist = LinearDepth.Load(int3(q, 0));
    const bool faded = dist >= 1e5 || (P3.y > 0.0 && dist >= P3.y) || (P3.x > 0.0 && dist <= P3.x);
    return outside || faded || game_shadowed(q);
}

// One of WriteScreenSpaceShadow's reads (r).
void contact_read(int r, float far_depth, float z_sign, bool x_axis_major, float pixel_distance, float direction,
                  float2 xy_delta, inout float2 pixel_xy, inout float sampling_depth[MAX_READS],
                  inout float shadowing_depth[MAX_READS], inout float depth_thickness_scale[MAX_READS],
                  inout float sample_distance[MAX_READS])
{
    const float2 read_xy = floor(pixel_xy);
    const float minor_axis = x_axis_major ? pixel_xy.y : pixel_xy.x;
    const float bilinear = frac(minor_axis) - 0.5;
    const int bias = bilinear > 0 ? 1 : -1;
    const int2 offset_xy = int2(x_axis_major ? 0 : bias, x_axis_major ? bias : 0);
    float2 depths;
    depths.x = contact_depth(int2(read_xy));
    depths.y = contact_depth(int2(read_xy) + offset_xy);
    depth_thickness_scale[r] = max(abs(far_depth - depths.x), 1e-6);
    const bool use_point_filter = abs(depths.x - depths.y) > depth_thickness_scale[r] * P1.y;
    sampling_depth[r] = depths.x;
    const float shadow_depth = depths.x + abs(depths.x - depths.y) * z_sign;
    shadowing_depth[r] = use_point_filter ? depths.x : shadow_depth;
    sample_distance[r] = pixel_distance + (WAVE * r) * direction;
    pixel_xy += xy_delta * direction;
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(WAVE, 1, 1)]
void SSSContact(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    // Rows of the flat grid past the list's total belong to no dispatch and end here.
    const uint state = List.Load(int3(LIST_STATE, 0, 0));
    if ((state & 1u) == 0 || gid.y >= List.Load(int3(LIST_TOTAL, 0, 0)))
        return;
    // Which dispatch of the list this group belongs to (uniform over the group).
    const uint count = min(List.Load(int3(LIST_COUNT, 0, 0)), 8u);
    int d = -1;
    uint first = 0, cy = 1, cz = 1;
    for (uint i = 0; i < 8; ++i)
    {
        if (i >= count || d >= 0)
            continue;
        const uint y = List.Load(int3(LIST_DISPATCH + i * 8 + 0, 0, 0)), z = List.Load(int3(LIST_DISPATCH + i * 8 + 1, 0, 0));
        const uint f = List.Load(int3(LIST_DISPATCH + i * 8 + 4, 0, 0));
        if (y > 0 && z > 0 && gid.y >= f && gid.y < f + y * z)
        {
            d = int(i);
            first = f;
            cy = y;
            cz = z;
        }
    }
    if (d < 0)
        return;
    const uint local = gid.y - first;
    const int3 group = int3(int(gid.x), int(local % cy), int(local / cy));
    const int2 wave_offset = int2(asint(List.Load(int3(LIST_DISPATCH + d * 8 + 2, 0, 0))),
                                  asint(List.Load(int3(LIST_DISPATCH + d * 8 + 3, 0, 0))));
    const float4 light = float4(list_float(LIST_LIGHT), list_float(LIST_LIGHT + 1), list_float(LIST_LIGHT + 2),
                                list_float(LIST_LIGHT + 3));
    const int samples = int(clamp(P0.w, 16u, 128u) & ~3u);
    const int reads = int(uint(samples) / uint(WAVE)) + 2;
    const float far_depth = 1.0, near_depth = 0.0;

    // ComputeWavefrontExtents
    int2 xy = group.yz * WAVE + wave_offset;
    const float2 light_xy = floor(light.xy) + 0.5;
    const float2 light_xy_fraction = light.xy - light_xy;
    const bool reverse_direction = light.w > 0.0;
    const int2 sign_xy = int2(sign(xy));
    const bool horizontal = abs(xy.x + sign_xy.y) < abs(xy.y - sign_xy.x);
    int2 axis;
    axis.x = horizontal ? (+sign_xy.y) : 0;
    axis.y = horizontal ? 0 : (-sign_xy.x);
    xy = axis * group.x + xy;
    const float2 xy_f = (float2)xy;
    const bool x_axis_major = abs(xy_f.x) > abs(xy_f.y);
    const float major_axis = x_axis_major ? xy_f.x : xy_f.y;
    const float major_axis_start = abs(major_axis);
    const float major_axis_end = abs(major_axis) - (float)WAVE;
    float ma_light_frac = x_axis_major ? light_xy_fraction.x : light_xy_fraction.y;
    ma_light_frac = major_axis > 0 ? -ma_light_frac : ma_light_frac;
    const float2 start_xy = xy_f + light_xy;
    const float2 end_xy = lerp(light.xy, start_xy, (major_axis_end + ma_light_frac) / (major_axis_start + ma_light_frac));
    const float2 xy_delta = start_xy - end_xy;
    const float thread_step = (float)(gi ^ (reverse_direction ? 0u : (WAVE - 1u)));
    float2 pixel_xy = lerp(start_xy, end_xy, thread_step / (float)WAVE);
    const float pixel_distance = major_axis_start - thread_step + ma_light_frac;

    // WriteScreenSpaceShadow
    float sampling_depth[MAX_READS];
    float shadowing_depth[MAX_READS];
    float depth_thickness_scale[MAX_READS];
    float sample_distance[MAX_READS];
    const float direction = -light.w;
    const float z_sign = near_depth > far_depth ? -1.0 : +1.0;
    const float2 write_xy = floor(pixel_xy);
    [unroll] for (int r0 = 0; r0 < MAX_READS; ++r0)
    {
        sampling_depth[r0] = far_depth;
        shadowing_depth[r0] = far_depth;
        depth_thickness_scale[r0] = 1e-6;
        sample_distance[r0] = 1.0;
    }
    // The first read (the pixel itself) decides the skip. The others only when the group shades.
    contact_read(0, far_depth, z_sign, x_axis_major, pixel_distance, direction, xy_delta, pixel_xy, sampling_depth,
                 shadowing_depth, depth_thickness_scale, sample_distance);

    // Early out: the original's DepthBounds (0, 1) test on the first depth, through groupshared memory. Sky and far
    // pixels get no shadow. A group with none to shade ends here.
    const bool skip_pixel =
        sampling_depth[0] >= far_depth || sampling_depth[0] <= near_depth || contact_unused(int2(write_xy));
    if (gi == 0)
        LdsAlive = 0;
    GroupMemoryBarrierWithGroupSync();
    if (!skip_pixel)
        LdsAlive = 1;
    GroupMemoryBarrierWithGroupSync();
    if (LdsAlive == 0)
        return;

    [unroll] for (int r = 1; r < MAX_READS; ++r)
    {
        if (r < reads)
            contact_read(r, far_depth, z_sign, x_axis_major, pixel_distance, direction, xy_delta, pixel_xy,
                         sampling_depth, shadowing_depth, depth_thickness_scale, sample_distance);
    }

    [unroll] for (int w = 0; w < MAX_READS; ++w)
    {
        if (w < reads)
        {
            float stored_depth = (shadowing_depth[w] - light.z) / sample_distance[w];
            if (w != 0)
                stored_depth = sample_distance[w] > 0 ? stored_depth : 1e10;
            DepthData[w * WAVE + gi] = stored_depth;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (skip_pixel)
        return;

    float start_depth = sampling_depth[0];
    start_depth = (start_depth - light.z) / sample_distance[0];
    const int sample_index = int(gi) + 1;
    float4 shadow_value = 1;
    float hard_shadow = 1;
    const float depth_scale = min(sample_distance[0] + direction, 1.0 / P1.x) * sample_distance[0] / depth_thickness_scale[0];
    start_depth = start_depth * depth_scale - z_sign;
    [unroll] for (int h = 0; h < HARD_SHADOW_SAMPLES; ++h)
    {
        const float depth_delta = abs(start_depth - DepthData[sample_index + h] * depth_scale);
        hard_shadow = min(hard_shadow, depth_delta);
    }
    // saturate(v x contrast + 1 - contrast) is 0 for every v <= dead (contrast >= 1). dead sits 1e-5 below
    // (contrast - 1) / contrast. That is far more than the rounding of that mad. The minima only fall from here on. A
    // dead hard shadow makes the result min(0, ...) = 0. Four dead values make dot(0, 0.25) = 0.
    const float dead = (P1.z - 1.0) / P1.z - 1e-5;
    const int end = hard_shadow <= dead ? HARD_SHADOW_SAMPLES : samples;
    // The original's main and fade-out loops, four samples at a time: sample i goes to shadow_value[i & 3] and the
    // last FADE_OUT_SAMPLES get (i + 1 - (count - fade)) / (fade + 1) x 0.75 added.
    const float fade_from = float(samples - FADE_OUT_SAMPLES);
    [loop] for (int g = HARD_SHADOW_SAMPLES; g < end; g += 4)
    {
        if (max(max(shadow_value.x, shadow_value.y), max(shadow_value.z, shadow_value.w)) <= dead)
            break;
        const float4 depth_delta = abs(start_depth - float4(DepthData[sample_index + g], DepthData[sample_index + g + 1],
                                                            DepthData[sample_index + g + 2],
                                                            DepthData[sample_index + g + 3]) * depth_scale);
        const float4 i4 = float(g) + float4(0.0, 1.0, 2.0, 3.0);
        const float4 fade_out = max(i4 + 1.0 - fade_from, 0.0) / (float)(FADE_OUT_SAMPLES + 1) * 0.75;
        shadow_value = min(shadow_value, depth_delta + fade_out);
    }
    shadow_value = saturate(shadow_value * P1.z + (1 - P1.z));
    hard_shadow = saturate(hard_shadow * P1.z + (1 - P1.z));
    float result = dot(shadow_value, 0.25);
    result = min(hard_shadow, result);
    // Two waves can write one pixel. The larger 8-bit value (the lighter one) is kept. It is the same every frame.
    if (all(write_xy >= 0.0) && all(write_xy < float2(P0.xy)))
        InterlockedMax(ContactOut[uint2(write_xy)], uint(round(saturate(result) * 255.0)) + 1u);
}

// ---------------------------------------------------------------- distant shadows and the occlusion
// P0.xy size, P0.w distant end (m, float).
// P1 distant: reach as a share of the distance, reach cap (m), thickness (m), thickness per meter of distance.
// P2.x frame, .y flags, .z distant steps.
// P3 distant start (m, full at twice), bias toward the sun per meter of distance.
// The contact values from the list at LIST_FINAL.
// t0 contact, t1 normals, t2 linear depth, t5 the list. u0 the occlusion (R8).

Texture2D<uint> ContactIn : register(t0);
RWTexture2D<float> Occlusion : register(u0);

float noise_of(uint2 p, uint frame)
{
    // Interleaved gradient noise, moved by the golden ratio each frame.
    const float ign = frac(52.9829189 * frac(dot(float2(p) + 0.5, float2(0.06711056, 0.00583715))));
    return frac(ign + 0.61803399 * float(frame & 1023u));
}

// A march from `o` toward the sun over `reach` meters in `steps` steps. Quadratic spacing is finer near the start.
// True when a depth sample lies in front of a march point by more than eps x distance and less than the thickness.
bool march(float3 o, float3 l, float reach, uint steps, float jitter, float thick, float thick_per_m, float eps)
{
    const float4x4 vp = rows(Cam, CAM_VP);
    const float2 size = float2(P0.xy);
    for (uint i = 0; i < steps; ++i)
    {
        const float s = (float(i) + jitter) / float(steps);
        const float3 q = o + l * (reach * s * s);
        const float4 c = mul(vp, float4(q, 1.0));
        if (c.w <= 0.0)
            break;
        const float2 uv = to_uv(c.xy / c.w);
        if (any(uv < 0.0) || any(uv >= 1.0))
            break;
        const uint2 p = min(uint2(uv * size), P0.xy - 1);
        const float ds = LinearDepth.Load(int3(p, 0));
        const float dq = length(q);
        const float delta = dq - ds;
        if (delta > eps * dq && delta < thick + thick_per_m * dq)
            return true;
    }
    return false;
}

// i / 255 correctly rounded to float, what an 8-bit UNORM load gives for the stored i. Built from integer operations
// only: in binary i / 255 is the 8 bits of i repeated forever. So the 24 mantissa bits start at i's highest set bit and
// round up when the next bit is 1. For 0 < i < 255 the tail is never zero. So there is no tie.
float unorm8_float(uint i)
{
    const uint p = 7u - uint(firstbithigh(max(i, 1u)));
    const uint t = (i * 0x01010101u) << p;
    uint m = (t >> 8) + ((t >> 7) & 1u);
    uint e = 126u - p;
    const bool carry = (m >> 24) != 0;
    m = carry ? m >> 1 : m;
    e = carry ? e + 1u : e;
    const float f = asfloat((e << 23) | (m & 0x7FFFFFu));
    return i == 0 ? 0.0 : (i >= 255 ? 1.0 : f);
}

// The contact value at a pixel: lit where nothing was written.
float contact_at(uint2 p)
{
    const uint u = ContactIn.Load(int3(p, 0));
    return u == 0 ? 1.0 : unorm8_float(u - 1u);
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSSFinal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.xy))
        return;
    const uint flags = P2.y;
    const bool light_ok = (List.Load(int3(LIST_STATE, 0, 0)) & 1u) != 0;
    const float contact_strength = list_float(LIST_FINAL + 0), distant_strength = list_float(LIST_FINAL + 1);
    const float contact_near = list_float(LIST_FINAL + 2), contact_far = list_float(LIST_FINAL + 3);
    const float dist = LinearDepth.Load(int3(id.xy, 0));
    const bool sky = dist >= 1e5;
    const bool shadowed = game_shadowed(int2(id.xy));
    const float4 sun = sun_direction();
    const float3 l = sun.xyz;
    // Facing away from the sun, the lighting's NdotL has it dark already. Only the translucency term, sat(-NdotL),
    // lights it. Both effects leave it to the game.
    const bool back = dot(Normals.Load(int3(id.xy, 0)).xyz, l) <= 0.0;

    // Distant shadows
    float m = 1.0;
    if (sun.w >= 0.5 && !sky && !shadowed)
    {
        const float far_end = asfloat(P0.w);
        if ((flags & FLAG_FAR) != 0 && P3.x > 0.0 && dist > P3.x && dist < far_end)
        {
            const float2 uv = (id.xy + 0.5) / float2(P0.xy);
            const float3 p = ray_of(rows(Cam, CAM_INV_VP), uv) * dist;
            const float3 n = Normals.Load(int3(id.xy, 0)).xyz;
            if (!(dot(n, l) <= 0.0))
            {
                const float jitter = (flags & FLAG_JITTER) != 0 ? noise_of(id.xy, P2.x) : 0.5;
                // Moved toward the sun and a little off the surface before testing. So the surface doesn't shadow
                // itself.
                const float bias = P3.y * dist;
                const float3 o = p + l * bias + n * (0.5 * bias);
                const float w = saturate((dist - P3.x) / P3.x) * saturate((far_end - dist) / (0.2 * far_end));
                const float reach = min(P1.x * dist, P1.y);
                if (w > 0.0 && march(o, l, reach, P2.z, jitter, P1.z, P1.w, 0.001))
                    m = 1.0 - w;
            }
        }
    }
    // Rounded to 8 bits like the contact value.
    m = unorm8_float(uint(round(saturate(m) * 255.0)));

    float contact = 1.0, distant = 1.0;
    if (light_ok && !sky)
    {
        if ((flags & FLAG_CONTACT) != 0 && !back)
        {
            const float c = contact_at(id.xy);
            const float near_w = contact_near > 0.0 ? saturate((dist - contact_near) / contact_near) : 1.0;
            const float far_w = contact_far > 0.0 ? saturate((contact_far - dist) / (0.2 * contact_far)) : 1.0;
            contact = 1.0 - contact_strength * near_w * far_w * (1.0 - c);
        }
        distant = 1.0 - distant_strength * (1.0 - m);
    }
    Occlusion[id.xy] = 1.0 - saturate(min(contact, distant));
}
