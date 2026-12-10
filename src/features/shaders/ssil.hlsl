// Screen-space indirect light (one diffuse bounce) from a visibility bitmask.
//
// The method is the visibility bitmask of the paper "Screen Space Indirect Lighting with Visibility Bitmask".
// It uses the sector mapping of the GTAO cosine-weighted measure. Each slice's hemisphere around the normal is split
// into 32 sectors of equal share of that measure. A fully open pixel gives V = 1. An occluder T meters thick marks
// the sectors between its front and its back.
// A sample that marks sectors still open is what the pixel sees through them. Its radiance, last frame's lit color
// there, is added with the share of the newly marked sectors. Sectors already marked add nothing. So a near occluder
// hides a farther one.
//
// Per pixel: V = sum_s w_s (1 - popcount(mask_s) / 32) / sum_s w_s and S = sum_s w_s sum_new (popcount(new) / 32) L
// / sum_s w_s, with w_s = |projected normal| (cos n + n sin n), the open slice value of the game's GTAO. S is
// irradiance in radiance units (no 1/pi), like the ambient the lighting multiplies by albedo, in this frame's exposed
// units.

#include "common.hlsli"

#define PI 3.14159265

#define FLAG_HALF 524288u // the passes before the final one run at half resolution
#define FLAG_SPEC 33554432u // the trace also sums the visibility of the reflection lobe (specular occlusion)



// t0 linear depth (mip 0 full, 1 half), t1 normals (full), t2 capture (last frame, exposed, mips), t3 the shared
// motion (full), t7 camera. u0: rgb S, a V.
// P0.xy trace size, P0.zw full size. P1: x radius (m), y thickness (m), z falloff start (share of the radius),
// w step spread. P2: x frame, y flags, z foliage share (float bits, 0 off; albedo at t5),
// w slices | steps << 16 | depth mip << 24. P3: x luminance cap (exposed units), y back-face band, z max radius in
// full-resolution pixels, w the AO section's Bitmask thickness per distance k.
// Thickness per distance: a sample counts as at most k |d| deep, min(T, k |d|), as in the AO (0 off).
// The AO's Far occluder fade is not used here. It takes bounce light away and cuts no darkening.
// A camera cut: the capture still shows the view before it. So no sample reads it (S = 0).

Texture2D<float> LinearDepth : register(t0);
Texture2D<float4> Normals : register(t1);
Texture2D<float4> Capture : register(t2);
Texture2D<float2> Motion : register(t3);
StructuredBuffer<float4> Cam : register(t7);
RWTexture2D<float4> Out : register(u0);
// Foliage thickness: the G-buffer's albedo. Its id (w x 255) 1 is grass, bushes and leaves. Such a sample counts as
// P2.z of the thickness. Only samples that would mark new sectors need the class: a thinner sample marks part of the
// same ones.
Texture2D<float4> TraceAlbedo : register(t5);

// The share of the slice's cosine-weighted measure from the hemisphere's edge n - pi/2 up to angle a (from V, signed:
// + toward the slice direction), times W = cos n + n sin n.
float measure(float a, float n, float cn, float sn)
{
    const float sg = a < 0.0 ? -1.0 : 1.0;
    return sg * (0.25 * cn - 0.25 * cos(2.0 * a - n)) + 0.5 * abs(a) * sn;
}

// Sectors [floor(32 lo + j), floor(32 hi + j)) as bits (v2 centered rounding with a dither j).
uint sectors(float lo, float hi, float j)
{
    const int s = clamp((int)floor(32.0 * lo + j), 0, 32), e = clamp((int)floor(32.0 * hi + j), 0, 32);
    const int c = e - s;
    const uint run = c >= 32 ? 0xFFFFFFFFu : (((1u << (uint)clamp(c, 0, 31)) - 1u) << (uint)min(s, 31));
    return c <= 0 ? 0u : run;
}

