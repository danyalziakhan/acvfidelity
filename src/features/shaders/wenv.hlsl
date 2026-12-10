// The water trace's environment fallback. Where a reflection ray misses, the game's water lighting shows its sky
// probe. The probe does not match the scene. These passes keep a map of what the screen showed around the camera. At
// the resolve, misses take the color of that map along the ray.
//
// Run on the trace's command list right before the trace draw (scene_inject.cpp wenv_draw):
//   CSEnvGather  per map texel (equirect over world directions, +z up), 2 x 2 taps per texel, kept where the scene
//                color holds lit geometry (T3.a > 0.5, T4 >= 0: no sky, no water). Stored premultiplied by coverage:
//                rgb x cov, cov and distance x cov. Directions on screen take this frame's value, half blended with
//                the old one where both see geometry. Directions off screen keep the old one, its coverage kept by
//                P1.x a frame.
//                The map's center (P2.z). 0: the camera. A direction projected as a point at infinity lands on one
//                texel. Off screen the coverage also decays by how far the camera moved against the distance (P1.y).
//                1: an anchor A. The map stays centered where it was started and is not re-sampled while the camera
//                moves, because re-sampling every frame blurs it. A tap direction w from A finds its screen point by
//                a fixed point on the stored distance: X = A + w D, project, the depth there gives Xs, D = |Xs - A|.
//                It is done when Xs lies within P1.w (radians) of w. With A = C this is the camera-centered tap.
//                When the camera is more than P3.x meters from A, or nothing is held, the map starts again at A = C.
//                On a still camera more than 0.25 m from A the map is re-centered at C (one re-projection).
//   CSRayInfo    (wray.hlsl) per trace texel: the trace's own reflection ray as its first 40 instructions build it
//                (normal smoothed toward up with the copy's Smoothing, reflected view), its distance from the camera
//                and the intensity factor the trace multiplies its output with.
// At the resolve, wenvfill.hlsl CSEnvFill reads them and the state (the map's center) for its march.
//
// Rows buffer (StructuredBuffer<float4>): the trace's CB1 rows 0..76, then its CB2 rows 0..16 (at 77).

#include "common.hlsli"

#define CB1(i) Rows[i]
#define CB2(i) Rows[77 + (i)]

Texture2D<float4> SceneColour : register(t0);  // the trace's T3 (s4 t2), mip 0
Texture2D<float> TraceDepth : register(t1);    // the trace's T4 (s4 t3)
StructuredBuffer<float4> Rows : register(t2);
Texture2D<float4> EnvBefore : register(t3);    // rgb x cov, cov
Texture2D<float2> DistBefore : register(t4);   // distance x cov, y: anchored the freshness x cov, else the color
                                                // scale CB1[62].x at the gather x cov
Texture2D<float4> StateBefore : register(t5);  // xyz the map's center, w 1 valid
RWTexture2D<float4> EnvNow : register(u0);
RWTexture2D<float2> DistNow : register(u1);
RWTexture2D<float4> StateNow : register(u2);

float3 unproject_abs(float2 uv, float device)
{
    const float4 ndc = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, abs(device) * CB2(12).x + CB2(12).y, 1.0);
    const float4 p = float4(dot(ndc, CB1(73)), dot(ndc, CB1(74)), dot(ndc, CB1(75)), dot(ndc, CB1(76)));
    return p.xyz / p.w;
}

// Rows: latitude warped toward c with strength s (0: uniform rows). v = 0 at +90 degrees, 1 at -90:
// v = 1 - (A(lat - c) - A(-pi/2 - c)) / (A(pi/2 - c) - A(-pi/2 - c)), A(x) = asinh(s x).
float asinh_(float x)
{
    const float a = abs(x);
    return sign(x) * log(a + sqrt(a * a + 1.0));
}

// The warp's ends for this dispatch's constants, once a thread (the gather's taps read them 4 times or more).
static float g_wa0 = 0.0, g_wa1 = 1.0;

float warp_lat(float v, float s, float c)
{
    return sinh((1.0 - v) * (g_wa1 - g_wa0) + g_wa0) / s + c;
}

float warp_v(float lat, float s, float c)
{
    return 1.0 - (asinh_(s * (lat - c)) - g_wa0) / (g_wa1 - g_wa0);
}

// The map uv of a direction (the inverse of env_dir).
float2 env_uv(float3 w)
{
    const float lon = atan2(w.y, w.x), lat = asin(clamp(w.z, -1.0, 1.0));
    return float2((lon + 3.14159265) / 6.28318531,
                  P3.w > 0.0 ? warp_v(lat, P3.w, asfloat(P0.z)) : (1.57079633 - lat) / 3.14159265);
}

// P3.w the warp strength s (0: uniform rows), P0.z the warp's center latitude (float bits, radians).
float3 env_dir(float2 texel, float2 size)
{
    const float lon = texel.x / size.x * 6.28318531 - 3.14159265;
    const float lat = P3.w > 0.0 ? warp_lat(texel.y / size.y, P3.w, asfloat(P0.z))
                                 : 1.57079633 - texel.y / size.y * 3.14159265;
    return float3(cos(lat) * cos(lon), cos(lat) * sin(lon), sin(lat));
}

