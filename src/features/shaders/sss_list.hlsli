// Screen-space sun shadows: the dispatch list of Bend Studio's screen-space shadows, run on the GPU. The light's
// screen position needs the sun direction and the camera, and here only the GPU has both.
//
// Derived from bend_sss_cpu.h, BuildDispatchList():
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
// Changes from the original:
// - Dispatches are addressed by index, not by reference.
// - The light coordinate is four floats.
// - The render bounds are always the whole viewport [0,0]..[width,height].
// - Integer divides go through sss_idiv, with the same truncation toward zero.
// The logic, order and results are the original's.

#ifndef SSS_LIST_HLSLI
#define SSS_LIST_HLSLI

#define SSS_ZERO(T) (T)0
#define SSS_UNROLL [unroll]

struct SSSDispatchList
{
    float light[4];  // LightCoordinate_Shader
    int count;       // DispatchCount
    int4 waves[8];   // per dispatch: WaveCount[1], WaveCount[2] (WaveCount[0] is the wave size), WaveOffset_Shader x, y
};

int sss_imin(int a, int b)
{
    return a > b ? b : a;
}

int sss_imax(int a, int b)
{
    return a > b ? a : b;
}

// a / b for b > 0, truncated toward zero as C++ does (FXC warns about signed integer divides).
int sss_idiv(int a, int b)
{
    return a >= 0 ? int(uint(a) / uint(b)) : -int(uint(-a) / uint(b));
}

// light: the light's homogeneous clip position (for the sun: view-projection x float4(direction, 0)).
SSSDispatchList sss_build_list(float lp0, float lp1, float lp2, float lp3, int width, int height, int wave)
{
    SSSDispatchList r = SSS_ZERO(SSSDispatchList);
    // The dispatches go in a local array. FXC can write a local array at a computed index but not one in a struct.
    int4 wv[8];
    for (int z = 0; z < 8; z++)
        wv[z] = SSS_ZERO(int4);
    float xy_light_w = lp3;
    const float fp_limit = 0.000002f * (float)wave;
    if (xy_light_w >= 0 && xy_light_w < fp_limit)
        xy_light_w = fp_limit;
    else if (xy_light_w < 0 && xy_light_w > -fp_limit)
        xy_light_w = -fp_limit;
    r.light[0] = ((lp0 / xy_light_w) * +0.5f + 0.5f) * (float)width;
    r.light[1] = ((lp1 / xy_light_w) * -0.5f + 0.5f) * (float)height;
    r.light[2] = lp3 == 0 ? 0 : (lp2 / lp3);
    r.light[3] = lp3 > 0 ? 1.0f : -1.0f;

    const int light_x = (int)(r.light[0] + 0.5f), light_y = (int)(r.light[1] + 0.5f);
    // Inclusive bounds relative to the light (min bounds 0, 0; max bounds width, height).
    int biased[4];
    biased[0] = 0 - light_x;
    biased[1] = -(height - light_y);
    biased[2] = width - light_x;
    biased[3] = -(0 - light_y);

    for (int q = 0; q < 4; q++)
    {
        const bool vertical = q == 0 || q == 3;
        int b[4];
        b[0] = sss_idiv(sss_imax(0, ((q & 1) != 0 ? biased[0] : -biased[2])), wave);
        b[1] = sss_idiv(sss_imax(0, ((q & 2) != 0 ? biased[1] : -biased[3])), wave);
        b[2] = sss_idiv(sss_imax(0, (((q & 1) != 0 ? biased[2] : -biased[0]) + wave * (vertical ? 1 : 2) - 1)), wave);
        b[3] = sss_idiv(sss_imax(0, (((q & 2) != 0 ? biased[3] : -biased[1]) + wave * (vertical ? 2 : 1) - 1)), wave);

        if ((b[2] - b[0]) > 0 && (b[3] - b[1]) > 0)
        {
            const int bias_x = (q == 2 || q == 3) ? 1 : 0;
            const int bias_y = (q == 1 || q == 3) ? 1 : 0;

            const int d = r.count++;
            wv[d].x = b[2] - b[0];
            wv[d].y = b[3] - b[1];
            wv[d].z = ((q & 1) != 0 ? b[0] : -b[2]) + bias_x;
            wv[d].w = ((q & 2) != 0 ? -b[3] : b[1]) + bias_y;

            int axis_delta = +biased[0] - biased[1];
            if (q == 1)
                axis_delta = +biased[2] + biased[1];
            if (q == 2)
                axis_delta = -biased[0] - biased[3];
            if (q == 3)
                axis_delta = -biased[2] + biased[3];
            axis_delta = sss_idiv(axis_delta + wave - 1, wave);

            if (axis_delta > 0)
            {
                const int e = r.count++;
                wv[e] = wv[d];
                if (q == 0)
                {
                    // Split on Y, the split becomes 1 larger on x
                    wv[e].y = sss_imin(wv[d].y, axis_delta);
                    wv[d].y -= wv[e].y;
                    wv[e].w = wv[d].w + wv[d].y;
                    wv[e].z--;
                    wv[e].x++;
                }
                if (q == 1)
                {
                    // Split on X, the split becomes 1 larger on y
                    wv[e].x = sss_imin(wv[d].x, axis_delta);
                    wv[d].x -= wv[e].x;
                    wv[e].z = wv[d].z + wv[d].x;
                    wv[e].y++;
                }
                if (q == 2)
                {
                    // Split on X, the split becomes 1 larger on y
                    wv[e].x = sss_imin(wv[d].x, axis_delta);
                    wv[d].x -= wv[e].x;
                    wv[d].z += wv[e].x;
                    wv[e].y++;
                    wv[e].w--;
                }
                if (q == 3)
                {
                    // Split on Y, the split becomes 1 larger on x
                    wv[e].y = sss_imin(wv[d].y, axis_delta);
                    wv[d].y -= wv[e].y;
                    wv[d].w += wv[e].y;
                    wv[e].x++;
                }
                // Remove if too small: the last one moves into the removed one's place.
                if (wv[e].x <= 0 || wv[e].y <= 0)
                {
                    const int last = --r.count;
                    wv[e] = wv[last];
                }
                if (wv[d].x <= 0 || wv[d].y <= 0)
                {
                    const int last = --r.count;
                    wv[d] = wv[last];
                }
            }
        }
    }

    // The shader expects the offsets in pixels.
    SSS_UNROLL for (int i = 0; i < 8; i++)
    {
        if (i < r.count)
        {
            wv[i].z *= wave;
            wv[i].w *= wave;
        }
        r.waves[i] = wv[i];
    }
    return r;
}

#endif
