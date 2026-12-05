#pragma once

#include <d3d12.h>

// The adapter's local video memory against the budget Windows gives the game. Read about once a second.

// Once a frame, with the game's device.
void vram_frame(ID3D12Device *device);
// Local usage over the budget (0 before the first read or when it can't be read).
float vram_share();
