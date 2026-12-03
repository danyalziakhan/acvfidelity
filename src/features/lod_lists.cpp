// The game's object list and pool limits (see lod_lists.h). Steam build 26142239.
//
//   ACValhalla.exe+0x92CD40  B8 00 00 08 00 C3   mov eax, 0x80000; ret
//
// Its 13 calls (one more pointer to it sits in a class vtable and is left alone):
//   constructor 0x16F3200 (its object in rsi):
//     0x16F380E list F +0xF38 capacity    0x16F396D list G +0x1078    0x16F3AF8 list H +0x11F8
//     0x16F3CA2 list +0x17F8 (capacity)   0x16F3CB5 list +0x18B8 (capacity / 4)    0x16F3FC5 list +0x1BF8 (cap / 4)
//   the others:
//     0xB386E0  adds it to a memory sum
//     0x16F4AA7 per-pass budget (cap / 4 x a factor, 12 pass objects). The budget is [pass+0x44]. 0x171DA00 sizes
//       each pass's 9969 outputs from it: 80 B x [+0x44] for the instance records and 4 B x [+0x44]. 9969 writes one
//       record per entry of the shared pass list with no bound check. So the budget returns the raised value from
//       load on, like the constructor's calls.
//     0x16F9F8D compares a running count with cap / 4 (adds to an overflow count)
//     0x1751869 / 0x1751878 constant buffer +0x208 = cap, +0x20C = cap / 4    0x1751FF0 constant buffer [0] = cap
//     0x175C969 CD5D's constant buffer +8 = cap (its per-draw prefix clamp)
// Each list keeps its capacity at [list+0x40] and its buffer size at [list+0x60]. The per-frame header
// {0, capacity} that the shaders clamp with comes from [list+0x40].
//
// The pass capacity: the shared pass list (+0x18B8 4 B, +0x1BF8 8 B per entry), E6CA's start clamp (constant
// buffer +0x20C) and each pass's 9969 output budget are cap / 4 in the game. The stubs return 4 x P where the game
// shifts right by 2.
//
// The cluster ranges: ACValhalla.exe+0x92CD50 (B8 00 40 00 00 C3, mov eax, 0x4000; ret) has 9 calls. 8 are in the
// same constructor. The 9th (0x4277DF4) is the C runtime's _set_fmode(_get_startup_file_mode()) (0x4000 = _O_TEXT,
// the linker folded the two functions), so again the calls are patched, never the function. Raised: FDC8 +0x468
// (CPU, 16 B, 2 x the value: 0x16F32CE), its GPU copy C +0xBF8 (2x: 0x16F34EC), the 2B77 prefix list D +0xD38 (8 B,
// 4x: 0x16F35C0) and the 4D3B block table E +0xE38 (8 B, 16x: 0x16F36E7), all by the same factor. The CPU appends
// and the upload 0x85B860 have no bound check, so past the capacity they would write past the array. Lists +8,
// +0x120, +0x238 and +0x350 keep the game's 0x4000.
//
// The CPU slot pools: the owner constructor 0x8E1190 passes each pool's capacity as an immediate (mov edx, N) to the
// pool constructor, 0x8E61B0 for the batch pool and 0x8DB5B0 for the others. The pool sizes its storage from it in
// pages of 4,096 slots, reserved to the next power of two and committed up to the high-water mark. Every slot
// reference stores a 32-bit slot, and the tightest byte offset is the batch pool's at 44.7 M slots. No pool slot
// reaches the GPU.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "lod_lists.h"

#include <reshade.hpp>

#include "log.h"
#include "lod_stream_core.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{
const uint32_t GAME_CAPACITY = 0x80000;
// The game's function: mov eax, 0x80000; ret.
const uint8_t TARGET_CODE[] = {0xB8, 0x00, 0x00, 0x08, 0x00, 0xC3};
// lea r12, [rsi+0x11F8] right before the call that sizes list H.
const uint8_t ANCHOR[] = {0x4C, 0x8D, 0xA6, 0xF8, 0x11, 0x00, 0x00, 0xE8};

struct site_def
{
    const char *name;
    bool constructor; // stores rsi as the lists' object and returns the raised capacity
    bool raised;      // returns the raised capacity from load on (sizes buffers once), not the per-frame value
    const char *pre;  // hex bytes right before the call, or nullptr
    const char *post; // hex bytes right after it, or nullptr
    bool pass;        // the caller takes cap / 4 for the pass lists: the stub returns 4 x the pass capacity
};
const site_def SITES[] = {
    {"list F (constructor 0x16F380E)", true, false, "4C8DA6380F0000", nullptr, false},
    {"list G (0x16F396D)", true, false, "4C8DA678100000", nullptr, false},
    {"list H (0x16F3AF8)", true, false, "4C8DA6F8110000", nullptr, false},
    {"list +0x17F8 (0x16F3CA2)", true, false, nullptr, "8BD0488D8EF8170000", false},
    {"list +0x18B8 (0x16F3CB5)", true, false, nullptr, "C1E802488D8EB8180000", true},
    {"list +0x1BF8 (0x16F3FC5)", true, false, "4C8DA6F81B0000", nullptr, true},
    {"memory sum (0xB386E0)", false, false, nullptr, "498B8FE0000000", false},
    {"pass budget (0x16F4AA7)", false, true, nullptr, "C1E8020F57C0F3480F2AC0", true},
    {"overflow count (0x16F9F8D)", false, false, nullptr, "C1E802443BE8", true},
    {"constant buffer +0x208 (0x1751869)", false, false, nullptr, "488B4D80898108020000", false},
    {"constant buffer +0x20C (0x1751878)", false, false, nullptr, "488B4D80C1E80289810C020000", true},
    {"constant buffer [0] (0x1751FF0)", false, false, nullptr, "8BC8418BDC488B4580", false},
    {"CD5D clamp (0x175C969)", false, false, nullptr, "488B4D90894108", false},
};
const int SITE_COUNT = int(sizeof(SITES) / sizeof(SITES[0]));