// Specular occlusion: the share of the game's reflection lobe each slice's mask leaves open. SPEC_ANGLES directions
// span the slice's hemisphere from na - pi/2 to na + pi/2, jittered per frame and slice. Each is open or occluded by
// the sector its cosine-weighted measure falls in, with the mask's dither j. Each is weighted by the GGX distribution
// of its half vector with v, the cosine to n and |sin a|, the solid angle of the slices around v. Alpha is
// roughness^2 of the lighting's own gloss, at least SPEC_ALPHA_MIN. Narrower lobes fall between the directions.
// One loop runs after the slice's mask is final. Sin and cos step by rotation, and |om + v|^2 = 2 + 2 cos a.
// W_open and W go to SpecOut as the mean per slice.
#define SPEC_ANGLES 32
#define SPEC_ALPHA_MIN 0.1
RWTexture2D<float4> SpecOut : register(u5);

// Directional sky light (SSILTraceDir). The game's ambient is occlusion x E(n), E the irradiance of the probe
// volume's L1 SH and the sky's L2 SH at the normal. Split the hemisphere into regions, take each region's open share
// and E from its directions: sum_r V_r E_r. For L1 radiance that sum is exact with one evaluation, V E(e),
// e = (sum_open w w_dir / sum_open w) x (sum w / sum w (w_dir . n)), w = cos to n x the solid angle (E is affine in
// its direction). Fully open: e = n. The sky's L2 part is evaluated at e too (not exact). The regions are DIR_ANGLES
// directions per slice across the slice's hemisphere, each open or occluded by the slice's final mask (its dither j
// included), weight saturate(n . w) |sin a|.
// DirOut = (P, Q) / slices, Q = sum_open w, P = Q (e - n). The offset e - n = P / Q is taken against this frame's
// normal. The history and the upsample average P and Q (ratio of sums): a normal that changes between frames or
// texels (jitter, fur, normal maps) keeps its own detail. A fully open pixel stays at offset 0.
#define DIR_ANGLES 16
RWTexture2D<float4> DirOut : register(u3);

// (P, Q) from the sums: all = sum w, alln = sum w (w_dir . n), open = sum_open w, vec = sum_open w w_dir.
float4 dir_pq(float3 vec, float open, float all, float alln, float3 n)
{
    const float r = alln > 1e-6 ? all / alln : 0.0;
    return float4(vec * r - n * open, open);
}

#define TRACE_NAME SSILTrace
#define TRACE_DIR false
#include "ssil_trace.hlsli"
#undef TRACE_NAME
#undef TRACE_DIR

// The same trace that also writes the directional sky light's (P, Q) to u3.
#define TRACE_NAME SSILTraceDir
#define TRACE_DIR true
#include "ssil_trace.hlsli"
#undef TRACE_NAME
#undef TRACE_DIR

// ---------------------------------------------------------------- spatial (a-trous, 3x3, one pass per step size)
// t0 the temporal result, t1 linear depth, t2 normals. P0.xy pass size, P0.zw full size, P1.x step (pixels),
// P1.y depth tolerance (share of the distance), P1.z normal power. P2.z depth mip.

Texture2D<float4> Accumulated : register(t0);
Texture2D<float> PassDepth : register(t1);
Texture2D<float4> PassNormals : register(t2);
Texture2D<float4> THistory : register(t4);
Texture2D<float> TLength : register(t5);
Texture2D<float> TDepthBefore : register(t6);
RWTexture2D<float> TLengthOut : register(u2);