// One tap of the anchored map: direction d from the center A, first guess D0 for its distance. Returns 0 when not
// seen (off screen, or no consistent screen point: the old value stays), 1 when seen with no geometry (it clears)
// and 2 for geometry (color, distance from A).
uint anchored_tap(float3 d, float3 A, float D0, uint cw, uint ch, uint dw, uint dh, out float3 rgb, out float dist)
{
    rgb = 0.0;
    dist = 0.0;
    const float FAR = 1e5;
    float D = D0;
    [loop] for (int it = 0; it < 4; ++it)
    {
        const float3 X = A + d * D;
        const float4 clip = float4(dot(float4(X, 1.0), CB2(0)), dot(float4(X, 1.0), CB2(1)), dot(float4(X, 1.0), CB2(2)),
                                   dot(float4(X, 1.0), CB2(3)));
        if (clip.w <= 1e-6)
            return 0;
        const float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
        if (any(uv < 0.0) || any(uv >= 1.0))
            return 0;
        const float4 c = SceneColour.Load(int3(uint2(uv * float2(cw, ch)), 0));
        const uint2 pd = uint2(uv * float2(dw, dh));
        const float s = TraceDepth.Load(int3(pd, 0));
        if (!(c.w > 0.5) || !(s >= 0.0))
        {
            // Sky or water there. At the far guess the direction itself shows no geometry. Else look far once more.
            if (D >= FAR * 0.999)
                return 1;
            D = FAR;
            continue;
        }
        const float3 v = unproject_abs((float2(pd) + 0.5) / float2(dw, dh), s) - A;
        const float Ds = length(v);
        if (dot(v, d) >= Ds * cos(P1.w))
        {
            rgb = c.rgb;
            dist = Ds;
            return 2;
        }
        D = Ds;
    }
    return 0;
}