// The cluster-range sizes: ACValhalla.exe+0x92CD50, mov eax, 0x4000; ret. Found from the FDC8 call
// (lea r14, [rsi+0x468]; movdqu [rbp-0x30], xmm0; call). 9 calls in its section, 4 of them patched.
const uint32_t GAME_RANGE_UNIT = 0x4000;
const uint8_t RANGE_TARGET_CODE[] = {0xB8, 0x00, 0x40, 0x00, 0x00, 0xC3};
const uint8_t RANGE_ANCHOR[] = {0x4C, 0x8D, 0xB6, 0x68, 0x04, 0x00, 0x00, 0xF3, 0x0F, 0x7F, 0x45, 0xD0, 0xE8};
const int RANGE_CALLS = 9;
struct range_def
{
    const char *name;
    unsigned list;     // offset of the list in the constructor's object
    uint32_t multiple; // the caller's multiple of the value
    const char *pre;
    const char *post;
};
const range_def RANGE_SITES[] = {
    {"FDC8 +0x468 (0x16F32CE)", 0x468, 2, "4C8DB668040000F30F7F45D0", "8BF84D8D8650010000"},
    {"C +0xBF8 (0x16F34EC)", 0xBF8, 2, "4C8DB6F80B0000", "8BF84D8D8630010000"},
    {"D +0xD38 (0x16F35C0)", 0xD38, 4, "895E5049890649895E48", "895C2440498D7C2470"},
    {"E +0xE38 (0x16F36E7)", 0xE38, 16, "4C8DA6380E0000", "895C24404D8DB424F0000000"},
};
const int RANGE_SITE_COUNT = int(sizeof(RANGE_SITES) / sizeof(RANGE_SITES[0]));

// Cave layout: one stub per site at 32-byte steps, the data after them.
const size_t STUB_STEP = 32;
const size_t AT_RANGE_STUBS = 0x200;  // the cluster-range stubs, 32 bytes each (4)
const size_t AT_CURRENT = 0x400;      // dword: what the per-frame calls return now
const size_t AT_RAISED = 0x404;       // dword: the raised capacity (the constructor's calls)
const size_t AT_OBJECT = 0x408;       // qword: the constructor's object (rsi), last seen
const size_t AT_CALLS = 0x410;        // dword per site: calls since load
const size_t AT_PASS_RAISED = 0x480;  // dword: 4 x the pass capacity (pass sites from load on)
const size_t AT_PASS_CURRENT = 0x484; // dword: what the per-frame pass sites return now (4 x P, or the game's)
const size_t AT_RANGE_UNIT = 0x488;   // dword: the raised cluster-range value (the game's 0x4000)
const size_t AT_RANGE_CALLS = 0x490;  // dword per cluster-range site
const size_t AT_PASS_STUB = 0x300;    // the pass budget's stub (longer: it keeps the pass objects)
const size_t AT_PASS_OBJECTS = 0x500; // qword per pass budget call (rdi = the pass object), up to PASS_OBJECTS
const uint32_t PASS_OBJECTS = 32;
const int PASS_BUDGET_SITE = 7;       // SITES index of the pass budget (0x16F4AA7)

uint8_t *g_cave = nullptr;
uint8_t *g_site[SITE_COUNT] = {};
int32_t g_original[SITE_COUNT] = {};
bool g_installed = false;
bool g_armed = false;
bool g_arm_failed = false;
bool g_waiting_logged = false;
uint32_t g_capacity = 0;
uint32_t g_pass_capacity = 0; // the pass lists' capacity and the factor-1 pass budget (the game's cap / 4)
uint32_t g_range_unit = 0;    // the cluster-range value (the game's 0x4000)
uint8_t *g_range_site[RANGE_SITE_COUNT] = {};
int32_t g_range_original[RANGE_SITE_COUNT] = {};
bool g_range_installed = false;
uint64_t g_frames = 0;