// The temporal accumulation: scene.hlsl CSTemporal (the same reprojection, disocclusion test, length and blend)
// without its history clamp. A clamp to this frame's neighbors pulls sparse bright history to 0. t0 this frame's
// trace, t1 linear depth now, t3 the shared motion, t4 history, t5 history length, t6 linear depth before. u0 new
// history, u2 new length. P0.xy pass size, P0.zw full size, P1.x minimum blend, P1.y maximum length, P2.z depth mip.
// A pass texel q is traced at the full pixel s q, with s = full / pass size. A bilinear fetch has texel q's value at
// its block's center, (s - 1) / 2 full pixels further right and down. So the history is fetched at the traced
// pixel's own position, with that offset added to its uv. Each of the four taps must be the same surface, a
// disocclusion test per tap. At the plain uv each frame takes a quarter of the texels up-left of it at half
// resolution. The running mean then drifts down-right and leaves bright rims right of and below objects.
// A frame without our light (a camera cut, or no capture) writes length 0: the next frame starts the history again
// from its own trace. So nothing of that frame stays in the running mean.
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSILTemporal(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= P0.xy))
        return;
    const uint2 id = tid.xy;
    const float4 now = Accumulated[id];
    const uint mip = P2.z;
    const float dist = PassDepth.Load(int3(id, mip));
    const uint2 full = min(uint2(id * float2(P0.zw) / float2(P0.xy)), P0.zw - 1);
    const float2 uv = (full + 0.5) / float2(P0.zw);
    bool valid = (P2.y & FLAG_FIRST) == 0 && Cam[CAM_INFO].y < 0.5 && dist < 1e5;
    reprojected r = (reprojected)0;
    if (valid)
    {
        r = reproject(Cam, ray_of(rows(Cam, CAM_INV_VP), uv) * dist);
        r.uv = previous_uv(Motion, full, uv) + 0.5 * (float2(P0.zw) / float2(P0.xy) - 1.0) / float2(P0.zw);
        valid = all(r.uv >= 0.0) && all(r.uv <= 1.0);
    }
    if (valid)
    {
        const float before = TDepthBefore.SampleLevel(PointClamp, r.uv, mip);
        valid = abs(before - r.distance) < 0.05 * r.distance + 0.05;
    }
    float4 history = 0.0;
    if (valid)
    {
        const float2 tc = r.uv * float2(P0.xy) - 0.5;
        const int2 base = int2(floor(tc));
        const float2 f = tc - base;
        float weight = 0.0;
        [unroll] for (int y = 0; y < 2; ++y)
            [unroll] for (int x = 0; x < 2; ++x)
            {
                const int2 q = clamp(base + int2(x, y), 0, int2(P0.xy) - 1);
                const float before = TDepthBefore.Load(int3(q, mip));
                const float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y) *
                                (abs(before - r.distance) < 0.05 * r.distance + 0.05 ? 1.0 : 0.0);
                history += THistory.Load(int3(q, 0)) * w;
                weight += w;
            }
        valid = weight > 1e-4;
        history = valid ? history / weight : 0.0;
    }
    const bool unlit = Cam[CAM_INFO].y > 0.5 || (P2.y & FLAG_CAPTURE) == 0;
    const float held = valid ? TLength.SampleLevel(PointClamp, r.uv, 0) : 0.0;
    if (!valid || held < 0.5 || unlit)
    {
        Out[id] = now;
        TLengthOut[id] = unlit ? 0.0 : 1.0;
        return;
    }
    const float length = min(held + 1.0, P1.y);
    Out[id] = lerp(history, now, max(1.0 / length, P1.x));
    TLengthOut[id] = length;
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSILSpatial(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.xy))
        return;
    const float2 scale = float2(P0.zw) / float2(P0.xy);
    const float d = PassDepth.Load(int3(id.xy, P2.z));
    const float4 centre = Accumulated[id.xy];
    if (d >= 1e5)
    {
        Out[id.xy] = centre;
        return;
    }
    const float3 n = PassNormals.Load(int3(min(uint2(id.xy * scale), P0.zw - 1), 0)).xyz;
    const int step = max((int)P1.x, 1);
    float4 sum = 0.0;
    float weight = 0.0;
    [unroll] for (int j = 0; j < 9; ++j)
    {
        const int x = j % 3 - 1, y = j / 3 - 1;
        const int2 q = clamp(int2(id.xy) + int2(x, y) * step, 0, int2(P0.xy) - 1);
        const float dq = PassDepth.Load(int3(q, P2.z));
        const float3 nq = PassNormals.Load(int3(min(uint2(q * scale), P0.zw - 1), 0)).xyz;
        const float k = (x == 0 ? 0.5 : 0.25) * (y == 0 ? 0.5 : 0.25);
        const float wq = dq >= 1e5 ? 0.0 : k * exp(-abs(dq - d) / (P1.y * d + 0.01)) * pow(saturate(dot(n, nq)), P1.z);
        sum += Accumulated[q] * wq;
        weight += wq;
    }
    Out[id.xy] = weight > 0.0 ? sum / weight : centre;
}

