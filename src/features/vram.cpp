#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dxgi1_4.h>

#include <reshade.hpp>

#include "vram.h"
#include "log.h"

#include <chrono>
#include <cstdio>

namespace
{
IDXGIAdapter3 *g_adapter = nullptr;
bool g_failed = false; // no adapter: don't try every second
float g_share = 0.0f;
bool g_over = false; // logged at or above the warning share
std::chrono::steady_clock::time_point g_next{};
const float WARN_SHARE = 0.95f;

IDXGIAdapter3 *adapter(ID3D12Device *device)
{
    if (g_adapter != nullptr || g_failed || device == nullptr)
        return g_adapter;
    g_failed = true;
    IDXGIFactory4 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return nullptr;
    IDXGIAdapter3 *a = nullptr;
    if (SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&a))) && a != nullptr)
    {
        g_adapter = a;
        g_failed = false;
    }
    factory->Release();
    return g_adapter;
}
} // namespace

void vram_frame(ID3D12Device *device)
{
    const auto now = std::chrono::steady_clock::now();
    if (now < g_next)
        return;
    g_next = now + std::chrono::seconds(1);
    IDXGIAdapter3 *a = adapter(device);
    if (a == nullptr)
        return;
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    if (FAILED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
        return;
    g_share = float(double(info.CurrentUsage) / double(info.Budget));
    // One line when the share crosses the warning level, either way (with a little room so it doesn't repeat).
    if (g_share >= WARN_SHARE != g_over && (g_share >= WARN_SHARE || g_share < WARN_SHARE - 0.02f))
    {
        g_over = g_share >= WARN_SHARE;
        char text[160];
        snprintf(text, sizeof(text), "video memory %s: %.0f of %.0f MB (%.0f%%)", g_over ? "near or over the budget" : "back under the budget",
                 double(info.CurrentUsage) / 1048576.0, double(info.Budget) / 1048576.0, 100.0 * g_share);
        dd_log(g_over ? reshade::log::level::warning : reshade::log::level::info, text);
    }
}

float vram_share()
{
    return g_share;
}
