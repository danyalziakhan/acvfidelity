// Screen-space indirect light (one diffuse bounce) from a visibility bitmask.
//
// The method is the visibility bitmask of the paper "Screen Space Indirect Lighting with Visibility Bitmask".
// It uses the sector mapping of the GTAO cosine-weighted measure. Each slice's hemisphere around the normal is split
// into 32 sectors of equal share of that measure. A fully open pixel gives V = 1. An occluder T meters thick marks
// the sectors between its front and its back.
// A sample that marks sectors still open is what the pixel sees through them. Its radiance, last frame's lit color
// there, is added with the share of the newly marked sectors. Sectors already marked add nothing, so a near occluder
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
// w step spread. P2: x frame, y flags, z foliage share (float bits, 0 off; albedo at t5), w slices | steps << 16 | depth mip << 24. P3: x luminance cap (exposed units), y back-face band, z max radius in full-resolution pixels,
// w the AO section's Bitmask thickness per distance k.
// Thickness per distance: a sample counts as at most k |d| deep, min(T, k |d|), as in the AO (0 off).
// The AO's Far occluder fade is not used here. It takes bounce light away and cuts no darkening.
// A camera cut: the capture still shows the view before it, so no sample reads it (S = 0).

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

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void SSILTrace(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.xy))
        return;
    const float2 size = float2(P0.zw), tsize = float2(P0.xy);
    const float scale = size.x / tsize.x;
    const uint mip = P2.w >> 24;
    const uint2 full = min(uint2(id.xy * size / tsize), P0.zw - 1);
    const float dist = LinearDepth.Load(int3(id.xy, mip));
    if (dist >= 1e5 || (P2.y & FLAG_CAPTURE) == 0)
    {
        Out[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        if ((P2.y & FLAG_SPEC) != 0u)
            SpecOut[id.xy] = 0.0;
        return;
    }
    const float4x4 inv = rows(Cam, CAM_INV_VP), vp = rows(Cam, CAM_VP);
    const bool reversed = Cam[CAM_INFO].x > 0.5;
    const float2 uv = (full + 0.5) / size;
    const float3 pos = ray_of(inv, uv) * dist;
    const float3 v = -pos / dist;
    const float4 n_rough = Normals.Load(int3(full, 0));
    const float3 n = n_rough.xyz;
    // The reflection lobe: only where the lighting reflects (roughness >= 0).
    const bool spec = (P2.y & FLAG_SPEC) != 0u && n_rough.w >= 0.0;
    const float spec_alpha = max(n_rough.w * n_rough.w, SPEC_ALPHA_MIN), a2 = spec_alpha * spec_alpha;
    float spec_open = 0.0, spec_total = 0.0;
    const float radius = P1.x, thick = P1.y;
    const float fstart = P1.z * radius, frange = max((1.0 - P1.z) * radius, 1e-4);
    const uint slices = max(P2.w & 0xFFFFu, 1u), steps = max((P2.w >> 16) & 0xFFu, 1u);
    const float2 noise = random2(id.xy, P2.x);
    const float exposure_ratio = Cam[CAM_INFO].w;
    const bool cut = Cam[CAM_INFO].y > 0.5;
    const float per_dist = P3.w;
    const float leaf_k = P2.z != 0u ? asfloat(P2.z) : 1.0;

    float vis = 0.0, wsum = 0.0, known = 0.0, unknown = 0.0;
    float3 light = 0.0;
    for (uint s = 0; s < slices; ++s)
    {
        const float phi = (s + noise.x) * PI / slices;
        const float2 dir = float2(cos(phi), sin(phi)); // in pixels, y down
        // The slice plane holds the view ray and the screen line through the pixel along dir. d3: its direction
        // across the view ray, toward +dir.
        const float3 q = ray_of(inv, uv + dir / size) * dist;
        float3 d3 = q - pos;
        d3 = normalize(d3 - v * dot(d3, v) + 1e-12);
        const float3 axis = cross(d3, v);
        const float3 pn = n - axis * dot(n, axis);
        const float pl = length(pn);
        if (pl < 1e-4)
            continue;
        const float na = clamp(atan2(dot(pn, d3), dot(pn, v)), -PI * 0.5 + 1e-3, PI * 0.5 - 1e-3);
        const float cn = cos(na), sn = sin(na);
        const float open = cn + na * sn;
        const float w = pl * open;
        const float m0 = measure(na - PI * 0.5, na, cn, sn);
        const float inv_open = 1.0 / open;
        // The radius on screen along this slice, in full-resolution pixels.
        const float4 e = project(vp, pos + d3 * radius, reversed);
        float rpx = e.w > 1e-4 ? length((e.xy - uv) * size) : P3.z;
        rpx = min(rpx, P3.z);
        const float rt = rpx / scale; // trace pixels
        const float smip = clamp(log2(max(rpx / steps, 1.0)) - 1.0, 0.0, 4.0);
        // Per slice dither of the sector grid.
        const float j = frac(noise.y + 0.618034 * s + 0.75487767 * (P2.x & 255));
        uint mask = 0u;
        if (rt >= 1.0)
        {
            for (uint k = 0; k < steps; ++k)
            {
                const float t = (k + frac(noise.y * 7.0 + 0.5 * s)) / steps;
                const float off = 1.0 + (rt - 1.0) * pow(t, P1.w);
                [unroll] for (int side = 0; side < 2; ++side)
                {
                    const float sg = side == 0 ? 1.0 : -1.0;
                    const int2 sp = int2(floor(id.xy + 0.5 + sg * dir * off));
                    if (any(sp < 0) || any(sp >= int2(P0.xy)))
                        continue;
                    const float sd = LinearDepth.Load(int3(sp, mip));
                    if (sd >= 1e5)
                        continue;
                    const uint2 sf = min(uint2(sp * size / tsize), P0.zw - 1);
                    const float2 suv = (sf + 0.5) / size;
                    const float3 d = ray_of(inv, suv) * sd - pos;
                    const float len = length(d);
                    if (len < 1e-4 || len > radius)
                        continue;
                    const float e1 = dot(d, v);
                    // The back of the sample: T meters further along the pixel's view ray (at most k |d|).
                    const float th = per_dist > 0.0 ? min(thick, per_dist * len) : thick;
                    const float lb = sqrt(max(len * len - 2.0 * th * e1 + th * th, 1e-8));
                    const float fall = 2.0 * saturate((len - fstart) / frange);
                    const float cf = clamp(e1 / len - fall, -1.0, 1.0), cb = clamp((e1 - th) / lb - fall, -1.0, 1.0);
                    float a0 = sg * acos(cf), a1 = sg * acos(cb);
                    float lo = clamp(min(a0, a1), na - PI * 0.5, na + PI * 0.5);
                    float hi = clamp(max(a0, a1), na - PI * 0.5, na + PI * 0.5);
                    const float ulo = (measure(lo, na, cn, sn) - m0) * inv_open;
                    const float uhi = (measure(hi, na, cn, sn) - m0) * inv_open;
                    uint bits = sectors(ulo, uhi, j);
                    uint fresh = bits & ~mask;
                    [branch] if (leaf_k < 1.0 && fresh != 0u)
                    {
                        [branch] if ((uint)round(TraceAlbedo.Load(int3(sf, 0)).w * 255.0) == 1u)
                        {
                            const float tl = th * leaf_k;
                            const float lbl = sqrt(max(len * len - 2.0 * tl * e1 + tl * tl, 1e-8));
                            const float a1l = sg * acos(clamp((e1 - tl) / lbl - fall, -1.0, 1.0));
                            const float lol = clamp(min(a0, a1l), na - PI * 0.5, na + PI * 0.5);
                            const float hil = clamp(max(a0, a1l), na - PI * 0.5, na + PI * 0.5);
                            bits = sectors((measure(lol, na, cn, sn) - m0) * inv_open,
                                           (measure(hil, na, cn, sn) - m0) * inv_open, j);
                            fresh = bits & ~mask;
                        }
                    }
                    if (fresh == 0u)
                        continue;
                    mask |= bits;
                    const float share = w * countbits(fresh) / 32.0;
                    // Back faces toward the pixel send nothing.
                    const float3 ns = Normals.Load(int3(sf, 0)).xyz;
                    const float facing = P3.y > 0.0 ? saturate(dot(ns, -d / len) / P3.y) : (dot(ns, -d) > 0.0 ? 1.0 : 0.0);
                    const float2 before = suv - Motion.Load(int3(sf, 0));
                    if (!cut && all(before >= 0.0) && all(before <= 1.0))
                    {
                        float3 c = Capture.SampleLevel(LinearClamp, before, smip).rgb * exposure_ratio;
                        const float l = luminance(c);
                        c *= l > P3.x ? P3.x / l : 1.0;
                        light += share * facing * max(c, 0.0);
                        known += share;
                    }
                    else
                        unknown += share; // off screen last frame: filled with the mean of the known ones
                }
            }
        }
        vis += w * (1.0 - countbits(mask) / 32.0);
        wsum += w;
        if (spec)
        {
            const float sj = frac(noise.x * 7.31 + 0.381966 * s + 0.5);
            const float da = PI / SPEC_ANGLES, nv = dot(n, v), nd = dot(n, d3);
            const float a_first = na - PI * 0.5 + sj * da;
            float sa, ca, sr, cr;
            sincos(a_first, sa, ca);
            sincos(da, sr, cr);
            for (uint kf = 0; kf < SPEC_ANGLES; ++kf)
            {
                const float a = a_first + kf * da;
                const float on = nv * ca + nd * sa;
                const float nh = saturate((on + nv) * rsqrt(max(2.0 + 2.0 * ca, 1e-12)));
                const float dd = nh * nh * (a2 - 1.0) + 1.0;
                const float wgt = a2 / (PI * dd * dd) * saturate(on) * abs(sa);
                const float c2 = (ca * ca - sa * sa) * cn + 2.0 * sa * ca * sn;
                const float m = (a < 0.0 ? -1.0 : 1.0) * (0.25 * cn - 0.25 * c2) + 0.5 * abs(a) * sn;
                const int bit = clamp((int)floor(32.0 * (m - m0) * inv_open + j), 0, 31);
                spec_total += wgt;
                spec_open += ((mask >> (uint)bit) & 1u) != 0u ? 0.0 : wgt;
                const float sa2 = sa * cr + ca * sr;
                ca = ca * cr - sa * sr;
                sa = sa2;
            }
        }
    }
    if ((P2.y & FLAG_SPEC) != 0u)
        SpecOut[id.xy] = float4(spec_open, spec_total, 0.0, 0.0) / slices;
    if (wsum <= 0.0)
    {
        Out[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    if (known > 0.0)
        light += light * (unknown / known);
    Out[id.xy] = float4(light / wsum, vis / wsum);
}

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
// from its own trace, so nothing of that frame stays in the running mean.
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
// receiver ours = strength x S with S at most (1 - V) x the brightest sender (the same weights filter S and V), so the
// light fed back per frame is at most g' = strength x albedo x (1 - V) of what was read. Where g' > g the strength is
// lowered to g / (albedo (1 - V)). Every receiver's row of that feedback then sums to g or less, and the light read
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
// P2.w 0, at the pass size: the running means of the trace's lobe sums (x W_open, y W; z the length), with the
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