// ---------------------------------------------------------------- final: the texture the lighting reads (full size)
// t0 the filtered result (pass size), t1 linear depth, t2 normals. u0 the lighting's texture (space-2 t15
// there): rgb = what is added to the ambient, in exposed units (the lighting divides by its exposure), a = 1 + our
// visibility. t3 the G-buffer's albedo. P0.xy full size, P0.zw pass size. P1.x strength. P2.y flags. P3.x loop gain
// bound g (0 off), P3.y the AO section's Min visibility (0 off).
// Loop gain: our light reaches the capture as albedo x ours and is read back as sender radiance next frame. Per
// receiver ours = strength x S with S at most (1 - V) x the brightest sender (the same weights filter S and V). So the
// light fed back per frame is at most g' = strength x albedo x (1 - V) of what was read. Where g' > g the strength is
// lowered to g / (albedo (1 - V)). Every receiver's row of that feedback then sums to g or less. The light read
// back converges to at most 1 / (1 - g) times what the scene sends on its own. Albedo: its largest channel.
// No value where the frame has no light of ours (a camera cut, no capture): the lighting keeps the game's ambient
// and AO there.
// The upsample takes each pass texel at the full pixel it was traced at, texel q at pixel 2 q. A pixel none of whose
// four texels is its surface takes the texel of the nearest depth, not the plain mean of the four.

Texture2D<float4> FinalAlbedo : register(t3);

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSILFinal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.xy))
        return;
    const float d = PassDepth.Load(int3(id.xy, 0));
    float4 r;
    if ((P2.y & FLAG_HALF) != 0)
    {
        // Joint bilateral 2x2 upsample on depth.
        const float2 low = id.xy * float2(P0.zw) / float2(P0.xy);
        const int2 base = int2(floor(low));
        const float2 f = low - base;
        float4 sum = 0.0, pick = 0.0;
        float weight = 0.0, matched = 0.0, best = -1.0;
        [unroll] for (int y = 0; y < 2; ++y)
            [unroll] for (int x = 0; x < 2; ++x)
            {
                const int2 q = clamp(base + int2(x, y), 0, int2(P0.zw) - 1);
                const float bilinear = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
                const float k = exp(-abs(PassDepth.Load(int3(q, 1)) - d) / (0.02 * d + 0.01));
                const float w = bilinear * k + 1e-5;
                sum += Accumulated[q] * w;
                weight += w;
                matched += bilinear * k;
                if (k > best)
                {
                    best = k;
                    pick = Accumulated[q];
                }
            }
        r = matched < 1e-3 ? pick : sum / weight;
    }
    else
        r = Accumulated[id.xy];
    // Broken values or no receiver (sky) give exactly 0. The lighting then keeps the game's ambient bit for bit.
    const bool bad = any((asuint(r) & 0x7F800000u) == 0x7F800000u);
    const bool unlit = Cam[CAM_INFO].y > 0.5 || (P2.y & FLAG_CAPTURE) == 0;
    const bool none = bad || d >= 1e5 || unlit;
    const float3 s = none ? 0.0 : max(r.rgb, 0.0);
    const float vis = none ? 1.0 : saturate(r.a);
    float strength = P1.x;
    if (P3.x > 0.0)
    {
        const float3 albedo = saturate(FinalAlbedo.Load(int3(id.xy, 0)).rgb);
        const float g = strength * max(albedo.r, max(albedo.g, albedo.b)) * (1.0 - vis);
        strength = g > P3.x ? strength * (P3.x / g) : strength;
    }
    const float vis_out = P3.y > 0.0 ? max(vis, P3.y) : vis;
    // a = 1 + V where we have a value. 0 stays "nothing": the lighting keeps the game's ambient there.
    Out[id.xy] = none ? 0.0 : float4(s * strength, 1.0 + vis_out);
}

