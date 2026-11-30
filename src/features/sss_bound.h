#pragma once

// Screen-space sun shadows: the most waves (groups of 64 threads) Bend's dispatch list can hold for a viewport, summed
// over its dispatches. The bound holds against the original list over many light positions. sss.cpp dispatches this
// many groups (x 64 along the rays) once. Groups past the list's own total exit right away.
inline int sss_wave_bound(int width, int height)
{
    const int x = (width + 63) / 64 + 4, y = (height + 63) / 64 + 4;
    return x * y + 2 * (x > y ? x : y);
}