bool executable(DWORD protect)
{
    return (protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0 &&
           (protect & PAGE_GUARD) == 0;
}

int hex_bytes(const char *hex, uint8_t *out, int max)
{
    int n = 0;
    for (; hex[0] != 0 && hex[1] != 0 && n < max; hex += 2)
    {
        const auto v = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
        out[n++] = uint8_t(v(hex[0]) << 4 | v(hex[1]));
    }
    return n;
}

template <typename F> void each_code_region(uint8_t *from, uint8_t *to, F &&f)
{
    MEMORY_BASIC_INFORMATION region;
    for (uint8_t *at = from; at < to && VirtualQuery(at, &region, sizeof(region)) == sizeof(region);
         at = static_cast<uint8_t *>(region.BaseAddress) + region.RegionSize)
    {
        if (region.State != MEM_COMMIT || !executable(region.Protect))
            continue;
        uint8_t *a = std::max(static_cast<uint8_t *>(region.BaseAddress), from);
        uint8_t *b = std::min(static_cast<uint8_t *>(region.BaseAddress) + region.RegionSize, to);
        if (a < b)
            f(a, b);
    }
}

// Executable memory within 2 GB below the code. A rel32 call then reaches it.
uint8_t *alloc_near(uint8_t *code)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t step = si.dwAllocationGranularity;
    uintptr_t at = (reinterpret_cast<uintptr_t>(code) & ~(step - 1)) - step;
    for (int i = 0; i < 16384; ++i, at -= step)
        if (void *p = VirtualAlloc(reinterpret_cast<void *>(at), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
            return static_cast<uint8_t *>(p);
    return nullptr;
}

void put32(uint8_t *at, int32_t v)
{
    memcpy(at, &v, 4);
}

// rel32 of an instruction of `length` bytes at `ins` to `target`.
int32_t rel(const uint8_t *ins, size_t length, const uint8_t *target)
{
    return int32_t(target - (ins + length));
}

void build_stubs()
{
    for (int k = 0; k < SITE_COUNT; ++k)
    {
        if (SITES[k].raised)
        {
            // The pass budget (0x16F49F0: rdi is the pass object; rax, r11 are free at the call):
            //   mov eax, 1; lock xadd [calls_k], eax; cmp eax, 31; ja done; lea r11, [objects];
            //   mov [r11 + rax*8], rdi; done: mov eax, [raised]; ret
            uint8_t *c = g_cave + AT_PASS_STUB;
            size_t n = 0;
            c[n++] = 0xB8; put32(c + n, 1); n += 4;
            c[n++] = 0xF0; c[n++] = 0x0F; c[n++] = 0xC1; c[n++] = 0x05;
            put32(c + n, rel(c + n - 4, 8, g_cave + AT_CALLS + 4 * k));
            n += 4;
            c[n++] = 0x83; c[n++] = 0xF8; c[n++] = uint8_t(PASS_OBJECTS - 1);
            c[n++] = 0x77; c[n++] = 0x0B; // ja +11 (lea 7 + mov 4)
            c[n++] = 0x4C; c[n++] = 0x8D; c[n++] = 0x1D;
            put32(c + n, rel(c + n - 3, 7, g_cave + AT_PASS_OBJECTS));
            n += 4;
            c[n++] = 0x49; c[n++] = 0x89; c[n++] = 0x3C; c[n++] = 0xC3; // mov [r11 + rax*8], rdi
            c[n++] = 0x8B; c[n++] = 0x05;
            put32(c + n, rel(c + n - 2, 6, g_cave + (SITES[k].pass ? AT_PASS_RAISED : AT_RAISED)));
            n += 4;
            c[n++] = 0xC3;
            continue;
        }
        uint8_t *c = g_cave + STUB_STEP * k;
        size_t n = 0;
        // lock inc dword [rip+calls_k]
        c[n++] = 0xF0; c[n++] = 0xFF; c[n++] = 0x05;
        put32(c + n, rel(c + n - 3, 7, g_cave + AT_CALLS + 4 * k));
        n += 4;
        if (SITES[k].constructor)
        {
            // mov [rip+object], rsi
            c[n++] = 0x48; c[n++] = 0x89; c[n++] = 0x35;
            put32(c + n, rel(c + n - 3, 7, g_cave + AT_OBJECT));
            n += 4;
        }
        // mov eax, [rip+raised or current]; ret
        const bool from_load = SITES[k].constructor || SITES[k].raised;
        const size_t value = SITES[k].pass ? (from_load ? AT_PASS_RAISED : AT_PASS_CURRENT)
                                           : (from_load ? AT_RAISED : AT_CURRENT);
        c[n++] = 0x8B; c[n++] = 0x05;
        put32(c + n, rel(c + n - 2, 6, g_cave + value));
        n += 4;
        c[n++] = 0xC3;
    }
    // The cluster-range stubs: lock inc dword [rip+calls_j]; mov eax, [rip+unit]; ret.
    for (int j = 0; j < RANGE_SITE_COUNT; ++j)
    {
        uint8_t *c = g_cave + AT_RANGE_STUBS + STUB_STEP * j;
        size_t n = 0;
        c[n++] = 0xF0; c[n++] = 0xFF; c[n++] = 0x05;
        put32(c + n, rel(c + n - 3, 7, g_cave + AT_RANGE_CALLS + 4 * j));
        n += 4;
        c[n++] = 0x8B; c[n++] = 0x05;
        put32(c + n, rel(c + n - 2, 6, g_cave + AT_RANGE_UNIT));
        n += 4;
        c[n++] = 0xC3;
    }
    const uint32_t game = GAME_CAPACITY, pass_raised = 4 * g_pass_capacity;
    memcpy(g_cave + AT_CURRENT, &game, 4);
    memcpy(g_cave + AT_RAISED, &g_capacity, 4);
    memcpy(g_cave + AT_PASS_RAISED, &pass_raised, 4);
    memcpy(g_cave + AT_PASS_CURRENT, &game, 4);
    memcpy(g_cave + AT_RANGE_UNIT, &g_range_unit, 4);
    FlushInstructionCache(GetCurrentProcess(), g_cave, 4096);
}

bool write_rel(uint8_t *site, int32_t value)
{
    DWORD old = 0;
    if (!VirtualProtect(site + 1, 4, PAGE_EXECUTE_READWRITE, &old))
        return false;
    memcpy(site + 1, &value, 4);
    VirtualProtect(site + 1, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site + 1, 4);
    return true;
}

uint32_t cave_dword(size_t at)
{
    return g_cave != nullptr ? reinterpret_cast<volatile LONG *>(g_cave + at)[0] : 0;
}

template <typename T> bool read(uintptr_t address, T &value)
{
    SIZE_T got = 0;
    return address > 0x10000 &&
           ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(address), &value, sizeof(T), &got) &&
           got == sizeof(T);
}

uintptr_t object()
{
    if (g_cave == nullptr)
        return 0;
    uintptr_t v = 0;
    memcpy(&v, g_cave + AT_OBJECT, 8);
    return v;
}

// The cluster-range lists after the constructor: FDC8, C, D and E hold multiple x the raised value.
void range_note(uintptr_t o)
{
    if (!g_range_installed)
        return;
    int ok = 0;
    uint32_t cap[RANGE_SITE_COUNT] = {};
    for (int j = 0; j < RANGE_SITE_COUNT; ++j)
    {
        read(o + RANGE_SITES[j].list + 0x40, cap[j]);
        ok += cap[j] == RANGE_SITES[j].multiple * g_range_unit;
    }
    char text[200];
    snprintf(text, sizeof(text), "LOD lists: cluster ranges hold %u, %u, %u, %u (%d of %d raised)", cap[0], cap[1],
             cap[2], cap[3], ok, RANGE_SITE_COUNT);
    dd_log(ok == RANGE_SITE_COUNT ? reshade::log::level::info : reshade::log::level::warning, text);
}

// The live pass capacity (lod_stream_core.h). The pass lists +0x18B8 / +0x1BF8 keep their buffers at the startup
// size; their capacity field [list+0x40], each pass object's budget [pass+0x44] (P x its factor: 0x171DA00 declares
// 9969's U1 / U2 from it each frame, so the own memory follows) and the per-frame pass users (4 P) take the live P.
pass_policy g_policy(0);
bool g_pass_live = false;
uint32_t g_pass_now = 0;     // P written, 0 before the first write
uint32_t g_pass_seen = 0;    // pass budget calls looked at
uint32_t g_pass_count = 0;   // pass objects kept
uintptr_t g_pass_object[PASS_OBJECTS] = {};
float g_pass_factor[PASS_OBJECTS] = {};
std::atomic<uint32_t> g_stream_min{0xFFFFFFFFu}; // the frame's smallest consumer stream view (entries), lod_stream.cpp
std::atomic<uint32_t> g_stream_bad{0};            // consumer draws whose stream view had no size or stride

bool write_dword(uintptr_t address, uint32_t value)
{
    SIZE_T done = 0;
    return address > 0x10000 &&
           WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(address), &value, 4, &done) && done == 4;
}

// Pass objects made since the last look. Their budget holds the startup P x their factor.
bool pass_refresh()
{
    const uint32_t calls = std::min<uint32_t>(cave_dword(AT_CALLS + 4 * PASS_BUDGET_SITE), PASS_OBJECTS);
    bool added = false;
    for (uint32_t k = g_pass_seen; k < calls; ++k)
    {
        uintptr_t obj = 0;
        memcpy(&obj, g_cave + AT_PASS_OBJECTS + 8 * k, 8);
        uint32_t v = 0;
        if (obj == 0 || !read(obj + 0x44, v) || g_pass_count >= PASS_OBJECTS)
            continue;
        g_pass_object[g_pass_count] = obj;
        g_pass_factor[g_pass_count] = float(v) / float(g_pass_capacity);
        ++g_pass_count;
        added = true;
    }
    g_pass_seen = calls;
    return added;
}