// ---------------------------------------------------------------- specular occlusion (SSILSpec)
// P2.w 0, at the pass size: the running means of the trace's lobe sums (x W_open, y W, z the length), with the
// temporal pass's reprojection, disocclusion test and per-tap fetch at the traced pixel's position. t0 this frame's
// sums, t1 linear depth now, t3 the shared motion, t4 the history, t6 linear depth before. u0 the new history.
// P0.xy pass size, P0.zw full size, P1.y maximum length, P2.z depth mip.
// P2.w 1, at full size: the texture the lighting reads at space-2 t12: x = strength (1 - V), V = W_open / W, 0 where
// there is no value (sky, a pixel the lighting does not reflect at, no lobe weight, broken values). t0 the history,
// t1 linear depth (mips 0 and 1), t2 normals (w roughness, < 0 not reflecting). Upsample as SSILFinal. u0 the texture.
// P0.xy full size, P0.zw pass size, P1.x strength, P2.y flags.
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSILSpec(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= P0.xy))
        return;
    const uint2 id = tid.xy;
    if (P2.w == 0u)
    {
        const float4 now = Accumulated[id];
        const uint mip = P2.z;
        const float dist = PassDepth.Load(int3(id, mip));
        const uint2 full = min(uint2(id * float2(P0.zw) / float2(P0.xy)), P0.zw - 1);
        const float2 uv = (full + 0.5) / float2(P0.zw);
        bool valid = (P2.y & FLAG_FIRST) == 0 && Cam[CAM_INFO].y < 0.5 && dist < 1e5;
        reprojected r = (reprojected)0;
        if (valid)
        {
            r = reproject(Cam, ray_of(rows(Cam, CAM_INV_VP), uv) * dist);
            r.uv = previous_uv(Motion, full, uv) + 0.5 * (float2(P0.zw) / float2(P0.xy) - 1.0) / float2(P0.zw);
            valid = all(r.uv >= 0.0) && all(r.uv <= 1.0);
        }
        float4 history = 0.0;
        if (valid)
        {
            const float2 tc = r.uv * float2(P0.xy) - 0.5;
            const int2 base = int2(floor(tc));
            const float2 f = tc - base;
            float weight = 0.0;
            [unroll] for (int y = 0; y < 2; ++y)
                [unroll] for (int x = 0; x < 2; ++x)
                {
                    const int2 q = clamp(base + int2(x, y), 0, int2(P0.xy) - 1);
                    const float before = TDepthBefore.Load(int3(q, mip));
                    const float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y) *
                                    (abs(before - r.distance) < 0.05 * r.distance + 0.05 ? 1.0 : 0.0);
                    history += THistory.Load(int3(q, 0)) * w;
                    weight += w;
                }
            valid = weight > 1e-4;
            history = valid ? history / weight : 0.0;
        }
        const float len = valid ? clamp(history.z + 1.0, 1.0, max(P1.y, 1.0)) : 1.0;
        Out[id] = valid ? float4(lerp(history.xy, now.xy, 1.0 / len), len, 0.0) : float4(now.xy, 1.0, 0.0);
        return;
    }
    const float d = PassDepth.Load(int3(id, 0));
    const float rough = PassNormals.Load(int3(id, 0)).w;
    float4 a;
    if ((P2.y & FLAG_HALF) != 0)
    {
        const float2 low = id * float2(P0.zw) / float2(P0.xy);
        const int2 base = int2(floor(low));
        const float2 f = low - base;
        float4 sum = 0.0, pick = 0.0;
        float weight = 0.0, matched = 0.0, best = -1.0;
        [unroll] for (int y = 0; y < 2; ++y)
            [unroll] for (int x = 0; x < 2; ++x)
            {
                const int2 q = clamp(base + int2(x, y), 0, int2(P0.zw) - 1);
                const float bilinear = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
                const float k = exp(-abs(PassDepth.Load(int3(q, 1)) - d) / (0.02 * d + 0.01));
                const float w = bilinear * k + 1e-5;
                sum += Accumulated[q] * w;
                weight += w;
                matched += bilinear * k;
                if (k > best)
                {
                    best = k;
                    pick = Accumulated[q];
                }
            }
        a = matched < 1e-3 ? pick : sum / weight;
    }
    else
        a = Accumulated[id];
    const bool bad = any((asuint(a) & 0x7F800000u) == 0x7F800000u);
    const bool none = bad || d >= 1e5 || rough < 0.0 || a.y <= 1e-4;
    Out[id] = none ? 0.0 : float4(saturate(P1.x * (1.0 - saturate(a.x / a.y))), 0.0, 0.0, 0.0);
}

