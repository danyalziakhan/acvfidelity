// The water trace's environment fallback at the resolve (see wenv.hlsl). Runs on the resolve's command list right
// before the resolve draw (scene_inject.cpp wenv_fill). Every traced texel whose alpha is below the full intensity
// takes the color of the map along its ray for the rest. The ray P + R s is marched over the map's distance field
// (24 log-spaced s, then the bisections) to the first point at or past the stored surface in its own direction from the
// camera. It is accepted within the relative tolerance, with the coverage there as confidence.
// out = o0 + I (rgb c (1 - f), c (1 - f)), f = alpha / I, c = coverage x strength. o1 stays. So a miss stays a miss
// for the resolve's history. Hit colors stay. Texels not written keep the trace's bytes: our output starts as a copy
// of o0. The march starts at Q = P - A, A the map's center from the gather's state. P2.w sets the bisections (0: 4),
// P3.y the coverage that counts as full confidence (0: confidence = coverage).

#include "common.hlsli"

Texture2D<float4> TraceColour : register(t0);   // the trace's o0 (the resolve's s4 t3)
Texture2D<float4> EnvMap : register(t2);        // rgb x cov, cov
Texture2D<float2> EnvDist : register(t3);       // distance x cov, the freshness x cov (1 = seen this frame)
Texture2D<float4> RayInfo : register(t4);       // xyz R, w distance from the camera (0: not traced)
Texture2D<float> RayIntensity : register(t5);
StructuredBuffer<float4> Rows : register(t6);   // the trace's CB1 rows 0..76, CB2 rows 0..16; [96] the map's
                                                // center (xyz, w 1 valid), copied from the gather's state (the
                                                // scene hook binds 7 SRVs: t7 is its camera block)
RWTexture2D<float4> FillColour : register(u0);  // copy of o0, filled texels overwritten

// Rows: latitude warped toward c with strength s (0: uniform rows). v = 0 at +90 degrees, 1 at -90:
// v = 1 - (A(lat - c) - A(-pi/2 - c)) / (A(pi/2 - c) - A(-pi/2 - c)), A(x) = asinh(s x).
float asinh_(float x)
{
    const float a = abs(x);
    return sign(x) * log(a + sqrt(a * a + 1.0));
}

float warp_lat(float v, float s, float c)
{
    const float a0 = asinh_(s * (-1.57079633 - c)), a1 = asinh_(s * (1.57079633 - c));
    return sinh((1.0 - v) * (a1 - a0) + a0) / s + c;
}

float warp_v(float lat, float s, float c)
{
    const float a0 = asinh_(s * (-1.57079633 - c)), a1 = asinh_(s * (1.57079633 - c));
    return 1.0 - (asinh_(s * (lat - c)) - a0) / (a1 - a0);
}

// The warp's ends for this dispatch's constants, once a thread (the march reads the map 30 times).
static float g_wa0 = 0.0, g_wa1 = 1.0;

float warp_v_fast(float lat, float s, float c)
{
    return 1.0 - (asinh_(s * (lat - c)) - g_wa0) / (g_wa1 - g_wa0);
}

// P3.z the warp strength s (0: uniform rows), P2.z the warp's center latitude (float bits, radians).
float2 env_coord(float3 w, float2 size)
{
    const float lon = atan2(w.y, w.x), lat = asin(clamp(w.z, -1.0, 1.0));
    return float2((lon + 3.14159265) / 6.28318531,
                  P3.z > 0.0 ? warp_v_fast(lat, P3.z, asfloat(P2.z)) : (1.57079633 - lat) / 3.14159265);
}

// Coverage, distance and color of the map along w (bilinear on the premultiplied values).
float env_at(float3 w, out float dist, out float3 rgb, out float scale)
{
    float ew, eh;
    EnvMap.GetDimensions(ew, eh);
    const float2 uv = env_coord(w, float2(ew, eh));
    const float4 e = EnvMap.SampleLevel(LinearClamp, uv, 0);
    const float2 d = EnvDist.SampleLevel(LinearClamp, uv, 0);
    dist = e.w > 1e-3 ? d.x / e.w : 0.0;
    scale = e.w > 1e-3 ? d.y / e.w : 0.0;
    rgb = e.w > 1e-3 ? e.rgb / e.w : 0.0;
    return e.w;
}