void pass_apply(uint32_t n, const char *why)
{
    pass_refresh();
    const uintptr_t o = object();
    int lists = 0, passes = 0;
    for (const unsigned at : {0x18B8u, 0x1BF8u})
        lists += write_dword(o + at + 0x40, n) ? 1 : 0;
    uint32_t largest = 0;
    for (uint32_t k = 0; k < g_pass_count; ++k)
    {
        const uint32_t budget = std::max(1u, uint32_t(float(n) * g_pass_factor[k]));
        largest = std::max(largest, budget);
        passes += write_dword(g_pass_object[k] + 0x44, budget) ? 1 : 0;
    }
    InterlockedExchange(reinterpret_cast<volatile LONG *>(g_cave + AT_PASS_CURRENT), LONG(4 * n));
    const bool changed = n != g_pass_now;
    g_pass_now = n;
    if (!changed)
        return;
    char text[320];
    snprintf(text, sizeof(text),
             "LOD lists: pass capacity %u %s (instance stream %s, smallest view %u entries; startup %u, game %u): %d "
             "pass lists, %d of %u pass budgets, own memory per pass %.1f MiB",
             n, why,
             g_policy.state() == pass_policy::measured ? "read" : g_policy.state() == pass_policy::unreadable
                                                                     ? "not readable"
                                                                     : "not read yet",
             g_policy.smallest_view() == 0xFFFFFFFFu ? 0u : g_policy.smallest_view(), g_pass_capacity,
             GAME_CAPACITY >> 2, lists, passes, g_pass_count, double(largest) * 80.0 / 1048576.0);
    dd_log(g_policy.state() == pass_policy::unreadable ? reshade::log::level::warning : reshade::log::level::info,
           text);
}

// The constructor may still be running when its first call is seen, so a mismatch is read again for ARM_FRAMES
// frames before the game's limits are kept.
const uint64_t ARM_FRAMES = 300;
uint64_t g_arm_since = 0;

void arm()
{
    const uintptr_t o = object();
    uint32_t cap[3] = {};
    const unsigned at[3] = {0xF38, 0x1078, 0x11F8};
    bool ok = o != 0;
    for (int i = 0; i < 3 && ok; ++i)
        ok = read(o + at[i] + 0x40, cap[i]);
    const bool held = ok && cap[0] == g_capacity && cap[1] == g_capacity && cap[2] == g_capacity;
    if (g_arm_since == 0)
        g_arm_since = g_frames;
    if (!held && g_frames - g_arm_since < ARM_FRAMES)
        return;
    if (o != 0)
        range_note(o);
    char text[240];
    if (held)
    {
        uint32_t pass_list = 0;
        read(o + 0x18B8 + 0x40, pass_list);
        InterlockedExchange(reinterpret_cast<volatile LONG *>(g_cave + AT_CURRENT), LONG(g_capacity));
        // The pass capacity is switched live only when both pass lists hold the raised value. It starts at the
        // game's own (pass_policy) and follows the instance stream once that was read (lod_lists_frame).
        uint32_t pass_list2 = 0;
        read(o + 0x1BF8 + 0x40, pass_list2);
        g_pass_live = pass_list == g_pass_capacity && pass_list2 == g_pass_capacity;
        g_armed = true;
        if (g_pass_live)
            pass_apply(g_policy.p(), "at arming");
        snprintf(text, sizeof(text),
                 "LOD lists: the lists hold capacity %u, the pass list %u. The per-frame limits follow them",
                 g_capacity, pass_list);
        dd_log(reshade::log::level::info, text);
        return;
    }
    g_arm_failed = true;
    snprintf(text, sizeof(text),
             "LOD lists: the lists read %u, %u, %u instead of %u. The per-frame limits keep the game's %u", cap[0],
             cap[1], cap[2], g_capacity, GAME_CAPACITY);
    dd_log(reshade::log::level::warning, text);
}

// The pass capacity the buffers are made for at load: 2 x the largest pass at the window's maxima (236,914 entries),
// rounded up to 64 Ki, at least cap / 4 (the game's relation). The game works with less: the smaller of this and the
// record consumers' instance stream (pass_policy), the game's own until that stream was read.
uint32_t pass_capacity_for(uint32_t capacity)
{
    const double peak = 236914.0;
    const uint32_t step = 0x10000;
    const uint32_t want = uint32_t(std::ceil(2.0 * peak / step)) * step;
    return std::clamp<uint32_t>(std::max(want, capacity >> 2), GAME_CAPACITY >> 2, 0x100000);
}

// The cluster-range value: FDC8 holds 2 x it. Its appends have no bound check, so it gets 4 x the peak at the
// window's maxima (13,771 entries), the smallest multiple of the game's 0x4000 that gives it.
uint32_t range_unit_for()
{
    const double peak = 13771.0;
    const double want = 4.0 * peak / 2.0;
    const uint32_t k = uint32_t(std::ceil(want / GAME_RANGE_UNIT));
    return std::clamp<uint32_t>(k * GAME_RANGE_UNIT, GAME_RANGE_UNIT, 0x40000);
}

struct image
{
    uint8_t *base = nullptr, *end = nullptr;
    const IMAGE_NT_HEADERS64 *nt = nullptr;
};

image image_at(uint8_t *base)
{
    image m;
    m.base = base;
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    m.nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    m.end = base + m.nt->OptionalHeader.SizeOfImage;
    return m;
}

// The call right after `anchor` (which ends with E8), when the anchor is found exactly once and the call's target
// starts with `code`. Returns the call instruction and the target. The count of anchors goes to `anchors`.
uint8_t *find_anchor_call(const image &m, const uint8_t *anchor, size_t anchor_len, const uint8_t *code,
                          size_t code_len, uint8_t *&target, int &anchors)
{
    uint8_t *call = nullptr;
    anchors = 0;
    target = nullptr;
    each_code_region(m.base, m.end, [&](uint8_t *a, uint8_t *b) {
        for (uint8_t *p = a; p + anchor_len + 4 <= b; ++p)
        {
            p = static_cast<uint8_t *>(memchr(p, anchor[0], size_t(b - p)));
            if (p == nullptr || p + anchor_len + 4 > b)
                break;
            if (memcmp(p, anchor, anchor_len) == 0)
            {
                call = p + anchor_len - 1;
                ++anchors;
            }
        }
    });
    if (anchors != 1)
        return nullptr;
    int32_t r = 0;
    memcpy(&r, call + 1, 4);
    uint8_t *const t = call + 5 + r;
    if (t < m.base || t + code_len > m.end || memcmp(t, code, code_len) != 0)
        return nullptr;
    target = t;
    return call;
}