// P0.xy map size. P1.x coverage kept per frame off screen, P1.y angular tolerance for camera moves (radians, not
// anchored only), P1.z blend of a new on-screen value with the old one, P1.w the anchored tap's tolerance (radians).
// P2.y 1 when the before maps hold nothing yet, P2.z 1 anchored, P2.w the re-center distance (mm, 0: still only).
// P3.x the distance from the anchor that starts the map again. P3.y / P3.z: a new on-screen value whose color
// (relative, L1) or distance (relative) differs from the old one by more replaces it instead of blending (0: that
// rule is off).
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void CSEnvGather(uint3 id : SV_DispatchThreadID)
{
    g_wa0 = asinh_(P3.w * (-1.57079633 - asfloat(P0.z)));
    g_wa1 = asinh_(P3.w * (1.57079633 - asfloat(P0.z)));
    const float3 C = CB1(2).xyz;
    const bool anchored = P2.z != 0;
    const float4 st = StateBefore.Load(int3(0, 0, 0));
    bool fresh = P2.y != 0;
    float3 A = C;
    bool recenter = false;
    float state_w = 1.0;
    if (anchored)
    {
        const bool keep_anchor = !fresh && st.w > 0.0 && length(C - st.xyz) <= P3.x;
        // Still: the camera kept its distance to the anchor (mm) since the last gather. Counted up to 255.
        const float v = max(st.w - 1.0, 0.0);
        const float q_old = floor(v / 256.0), n_old = v - q_old * 256.0;
        const float q_now = keep_anchor ? round(length(C - st.xyz) * 1000.0) : 0.0;
        const float n_now = keep_anchor && abs(q_now - q_old) <= 1.0 ? min(n_old + 1.0, 255.0) : 0.0;
        // On a still camera. With P2.w > 0 (mm, a hidden key) also past that distance. Every re-projection drops
        // texels whose surface is not found again (a 1.5 m move lost 11-18% of the fills).
        recenter = keep_anchor && ((n_now >= 30.0 && q_now > 250.0) || (P2.w > 0u && q_now > float(P2.w)));
        A = keep_anchor && !recenter ? st.xyz : C;
        fresh = !keep_anchor;
        state_w = 1.0 + (recenter ? 0.0 : q_now * 256.0 + n_now);
    }
    if (all(id.xy == 0))
        StateNow[uint2(0, 0)] = float4(A, state_w);
    if (any(id.xy >= P0.xy))
        return;
    uint cw, ch, dw, dh;
    SceneColour.GetDimensions(cw, ch);
    TraceDepth.GetDimensions(dw, dh);
    const float scale = CB1(62).x;
    float3 acc = 0.0;
    float dsum = 0.0, kept = 0.0;
    bool seen = false;
    float4 old = fresh ? 0.0 : EnvBefore.Load(int3(id.xy, 0));
    float2 old_ds = fresh ? 0.0 : DistBefore.Load(int3(id.xy, 0));
    if (recenter)
    {
        // The old map (centered at the old anchor) re-projected to this texel's direction from the camera.
        const float3 A0 = st.xyz, w = env_dir(float2(id.xy) + 0.5, float2(P0.xy)), delta = C - A0;
        float4 e = EnvBefore.SampleLevel(LinearClamp, env_uv(w), 0);
        float2 ds = DistBefore.SampleLevel(LinearClamp, env_uv(w), 0);
        float D = e.w > 1e-3 ? ds.x / e.w : 0.0;
        float3 wp = w;
        [unroll] for (int it = 0; it < 4; ++it)
        {
            const float3 X = delta + w * D;
            wp = X / max(length(X), 1e-6);
            e = EnvBefore.SampleLevel(LinearClamp, env_uv(wp), 0);
            ds = DistBefore.SampleLevel(LinearClamp, env_uv(wp), 0);
            const float Dold = e.w > 1e-3 ? ds.x / e.w : 0.0;
            D = length(wp * Dold - delta);
        }
        const float Dold = e.w > 1e-3 ? ds.x / e.w : 0.0;
        const float3 P = wp * Dold - delta;
        const bool ok = e.w > 1e-3 && dot(P, w) >= length(P) * cos(2.0 * P1.w);
        old = ok ? e : 0.0;
        old_ds = ok ? float2(D * e.w, ds.y) : 0.0;
    }
    const float old_d = old_ds.x;
    if (anchored && any(A != C))
    {
        const float D0 = old.w > 1e-3 ? old_d / old.w : 1e5;
        [unroll] for (uint j = 0; j < 2; ++j)
            [unroll] for (uint i = 0; i < 2; ++i)
            {
                const float3 d = env_dir(float2(id.xy) + float2(i + 0.5, j + 0.5) * 0.5, float2(P0.xy));
                float3 rgb;
                float dist;
                const uint r = anchored_tap(d, A, D0, cw, ch, dw, dh, rgb, dist);
                seen = seen || r != 0;
                if (r == 2)
                {
                    acc += rgb * scale;
                    dsum += dist;
                    kept += 1.0;
                }
            }
    }
    else
    {
        [unroll] for (uint j = 0; j < 2; ++j)
            [unroll] for (uint i = 0; i < 2; ++i)
            {
                const float3 d = env_dir(float2(id.xy) + float2(i + 0.5, j + 0.5) * 0.5, float2(P0.xy));
                const float4 clip = float4(dot(d, CB2(0).xyz), dot(d, CB2(1).xyz), dot(d, CB2(2).xyz), dot(d, CB2(3).xyz));
                if (clip.w <= 1e-6)
                    continue;
                const float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
                if (any(uv < 0.0) || any(uv >= 1.0))
                    continue;
                seen = true;
                const float4 c = SceneColour.Load(int3(uint2(uv * float2(cw, ch)), 0));
                const uint2 pd = uint2(uv * float2(dw, dh));
                const float s = TraceDepth.Load(int3(pd, 0));
                if (!(c.w > 0.5) || !(s >= 0.0))
                    continue;
                const float3 X = unproject_abs((float2(pd) + 0.5) / float2(dw, dh), s);
                acc += c.rgb * scale;
                dsum += length(X - C);
                kept += 1.0;
            }
    }
    float4 env = 0.0;
    float2 dist = 0.0;
    if (seen)
    {
        // The screen shows this direction now. Its value replaces the old one (half blended while both see geometry).
        const float cov = kept * 0.25;
        if (kept > 0.0)
        {
            float3 rgb = acc / kept;
            float d = dsum / kept, sc = anchored ? 1.0 : scale;
            if (old.w > 1e-3)
            {
                // A strong change of color or distance (a moving object) replaces the old value. Each rule is off at 0.
                const float3 o = old.rgb / old.w;
                const float od = old_d / old.w;
                const bool changed =
                    (P3.y > 0.0 &&
                     dot(abs(rgb - o), 1.0) > P3.y * max(max(dot(abs(o), 1.0), dot(abs(rgb), 1.0)), 1e-4)) ||
                    (P3.z > 0.0 && abs(d - od) > P3.z * max(max(d, od), 1e-3));
                if (!changed)
                {
                    rgb = lerp(o, rgb, P1.z);
                    d = lerp(od, d, P1.z);
                    if (!anchored)
                        sc = lerp(old_ds.y / old.w, sc, P1.z);
                }
            }
            env = float4(rgb * cov, cov);
            dist = float2(d, sc) * cov;
        }
    }
    else if (old.w > 1e-3)
    {
        // Off screen: the old value ages. Without an anchor it also fades faster for near surfaces when the camera
        // moved. The anchored map keeps its center. So a move does not misplace it. Anchored, only the freshness
        // ages: a faded near surface still stops the march (a decayed coverage below the least let rays pass it).
        float k = P1.x;
        if (!anchored)
        {
            const float moved = st.w > 0.0 ? length(C - st.xyz) : 0.0;
            const float d = old_d / old.w;
            k *= exp(-moved / max(P1.y * d, 1e-3));
        }
        if (anchored)
        {
            // Anchored: the surface stays (presence). Only its freshness ages. The freshness weights the fill.
            env = old;
            dist = float2(old_ds.x, old_ds.y * k);
        }
        else
        {
            env = old * k;
            dist = old_ds * k;
        }
    }
    EnvNow[id.xy] = env;
    DistNow[id.xy] = dist;
}