// The map's color along the ray from Q = P - A along R. Confidence is 0 when it finds no surface.
float env_march(float3 Q, float3 R, float cmin, float tol, uint bisect, out float3 rgb, out float scale)
{
    rgb = 0.0;
    scale = 0.0;
    float sc = 0.0;
    const float s0 = 0.5, s1 = 20000.0;
    float lo = 0.0, hi = 0.0, prev = 0.0;
    bool found = false;
    float d = 0.0;
    float3 c = 0.0;
    [loop] for (int i = 0; i < 24 && !found; ++i)
    {
        const float s = s0 * pow(s1 / s0, float(i) / 23.0);
        const float3 X = Q + R * s;
        const float r = length(X);
        const float cov = env_at(X / r, d, c, sc);
        if (cov > cmin && r >= d)
        {
            lo = prev;
            hi = s;
            found = true;
        }
        prev = s;
    }
    float result = 0.0;
    if (found) // without a crossing there is nothing to refine: confidence 0
    {
        [loop] for (uint k = 0; k < bisect; ++k)
        {
            const float mid = 0.5 * (lo + hi);
            const float3 X = Q + R * mid;
            const float r = length(X);
            const float cov = env_at(X / r, d, c, sc);
            if (cov > cmin && r >= d)
                hi = mid;
            else
                lo = mid;
        }
        const float3 X = Q + R * hi;
        const float r = length(X);
        const float cov = env_at(X / r, d, c, sc);
        // The last point in front must sit at the same stored surface. Otherwise the ray slipped behind an outline as
        // seen from the map's center (a depth jump). That is no crossing as seen from the water point.
        float dl, scl;
        float3 cl;
        const float3 Xl = Q + R * lo;
        const float rl = length(Xl);
        const bool near_lo = env_at(Xl / max(rl, 1e-6), dl, cl, scl) > cmin && abs(rl - dl) <= tol * max(dl, 1e-3);
        if (near_lo && abs(r - d) <= tol * max(d, 1e-3))
        {
            rgb = c;
            scale = sc;
            result = saturate(cov);
        }
    }
    return result;
}

// P0.xy size. P1.z strength, P1.w tolerance (relative), P2.w bisections (0: 4), P3.x least coverage, P3.y coverage at
// full confidence (0: confidence = coverage).
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void CSEnvFill(uint3 id : SV_DispatchThreadID)
{
    g_wa0 = asinh_(P3.z * (-1.57079633 - asfloat(P2.z)));
    g_wa1 = asinh_(P3.z * (1.57079633 - asfloat(P2.z)));
    if (any(id.xy >= P0.xy))
        return;
    const float4 c = TraceColour.Load(int3(id.xy, 0));
    const float4 ray = RayInfo.Load(int3(id.xy, 0));
    const float I = RayIntensity.Load(int3(id.xy, 0));
    if (P1.z > 0.0 && ray.w > 0.0 && I > 0.0 && c.w < I)
    {
        // The camera-relative water point: the pixel's view ray (two depths through the inverse view-projection)
        // at the stored distance.
        const float2 uv = (float2(id.xy) + 0.5) / float2(P0.xy);
        const float4 n0 = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.25, 1.0);
        const float4 n1 = float4(n0.xy, 0.75, 1.0);
        const float4 a0 = float4(dot(n0, Rows[73]), dot(n0, Rows[74]), dot(n0, Rows[75]), dot(n0, Rows[76]));
        const float4 a1 = float4(dot(n1, Rows[73]), dot(n1, Rows[74]), dot(n1, Rows[75]), dot(n1, Rows[76]));
        const float3 C = Rows[2].xyz;
        float3 V = a0.xyz / a0.w - C;
        const float3 V1 = a1.xyz / a1.w - C;
        V = normalize(dot(V, V) > dot(V1, V1) ? V : V1);
        const float4 st = Rows[96];
        const float3 Q = st.w > 0.0 ? V * ray.w + (C - st.xyz) : V * ray.w;
        float3 rgb;
        float scale;
        float cov = env_march(Q, normalize(ray.xyz), P3.x, P1.w, P2.w != 0 ? P2.w : 4u, rgb, scale);
        // The weight: the coverage aged by the freshness at the crossing (the map's second channel).
        if (P3.y > 0.0)
            cov = min(cov * scale / P3.y, 1.0);
        const float conf = cov * P1.z;
        if (conf > 0.0)
        {
            const float rest = 1.0 - max(c.w, 0.0) / I;
            float3 avg;
            const float4 base = band_ssr(TraceColour, int2(id.xy), int2(P0.xy), max(c, 0.0), I, avg);
            const float gain = any(avg > 0.0) ? band_gain(avg, rgb, 1.0 - rest) : 1.0;
            FillColour[id.xy] = base + I * float4(rgb * (gain * conf * rest), conf * rest);
        }
    }
}