// Every rel32 call to `target` in the section that holds `at`. Up to `max` are kept. Returns how many there are.
int find_calls(const image &m, const uint8_t *at, const uint8_t *target, uint8_t **calls, int max)
{
    uint8_t *sec_from = m.base, *sec_to = m.end;
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(m.nt);
    for (unsigned i = 0; i < m.nt->FileHeader.NumberOfSections; ++i)
    {
        uint8_t *a = m.base + sec[i].VirtualAddress;
        uint8_t *b = a + std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
        if (at >= a && at < b)
        {
            sec_from = a;
            sec_to = std::min(b, m.end);
        }
    }
    int found = 0;
    each_code_region(sec_from, sec_to, [&](uint8_t *a, uint8_t *b) {
        for (uint8_t *p = a; p + 5 <= b; ++p)
        {
            p = static_cast<uint8_t *>(memchr(p, 0xE8, size_t(b - p)));
            if (p == nullptr || p + 5 > b)
                break;
            int32_t d = 0;
            memcpy(&d, p + 1, 4);
            if (p + 5 + d == target)
            {
                if (found < max)
                    calls[found] = p;
                ++found;
            }
        }
    });
    return found;
}

// The one call among `calls` with these bytes before and after it. nullptr unless exactly one matches.
uint8_t *match_call(const image &m, uint8_t *const *calls, int found, const char *pre_hex, const char *post_hex,
                    int &hits)
{
    uint8_t pre[32], post[32];
    const int np = pre_hex != nullptr ? hex_bytes(pre_hex, pre, 32) : 0;
    const int nq = post_hex != nullptr ? hex_bytes(post_hex, post, 32) : 0;
    uint8_t *site = nullptr;
    hits = 0;
    for (int c = 0; c < found; ++c)
    {
        uint8_t *p = calls[c];
        if ((np == 0 || (p - np >= m.base && memcmp(p - np, pre, size_t(np)) == 0)) &&
            (nq == 0 || (p + 5 + nq <= m.end && memcmp(p + 5, post, size_t(nq)) == 0)))
        {
            site = p;
            ++hits;
        }
    }
    return hits == 1 ? site : nullptr;
}

void range_warning(const char *text)
{
    dd_log(reshade::log::level::warning, (std::string("LOD lists: cluster ranges: ") + text).c_str());
}

// The 4 cluster-range calls (FDC8, C, D, E), after the main sites are in place. Changes nothing unless the function,
// its 9 calls and all 4 sites are found as expected.
void install_ranges(const image &m)
{
    uint8_t *target = nullptr;
    int anchors = 0;
    if (find_anchor_call(m, RANGE_ANCHOR, sizeof(RANGE_ANCHOR), RANGE_TARGET_CODE, sizeof(RANGE_TARGET_CODE), target,
                         anchors) == nullptr)
    {
        char text[160];
        snprintf(text, sizeof(text),
                 "the FDC8 call was found %d times or its function is not 'mov eax, 0x4000; ret'. Nothing is changed",
                 anchors);
        range_warning(text);
        return;
    }
    uint8_t *calls[16];
    const int found = find_calls(m, target, target, calls, 16);
    if (found != RANGE_CALLS)
    {
        char text[160];
        snprintf(text, sizeof(text), "%d calls of its function, %d expected. Nothing is changed", found, RANGE_CALLS);
        range_warning(text);
        return;
    }
    uint8_t *site[RANGE_SITE_COUNT] = {};
    for (int j = 0; j < RANGE_SITE_COUNT; ++j)
    {
        int hits = 0;
        site[j] = match_call(m, calls, found, RANGE_SITES[j].pre, RANGE_SITES[j].post, hits);
        if (site[j] == nullptr)
        {
            char text[160];
            snprintf(text, sizeof(text), "the call for %s was found %d times. Nothing is changed", RANGE_SITES[j].name,
                     hits);
            range_warning(text);
            return;
        }
    }
    for (int j = 0; j < RANGE_SITE_COUNT; ++j)
    {
        memcpy(&g_range_original[j], site[j] + 1, 4);
        const int64_t d = (g_cave + AT_RANGE_STUBS + STUB_STEP * j) - (site[j] + 5);
        if (d != int64_t(int32_t(d)) || !write_rel(site[j], int32_t(d)))
        {
            for (int i = 0; i < j; ++i)
                write_rel(g_range_site[i], g_range_original[i]);
            range_warning("the calls could not be changed");
            return;
        }
        g_range_site[j] = site[j];
    }
    g_range_installed = true;
    char text[200];
    snprintf(text, sizeof(text),
             "LOD lists: cluster ranges %u set at load (function at ACValhalla.exe+0x%llX, 4 of its 9 calls). FDC8 "
             "holds %u entries, the game's %u",
             g_range_unit, static_cast<unsigned long long>(target - m.base), 2 * g_range_unit, 2 * GAME_RANGE_UNIT);
    dd_log(reshade::log::level::info, text);
}

struct pool_site
{
    const char *name;
    uint32_t game;      // the game's immediate
    uint32_t raised;    // 2x the game's, over 2x the peak at the window's maxima
    const char *window; // mov edx, game ... E8 (the call opcode), exact
    const char *post;   // bytes right after the call
    const char *target; // the pool constructor's first bytes
};
const char POOL_CTOR[] = "48895C241048896C2418488974242057";       // 0x8DB5B0
const char BATCH_POOL_CTOR[] = "48895C240848896C2410488974241857"; // 0x8E61B0
const pool_site POOL_SITES[] = {
    {"batch +0x488", 0x4000, 0x8000,
     "BA0040000048894424304C8D4520488D45F0498BCC4889442428488D45004889442420E8", "4C8DB7C0090000", BATCH_POOL_CTOR},
    {"+0x9C0", 0x2000, 0x4000, "BA00200000498BCE0F10000F1048100F1145900F1040200F114DA00F1145B0E8", "498B5648",
     POOL_CTOR},
    {"+0xD00", 0x20000, 0x40000,
     "BA000002000F104424504489014C8D4590C741040C0000000F11459048C7410800C00000498BCF0F104424700F114DA00F1145B0E8",
     "4D89BF70010000", POOL_CTOR},
    {"instance +0x12F0", 0x80000, 0x100000,
     "BA000008000F104424504C8929C74108040000000F114530C7410C04000000498BCC0F104424700F114D400F114550E8", "F30F101D",
     POOL_CTOR},
};
const int POOL_SITE_COUNT = int(sizeof(POOL_SITES) / sizeof(POOL_SITES[0]));
// Their own cave: one stub per site, then per site a dword call count, a dword raised value and a qword pool.
const size_t POOL_STUB_STEP = 48;
const size_t POOL_AT_CALLS = 0x200, POOL_AT_RAISED = 0x220, POOL_AT_POOL = 0x240;
uint8_t *g_pool_cave = nullptr;
uint8_t *g_pool_site[POOL_SITE_COUNT] = {};
int32_t g_pool_original[POOL_SITE_COUNT] = {};
bool g_pools_installed = false;
bool g_pools_logged = false;

