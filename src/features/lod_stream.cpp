// The record consumers' instance stream, for the pass capacity (lod_stream_core.h, lod_lists.h).
//
// A record consumer is a graphics pipeline whose input layout has a per-instance R32_UINT element (the record index)
// and draws with 16-bit indices. At each of its draws the view its slot was given by IASetVertexBuffers goes to
// lod_lists_stream_view: SizeInBytes and stride. ReShade's bind_vertex_buffers event carries no size. So
// IASetVertexBuffers (ID3D12GraphicsCommandList slot 44) is hooked on the native list's vtable. The hook only notes the
// views on this thread and calls the original.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

#include <reshade.hpp>

#include "lod_stream.h"
#include "lod_lists.h"
#include "log.h"

#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

using namespace reshade::api;

namespace
{
const int VB_SLOT = 44; // ID3D12GraphicsCommandList::IASetVertexBuffers
const int VB_MAX = 16;
typedef void(STDMETHODCALLTYPE *vb_fn)(ID3D12GraphicsCommandList *, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW *);

struct hooked
{
    void **vtable = nullptr;
    vb_fn orig = nullptr;
};
const int VTABLES = 8;
hooked g_hooked[VTABLES];
int g_hooked_count = 0;
std::mutex g_hook_lock;
bool g_hook_failed_logged = false;

// The views IASetVertexBuffers set on the list this thread records.
struct ia_state
{
    ID3D12GraphicsCommandList *list = nullptr;
    uint64_t size[VB_MAX] = {};
    uint32_t stride[VB_MAX] = {};
    int consumer_slot = -1; // the bound pipeline's instance slot, -1 when it is no record consumer
    uint32_t index_size = 0;
};
thread_local ia_state t_ia;

ia_state &state_for(ID3D12GraphicsCommandList *list)
{
    if (t_ia.list != list)
    {
        t_ia = ia_state();
        t_ia.list = list;
    }
    return t_ia;
}

vb_fn orig_for(void **vtable)
{
    for (int i = 0; i < g_hooked_count; ++i)
        if (g_hooked[i].vtable == vtable)
            return g_hooked[i].orig;
    return nullptr;
}

void STDMETHODCALLTYPE hk_vb(ID3D12GraphicsCommandList *self, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW *v)
{
    ia_state &s = state_for(self);
    for (UINT i = 0; i < n && start + i < VB_MAX; ++i)
    {
        s.size[start + i] = v != nullptr ? v[i].SizeInBytes : 0;
        s.stride[start + i] = v != nullptr ? v[i].StrideInBytes : 0;
    }
    if (vb_fn f = orig_for(*reinterpret_cast<void ***>(self)))
        f(self, start, n, v);
}

// Hooks the vtable of this native list once (the game's lists share a few vtables).
thread_local void **t_hooked_vtable = nullptr; // this thread's last vtable known hooked: no lock per bind

void hook(ID3D12GraphicsCommandList *list)
{
    void **vtable = *reinterpret_cast<void ***>(list);
    if (vtable == t_hooked_vtable)
        return;
    t_hooked_vtable = vtable;
    {
        std::lock_guard lock(g_hook_lock);
        if (orig_for(vtable) != nullptr || g_hooked_count >= VTABLES)
            return;
        void **slot = vtable + VB_SLOT;
        DWORD old = 0;
        if (!VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old))
        {
            if (!g_hook_failed_logged)
                dd_log(reshade::log::level::warning,
                       "LOD lists: the instance stream can't be read (IASetVertexBuffers not hooked). The pass capacity "
                       "stays the game's");
            g_hook_failed_logged = true;
            return;
        }
        // The original goes in the table before the slot points at the hook: a call in between finds it.
        g_hooked[g_hooked_count].vtable = vtable;
        g_hooked[g_hooked_count].orig = reinterpret_cast<vb_fn>(*slot);
        ++g_hooked_count;
        InterlockedExchangePointer(slot, reinterpret_cast<void *>(&hk_vb));
        VirtualProtect(slot, sizeof(void *), old, &old);
        FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void *));
    }
}

