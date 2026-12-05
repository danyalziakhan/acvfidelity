// The water trace's environment fallback: the trace's rays (see wenv.hlsl).

#include "common.hlsli"

#define CB1(i) Rows[i]
#define CB2(i) Rows[77 + (i)]

StructuredBuffer<float4> Rows : register(t2);
Texture2D<float4> TraceNormal : register(t0);  // the trace's T1 (s4 t0)
Texture2D<float> TraceSurface : register(t1);  // the trace's T5 (s4 t4), .x
Texture2D<float4> TraceMask : register(t3);    // the trace's T0 (s1 t13), .y
RWTexture2D<float4> RayNow : register(u0);     // xyz R, w distance from the camera (0: not traced)
RWTexture2D<float> RayIntensity : register(u1);

float3 unproject_abs(float2 uv, float device)
{
    const float4 ndc = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, abs(device) * CB2(12).x + CB2(12).y, 1.0);
    const float4 p = float4(dot(ndc, CB1(73)), dot(ndc, CB1(74)), dot(ndc, CB1(75)), dot(ndc, CB1(76)));
    return p.xyz / p.w;
}


float3 position_at(uint2 p, float2 size)
{
    const float2 uv = (float2(p) + 0.5) / size;
    return unproject_abs(uv, TraceSurface.SampleLevel(PointClamp, uv, 0));
}

// P0.xy trace size. P1.x the copy's Smoothing, P1.y its Distance smoothing, P1.z its Far ripple detail (below 0: the
// game's live constant, which the copy reads then). The ray is stored as the trace marches it: never downward.
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void CSRayInfo(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.xy))
        return;
    const float2 size = float2(P0.xy);
    const float2 uv = (float2(id.xy) + 0.5) / size;
    float3 n = TraceNormal.SampleLevel(PointClamp, uv, 0).xyz * 2.0 - 1.0;
    // The pixel footprint as the trace's coarse derivatives: the 2x2 quad's x and y differences of the position.
    const uint2 q = id.xy & ~1u;
    const float3 p00 = position_at(q, size);
    const float3 px = position_at(min(q + uint2(1, 0), P0.xy - 1), size);
    const float3 py = position_at(min(q + uint2(0, 1), P0.xy - 1), size);
    const float foot = length(px.xy - p00.xy) * length(py.xy - p00.xy);
    const float3 P = position_at(id.xy, size);
    float3 V = CB1(2).xyz - P;
    const float dist = length(V);
    const float f = saturate(foot * (P1.y >= 0.0 ? P1.y : CB2(15).x));
    const float blend = saturate(max(exp2(log2(f) * dist * P1.z) + f, P1.x >= 0.0 ? P1.x : CB2(14).w));
    n = normalize(lerp(n, float3(0.0, 0.0, 1.0), blend));
    V /= max(dist, 1e-6);
    const float3 R = normalize(n * (-2.0 * dot(-V, n)) - V);
    const bool traced = !(dot(V, float3(R.xy, abs(R.z))) > 0.86602) && dist > 0.0;
    RayNow[id.xy] = float4(R.xy, abs(R.z), traced ? dist : 0.0);
    const float m = TraceMask.SampleLevel(PointClamp, uv, 0).y;
    const float thr = m > 0.498039 ? CB2(14).z : CB2(14).y;
    const float x = saturate((m * 255.0 - 127.0) / thr * 0.5 + 0.5);
    RayIntensity[id.xy] = lerp(CB2(13).w, CB2(14).x, x);
}