void pool_warning(const char *text)
{
    dd_log(reshade::log::level::warning, (std::string("LOD lists: CPU pools: ") + text).c_str());
}

// The call of a site: its window once in the code, the bytes after it, and its target's first bytes. nullptr else.
uint8_t *find_pool_site(const image &m, const pool_site &s, int &hits)
{
    uint8_t window[128], post[16], code[16];
    const int nw = hex_bytes(s.window, window, 128), np = hex_bytes(s.post, post, 16),
              nc = hex_bytes(s.target, code, 16);
    uint8_t *call = nullptr;
    hits = 0;
    each_code_region(m.base, m.end, [&](uint8_t *a, uint8_t *b) {
        for (uint8_t *p = a; p + nw + 4 + np <= b; ++p)
        {
            p = static_cast<uint8_t *>(memchr(p, window[0], size_t(b - p)));
            if (p == nullptr || p + nw + 4 + np > b)
                break;
            if (memcmp(p, window, size_t(nw)) == 0 && memcmp(p + nw + 4, post, size_t(np)) == 0)
            {
                call = p + nw - 1;
                ++hits;
            }
        }
    });
    if (hits != 1)
        return nullptr;
    int32_t r = 0;
    memcpy(&r, call + 1, 4);
    const uint8_t *t = call + 5 + r;
    if (t < m.base || t + nc > m.end || memcmp(t, code, size_t(nc)) != 0)
        return nullptr;
    return call;
}

bool install_pools_at(uint8_t *base)
{
    if (g_pools_installed)
        return true;
    const image m = image_at(base);
    uint8_t *site[POOL_SITE_COUNT] = {};
    for (int i = 0; i < POOL_SITE_COUNT; ++i)
    {
        int hits = 0;
        site[i] = find_pool_site(m, POOL_SITES[i], hits);
        // All four sit in one constructor, in this order, within 0x600 bytes.
        if (site[i] == nullptr || (i > 0 && (site[i] <= site[i - 1] || site[i] - site[0] > 0x600)))
        {
            char text[160];
            snprintf(text, sizeof(text),
                     "the constructor call of pool %s was found %d times or not as expected. Nothing is changed",
                     POOL_SITES[i].name, hits);
            pool_warning(text);
            return false;
        }
    }
    g_pool_cave = alloc_near(base);
    if (g_pool_cave == nullptr)
    {
        pool_warning("no memory near the game's code. Nothing is changed");
        return false;
    }
    for (int i = 0; i < POOL_SITE_COUNT; ++i)
    {
        // lock inc dword [calls_i]; mov [pool_i], rcx; cmp edx, game; jne +6; mov edx, [raised_i]; jmp target
        int32_t r = 0;
        memcpy(&r, site[i] + 1, 4);
        uint8_t *const target = site[i] + 5 + r;
        uint8_t *c = g_pool_cave + POOL_STUB_STEP * i;
        size_t n = 0;
        c[n++] = 0xF0; c[n++] = 0xFF; c[n++] = 0x05;
        put32(c + n, rel(c + n - 3, 7, g_pool_cave + POOL_AT_CALLS + 4 * i));
        n += 4;
        c[n++] = 0x48; c[n++] = 0x89; c[n++] = 0x0D;
        put32(c + n, rel(c + n - 3, 7, g_pool_cave + POOL_AT_POOL + 8 * i));
        n += 4;
        c[n++] = 0x81; c[n++] = 0xFA;
        put32(c + n, int32_t(POOL_SITES[i].game));
        n += 4;
        c[n++] = 0x75; c[n++] = 0x06;
        c[n++] = 0x8B; c[n++] = 0x15;
        put32(c + n, rel(c + n - 2, 6, g_pool_cave + POOL_AT_RAISED + 4 * i));
        n += 4;
        c[n++] = 0xE9;
        const int64_t d = target - (c + n + 4);
        if (d != int64_t(int32_t(d)))
        {
            pool_warning("the stubs cannot reach the game's code. Nothing is changed");
            return false;
        }
        put32(c + n, int32_t(d));
        memcpy(g_pool_cave + POOL_AT_RAISED + 4 * i, &POOL_SITES[i].raised, 4);
    }
    FlushInstructionCache(GetCurrentProcess(), g_pool_cave, 4096);
    for (int i = 0; i < POOL_SITE_COUNT; ++i)
    {
        memcpy(&g_pool_original[i], site[i] + 1, 4);
        const int64_t d = (g_pool_cave + POOL_STUB_STEP * i) - (site[i] + 5);
        if (d != int64_t(int32_t(d)) || !write_rel(site[i], int32_t(d)))
        {
            for (int j = 0; j < i; ++j)
                write_rel(g_pool_site[j], g_pool_original[j]);
            pool_warning("the calls could not be changed. Nothing is changed");
            return false;
        }
        g_pool_site[i] = site[i];
    }
    g_pools_installed = true;
    char text[240];
    snprintf(text, sizeof(text),
             "LOD lists: CPU pools set at load (owner constructor at ACValhalla.exe+0x%llX): batch %u, +0x9C0 %u, "
             "+0xD00 %u, instance %u. The game's are %u, %u, %u, %u",
             static_cast<unsigned long long>(site[0] - base), POOL_SITES[0].raised, POOL_SITES[1].raised,
             POOL_SITES[2].raised, POOL_SITES[3].raised, POOL_SITES[0].game, POOL_SITES[1].game, POOL_SITES[2].game,
             POOL_SITES[3].game);
    dd_log(reshade::log::level::info, text);
    return true;
}

