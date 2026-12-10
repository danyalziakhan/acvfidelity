// The water trace's min/max pyramid of its depth input T4, for Skip empty steps and Fill misses. Built on the trace's
// command list right before the trace draw and bound in T4's slot with every mip (scene_inject.cpp, wpyr_draw).
// R16G16_FLOAT:
//   mip 0: (s, s >= 0 ? s : -inf). .x is T4's own fp16 value. So the game's sample_l .x reads the same bits.
//   mip k: (min, max) of s over the texels of the cell with s >= 0, the game's "can be hit" sign test. NaN fails it.
//          (+inf, -inf) when there is none. The last row and column of an odd size fold into the last cell. So cell
//          min(x >> k, size_k - 1) holds texel x (size_k = max(size >> k, 1)).
// All values are copies of fp16 values. Nothing is rounded.

#include "common.hlsli"

Texture2D<float> WaterDepth : register(t0);       // the trace's T4 (s4 t3 of the trace)
RWTexture2D<float2> HiZSource : register(u0);     // mip k - 1
RWTexture2D<float2> HiZTarget : register(u1);     // mip k (mip 0 for CSWaterHiZ0)

static const float NEG_INF = asfloat(0xFF800000u);
static const float POS_INF = asfloat(0x7F800000u);

// P0.xy T4's size.
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void CSWaterHiZ0(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.xy))
        return;
    const float s = WaterDepth.Load(int3(id.xy, 0));
    HiZTarget[id.xy] = float2(s, s >= 0.0 ? s : NEG_INF);
}

// P0.xy the source mip's size, P0.zw the target's, P2.z 1 when the source is mip 0.
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void CSWaterHiZDown(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= P0.zw))
        return;
    const uint2 base = id.xy * 2;
    const uint2 last = P0.xy - 1;
    const uint2 extra = uint2(id.x == P0.z - 1 && (P0.x & 1) ? 3 : 2, id.y == P0.w - 1 && (P0.y & 1) ? 3 : 2);
    float lo = POS_INF, hi = NEG_INF;
    for (uint y = 0; y < extra.y; ++y)
        for (uint x = 0; x < extra.x; ++x)
        {
            const float2 v = HiZSource[min(base + uint2(x, y), last)];
            // Mip 0 holds (s, s or -inf). Its min is .y where that is a hittable value.
            const float m = P2.z != 0 ? (v.y >= 0.0 ? v.y : POS_INF) : v.x;
            lo = min(lo, m);
            hi = max(hi, v.y);
        }
    HiZTarget[id.xy] = float2(lo, hi);
}