// ---------------------------------------------------------------- directional sky light (SSILDir)
// P2.w 0, at the pass size: the running mean of the trace's (P, Q). t0 this frame's (P, Q), t1 linear depth now,
// t3 the shared motion, t4 the history, t5 its length, t6 linear depth before. u0 the new history, u2 the new length.
// The reprojection, the test of the traced pixel's own depth and the per-tap fetch at the traced pixel's position are
// the temporal pass's. P0.xy pass size, P0.zw full size, P1.y maximum length, P2.y flags, P2.z depth mip.
// P2.w 1, at full size: the texture the lighting reads at space-2 t11: xyz = strength x o, w 1, and 0 where there is
// no value (the lighting keeps its normal there). o = sum P / sum Q over the four pass texels, each weighted
// bilinear x depth x its normal's agreement with this pixel's (a texel of another face gives nothing), |n + o| at
// most 2. Texels of the other face of an edge in one offset would draw outlines along corners and door frames.
// t0 the history, t1 linear depth (mips 0 and 1), t2 normals. P0.xy full size, P0.zw pass size, P1.x strength,
// P2.y flags.
// Normal agreement: a texel whose normal is DIR_NORMAL_COS or less from this pixel's gives nothing. Above, the weight
// rises as ((cos - c) / (1 - c))^2.
#define DIR_NORMAL_COS 0.5

// The history at huv: the four taps weighted bilinear x (the tap's last-frame depth matches the reprojected
// distance). ok false when no tap matches. Used for the running mean and for its length.
float4 dir_history(Texture2D<float4> h, float2 huv, float hdist, out bool ok)
{
    const float2 tc = huv * float2(P0.xy) - 0.5;
    const int2 base = int2(floor(tc));
    const float2 f = tc - base;
    float4 sum = 0.0;
    float weight = 0.0;
    [unroll] for (int y = 0; y < 2; ++y)
        [unroll] for (int x = 0; x < 2; ++x)
        {
            const int2 q = clamp(base + int2(x, y), 0, int2(P0.xy) - 1);
            const float d = TDepthBefore.Load(int3(q, P2.z));
            const float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y) *
                            (abs(d - hdist) < 0.05 * hdist + 0.05 ? 1.0 : 0.0);
            sum += h.Load(int3(q, 0)) * w;
            weight += w;
        }
    ok = weight > 1e-4;
    return ok ? sum / weight : 0.0;
}