// Once all four pools were made through the stubs: one log line with the capacity each one holds.
void pools_note()
{
    if (!g_pools_installed || g_pools_logged)
        return;
    uint32_t cap[POOL_SITE_COUNT] = {};
    int raised = 0;
    for (int i = 0; i < POOL_SITE_COUNT; ++i)
    {
        if (reinterpret_cast<volatile LONG *>(g_pool_cave + POOL_AT_CALLS + 4 * i)[0] == 0)
            return;
        uintptr_t pool = 0;
        memcpy(&pool, g_pool_cave + POOL_AT_POOL + 8 * i, 8);
        read(pool + 0x40, cap[i]);
        raised += cap[i] == POOL_SITES[i].raised;
    }
    g_pools_logged = true;
    char text[200];
    snprintf(text, sizeof(text), "LOD lists: CPU pools hold %u, %u, %u, %u (%d of %d raised)", cap[0], cap[1], cap[2],
             cap[3], raised, POOL_SITE_COUNT);
    dd_log(raised == POOL_SITE_COUNT ? reshade::log::level::info : reshade::log::level::warning, text);
}

// The flags of 9969's instance record buffer, declared every frame in 0x171DA00 (see lod_lists.h):
//   mov eax, [rcx+0x44]; mov rcx, rsi; mov dword [rsp+0x20], 0xC8102; lea r9d, [rax+rax*4]; shl r9d, 2; call
// Bit 0x20 is in the graph's do-not-pool mask. The buffer then gets its own memory, kept across frames.
const char OWN_WINDOW[] = "8B4144488BCEC744242002810C00448D0C8041C1E102E8";
const size_t OWN_FLAG = 10; // the flags' low byte in the window
const uint8_t OWN_GAME = 0x02, OWN_SET = 0x22;
uint8_t *g_own_site = nullptr; // the window, found once at load
bool g_own_on = false;
bool g_own_failed = false;

void find_own_memory(const image &m)
{
    uint8_t window[32];
    const int nw = hex_bytes(OWN_WINDOW, window, 32);
    uint8_t *site = nullptr;
    int hits = 0;
    each_code_region(m.base, m.end, [&](uint8_t *a, uint8_t *b) {
        for (uint8_t *p = a; p + nw <= b; ++p)
        {
            p = static_cast<uint8_t *>(memchr(p, window[0], size_t(b - p)));
            if (p == nullptr || p + nw > b)
                break;
            if (memcmp(p, window, size_t(nw)) == 0)
            {
                site = p;
                ++hits;
            }
        }
    });
    if (hits != 1)
    {
        char text[160];
        snprintf(text, sizeof(text),
                 "LOD lists: the instance record declaration was found %d times. Its memory stays as the game has it",
                 hits);
        dd_log(reshade::log::level::warning, text);
        return;
    }
    g_own_site = site;
}

// The window with the flags byte as `flag`.
bool own_matches(uint8_t flag)
{
    uint8_t window[32];
    const int nw = hex_bytes(OWN_WINDOW, window, 32);
    window[OWN_FLAG] = flag;
    return memcmp(g_own_site, window, size_t(nw)) == 0;
}

bool own_write(uint8_t value)
{
    uint8_t *const at = g_own_site + OWN_FLAG;
    DWORD old = 0;
    if (!VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &old))
        return false;
    *reinterpret_cast<volatile uint8_t *>(at) = value;
    VirtualProtect(at, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 1);
    return true;
}

void main_warning(const char *text)
{
    dd_log(reshade::log::level::warning, (std::string("LOD lists: ") + text).c_str());
}

bool install_at(uint8_t *base, uint32_t capacity, uint32_t pass_capacity, uint32_t range_unit)
{
    if (g_installed)
        return true;
    g_capacity = std::clamp<uint32_t>(capacity & ~3u, GAME_CAPACITY, 0x400000);
    g_pass_capacity = pass_capacity != 0 ? std::clamp<uint32_t>(pass_capacity, GAME_CAPACITY >> 2, 0x100000)
                                         : pass_capacity_for(g_capacity);
    g_range_unit = range_unit != 0 ? std::clamp<uint32_t>(range_unit & ~0xFFFu, GAME_RANGE_UNIT, 0x40000)
                                   : range_unit_for();
    const image m = image_at(base);

    // The anchor call, exactly once, and its target.
    uint8_t *target = nullptr;
    int anchors = 0;
    uint8_t *const anchor = find_anchor_call(m, ANCHOR, sizeof(ANCHOR), TARGET_CODE, sizeof(TARGET_CODE), target,
                                             anchors);
    char text[240];
    if (anchors != 1)
    {
        snprintf(text, sizeof(text), "the list constructor was found %d times. Nothing is changed", anchors);
        main_warning(text);
        return false;
    }
    if (anchor == nullptr)
    {
        main_warning("the capacity function is not 'mov eax, 0x80000; ret' in this build. Nothing is changed");
        return false;
    }
    // Every call to it in the code section the anchor is in.
    uint8_t *calls[64];
    const int found = find_calls(m, anchor, target, calls, 64);
    // Each known call by the bytes around it, exactly once.
    for (int k = 0; k < SITE_COUNT; ++k)
    {
        int hits = 0;
        g_site[k] = match_call(m, calls, std::min(found, 64), SITES[k].pre, SITES[k].post, hits);
        if (g_site[k] == nullptr)
        {
            snprintf(text, sizeof(text), "the call for %s was found %d times (%d calls in all). Nothing is changed",
                     SITES[k].name, hits, found);
            main_warning(text);
            return false;
        }
    }
    if (found != SITE_COUNT)
    {
        snprintf(text, sizeof(text), "%d calls of the capacity function, %d expected. Nothing is changed", found,
                 SITE_COUNT);
        main_warning(text);
        return false;
    }
    g_cave = alloc_near(base);
    if (g_cave == nullptr)
    {
        main_warning("no memory near the game's code. Nothing is changed");
        return false;
    }
    build_stubs();
    // At add-on load the game has not started rendering, so no thread runs these calls while they change.
    for (int k = 0; k < SITE_COUNT; ++k)
    {
        memcpy(&g_original[k], g_site[k] + 1, 4);
        const int64_t d = (g_cave + (SITES[k].raised ? AT_PASS_STUB : STUB_STEP * k)) - (g_site[k] + 5);
        if (d != int64_t(int32_t(d)) || !write_rel(g_site[k], int32_t(d)))
        {
            for (int j = 0; j < k; ++j)
                write_rel(g_site[j], g_original[j]);
            main_warning("the calls could not be changed. Nothing is changed");
            return false;
        }
    }
    g_installed = true;
    g_policy = pass_policy(g_pass_capacity);
    snprintf(text, sizeof(text),
             "LOD lists: capacity %u, pass capacity %u set at load (function at ACValhalla.exe+0x%llX, %d calls). The "
             "game's are %u, %u",
             g_capacity, g_pass_capacity, static_cast<unsigned long long>(target - base), SITE_COUNT, GAME_CAPACITY,
             GAME_CAPACITY >> 2);
    dd_log(reshade::log::level::info, text);
    install_ranges(m);
    return true;
}
} // namespace

