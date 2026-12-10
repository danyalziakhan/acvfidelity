#pragma once

#include <cstdint>

// The game's object list and pool limits. Its GPU-driven draw path appends one record per visible instance to three GPU
// lists (shaders 77A0F61866AE206C, 2D5D5E18660ACDB0, DA15975FDE826AC5). Their capacity is the return value of a tiny
// function (ACValhalla.exe+0x92CD40 in Steam build 26142239: mov eax, 0x80000; ret). The lists' constructor
// (+0x16F3200) sizes their buffers from it. Per-frame code puts the same value into the shaders' clamps. Past the
// capacity the last list drops records and its per-draw clamp empties whole draws. So trees, canopies and building
// parts vanish at high detail.
//
// The add-on points the 13 calls of that function at its own code. The 6 calls inside the constructor return the
// raised capacity at once and note the constructor's object. The other 7 (per-frame clamps, budgets, a memory sum)
// return the game's value until the constructor's lists are seen holding the raised capacity, then the raised one.
// So the buffers are never smaller than any clamp, whenever the constructor runs. The function itself stays as it is
// because a class vtable in the game also points at it.
//
// The pass lists (+0x18B8, +0x1BF8), E6CA's start clamp and the per-pass 9969 output budget take their own pass
// capacity instead of the capacity / 4. The cluster-range lists (FDC8 and its GPU copies) are raised through 4
// constructor calls of a second function (ACValhalla.exe+0x92CD50, mov eax, 0x4000; ret). The LOD owner's four CPU
// slot pools get 2x the game's capacity through their constructor calls.
//
// Every site is found by its exact bytes. Any mismatch leaves that set of calls as the game has them.

// At add-on load, before the game creates its device, with the capacity from lod_lists_capacity_for.
// Returns false when the calls were not found as expected. Nothing is changed then.
// pass_capacity 0: 2 x the largest pass at the window's maxima (236,914), rounded up to 64 Ki, at least
// capacity / 4. range_unit 0: FDC8 at 4 x its peak at the window's maxima (13,771), a multiple of 0x4000.
bool lod_lists_install(uint32_t capacity, uint32_t pass_capacity = 0, uint32_t range_unit = 0);
// At add-on load too. The LOD owner's CPU slot pools (batch, +0x9C0, +0xD00, instance) get 2x the game's capacity
// through the 4 pool constructor calls of the owner constructor (ACValhalla.exe+0x8E1190). Owners made afterward
// use it.
bool lod_lists_install_pools();
#ifdef ACVF_LOD_LISTS_TEST
// Offline test only: the same install on a copy of the game's image at `base`.
bool lod_lists_install_at(uint8_t *base, uint32_t capacity, uint32_t pass_capacity, uint32_t range_unit);
uint8_t *lod_lists_test_cave();
bool lod_lists_test_ranges();
bool lod_lists_install_pools_at(uint8_t *base);
uint8_t *lod_lists_test_pool_cave();
#endif
// The instance records 9969 writes for each pass are read again in the next frame. The game declares their buffer as
// frame memory. It may hand that memory to another resource in between. Above the game's detail this breaks geometry,
// shows black flicker and can fault the GPU. At add-on load, lod_lists_install_own_memory finds the declaration's flags
// at ACValhalla.exe+0x171DA61 (mov dword [rsp+0x20], 0xC8102) by its exact bytes. Once a frame from the LOD control:
// above true gives the buffer its own memory (0xC8122), false gives the game's flags back. The game declares it every
// frame. So a change takes effect at the next frame. Nothing is written when the bytes differ or the declaration was
// not looked for.
bool lod_lists_install_own_memory();
void lod_lists_own_memory(bool above);
#ifdef ACVF_LOD_LISTS_TEST
bool lod_lists_find_own_memory_at(uint8_t *base);
uint8_t *lod_lists_test_own_memory_site();
#endif
// Gives the calls back to the game's functions (DLL_PROCESS_DETACH).
void lod_lists_remove();
// The capacity for the largest level of detail the window allows: detail distance times the objects and foliage
// distance. Demand at Fidelity III scaled by (distance / 7.5)^1.5, then 2x headroom, rounded up to 256 Ki. With the
// window's limits (2.5 x 3.0) it is 1,310,720.
uint32_t lod_lists_capacity_for(float max_detail, float max_category);
// Once a frame. Switches the per-frame calls to the raised capacity once the constructor's lists hold it.
void lod_lists_frame();

// The record consumers' instance stream view at a consumer draw (lod_stream.cpp, any thread): SizeInBytes and
// stride as IASetVertexBuffers set them. The pass capacity follows the smallest (lod_stream_core.h).
void lod_lists_stream_view(uint64_t size_bytes, uint32_t stride);
// False while the pass capacity waits for the stream: detail stays at the game's until then.
bool lod_lists_pass_ready();