// Record consumers: pipeline -> its per-instance R32_UINT slot.
std::shared_mutex g_map_lock;
std::unordered_map<uint64_t, int> g_consumers;

void on_init_pipeline(device *dev, pipeline_layout, uint32_t count, const pipeline_subobject *subobjects, pipeline pipe)
{
    if (dev->get_api() != device_api::d3d12 || pipe.handle == 0)
        return;
    int slot = -1;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (subobjects[i].type != pipeline_subobject_type::input_layout || subobjects[i].data == nullptr)
            continue;
        const auto *el = static_cast<const input_element *>(subobjects[i].data);
        for (uint32_t k = 0; k < subobjects[i].count; ++k)
            if (el[k].instance_step_rate != 0 && el[k].format == format::r32_uint && el[k].buffer_binding < VB_MAX)
                slot = int(el[k].buffer_binding);
    }
    if (slot < 0)
        return;
    std::unique_lock lock(g_map_lock);
    g_consumers[pipe.handle] = slot;
}

void on_destroy_pipeline(device *, pipeline pipe)
{
    std::unique_lock lock(g_map_lock);
    g_consumers.erase(pipe.handle);
}

void on_bind_pipeline(command_list *cmd, pipeline_stage stages, pipeline pipe)
{
    if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::input_assembler)) == 0 &&
        stages != pipeline_stage::all)
        return;
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (list == nullptr)
        return;
    hook(list);
    int slot = -1;
    {
        std::shared_lock lock(g_map_lock);
        if (const auto it = g_consumers.find(pipe.handle); it != g_consumers.end())
            slot = it->second;
    }
    state_for(list).consumer_slot = slot;
}

void on_bind_index_buffer(command_list *cmd, resource, uint64_t, uint32_t index_size)
{
    if (auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native()))
        state_for(list).index_size = index_size;
}

void consumer_draw(command_list *cmd)
{
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (list == nullptr || t_ia.list != list || t_ia.consumer_slot < 0 || t_ia.index_size != 2)
        return;
    const int slot = t_ia.consumer_slot;
    lod_lists_stream_view(t_ia.size[slot], t_ia.stride[slot]);
}

bool on_draw_indexed(command_list *cmd, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
    consumer_draw(cmd);
    return false;
}

bool on_indirect(command_list *cmd, indirect_command type, resource, uint64_t, uint32_t, uint32_t)
{
    if (type != indirect_command::dispatch)
        consumer_draw(cmd);
    return false;
}
} // namespace

#ifdef ACVF_LOD_STREAM_TEST
// Tests only: the hook on a list, and what this thread noted for a slot.
void lod_stream_test_hook(ID3D12GraphicsCommandList *list)
{
    hook(list);
}
void lod_stream_test_view(ID3D12GraphicsCommandList *list, int slot, uint64_t &size, uint32_t &stride)
{
    ia_state &s = state_for(list);
    size = s.size[slot];
    stride = s.stride[slot];
}
#endif

void lod_stream_unregister(bool events)
{
    if (events)
    {
    reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_indirect);
    reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::unregister_event<reshade::addon_event::bind_index_buffer>(on_bind_index_buffer);
    reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    }
    // The original IASetVertexBuffers back in every vtable this add-on changed.
    std::lock_guard lock(g_hook_lock);
    for (int i = 0; i < g_hooked_count; ++i)
    {
        void **slot = g_hooked[i].vtable + VB_SLOT;
        DWORD old = 0;
        if (VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old))
        {
            InterlockedExchangePointer(slot, reinterpret_cast<void *>(g_hooked[i].orig));
            VirtualProtect(slot, sizeof(void *), old, &old);
        }
    }
}

void lod_stream_register()
{
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::register_event<reshade::addon_event::bind_index_buffer>(on_bind_index_buffer);
    reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_indirect);
}