uint32_t lod_lists_capacity_for(float max_detail, float max_category)
{
    // The peak of list H at Fidelity III (detail 2.5x times objects and foliage 3x = 7.5) at a dense ruin seen from
    // above. Demand grows with the distance product to the power 1.5. Twice that, rounded up to 256 Ki (a multiple
    // of 4, since cap / 4 is used).
    const double d = std::max(1.0, double(max_detail) * double(max_category));
    const double demand = 560909.0 * std::pow(d / 7.5, 1.5);
    const double want = 2.0 * demand;
    const uint32_t step = 0x40000;
    const uint32_t cap = uint32_t(std::ceil(want / step)) * step;
    return std::clamp<uint32_t>(cap, GAME_CAPACITY, 0x400000);
}

bool lod_lists_install(uint32_t capacity, uint32_t pass_capacity, uint32_t range_unit)
{
    return install_at(reinterpret_cast<uint8_t *>(GetModuleHandleW(nullptr)), capacity, pass_capacity, range_unit);
}

bool lod_lists_install_pools()
{
    return install_pools_at(reinterpret_cast<uint8_t *>(GetModuleHandleW(nullptr)));
}

bool lod_lists_install_own_memory()
{
    if (g_own_site == nullptr)
        find_own_memory(image_at(reinterpret_cast<uint8_t *>(GetModuleHandleW(nullptr))));
    return g_own_site != nullptr;
}

#ifdef ACVF_LOD_LISTS_TEST
bool lod_lists_install_at(uint8_t *base, uint32_t capacity, uint32_t pass_capacity, uint32_t range_unit)
{
    return install_at(base, capacity, pass_capacity, range_unit);
}
uint8_t *lod_lists_test_cave()
{
    return g_cave;
}
bool lod_lists_test_ranges()
{
    return g_range_installed;
}
bool lod_lists_install_pools_at(uint8_t *base)
{
    return install_pools_at(base);
}
uint8_t *lod_lists_test_pool_cave()
{
    return g_pool_cave;
}
bool lod_lists_find_own_memory_at(uint8_t *base)
{
    find_own_memory(image_at(base));
    return g_own_site != nullptr;
}
uint8_t *lod_lists_test_own_memory_site()
{
    return g_own_site;
}
#endif

void lod_lists_own_memory(bool above)
{
    if (g_own_site == nullptr || g_own_failed || above == g_own_on)
        return;
    // The bytes must still be the ones this add-on left there.
    if (!own_matches(g_own_on ? OWN_SET : OWN_GAME))
    {
        g_own_failed = true;
        dd_log(reshade::log::level::warning,
               "LOD lists: the instance record declaration changed. Nothing is written to it any more");
        return;
    }
    if (!own_write(above ? OWN_SET : OWN_GAME))
    {
        g_own_failed = true;
        dd_log(reshade::log::level::warning, "LOD lists: the instance record declaration could not be changed");
        return;
    }
    g_own_on = above;
    dd_log(reshade::log::level::info, above ? "LOD lists: instance records in their own memory (detail above the game's)"
                                            : "LOD lists: instance records in the game's frame memory (the game's detail)");
}


void lod_lists_remove()
{
    if (g_own_on && g_own_site != nullptr && own_matches(OWN_SET))
        own_write(OWN_GAME);
    g_own_on = false;
    // Pools already made keep their size. Owners made later get the game's again.
    if (g_pools_installed)
        for (int i = POOL_SITE_COUNT - 1; i >= 0; --i)
            write_rel(g_pool_site[i], g_pool_original[i]);
    g_pools_installed = false;
    if (!g_installed)
        return;
    // The per-frame users go back to the game's value. Buffers stay as large as they were, which is always safe.
    for (int k = SITE_COUNT - 1; k >= 0; --k)
        write_rel(g_site[k], g_original[k]);
    if (g_range_installed)
        for (int j = RANGE_SITE_COUNT - 1; j >= 0; --j)
            write_rel(g_range_site[j], g_range_original[j]);
    g_range_installed = false;
    g_installed = false; // the caves stay because a thread may still be in one
}

void lod_lists_stream_view(uint64_t size_bytes, uint32_t stride)
{
    if (size_bytes == 0 || stride == 0)
    {
        ++g_stream_bad;
        return;
    }
    const uint32_t e = uint32_t(std::min<uint64_t>(size_bytes / stride, 0xFFFFFFFEu));
    uint32_t cur = g_stream_min.load(std::memory_order_relaxed);
    while (e < cur && !g_stream_min.compare_exchange_weak(cur, e))
    {
    }
}

bool lod_lists_pass_ready()
{
    return !g_installed || g_arm_failed || (g_armed && (!g_pass_live || g_policy.decided()));
}

void lod_lists_frame()
{
    pools_note();
    if (g_armed && g_pass_live)
    {
        const uint32_t e = g_stream_min.exchange(0xFFFFFFFFu);
        if (e != 0xFFFFFFFFu)
            g_policy.view(uint64_t(e), 1);
        if (const uint32_t bad = g_stream_bad.exchange(0); bad != 0)
            for (uint32_t i = 0; i < std::min(bad, 1u); ++i)
                g_policy.view(0, 0);
        const bool changed = g_policy.frame();
        // New pass objects get the live P too.
        if (changed || pass_refresh())
            pass_apply(g_policy.p(), changed ? (g_policy.state() == pass_policy::measured ? "from the instance stream"
                                                                                         : "the game's (stream not readable)")
                                             : "for new passes");
    }
    if (!g_installed || g_armed || g_arm_failed)
        return;
    ++g_frames;
    if (cave_dword(AT_CALLS) != 0)
        arm();
    else if (g_frames == 600 && !g_waiting_logged)
    {
        g_waiting_logged = true;
        dd_log(reshade::log::level::info,
               "LOD lists: the list constructor has not run in the first 600 frames. The game's capacity is in use "
               "until it does");
    }
}
