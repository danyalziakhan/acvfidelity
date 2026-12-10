// The trace's entry, included twice by ssil.hlsl: SSILTrace (TRACE_DIR false) and SSILTraceDir (TRACE_DIR true,
// the directional sky light's (P, Q) to u3 as well). With TRACE_DIR false the directional code is left out.
[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void TRACE_NAME(uint3 id : SV_DispatchThreadID)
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
        if (TRACE_DIR)
            DirOut[id.xy] = 0.0;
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
    float3 dir_vec = 0.0;
    float dir_open = 0.0, dir_all = 0.0, dir_alln = 0.0;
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
        if (TRACE_DIR)
        {
            // DIR_ANGLES directions across the slice's hemisphere against the final mask. Sine and cosine by rotation,
            // the measure by the double angle, as the lobe's loop below.
            const float dj = frac(noise.x * 3.17 + 0.381966 * s + 0.25);
            const float da = PI / DIR_ANGLES, nv = dot(n, v), nd = dot(n, d3);
            const float a_first = na - PI * 0.5 + dj * da;
            float sa, ca, sr, cr;
            sincos(a_first, sa, ca);
            sincos(da, sr, cr);
            float open_c = 0.0, open_s = 0.0;
            for (uint kd = 0; kd < DIR_ANGLES; ++kd)
            {
                const float a = a_first + kd * da;
                const float on = nv * ca + nd * sa;
                const float wd = saturate(on) * abs(sa);
                const float c2 = (ca * ca - sa * sa) * cn + 2.0 * sa * ca * sn;
                const float m = (a < 0.0 ? -1.0 : 1.0) * (0.25 * cn - 0.25 * c2) + 0.5 * abs(a) * sn;
                const int bit = clamp((int)floor(32.0 * (m - m0) * inv_open + j), 0, 31);
                const float wo = ((mask >> (uint)bit) & 1u) != 0u ? 0.0 : wd;
                dir_all += wd;
                dir_alln += wd * on;
                dir_open += wo;
                open_c += wo * ca;
                open_s += wo * sa;
                const float sa2 = sa * cr + ca * sr;
                ca = ca * cr - sa * sr;
                sa = sa2;
            }
            dir_vec += v * open_c + d3 * open_s;
        }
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
    if (TRACE_DIR)
        DirOut[id.xy] = dir_pq(dir_vec, dir_open, dir_all, dir_alln, n) / slices;
    if (wsum <= 0.0)
    {
        Out[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    if (known > 0.0)
        light += light * (unknown / known);
    Out[id.xy] = float4(light / wsum, vis / wsum);
}
