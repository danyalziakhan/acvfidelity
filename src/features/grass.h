#pragma once

// Grass distance. Grass, flowers and small plants live in the world data and only exist in loaded cells. The
// ShortRangeGrid streams those cells, and a multiplier on it scales how far out it loads them. The game keeps
// two of these grids, one per world layer. Both get the same multiplier. 1.0 is the game's own. The grids are
// rebuilt on loads, so the value is written every frame. The game's per-collection streaming limit stays as it
// is. Lifting it streams so much grass at once that the GPU faults.

// The multiplier for every ShortRangeGrid. Called once a frame with the LOD object the LOD hook records.
// Returns false if the grids couldn't be found or didn't look as expected. Nothing is written then.
bool grass_apply(uintptr_t lod_object, float multiplier);

// Streaming distance. The multiplier for the main and long-range grids, which hold detailed models at mid distance
// and far tree lines. 1 to 2. grass_apply uses it while grass is above 1.0 and the game's 1.0 otherwise.
void grass_set_streaming(float multiplier);