// The history's length (R16F, read as float4: x).
Texture2D<float4> DirLength : register(t5);

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSILDir(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= P0.xy))
        return;
    const uint2 id = tid.xy;
    if (P2.w == 0u)
    {
        const float4 now = Accumulated[id];
        const uint mip = P2.z;
        const float dist = PassDepth.Load(int3(id, mip));
        const uint2 full = min(uint2(id * float2(P0.zw) / float2(P0.xy)), P0.zw - 1);
        const float2 uv = (full + 0.5) / float2(P0.zw);
        bool found = (P2.y & FLAG_FIRST) == 0 && Cam[CAM_INFO].y < 0.5 && dist < 1e5;
        reprojected r = (reprojected)0;
        if (found)
        {
            r = reproject(Cam, ray_of(rows(Cam, CAM_INV_VP), uv) * dist);
            r.uv = previous_uv(Motion, full, uv);
            found = all(r.uv >= 0.0) && all(r.uv <= 1.0);
        }
        r.uv += 0.5 * (float2(P0.zw) / float2(P0.xy) - 1.0) / float2(P0.zw);
        if (found)
        {
            const float before = TDepthBefore.SampleLevel(PointClamp, r.uv, mip);
            found = abs(before - r.distance) < 0.05 * r.distance + 0.05;
        }
        bool ok_a = false, ok_l = false;
        const float4 ha = found ? dir_history(THistory, r.uv, r.distance, ok_a) : 0.0;
        const float4 hl = found ? dir_history(DirLength, r.uv, r.distance, ok_l) : 0.0;
        float4 oa = now;
        float ol = 1.0;
        if (found && ok_a && ok_l)
        {
            ol = clamp(hl.x + 1.0, 1.0, max(P1.y, 1.0));
            oa = lerp(ha, now, 1.0 / ol);
        }
        Out[id] = oa;
        TLengthOut[id] = ol;
        return;
    }
    const float d = PassDepth.Load(int3(id, 0));
    const float3 n = PassNormals.Load(int3(id, 0)).xyz;
    float3 sp = 0.0;
    float sq = 0.0;
    if ((P2.y & FLAG_HALF) != 0)
    {
        const float2 low = id * float2(P0.zw) / float2(P0.xy);
        const int2 base = int2(floor(low));
        const float2 f = low - base;
        [unroll] for (int y = 0; y < 2; ++y)
            [unroll] for (int x = 0; x < 2; ++x)
            {
                const int2 q = clamp(base + int2(x, y), 0, int2(P0.zw) - 1);
                // The trace ran at the texel's top-left full pixel.
                const int2 fq = min(int2(float2(q) * float2(P0.xy) / float2(P0.zw)), int2(P0.xy) - 1);
                const float4 t = Accumulated[q];
                if (any((asuint(t) & 0x7F800000u) == 0x7F800000u))
                    continue;
                const float bilinear = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
                const float kd = exp(-abs(PassDepth.Load(int3(q, 1)) - d) / (0.02 * d + 0.01));
                const float c = saturate((dot(PassNormals.Load(int3(fq, 0)).xyz, n) - DIR_NORMAL_COS) / (1.0 - DIR_NORMAL_COS));
                const float w = bilinear * kd * c * c;
                sp += t.xyz * w;
                sq += t.w * w;
            }
    }
    else
    {
        const float4 t = Accumulated[id];
        const bool bad_t = any((asuint(t) & 0x7F800000u) == 0x7F800000u);
        sp = bad_t ? 0.0 : t.xyz;
        sq = bad_t ? 0.0 : t.w;
    }
    const bool none = d >= 1e5 || !(sq > 1e-4);
    float3 e = n + sp / max(sq, 1e-4);
    const float el = length(e);
    e = el > 2.0 ? e * (2.0 / el) : e;
    Out[id] = none ? 0.0 : float4(P1.x * (e - n), 1.0);
}
