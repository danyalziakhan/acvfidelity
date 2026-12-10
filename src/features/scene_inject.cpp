// The scene hook. See scene_inject.h for what it does and why.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

#include <reshade.hpp>

#include "scene_inject.h"
#include "descriptors.h"
#include "diagnostics.h"
#include "scene_state.h"
#include "light.h"
#include "light_patch.h"
#include "ao.h"
#include "log.h"
#include "retire.h"
#include "ssr.h"

#include "CSCapture.h"
#include "CSCaptureDown.h"
#include "CSDepthHalf.h"
#include "CSPrepare.h"
#include "CSPyramidDown.h"
#include "CSSetup.h"
#include "CSTemporal.h"
#include "CSWaterHiZ0.h"
#include "CSWaterHiZDown.h"
#include "CSEnvFill.h"
#include "CSEnvGather.h"
#include "CSMVCapture.h"
#include "CSMVDecide.h"
#include "CSMVFill.h"
#include "CSRayInfo.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

using namespace reshade::api;

namespace scene
{
namespace
{

// Our shader-visible heap, used in SLICES frame slices round robin. The GPU is never more than a few frames behind.
// So a slice is free again when its turn comes.
const uint32_t OUR_SIZE = 32768, SLICES = 4, SLICE = OUR_SIZE / SLICES;
const uint32_t FLAG_FIRST = 1, FLAG_EXPOSURE = 2, FLAG_CAPTURE = 4, FLAG_MOTION = 32, FLAG_GLOSS = 512;
// The game's AO history pass reads its motion vectors at space-4 t4. See decode_motion in shaders/common.hlsli.
const uint64_t AO_HISTORY_PASS = 0xC9582762947B8EC4ull;
const float CUT_METERS = 5.0f;

std::atomic<bool> g_on{false};
std::atomic<bool> g_broken{false}; // off for the rest of the session, logged
device *g_device = nullptr;
ID3D12Device *g_native = nullptr;

// Once per message.
std::mutex g_log_lock;
std::set<std::string> g_logged;

void log_once(const std::string &text, bool warning = true)
{
    std::lock_guard lock(g_log_lock);
    if (!g_logged.insert(text).second)
        return;
    dd_log(warning ? reshade::log::level::warning : reshade::log::level::info, ("scene hook: " + text).c_str());
}

// ---------------------------------------------------------------- our heap

ID3D12DescriptorHeap *g_heap = nullptr;
D3D12_CPU_DESCRIPTOR_HANDLE g_heap_cpu = {};
D3D12_GPU_DESCRIPTOR_HANDLE g_heap_gpu = {};
uint32_t g_increment = 0;
std::atomic<uint64_t> g_present{0};
std::atomic<uint32_t> g_used{0}; // descriptors this frame took from its slice
std::atomic<uint32_t> g_users{0}; // bit per user that has the hook on (enable_for)

struct span
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(uint32_t i) const
    {
        return {cpu.ptr + SIZE_T(i) * g_increment};
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(uint32_t i) const
    {
        return {gpu.ptr + UINT64(i) * g_increment};
    }
};

bool allocate(uint32_t count, span &out)
{
    if (g_heap == nullptr)
        return false;
    const uint32_t at = g_used.fetch_add(count);
    if (at + count > SLICE)
    {
        log_once("a frame needed more descriptors than its slice of our heap. Some draws kept the game's lighting");
        return false;
    }
    const uint32_t index = uint32_t(g_present.load() % SLICES) * SLICE + at;
    out.cpu = {g_heap_cpu.ptr + SIZE_T(index) * g_increment};
    out.gpu = {g_heap_gpu.ptr + UINT64(index) * g_increment};
    return true;
}

// ---------------------------------------------------------------- root signatures of the game

struct range_rec
{
    descriptor_type type;
    uint32_t offset, reg, space, count;
};
struct param_rec
{
    bool table = false;
    descriptor_type type = descriptor_type::sampler; // a root descriptor's type
    uint32_t reg = 0, space = 0;
    std::vector<range_rec> ranges;
};
std::shared_mutex g_layouts_lock;
std::unordered_map<uint64_t, std::vector<param_rec>> g_layouts;
// Static samplers of each root signature, under g_layouts_lock. The water trace's point sampler S1 (s0 space 99) must
// clamp for the pyramid skip's texel boxes.
struct static_sampler
{
    uint32_t reg, space;
    texture_address_mode u, v;
};
std::unordered_map<uint64_t, std::vector<static_sampler>> g_static_samplers;

void add_ranges(param_rec &p, uint32_t count, const descriptor_range *ranges, size_t stride)
{
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &r = *reinterpret_cast<const descriptor_range *>(reinterpret_cast<const uint8_t *>(ranges) + i * stride);
        p.ranges.push_back({r.type, r.binding, r.dx_register_index, r.dx_register_space, r.count});
    }
}

void on_init_layout(device *, uint32_t count, const pipeline_layout_param *params, pipeline_layout layout)
{
    std::vector<static_sampler> samplers;
    for (uint32_t i = 0; i < count; ++i)
    {
        const pipeline_layout_param &p = params[i];
        if (p.type != pipeline_layout_param_type::descriptor_table_with_flags &&
            p.type != pipeline_layout_param_type::push_descriptors_with_ranges_and_flags)
            continue;
        for (uint32_t k = 0; k < p.descriptor_table_with_flags.count && p.descriptor_table_with_flags.ranges != nullptr;
             ++k)
        {
            const descriptor_range_with_flags &r = p.descriptor_table_with_flags.ranges[k];
            if (r.static_samplers == nullptr || r.count == UINT32_MAX)
                continue;
            for (uint32_t j = 0; j < r.count; ++j)
                samplers.push_back({r.dx_register_index + j, r.dx_register_space, r.static_samplers[j].address_u,
                                    r.static_samplers[j].address_v});
        }
    }
    if (!samplers.empty())
    {
        std::unique_lock lock(g_layouts_lock);
        g_static_samplers[layout.handle] = std::move(samplers);
    }
    std::vector<param_rec> recs(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        const pipeline_layout_param &p = params[i];
        param_rec &r = recs[i];
        switch (p.type)
        {
        case pipeline_layout_param_type::descriptor_table:
            r.table = true;
            add_ranges(r, p.descriptor_table.count, p.descriptor_table.ranges, sizeof(descriptor_range));
            break;
        case pipeline_layout_param_type::descriptor_table_with_flags:
            r.table = true;
            add_ranges(r, p.descriptor_table_with_flags.count, p.descriptor_table_with_flags.ranges,
                       sizeof(descriptor_range_with_flags));
            break;
        case pipeline_layout_param_type::push_descriptors:
            r.type = p.push_descriptors.type;
            r.reg = p.push_descriptors.dx_register_index;
            r.space = p.push_descriptors.dx_register_space;
            break;
        case pipeline_layout_param_type::push_descriptors_with_ranges:
        case pipeline_layout_param_type::push_descriptors_with_ranges_and_flags:
            if (p.descriptor_table.count != 0 && p.descriptor_table.ranges != nullptr)
            {
                r.type = p.descriptor_table.ranges[0].type;
                r.reg = p.descriptor_table.ranges[0].dx_register_index;
                r.space = p.descriptor_table.ranges[0].dx_register_space;
            }
            break;
        default:
            break;
        }
    }
    std::unique_lock lock(g_layouts_lock);
    g_layouts[layout.handle] = std::move(recs);
}

bool is_srv(descriptor_type t)
{
    return t == descriptor_type::shader_resource_view || t == descriptor_type::buffer_shader_resource_view ||
           t == descriptor_type::texture_shader_resource_view;
}

// Where the lighting finds what we need, per root signature.
struct where
{
    long param = -1;      // root parameter
    uint32_t offset = 0;  // slot in its table
    bool table = false;   // false: a root descriptor
};
// A descriptor table parameter of the lighting's root signature.
struct table_param
{
    uint32_t param = 0;
    uint32_t size = 0;    // slots
    bool sampler = false; // in the sampler heap: re-set as it is
};
struct lighting_layout
{
    bool ok = false;
    const char *why = nullptr;
    where inputs[INPUT_COUNT];
    where cb2;            // b0 space 1
    where cb4;            // b0 space 3: sun direction and color, for screen-space shadows
    long space2 = -1;     // the table with our two registers
    uint32_t slot14 = 0, slot15 = 0;
    long slot12 = -1;     // t12, specular occlusion, output slot 2. -1 when the table does not reach it.
    long slot_sss = -1;   // t4, sun occlusion, output slot 3. Same rule.
    long slot_dir = -1;   // t11, the directional sky light's offset, output slot 4. Same rule.
    long slot_gloss = -1; // its u0, our gloss UAV. -1 when the table has no u0.
    std::vector<table_param> tables;
    uint32_t copy_size = 0; // CBV/SRV/UAV slots of all tables together
};
std::mutex g_analysis_lock;
std::unordered_map<uint64_t, lighting_layout> g_analysis;

where find_srv(const std::vector<param_rec> &params, uint32_t space, uint32_t reg)
{
    where w;
    for (size_t i = 0; i < params.size() && w.param < 0; ++i)
    {
        const param_rec &p = params[i];
        if (!p.table && is_srv(p.type) && p.space == space && p.reg == reg)
            w.param = long(i);
        for (const range_rec &r : p.ranges)
            if (p.table && is_srv(r.type) && r.space == space && reg >= r.reg && (r.count == UINT32_MAX || reg - r.reg < r.count))
            {
                w.param = long(i);
                w.offset = r.offset + (reg - r.reg);
                w.table = true;
                break;
            }
    }
    return w;
}

lighting_layout analyze(uint64_t layout)
{
    {
        std::lock_guard lock(g_analysis_lock);
        const auto it = g_analysis.find(layout);
        if (it != g_analysis.end())
            return it->second;
    }
    lighting_layout l;
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto it = g_layouts.find(layout);
        if (it != g_layouts.end())
            params = it->second;
    }
    const uint32_t regs[INPUT_MOTION] = {10, 7, 8, 6, 0};
    for (uint32_t i = 0; i < INPUT_MOTION; ++i)
        l.inputs[i] = find_srv(params, 1, regs[i]);
    l.inputs[INPUT_AO] = find_srv(params, 2, 3);
    for (size_t i = 0; i < params.size() && l.cb2.param < 0; ++i)
    {
        const param_rec &p = params[i];
        if (!p.table && p.type == descriptor_type::constant_buffer && p.reg == 0 && p.space == 1)
            l.cb2.param = long(i);
        for (const range_rec &r : p.ranges)
            if (p.table && r.type == descriptor_type::constant_buffer && r.space == 1 && r.reg == 0)
            {
                l.cb2 = {long(i), r.offset, true};
                break;
            }
    }
    for (size_t i = 0; i < params.size() && l.cb4.param < 0; ++i)
    {
        const param_rec &p = params[i];
        if (!p.table && p.type == descriptor_type::constant_buffer && p.reg == 0 && p.space == 3)
            l.cb4.param = long(i);
        for (const range_rec &r : p.ranges)
            if (p.table && r.type == descriptor_type::constant_buffer && r.space == 3 && r.reg == 0)
            {
                l.cb4 = {long(i), r.offset, true};
                break;
            }
    }
    const where a = find_srv(params, 2, LIGHT_SSR2_REGISTER), b = find_srv(params, 2, LIGHT_SSIL_REGISTER);
    if (a.table && b.table && a.param == b.param)
    {
        l.space2 = a.param;
        l.slot14 = a.offset;
        l.slot15 = b.offset;
        const where so = find_srv(params, 2, LIGHT_SPEC_OCC_REGISTER);
        if (so.table && so.param == a.param)
            l.slot12 = long(so.offset);
        const where sun = find_srv(params, 2, LIGHT_SSS_REGISTER);
        if (sun.table && sun.param == a.param)
            l.slot_sss = long(sun.offset);
        const where bent = find_srv(params, 2, LIGHT_DIR_OCC_REGISTER);
        if (bent.table && bent.param == a.param)
            l.slot_dir = long(bent.offset);
        for (const range_rec &r : params[size_t(a.param)].ranges)
            if (r.type == descriptor_type::unordered_access_view && r.space == 2 && r.reg <= LIGHT_SSR2_GLOSS_UAV &&
                (r.count == UINT32_MAX || LIGHT_SSR2_GLOSS_UAV - r.reg < r.count))
                l.slot_gloss = long(r.offset + (LIGHT_SSR2_GLOSS_UAV - r.reg));
    }
    bool unbounded = false, mixed = false;
    for (size_t i = 0; i < params.size(); ++i)
    {
        const param_rec &p = params[i];
        if (!p.table)
            continue;
        table_param t;
        t.param = uint32_t(i);
        int samplers = 0;
        for (const range_rec &r : p.ranges)
        {
            if (r.count == UINT32_MAX)
                unbounded = true;
            else
                t.size = std::max(t.size, r.offset + r.count);
            samplers += r.type == descriptor_type::sampler;
        }
        t.sampler = samplers != 0;
        mixed |= samplers != 0 && size_t(samplers) != p.ranges.size();
        if (!t.sampler)
            l.copy_size += t.size;
        l.tables.push_back(t);
    }
    if (params.empty())
        l.why = "the lighting's root signature was not seen";
    else if (l.space2 < 0)
        l.why = "the space-2 table does not reach t14 and t15";
    else if (unbounded || mixed)
        l.why = "a table of the lighting is unbounded or mixes samplers with views";
    else if (l.copy_size > 2048)
        l.why = "the lighting's tables are too large to copy";
    else if (l.cb2.param < 0)
        l.why = "the view constants (b0 space 1) were not found";
    else
    {
        l.ok = true;
        for (uint32_t i = 0; i < INPUT_EXPOSURE; ++i)
            if (l.inputs[i].param < 0 || !l.inputs[i].table)
            {
                l.ok = false;
                l.why = "a G-buffer texture is not in a table";
            }
    }
    std::lock_guard lock(g_analysis_lock);
    g_analysis[layout] = l;
    return l;
}

// ---------------------------------------------------------------- per command list

struct __declspec(uuid("8e0f3c52-17a4-4d6b-9b2e-5c1d7a90e3f4")) list_state
{
    uint64_t lighting = 0, ssr = 0, fallback = 0; // the game's lighting pipeline bound, its two copies
    uint64_t lighting_hash = 0;                   // its shader hash
    const char *missing = nullptr;                // why it has no SSR copy for good
    uint64_t current = 0;                         // the pipeline state really set on the list
    bool ssr_bound = false;
    bool ours_bound = false;   // our heap is set on the list. The game's tables are invalid until put back.
    ID3D12DescriptorHeap *game_heaps[2] = {};    // the game's CBV/SRV/UAV heap and sampler heap
    uint32_t game_heap_count = 0;
    bool lit = false;          // scene-lighting draws were recorded since the last capture
    uint64_t lit_target = 0;   // the lighting's render target resource
    struct seen
    {
        uint64_t res;
        uint32_t state;
    };
    std::vector<seen> states; // barriers recorded on this list, last state per resource
    uint64_t wpyr = 0, wpyr_plain = 0; // the bound water trace's pyramid copy and plain copy (route on), 0 none
    bool wpyr_bound = false;           // the pyramid copy is set on the list
    uint64_t wenv_resolve = 0;         // the bound water resolve's pipeline (environment fallback on), 0 none
    uint32_t route_gen = 0;            // g_route_gen at the bind that set wpyr and wenv_resolve

    void set_state(uint64_t res, uint32_t state)
    {
        for (seen &s : states)
            if (s.res == res)
            {
                s.state = state;
                return;
            }
        if (states.size() < 512)
            states.push_back({res, state});
    }
    bool state_of(uint64_t res, uint32_t &state) const
    {
        for (const seen &s : states)
            if (s.res == res)
            {
                state = s.state;
                return true;
            }
        return false;
    }
};
std::atomic<int> g_lists_on_ours{0}; // lists with our heap set: the restore checks skip the lookup when 0

// Our textures replaced at a new size or format, released once the GPU is done with them (retire.h). Every record of
// our passes ends with its marker.
retire_list g_retire;

// Ledger of our textures and buffers, from creation to the release (retired ones count until then).
std::mutex g_ledger_lock;
std::unordered_map<ID3D12Resource *, uint64_t> g_ledger;
uint64_t g_ledger_bytes = 0, g_ledger_logged = 0;
std::vector<idle_fn> g_idle;

// One line per texture made or released, only with the detailed log (Debug=1 under [Diagnostics]).
void ledger_line(const char *what, ID3D12Resource *res, uint64_t bytes, uint64_t held)
{
    if (!diagnostics_on())
        return;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    char text[200];
    snprintf(text, sizeof(text), "scene hook ledger: %s %llux%u format %d, %.1f MB (held %.1f MB)", what,
             static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), bytes / 1048576.0, held / 1048576.0);
    dd_log(reshade::log::level::info, text);
}

void ledger_add(ID3D12Resource *res)
{
    if (res == nullptr)
        return;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    const uint64_t bytes = g_native->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    uint64_t held;
    {
        std::lock_guard lock(g_ledger_lock);
        g_ledger[res] = bytes;
        held = g_ledger_bytes += bytes;
    }
    ledger_line("made", res, bytes, held);
}

void ledger_remove(ID3D12Resource *res)
{
    uint64_t bytes = 0, held;
    {
        std::lock_guard lock(g_ledger_lock);
        const auto it = g_ledger.find(res);
        if (it == g_ledger.end())
            return;
        bytes = it->second;
        g_ledger.erase(it);
        held = g_ledger_bytes -= bytes;
    }
    ledger_line("released", res, bytes, held);
}

list_state &state_of(command_list *cmd)
{
    if (list_state *s = cmd->get_private_data<list_state>())
        return *s;
    return *cmd->create_private_data<list_state>();
}

// A ReShade usage as a D3D12 state, for textures. False when it has no plain D3D12 meaning.
bool d3d12_state(resource_usage usage, uint32_t &state)
{
    const uint32_t u = static_cast<uint32_t>(usage);
    if ((u & 0x80000000u) != 0 || (u & 0x8000u) != 0 || u > 0xFFFFFu)
        return false;
    state = u;
    return true;
}

// ---------------------------------------------------------------- our objects

ID3D12RootSignature *g_root = nullptr;
std::mutex g_pipelines_lock;
std::unordered_map<const void *, ID3D12PipelineState *> g_pipelines;
ID3D12Resource *g_camera = nullptr; // 32 float4
std::vector<pass_fn> g_passes;
texture *g_outputs[5] = {}; // t14, t15, t12, t4, t11

texture g_depth[2], g_normals, g_pyramid, g_capture, g_motion;
// The lighting's final gloss in x and a 1 in y where a patched variant drew. The lighting writes g_gloss[run & 1]
// while our passes read the previous frame's as their roughness and reflects mask.
texture g_gloss[2];
texture *g_gloss_now = nullptr;          // the one the lighting writes this frame
std::atomic<int> g_gloss_state{0};       // 0 not decided, 1 the lighting exports it, -1 no u0 in its table
// The game's motion vector target as last seen at its AO history pass, and when (present count).
std::atomic<uint64_t> g_motion_res{0};
std::atomic<uint64_t> g_motion_seen{0};
bool g_captured = false;   // the capture holds a frame since its last resize
bool g_first = true;       // the next run has no history
uint64_t g_runs = 0;
std::atomic<uint64_t> g_ran_on{UINT64_MAX};   // present count of the last run
std::atomic<uint64_t> g_tried_on{UINT64_MAX}; // and of the last try

// This frame's game inputs. Written by the run and read by its passes on the same thread.
struct game_input
{
    bool copy = false;                        // copy the game's descriptor from `source`
    D3D12_CPU_DESCRIPTOR_HANDLE source = {};
    bool create = false;                      // or make a view of `res` with `desc`
    ID3D12Resource *res = nullptr;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
};
game_input g_inputs[INPUT_COUNT];
D3D12_GPU_VIRTUAL_ADDRESS g_cb2 = 0;
D3D12_GPU_VIRTUAL_ADDRESS g_cb4 = 0; // the lighting's b0 space 3 (the sun) at this frame's run, 0 when not found
std::vector<texture *> g_touched;             // our textures out of their canonical state in this batch

D3D12_RESOURCE_STATES canonical(const texture &t)
{
    if (t.uav_home)
        return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    return t.output ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource *res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

void end_batch(ID3D12GraphicsCommandList *list)
{
    std::vector<D3D12_RESOURCE_BARRIER> b;
    for (texture *t : g_touched)
        if (t->state != canonical(*t))
        {
            b.push_back(transition(t->res, t->state, canonical(*t)));
            t->state = canonical(*t);
        }
    g_touched.clear();
    if (!b.empty())
        list->ResourceBarrier(UINT(b.size()), b.data());
}

// Puts back the game's compute root state and pipeline after our passes. Tables are set only when the game's heap
// is on the list. Otherwise put_game_heaps sets them.
void restore(command_list *cmd, ID3D12GraphicsCommandList *list, uint64_t pipeline, bool tables)
{
    if (pipeline != 0)
        list->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(pipeline));
    const scene_state::root_state *root = scene_state::root_of(cmd, true);
    if (root == nullptr || root->layout == 0)
        return;
    list->SetComputeRootSignature(reinterpret_cast<ID3D12RootSignature *>(root->layout));
    for (uint32_t i = 0; i < root->param_count; ++i)
    {
        const scene_state::root_value &v = root->params[i];
        const D3D12_GPU_VIRTUAL_ADDRESS address =
            v.buffer.buffer.handle != 0
                ? reinterpret_cast<ID3D12Resource *>(v.buffer.buffer.handle)->GetGPUVirtualAddress() + v.buffer.offset
                : v.buffer.offset;
        switch (v.kind)
        {
        case scene_state::root_kind::table:
            if (tables)
                list->SetComputeRootDescriptorTable(i, {v.table});
            break;
        case scene_state::root_kind::buffer:
            if (v.type == descriptor_type::constant_buffer)
                list->SetComputeRootConstantBufferView(i, address);
            else if (v.type == descriptor_type::buffer_unordered_access_view)
                list->SetComputeRootUnorderedAccessView(i, address);
            else
                list->SetComputeRootShaderResourceView(i, address);
            break;
        case scene_state::root_kind::constants:
            list->SetComputeRoot32BitConstants(i, v.constant_count, v.constants, 0);
            break;
        default:
            break;
        }
    }
}

// Our heap on the list, with the game's sampler heap beside it.
void use_our_heap(ID3D12GraphicsCommandList *list, list_state &ls)
{
    if (ls.ours_bound)
        return;
    ID3D12DescriptorHeap *heaps[2] = {g_heap, nullptr};
    UINT count = 1;
    for (uint32_t i = 0; i < ls.game_heap_count; ++i)
        if (ls.game_heaps[i] != nullptr &&
            ls.game_heaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
            heaps[count++] = ls.game_heaps[i];
    list->SetDescriptorHeaps(count, heaps);
    ls.ours_bound = true;
    ++g_lists_on_ours;
}

// Puts back the game's heaps and every graphics and compute table the game had set.
void put_game_heaps(command_list *cmd, list_state &ls)
{
    if (!ls.ours_bound)
        return;
    ls.ours_bound = false;
    --g_lists_on_ours;
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (ls.game_heap_count != 0)
        list->SetDescriptorHeaps(ls.game_heap_count, ls.game_heaps);
    for (int point = 0; point < 2; ++point)
    {
        const scene_state::root_state *root = scene_state::root_of(cmd, point == 1);
        if (root == nullptr || root->layout == 0)
            continue;
        for (uint32_t i = 0; i < root->param_count; ++i)
            if (root->params[i].kind == scene_state::root_kind::table)
            {
                if (point == 0)
                    list->SetGraphicsRootDescriptorTable(i, {root->params[i].table});
                else
                    list->SetComputeRootDescriptorTable(i, {root->params[i].table});
            }
    }
}

// Typeless formats as the float or unorm view the lighting target needs.
DXGI_FORMAT readable(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return f;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

void null_srv(D3D12_CPU_DESCRIPTOR_HANDLE at)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g_native->CreateShaderResourceView(nullptr, &d, at);
}

void texture_srv(const texture &t, int mip, D3D12_CPU_DESCRIPTOR_HANDLE at)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    if (t.buffer)
    {
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.NumElements = t.width;
        d.Buffer.StructureByteStride = 16;
        g_native->CreateShaderResourceView(t.res, &d, at);
        return;
    }
    d.Format = t.format;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MostDetailedMip = mip < 0 ? 0 : UINT(mip);
    d.Texture2D.MipLevels = mip < 0 ? UINT(-1) : 1;
    g_native->CreateShaderResourceView(t.res, &d, at);
}

void camera_srv(D3D12_CPU_DESCRIPTOR_HANDLE at)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.NumElements = 32;
    d.Buffer.StructureByteStride = 16;
    g_native->CreateShaderResourceView(g_camera, &d, at);
}

// ---------------------------------------------------------------- shared helpers (scene_inject.h)
} // namespace

bool make_texture(texture &t, DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t mips, bool output)
{
    if (t.res != nullptr && t.format == format && t.width == width && t.height == height && t.mips == mips &&
        t.output == output)
        return false;
    if (t.res != nullptr)
    {
        // Lists recorded earlier may still use it: released once the GPU is done with them.
        g_retire.retire(t.res, g_present.load());
        t.res = nullptr;
    }
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = UINT16(mips);
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    t.format = format;
    t.width = width;
    t.height = height;
    t.mips = mips;
    t.output = output;
    t.state = canonical(t);
    if (FAILED(g_native->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, t.state, nullptr,
                                                 IID_PPV_ARGS(&t.res))))
    {
        t.res = nullptr;
        g_broken = true;
        log_once("a texture of our passes could not be made. The hook is off");
    }
    ledger_add(t.res);
    return true;
}

void drop_texture(texture &t)
{
    if (t.res == nullptr)
        return;
    // Its size and format stay. So a view of it is a typed null view until make_texture makes it again.
    g_retire.retire(t.res, g_present.load());
    t.res = nullptr;
}

void add_idle(idle_fn fn)
{
    g_idle.push_back(fn);
}

ID3D12PipelineState *pipeline(const void *code, size_t size)
{
    std::lock_guard lock(g_pipelines_lock);
    const auto it = g_pipelines.find(code);
    if (it != g_pipelines.end())
        return it->second;
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = g_root;
    d.CS = {code, size};
    ID3D12PipelineState *p = nullptr;
    if (g_root == nullptr || FAILED(g_native->CreateComputePipelineState(&d, IID_PPV_ARGS(&p))))
    {
        p = nullptr;
        g_broken = true;
        log_once("a pipeline of our passes could not be made. The hook is off");
    }
    g_pipelines[code] = p;
    return p;
}

void add_pass(pass_fn fn)
{
    if (std::find(g_passes.begin(), g_passes.end(), fn) == g_passes.end())
        g_passes.push_back(fn);
}

void set_output(uint32_t slot, texture *t)
{
    if (slot < 5)
        g_outputs[slot] = t;
}

bool has_light_constants()
{
    return g_cb4 != 0;
}

bool has_input(input i)
{
    return i < INPUT_COUNT && (g_inputs[i].copy || g_inputs[i].create);
}

bool dispatch(const frame &f, ID3D12PipelineState *pso, std::initializer_list<view> srvs,
              std::initializer_list<view> uavs, const uint32_t constants[16], uint32_t groups_x, uint32_t groups_y)
{
    if (pso == nullptr || g_broken)
        return false;
    span tables;
    if (!allocate(16, tables))
        return false;
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    auto touch = [&](texture &t, D3D12_RESOURCE_STATES want) {
        if (t.state == want && want == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = t.res;
            barriers.push_back(b);
        }
        else if (t.state != want)
        {
            barriers.push_back(transition(t.res, t.state, want));
            t.state = want;
        }
        if (std::find(g_touched.begin(), g_touched.end(), &t) == g_touched.end())
            g_touched.push_back(&t);
    };
    static texture camera_tex; // the camera buffer as a "texture" for state tracking
    camera_tex.res = g_camera;
    bool camera_written = false;

    uint32_t k = 0;
    for (const view &v : uavs)
    {
        if (k >= 8)
            break;
        const D3D12_CPU_DESCRIPTOR_HANDLE at = tables.cpu_at(8 + k++);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        if (v.kind == view::ours && v.tex != nullptr && v.tex->res != nullptr)
        {
            touch(*v.tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            d.Format = v.tex->format;
            d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipSlice = v.mip < 0 ? 0 : UINT(v.mip);
            g_native->CreateUnorderedAccessView(v.tex->res, nullptr, &d, at);
        }
        else if (v.kind == view::camera)
        {
            touch(camera_tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            camera_written = true;
            d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            d.Buffer.NumElements = 32;
            d.Buffer.StructureByteStride = 16;
            g_native->CreateUnorderedAccessView(g_camera, nullptr, &d, at);
        }
        else
        {
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g_native->CreateUnorderedAccessView(nullptr, nullptr, &d, at);
        }
    }
    for (; k < 8; ++k)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_R32_FLOAT;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_native->CreateUnorderedAccessView(nullptr, nullptr, &d, tables.cpu_at(8 + k));
    }
    k = 0;
    for (const view &v : srvs)
    {
        if (k >= 7)
            break;
        const D3D12_CPU_DESCRIPTOR_HANDLE at = tables.cpu_at(k++);
        if (v.kind == view::ours && v.tex != nullptr && v.tex->res != nullptr)
        {
            touch(*v.tex, canonical(*v.tex));
            texture_srv(*v.tex, v.mip, at);
        }
        else if (v.kind == view::game && g_inputs[v.in].copy)
            g_native->CopyDescriptorsSimple(1, at, g_inputs[v.in].source, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        else if (v.kind == view::game && g_inputs[v.in].create)
            g_native->CreateShaderResourceView(g_inputs[v.in].res, &g_inputs[v.in].desc, at);
        else if (v.kind == view::game && v.in == INPUT_EXPOSURE)
        {
            // No exposure buffer. Any structured view keeps the slot valid and the flag tells the shader.
            D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.NumElements = 32 * 4;
            d.Buffer.StructureByteStride = 4;
            if (!camera_written)
                touch(camera_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g_native->CreateShaderResourceView(g_camera, &d, at);
        }
        else
            null_srv(at);
    }
    for (; k < 7; ++k)
        null_srv(tables.cpu_at(k));
    if (!camera_written)
    {
        touch(camera_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        camera_srv(tables.cpu_at(7));
    }
    else
        null_srv(tables.cpu_at(7));

    ID3D12GraphicsCommandList *list = f.list;
    if (!barriers.empty())
        list->ResourceBarrier(UINT(barriers.size()), barriers.data());
    list->SetPipelineState(pso);
    list->SetComputeRootSignature(g_root);
    list->SetComputeRoot32BitConstants(0, 16, constants, 0);
    list->SetComputeRootConstantBufferView(1, g_cb2 != 0 ? g_cb2 : g_camera->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(2, tables.gpu);
    list->SetComputeRootDescriptorTable(3, tables.gpu_at(8));
    list->SetComputeRootConstantBufferView(4, g_cb4 != 0 ? g_cb4 : g_camera->GetGPUVirtualAddress());
    list->Dispatch(std::max(groups_x, 1u), std::max(groups_y, 1u), 1);
    return true;
}

void temporal(const frame &f, const shared_set &s, texture &signal, texture &history_before, texture &history_now,
              texture &length_before, texture &length_now, uint32_t depth_mip, float min_blend, float max_length)
{
    uint32_t c[16] = {history_now.width, history_now.height, f.width, f.height};
    memcpy(&c[4], &min_blend, 4);
    memcpy(&c[5], &max_length, 4);
    c[8] = uint32_t(f.run);
    c[9] = f.flags;
    c[10] = depth_mip;
    dispatch(f, pipeline(CSTemporal, sizeof(CSTemporal)),
             {view::of(signal), view::of(history_before), view::of(length_before), view::of(*s.depth_now),
              view::of(*s.depth_before), view::of(*s.motion)},
             {view::of(history_now, 0), view::of(length_now, 0)}, c, (history_now.width + 7) / 8,
             (history_now.height + 7) / 8);
}

namespace
{
uint32_t mip_count(uint32_t w, uint32_t h)
{
    uint32_t n = 1;
    while ((w > 1 || h > 1) && n < 16)
    {
        w = std::max(w / 2, 1u);
        h = std::max(h / 2, 1u);
        ++n;
    }
    return n;
}

D3D12_CPU_DESCRIPTOR_HANDLE heap_cpu(uint64_t heap, uint32_t offset, bool &shader_visible)
{
    auto *h = reinterpret_cast<ID3D12DescriptorHeap *>(heap);
    const D3D12_DESCRIPTOR_HEAP_DESC d = h->GetDesc();
    shader_visible = (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    return {h->GetCPUDescriptorHandleForHeapStart().ptr +
            SIZE_T(offset) * g_native->GetDescriptorHandleIncrementSize(d.Type)};
}

// The copy source of a game descriptor in a table slot. First the CPU-only slot where the game created it, if it
// still holds it. Else the slot in the game's shader-visible heap. That is what the GPU reads. D3D12 asks
// for CPU-only sources but desktop drivers copy from either.
D3D12_CPU_DESCRIPTOR_HANDLE game_slot(descriptor_heap heap, uint32_t offset)
{
    const descriptor_tracker *tracker = descriptor_tracker::of(g_device);
    uint64_t origin = 0;
    uint32_t at = 0;
    descriptor_type type;
    bool visible = true;
    D3D12_CPU_DESCRIPTOR_HANDLE source = {};
    if (tracker != nullptr && tracker->origin(heap, offset, origin, at, type))
        source = heap_cpu(origin, at, visible);
    if (!visible)
        return source;
    return heap_cpu(heap.handle, offset, visible);
}

ID3D12Resource *resource_of_slot(descriptor_heap heap, uint32_t offset)
{
    const descriptor_tracker *tracker = descriptor_tracker::of(g_device);
    const resource_view v = tracker != nullptr ? tracker->view(heap, offset) : resource_view{0};
    if (v.handle == 0)
        return nullptr;
    return reinterpret_cast<ID3D12Resource *>(g_device->get_resource_from_view(v).handle);
}

bool make_objects()
{
    if (g_root != nullptr)
        return true;
    D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
    if (FAILED(g_native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) ||
        !o.TypedUAVLoadAdditionalFormats)
    {
        g_broken = true;
        log_once("the GPU can't load RGBA16F from a UAV. The hook is off");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = OUR_SIZE;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_native->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap))))
    {
        g_heap = nullptr;
        g_broken = true;
        log_once("our descriptor heap could not be made. The hook is off");
        return false;
    }
    g_heap_cpu = g_heap->GetCPUDescriptorHandleForHeapStart();
    g_heap_gpu = g_heap->GetGPUDescriptorHandleForHeapStart();
    g_increment = g_native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(g_native->CreateRootSignature(0, CSSetup, sizeof(CSSetup), IID_PPV_ARGS(&g_root))))
    {
        g_root = nullptr;
        g_broken = true;
        log_once("our root signature could not be made. The hook is off");
        return false;
    }
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = 32 * 16;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g_native->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                 IID_PPV_ARGS(&g_camera))))
    {
        g_camera = nullptr;
        g_broken = true;
        log_once("the camera block could not be made. The hook is off");
        return false;
    }
    char text[160];
    snprintf(text, sizeof(text), "our shader-visible heap of %u descriptors is made (%u a frame)", OUR_SIZE, SLICE);
    log_once(text, false);
    if (!g_retire.init(g_native))
        log_once("the completion marker could not be made. Replaced textures are kept until the game ends", false);
    // Every pipeline of this file now, once, instead of in the frame that first needs it. Otherwise a switch to
    // Fidelity III makes the past views' three on the render thread at its first water frame. A failure turns the hook
    // off as it would at first use.
    const std::pair<const void *, size_t> shaders[] = {
        {CSSetup, sizeof(CSSetup)},         {CSPrepare, sizeof(CSPrepare)},       {CSDepthHalf, sizeof(CSDepthHalf)},
        {CSPyramidDown, sizeof(CSPyramidDown)}, {CSCapture, sizeof(CSCapture)},   {CSCaptureDown, sizeof(CSCaptureDown)},
        {CSTemporal, sizeof(CSTemporal)},   {CSWaterHiZ0, sizeof(CSWaterHiZ0)},   {CSWaterHiZDown, sizeof(CSWaterHiZDown)},
        {CSEnvGather, sizeof(CSEnvGather)}, {CSRayInfo, sizeof(CSRayInfo)},       {CSEnvFill, sizeof(CSEnvFill)},
        {CSMVDecide, sizeof(CSMVDecide)},   {CSMVCapture, sizeof(CSMVCapture)},   {CSMVFill, sizeof(CSMVFill)}};
    for (const auto &s : shaders)
        if (pipeline(s.first, s.second) == nullptr)
            return false;
    return true;
}

// Makes the game resources our passes read readable from compute when this list's barriers say they are not.
struct readable_input
{
    ID3D12Resource *res;
    uint32_t before;
};

// Runs the shared passes and every registered pass once a frame at a scene-lighting draw. False when nothing ran.
// ---------------------------------------------------------------- foliage thickness (ao.cpp), part 1
// The G-buffer's albedo as the lighting read it, kept for the AO pass of the next frame. The AO runs before the
// lighting. So this frame's descriptor is not known there yet. The descriptor is copied into a CPU-only heap of ours
// and its texture is held (AddRef) while that descriptor names it. A texture the game replaced is let go some frames
// later. Under g_record_lock.
ID3D12DescriptorHeap *g_fl_cpu = nullptr;
ID3D12Resource *g_fl_res = nullptr;
std::vector<std::pair<ID3D12Resource *, uint64_t>> g_fl_release; // released at that present count
uint64_t g_fl_taken = 0;                                         // present count + 1 of the last take, 0 never
uint32_t g_fl_width = 0, g_fl_height = 0;
const uint64_t FL_RELEASE_FRAMES = 8;

void fl_take(D3D12_CPU_DESCRIPTOR_HANDLE source, ID3D12Resource *res)
{
    if (!ao_foliage_wanted() || res == nullptr)
        return;
    if (g_fl_cpu == nullptr)
    {
        D3D12_DESCRIPTOR_HEAP_DESC d = {};
        d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        d.NumDescriptors = 1;
        if (FAILED(g_native->CreateDescriptorHeap(&d, IID_PPV_ARGS(&g_fl_cpu))))
        {
            g_fl_cpu = nullptr;
            log_once("foliage thickness: our CPU heap could not be made");
            return;
        }
    }
    g_native->CopyDescriptorsSimple(1, g_fl_cpu->GetCPUDescriptorHandleForHeapStart(), source,
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (g_fl_res != res)
    {
        res->AddRef();
        if (g_fl_res != nullptr)
            g_fl_release.push_back({g_fl_res, g_present.load() + FL_RELEASE_FRAMES});
        g_fl_res = res;
    }
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    g_fl_width = uint32_t(d.Width);
    g_fl_height = d.Height;
    g_fl_taken = g_present.load() + 1;
}

bool run(command_list *cmd, list_state &ls, const scene_state::root_state &root, const lighting_layout &l)
{
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (list == nullptr || !make_objects())
        return false;
    // The view constants and tables as the lighting has them for this draw.
    if (uint32_t(l.cb2.param) >= root.param_count)
    {
        log_once("the lighting's view constants are not bound yet at its draw");
        return false;
    }
    const scene_state::root_value &cb = root.params[l.cb2.param];
    g_cb2 = 0;
    if (!l.cb2.table && cb.kind == scene_state::root_kind::buffer && cb.buffer.buffer.handle != 0)
        g_cb2 = reinterpret_cast<ID3D12Resource *>(cb.buffer.buffer.handle)->GetGPUVirtualAddress() + cb.buffer.offset;
    else if (l.cb2.table && cb.kind == scene_state::root_kind::table)
    {
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({cb.table}, 0, 0, &heap, &base);
        const buffer_range r = descriptor_tracker::of(g_device)->buffer(heap, base + l.cb2.offset);
        if (r.buffer.handle != 0)
            g_cb2 = reinterpret_cast<ID3D12Resource *>(r.buffer.handle)->GetGPUVirtualAddress() + r.offset;
    }
    if (g_cb2 == 0)
    {
        log_once("the lighting's view constants could not be read");
        return false;
    }
    // The sun's constants. Only the screen-space shadows read them. So a miss is not an error.
    g_cb4 = 0;
    if (l.cb4.param >= 0 && uint32_t(l.cb4.param) < root.param_count)
    {
        const scene_state::root_value &c4 = root.params[l.cb4.param];
        if (!l.cb4.table && c4.kind == scene_state::root_kind::buffer && c4.buffer.buffer.handle != 0)
            g_cb4 = reinterpret_cast<ID3D12Resource *>(c4.buffer.buffer.handle)->GetGPUVirtualAddress() + c4.buffer.offset;
        else if (l.cb4.table && c4.kind == scene_state::root_kind::table)
        {
            descriptor_heap heap = {0};
            uint32_t base = 0;
            g_device->get_descriptor_heap_offset({c4.table}, 0, 0, &heap, &base);
            const buffer_range r = descriptor_tracker::of(g_device)->buffer(heap, base + l.cb4.offset);
            if (r.buffer.handle != 0)
                g_cb4 = reinterpret_cast<ID3D12Resource *>(r.buffer.handle)->GetGPUVirtualAddress() + r.offset;
        }
    }

    std::vector<readable_input> inputs;
    uint32_t width = 0, height = 0, albedo_w = 0, albedo_h = 0;
    for (uint32_t i = 0; i < INPUT_MOTION; ++i)
    {
        g_inputs[i] = {};
        const where &w = l.inputs[i];
        if (w.param < 0 || uint32_t(w.param) >= root.param_count)
            continue;
        const scene_state::root_value &v = root.params[w.param];
        if (w.table && v.kind == scene_state::root_kind::table)
        {
            descriptor_heap heap = {0};
            uint32_t base = 0;
            g_device->get_descriptor_heap_offset({v.table}, 0, 0, &heap, &base);
            g_inputs[i].copy = true;
            g_inputs[i].source = game_slot(heap, base + w.offset);
            if (i == INPUT_EXPOSURE)
                continue;
            ID3D12Resource *res = resource_of_slot(heap, base + w.offset);
            if (res == nullptr)
            {
                log_once("a G-buffer input of the lighting is not known to the descriptor tracker");
                return false;
            }
            const D3D12_RESOURCE_DESC d = res->GetDesc();
            if (i == INPUT_DEPTH)
            {
                width = uint32_t(d.Width);
                height = d.Height;
            }
            if (i == INPUT_ALBEDO)
            {
                albedo_w = uint32_t(d.Width);
                albedo_h = d.Height;
                fl_take(g_inputs[i].source, res);
            }
            uint32_t state = 0;
            if (ls.state_of(reinterpret_cast<uint64_t>(res), state))
                inputs.push_back({res, state});
            else
                log_once("the state of a G-buffer texture is not known on the lighting's list. Read as it is", false);
        }
        else if (!w.table && i == INPUT_EXPOSURE && v.kind == scene_state::root_kind::buffer && v.buffer.buffer.handle != 0)
        {
            game_input &g = g_inputs[i];
            g.create = true;
            g.res = reinterpret_cast<ID3D12Resource *>(v.buffer.buffer.handle);
            g.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            g.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            g.desc.Buffer.FirstElement = v.buffer.offset / 4;
            g.desc.Buffer.NumElements = 1;
            g.desc.Buffer.StructureByteStride = 4;
        }
    }
    if (!g_inputs[INPUT_EXPOSURE].copy && !g_inputs[INPUT_EXPOSURE].create)
        log_once("the exposure buffer (s1 t0) was not found. Exposure changes between frames are not corrected", false);
    if (width == 0 || height == 0 || width > 16384 || height > 16384)
    {
        log_once("the depth buffer's size is not known");
        return false;
    }
    // The patched lighting reads our texture with its albedo uv. So both must have one size.
    if (albedo_w != width || albedo_h != height)
    {
        char text[160];
        snprintf(text, sizeof(text), "the albedo (%ux%u) and the depth buffer (%ux%u) differ in size: our texture is "
                 "read at shifted pixels", albedo_w, albedo_h, width, height);
        log_once(text);
    }
    // The game's motion vectors, when its AO history pass ran this frame or the last with a target of G-buffer
    // size and a format we read.
    g_inputs[INPUT_MOTION] = {};
    if (ID3D12Resource *m = reinterpret_cast<ID3D12Resource *>(g_motion_res.load());
        m != nullptr && g_present.load() - g_motion_seen.load() <= 1)
    {
        const D3D12_RESOURCE_DESC d = m->GetDesc();
        const DXGI_FORMAT f = d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM
                              : d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                                          : d.Format;
        const bool known = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
                           f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_UNORM;
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == width && d.Height == height && known)
        {
            game_input &g = g_inputs[INPUT_MOTION];
            g.create = true;
            g.res = m;
            g.desc.Format = f;
            g.desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            g.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            g.desc.Texture2D.MipLevels = 1;
            uint32_t state = 0;
            if (ls.state_of(reinterpret_cast<uint64_t>(m), state))
                inputs.push_back({m, state});
        }
        else
            log_once("the game's motion vector target is not the G-buffer's size or a format we read. Camera motion only");
    }
    else
        log_once("the game's motion vectors were not seen this frame (AO history pass). Camera motion only", false);
    // The game's sun shadow mask the lighting reads (s2 t3). The shadows skip the pixels where it is 0. Used only at
    // the G-buffer's size. Without it the shadows run on every pixel.
    g_inputs[INPUT_AO] = {};
    if (const where &w = l.inputs[INPUT_AO]; w.table && w.param >= 0 && uint32_t(w.param) < root.param_count &&
                                             root.params[w.param].kind == scene_state::root_kind::table)
    {
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({root.params[w.param].table}, 0, 0, &heap, &base);
        ID3D12Resource *res = resource_of_slot(heap, base + w.offset);
        const D3D12_RESOURCE_DESC d = res != nullptr ? res->GetDesc() : D3D12_RESOURCE_DESC{};
        if (res != nullptr && d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == width && d.Height == height)
        {
            // In a write state it is left out. The run must not fail for it.
            uint32_t state = 0;
            const bool known = ls.state_of(reinterpret_cast<uint64_t>(res), state);
            if (known && (state & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_RENDER_TARGET |
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST)) != 0)
                log_once("the lighting's shadow mask (s2 t3) is in a write state at the lighting. Shadows run on every "
                         "pixel", false);
            else
            {
                g_inputs[INPUT_AO].copy = true;
                g_inputs[INPUT_AO].source = game_slot(heap, base + w.offset);
                if (known)
                    inputs.push_back({res, state});
            }
        }
        else
            log_once("the lighting's shadow mask (s2 t3) is not a texture of the G-buffer's size. Shadows run on every "
                     "pixel", false);
    }

    // Shared textures.
    bool fresh = false;
    fresh |= make_texture(g_depth[0], DXGI_FORMAT_R32_FLOAT, width, height, 2, false);
    fresh |= make_texture(g_depth[1], DXGI_FORMAT_R32_FLOAT, width, height, 2, false);
    fresh |= make_texture(g_normals, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, 1, false);
    fresh |= make_texture(g_motion, DXGI_FORMAT_R16G16_FLOAT, width, height, 1, false);
    for (texture &g : g_gloss)
    {
        g.uav_home = true;
        make_texture(g, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, 1, false);
    }
    const uint32_t mips = mip_count(width, height);
    fresh |= make_texture(g_pyramid, DXGI_FORMAT_R32_FLOAT, width, height, mips, false);
    if (g_broken)
        return false;
    if (fresh)
        g_first = true;

    // Game inputs readable from compute for the batch.
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    for (const readable_input &r : inputs)
        if ((r.before & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0)
        {
            if ((r.before & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_RENDER_TARGET |
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST)) != 0)
            {
                log_once("a G-buffer texture is in a write state at the lighting");
                return false;
            }
            const auto s = D3D12_RESOURCE_STATES(r.before);
            to.push_back(transition(r.res, s, s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            back.push_back(transition(r.res, s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s));
        }
    if (!to.empty())
        list->ResourceBarrier(UINT(to.size()), to.data());
    use_our_heap(list, ls);

    frame f;
    f.list = list;
    f.run = g_runs;
    f.width = width;
    f.height = height;
    f.pyramid_mips = mips;
    f.flags = (g_first ? FLAG_FIRST : 0) |
              (g_inputs[INPUT_EXPOSURE].copy || g_inputs[INPUT_EXPOSURE].create ? FLAG_EXPOSURE : 0) |
              (g_captured ? FLAG_CAPTURE : 0) | (g_inputs[INPUT_MOTION].create ? FLAG_MOTION : 0) |
              (g_gloss_state.load() == 1 && !g_first ? FLAG_GLOSS : 0);
    texture &gloss_before = g_gloss[(g_runs + 1) & 1];
    g_gloss_now = &g_gloss[g_runs & 1];
    texture &depth_now = g_depth[g_runs & 1], &depth_before = g_depth[(g_runs + 1) & 1];
    const uint32_t gx = (width + 7) / 8, gy = (height + 7) / 8;

    uint32_t c[16] = {};
    c[8] = uint32_t(g_runs);
    c[9] = f.flags;
    memcpy(&c[4], &CUT_METERS, 4);
    dispatch(f, pipeline(CSSetup, sizeof(CSSetup)), {view::from(INPUT_EXPOSURE)}, {view::cam()}, c, 1, 1);
    c[0] = width;
    c[1] = height;
    dispatch(f, pipeline(CSPrepare, sizeof(CSPrepare)),
             {view::from(INPUT_DEPTH), view::from(INPUT_NORMAL), view::from(INPUT_MATERIAL), view::from(INPUT_ALBEDO),
              view::from(INPUT_MOTION)},
             {view::of(depth_now, 0), view::of(g_normals, 0), view::of(g_pyramid, 0), view::of(g_motion, 0),
              view::of(gloss_before, 0), view::of(*g_gloss_now, 0)},
             c, gx, gy);
    c[2] = std::max(width / 2, 1u);
    c[3] = std::max(height / 2, 1u);
    dispatch(f, pipeline(CSDepthHalf, sizeof(CSDepthHalf)), {}, {view::of(depth_now, 0), view::of(depth_now, 1)}, c,
             (c[2] + 7) / 8, (c[3] + 7) / 8);
    uint32_t w = width, h = height;
    for (uint32_t m = 1; m < mips; ++m)
    {
        const uint32_t nw = std::max(w / 2, 1u), nh = std::max(h / 2, 1u);
        uint32_t p[16] = {w, h, nw, nh};
        p[8] = c[8];
        p[9] = c[9];
        dispatch(f, pipeline(CSPyramidDown, sizeof(CSPyramidDown)), {},
                 {view::of(g_pyramid, int(m - 1)), view::of(g_pyramid, int(m))}, p, (nw + 7) / 8, (nh + 7) / 8);
        w = nw;
        h = nh;
    }
    const shared_set s = {&depth_now, &depth_before, &g_normals, &g_pyramid, &g_capture, &g_motion, &gloss_before};
    for (pass_fn fn : g_passes)
        fn(f, s);
    end_batch(list);
    if (!back.empty())
        list->ResourceBarrier(UINT(back.size()), back.data());
    g_retire.mark(list, g_present.load());
    restore(cmd, list, ls.current, false);
    g_first = false;
    ++g_runs;
    return !g_broken;
}

// The lighting target into the capture, after the frame's scene lighting on this list.
void capture(command_list *cmd, list_state &ls)
{
    ls.lit = false;
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    auto *target = reinterpret_cast<ID3D12Resource *>(ls.lit_target);
    if (list == nullptr || target == nullptr || g_root == nullptr || g_broken)
        return;
    const D3D12_RESOURCE_DESC d = target->GetDesc();
    const DXGI_FORMAT format = readable(d.Format);
    if (format == DXGI_FORMAT_UNKNOWN || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1)
    {
        log_once("the lighting target's format can't be read for the capture");
        return;
    }
    uint32_t state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ls.state_of(ls.lit_target, state);
    if ((state & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST |
                  D3D12_RESOURCE_STATE_DEPTH_WRITE)) != 0)
    {
        log_once("the lighting target is being written at the capture point");
        return;
    }
    const uint32_t w = uint32_t(d.Width), h = d.Height, mips = std::min(mip_count(w, h), 6u);
    if (make_texture(g_capture, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, mips, false))
        g_captured = false;
    if (g_broken)
        return;

    const auto s = D3D12_RESOURCE_STATES(state);
    const bool move = (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    const auto readable_state =
        (state & (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE)) != 0
            ? s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (move)
    {
        const D3D12_RESOURCE_BARRIER b = transition(target, s, readable_state);
        list->ResourceBarrier(1, &b);
    }
    // The target goes in the depth input's place for this batch.
    game_input lit;
    lit.create = true;
    lit.res = target;
    lit.desc.Format = format;
    lit.desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    lit.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    lit.desc.Texture2D.MipLevels = 1;
    const game_input saved = g_inputs[INPUT_DEPTH];
    g_inputs[INPUT_DEPTH] = lit;
    use_our_heap(list, ls);

    frame f;
    f.list = list;
    f.width = w;
    f.height = h;
    uint32_t c[16] = {w, h};
    // CSCapture writes ColourTarget at u1. In scene.hlsl u0 is the mip source of CSCaptureDown. Bound at u0 the
    // capture stays all zero.
    dispatch(f, pipeline(CSCapture, sizeof(CSCapture)), {view::from(INPUT_DEPTH)}, {view(), view::of(g_capture, 0)}, c,
             (w + 7) / 8, (h + 7) / 8);
    uint32_t mw = w, mh = h;
    for (uint32_t m = 1; m < mips; ++m)
    {
        const uint32_t nw = std::max(mw / 2, 1u), nh = std::max(mh / 2, 1u);
        uint32_t p[16] = {mw, mh, nw, nh};
        dispatch(f, pipeline(CSCaptureDown, sizeof(CSCaptureDown)), {},
                 {view::of(g_capture, int(m - 1)), view::of(g_capture, int(m))}, p, (nw + 7) / 8, (nh + 7) / 8);
        mw = nw;
        mh = nh;
    }
    end_batch(list);
    g_retire.mark(list, g_present.load());
    g_inputs[INPUT_DEPTH] = saved;
    if (move)
    {
        const D3D12_RESOURCE_BARRIER b = transition(target, readable_state, s);
        list->ResourceBarrier(1, &b);
    }
    restore(cmd, list, ls.current, false);
    put_game_heaps(cmd, ls);
    g_captured = !g_broken;
}

// This frame's copies of the lighting's tables in our heap, by game table and parameter. Many lighting draws in a
// frame share tables.
struct table_copy
{
    uint64_t game;
    uint32_t param;
    D3D12_GPU_DESCRIPTOR_HANDLE ours;
};
std::vector<table_copy> g_copies;
uint64_t g_copies_frame = UINT64_MAX;

// Copies every CBV/SRV/UAV table of the lighting draw to our heap, with our textures at t14 and t15 of space 2.
// Then sets our heap and points every table parameter at our copy. Sampler tables stay as the game had them.
bool use_our_tables(command_list *cmd, list_state &ls, const scene_state::root_state &root, const lighting_layout &l)
{
    const uint64_t now = g_present.load();
    if (g_copies_frame != now)
    {
        g_copies.clear();
        g_copies_frame = now;
    }
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> handles(l.tables.size());
    for (size_t k = 0; k < l.tables.size(); ++k)
    {
        const table_param &t = l.tables[k];
        if (t.param >= root.param_count || root.params[t.param].kind != scene_state::root_kind::table)
        {
            log_once("a table of the lighting is not set at its draw. Those draws keep the game's lighting");
            return false;
        }
        const uint64_t game = root.params[t.param].table;
        handles[k] = {game};
        if (t.sampler)
            continue;
        const auto it = std::find_if(g_copies.begin(), g_copies.end(),
                                     [&](const table_copy &c) { return c.game == game && c.param == t.param; });
        if (it != g_copies.end())
        {
            handles[k] = it->ours;
            continue;
        }
        span ours;
        if (!allocate(t.size, ours))
            return false;
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({game}, 0, 0, &heap, &base);
        for (uint32_t slot = 0; slot < t.size; ++slot)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE at = ours.cpu_at(slot);
            if (long(t.param) == l.space2 && long(slot) == l.slot_gloss && g_gloss_state.load() == 1 &&
                g_gloss_now != nullptr && g_gloss_now->res != nullptr)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
                d.Format = g_gloss_now->format;
                d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                g_native->CreateUnorderedAccessView(g_gloss_now->res, nullptr, &d, at);
            }
            else if (long(t.param) == l.space2 &&
                     (slot == l.slot14 || slot == l.slot15 || long(slot) == l.slot12 || long(slot) == l.slot_sss ||
                      long(slot) == l.slot_dir))
            {
                const texture *tex = g_outputs[slot == l.slot14              ? 0
                                               : slot == l.slot15            ? 1
                                               : long(slot) == l.slot12      ? 2
                                               : long(slot) == l.slot_sss    ? 3
                                                                             : 4];
                if (tex != nullptr && tex->res != nullptr)
                    texture_srv(*tex, -1, at);
                else
                    null_srv(at);
            }
            else
                g_native->CopyDescriptorsSimple(1, at, game_slot(heap, base + slot),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        handles[k] = ours.gpu;
        g_copies.push_back({game, t.param, ours.gpu});
    }
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    use_our_heap(list, ls);
    for (size_t k = 0; k < l.tables.size(); ++k)
        list->SetGraphicsRootDescriptorTable(l.tables[k].param, handles[k]);
    return true;
}

// The game's CBV/SRV/UAV and sampler heaps, as the graphics and compute tables bound on this list show them.
// With no sampler table bound anywhere on the list the game is taken to use static samplers only. Logged once.
void learn_game_heaps(command_list *cmd, list_state &ls)
{
    ID3D12DescriptorHeap *found[2] = {};
    for (int point = 0; point < 2; ++point)
    {
        const scene_state::root_state *root = scene_state::root_of(cmd, point == 1);
        if (root == nullptr || root->layout == 0)
            continue;
        for (uint32_t i = 0; i < root->param_count; ++i)
        {
            if (root->params[i].kind != scene_state::root_kind::table || root->params[i].table == 0)
                continue;
            descriptor_heap heap = {0};
            uint32_t base = 0;
            g_device->get_descriptor_heap_offset({root->params[i].table}, 0, 0, &heap, &base);
            auto *h = reinterpret_cast<ID3D12DescriptorHeap *>(heap.handle);
            if (h == nullptr)
                continue;
            const bool sampler = h->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            if (found[sampler ? 1 : 0] == nullptr)
                found[sampler ? 1 : 0] = h;
        }
    }
    if (found[1] == nullptr)
        log_once("no sampler table is bound on the lighting's list. Only the game's view heap is put back after our "
                 "draws",
                 false);
    ls.game_heap_count = 0;
    for (ID3D12DescriptorHeap *h : found)
        if (h != nullptr)
            ls.game_heaps[ls.game_heap_count++] = h;
}

// ---------------------------------------------------------------- events

void on_init_device(device *dev)
{
    if (dev->get_api() != device_api::d3d12 || g_native != nullptr)
        return;
    g_device = dev;
    g_native = reinterpret_cast<ID3D12Device *>(dev->get_native());
}

void on_destroy_device(device *dev)
{
    if (dev != g_device)
        return;
    g_broken = true; // our objects belonged to it
    g_device = nullptr;
}

void unbind_ours(command_list *cmd, list_state &ls)
{
    put_game_heaps(cmd, ls);
    if (!ls.ssr_bound)
        return;
    ls.ssr_bound = false;
    ls.current = ls.fallback;
    reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())
        ->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(ls.fallback));
}

std::atomic<bool> g_wpyr_on{false}, g_wenv_on{false};
std::atomic<uint32_t> g_route_gen{0}; // counts route switches. A list's wpyr from an older count is stale.

void on_bind_pipeline(command_list *cmd, pipeline_stage stages, reshade::api::pipeline pipe)
{
    // The count before the switch: a switch in between leaves a stale count, never a stale value marked current.
    const uint32_t route_gen = g_route_gen.load();
    const bool wpyr = g_wpyr_on.load(), wenv = g_wenv_on.load(), on = g_on.load(std::memory_order_relaxed);
    if (!on && !wpyr && !wenv)
        return;
    list_state &ls = state_of(cmd);
    if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::pixel_shader)) != 0)
    {
        ls.wpyr = wpyr ? ssr_trace_pyramid(pipe.handle, &ls.wpyr_plain) : 0;
        if (ls.wpyr == 0)
            ls.wpyr_plain = 0;
        else if (ls.wpyr_plain == 0)
            ls.wpyr_plain = pipe.handle; // the game's own was set
        ls.wpyr_bound = false;
        ls.wenv_resolve = wenv && wpyr ? ssr_resolve_bound(pipe.handle) : 0;
        ls.route_gen = route_gen;
    }
    if (!on)
        return;
    ls.current = pipe.handle;
    ls.ssr_bound = false;
    uint64_t ssr = 0, fallback = 0, hash = 0;
    const char *missing = nullptr;
    if (pipe.handle != 0 && light_ssr_pipelines(pipe.handle, &ssr, &fallback, &hash, &missing))
    {
        ls.lighting = pipe.handle;
        ls.lighting_hash = hash;
        ls.missing = missing;
        ls.ssr = ssr;
        ls.fallback = fallback;
        ls.current = fallback; // light.cpp has bound it already
    }
    else
        ls.lighting = 0;
}

std::mutex g_record_lock; // our passes and our textures are recorded by one list at a time

void lighting_draw(command_list *cmd, list_state &ls)
{
    const scene_state::root_state *root = scene_state::root_of(cmd, false);
    const scene_state::targets *targets = scene_state::targets_of(cmd);
    if (root == nullptr || root->layout == 0)
        return;
    if (targets != nullptr && targets->count != 0 && targets->rtv[0].handle != 0)
    {
        ls.lit = true;
        ls.lit_target = g_device->get_resource_from_view(targets->rtv[0]).handle;
        ls.set_state(ls.lit_target, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (g_broken)
    {
        unbind_ours(cmd, ls);
        return;
    }
    const lighting_layout l = analyze(root->layout);
    if (!l.ok)
    {
        log_once(l.why != nullptr ? l.why : "the lighting's layout is not as expected");
        unbind_ours(cmd, ls);
        return;
    }
    if (!ls.ours_bound)
        learn_game_heaps(cmd, ls);
    // The gloss export needs u0 in the space-2 table. The patched copies declare it.
    if (g_gloss_state.load() == 0)
    {
        if (l.slot_gloss >= 0)
        {
            g_gloss_state = 1;
            light_set_ssr2_gloss(true);
            log_once("the lighting's space-2 table has u0: the SSR copies export the game's final gloss", false);
        }
        else
        {
            g_gloss_state = -1;
            log_once("the lighting's space-2 table has no u0: no gloss export. Roughness from t8.y, every lit pixel "
                     "reflects");
        }
    }
    if (ls.ssr == 0)
    {
        // The copy may have been made since the pipeline was bound.
        uint64_t ssr = 0, fallback = 0, hash = 0;
        const char *missing = nullptr;
        if (light_ssr_pipelines(ls.lighting, &ssr, &fallback, &hash, &missing))
        {
            ls.ssr = ssr;
            ls.missing = missing;
        }
    }
    if (ls.game_heap_count == 0 || ls.game_heaps[0]->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
    {
        log_once("the game's view heap is not known at the lighting");
        unbind_ours(cmd, ls);
        return;
    }
    const uint64_t now = g_present.load();
    if (g_tried_on.load() != now)
    {
        g_tried_on = now; // one try a frame
        if (run(cmd, ls, *root, l))
            g_ran_on = now;
    }
    if (g_ran_on.load() == now && ls.ssr != 0 && use_our_tables(cmd, ls, *root, l))
    {
        if (!ls.ssr_bound || ls.current != ls.ssr)
            reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())
                ->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(ls.ssr));
        ls.ssr_bound = true;
        ls.current = ls.ssr;
        return;
    }
    unbind_ours(cmd, ls);
}

// ---------------------------------------------------------------- the water trace's pyramid, under g_record_lock

const uint32_t WRITE_STATES = D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_RENDER_TARGET |
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST |
                              D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_RESOLVE_DEST;

// The resource and the game's view format at an SRV register of the bound graphics root signature.
bool game_srv(const scene_state::root_state &root, const std::vector<param_rec> &params, uint32_t space, uint32_t reg,
              ID3D12Resource *&res, DXGI_FORMAT &format)
{
    const where w = find_srv(params, space, reg);
    if (!w.table || w.param < 0 || uint32_t(w.param) >= root.param_count ||
        root.params[w.param].kind != scene_state::root_kind::table)
        return false;
    descriptor_heap heap = {0};
    uint32_t base = 0;
    g_device->get_descriptor_heap_offset({root.params[w.param].table}, 0, 0, &heap, &base);
    const descriptor_tracker *tracker = descriptor_tracker::of(g_device);
    const resource_view v = tracker != nullptr ? tracker->view(heap, base + w.offset) : resource_view{0};
    if (v.handle == 0)
        return false;
    res = reinterpret_cast<ID3D12Resource *>(g_device->get_resource_from_view(v).handle);
    format = DXGI_FORMAT(g_device->get_resource_view_desc(v).format);
    return res != nullptr;
}

// R16G16_FLOAT, every mip, T4's size. Mip 0 holds (s, s or -inf), mip k the (min, max) of the hittable depths under
// each cell (shaders/wpyr.hlsl).
texture g_wpyr;

// The view tables of a water trace's root signature and where T4 is in them. Cached per layout.
struct wpyr_layout
{
    const char *why = nullptr;
    where t4;
    std::vector<table_param> tables;
};
std::unordered_map<uint64_t, wpyr_layout> g_wpyr_layouts;

wpyr_layout wpyr_analyze(uint64_t layout)
{
    const auto it = g_wpyr_layouts.find(layout);
    if (it != g_wpyr_layouts.end())
        return it->second;
    wpyr_layout l;
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto p = g_layouts.find(layout);
        if (p != g_layouts.end())
            params = p->second;
    }
    l.t4 = find_srv(params, 4, 3);
    bool unbounded = false, mixed = false;
    uint32_t size = 0;
    for (size_t i = 0; i < params.size(); ++i)
    {
        const param_rec &p = params[i];
        if (!p.table)
            continue;
        table_param tp;
        tp.param = uint32_t(i);
        int samplers = 0;
        for (const range_rec &r : p.ranges)
        {
            if (r.count == UINT32_MAX)
                unbounded = true;
            else
                tp.size = std::max(tp.size, r.offset + r.count);
            samplers += r.type == descriptor_type::sampler;
        }
        tp.sampler = samplers != 0;
        mixed |= samplers != 0 && size_t(samplers) != p.ranges.size();
        if (!tp.sampler)
            size += tp.size;
        l.tables.push_back(tp);
    }
    if (params.empty())
        l.why = "the trace's root signature was not seen";
    else if (!l.t4.table)
        l.why = "the trace's T4 (s4 t3) is not in a descriptor table";
    else if (unbounded || mixed)
        l.why = "a table of the trace is unbounded or mixes samplers with views";
    else if (size > 2048)
        l.why = "the trace's tables are too large to copy";
    g_wpyr_layouts[layout] = l;
    return l;
}

// False when the trace's point sampler S1 (s0 space 99) is a static sampler that does not clamp. The skip's texel
// boxes assume clamp. A sampler that is not static is taken to clamp.
bool wpyr_sampler_ok(uint64_t layout)
{
    std::shared_lock lock(g_layouts_lock);
    const auto it = g_static_samplers.find(layout);
    if (it != g_static_samplers.end())
        for (const static_sampler &s : it->second)
            if (s.reg == 0 && s.space == 99)
                return s.u == texture_address_mode::clamp && s.v == texture_address_mode::clamp;
    return true;
}

// Builds the pyramid and binds it with the pyramid copy. nullptr when done, else why not. Nothing of ours is then left
// on the list but what put_game_heaps undoes.
const char *wpyr_bind(command_list *cmd, list_state &ls)
{
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (list == nullptr || g_native == nullptr || g_device == nullptr || g_broken)
        return "the scene hook is off after an error";
    if (!make_objects())
        return "our heap, root signature or camera block could not be made";
    const scene_state::root_state *root = scene_state::root_of(cmd, false);
    if (root == nullptr || root->layout == 0)
        return "the trace's root signature is not set at its draw";
    const wpyr_layout l = wpyr_analyze(root->layout);
    if (l.why != nullptr)
        return l.why;
    if (!wpyr_sampler_ok(root->layout))
        return "the trace's point sampler S1 does not clamp";
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto it = g_layouts.find(root->layout);
        if (it != g_layouts.end())
            params = it->second;
    }
    ID3D12Resource *t4 = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    if (!game_srv(*root, params, 4, 3, t4, format))
        return "the trace's T4 view was not found";
    const D3D12_RESOURCE_DESC d = t4->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
        format != DXGI_FORMAT_R16_FLOAT)
        return "the trace's T4 is not a plain R16_FLOAT 2D texture";
    uint32_t state = 0;
    if (!ls.state_of(reinterpret_cast<uint64_t>(t4), state))
        return "the state of the trace's T4 is not known on its list";
    if ((state & WRITE_STATES) != 0)
        return "the trace's T4 is in a write state at the trace";
    for (const table_param &t : l.tables)
        if (t.param >= root->param_count || root->params[t.param].kind != scene_state::root_kind::table)
            return "a table of the trace is not set at its draw";
    const uint32_t w = uint32_t(d.Width), h = d.Height, mips = mip_count(w, h);
    make_texture(g_wpyr, DXGI_FORMAT_R16G16_FLOAT, w, h, mips, true);
    if (g_broken || g_wpyr.res == nullptr)
        return "our pyramid texture could not be made";

    // Our heap with the game's sampler heap. T4 readable from compute for the build.
    if (!ls.ours_bound)
        learn_game_heaps(cmd, ls);
    if (ls.game_heap_count == 0 || ls.game_heaps[0]->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        return "the game's view heap is not known at the trace";
    // The trace's tables in our heap, T4's slot with the pyramid (every mip). Made before anything is recorded.
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> handles(l.tables.size());
    for (size_t k = 0; k < l.tables.size(); ++k)
    {
        const table_param &t = l.tables[k];
        const uint64_t game = root->params[t.param].table;
        handles[k] = {game};
        if (t.sampler)
            continue;
        span copy;
        if (!allocate(t.size, copy))
            return "our heap's slice for this frame is full";
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({game}, 0, 0, &heap, &base);
        for (uint32_t slot = 0; slot < t.size; ++slot)
            if (long(t.param) == l.t4.param && slot == l.t4.offset)
                texture_srv(g_wpyr, -1, copy.cpu_at(slot));
            else
                g_native->CopyDescriptorsSimple(1, copy.cpu_at(slot), game_slot(heap, base + slot),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        handles[k] = copy.gpu;
    }
    const auto s = D3D12_RESOURCE_STATES(state);
    const bool move = (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    if (move)
    {
        const D3D12_RESOURCE_BARRIER b = transition(t4, s, s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &b);
    }
    game_input in;
    in.create = true;
    in.res = t4;
    in.desc.Format = DXGI_FORMAT_R16_FLOAT;
    in.desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    in.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    in.desc.Texture2D.MipLevels = 1;
    const game_input saved = g_inputs[INPUT_DEPTH];
    g_inputs[INPUT_DEPTH] = in;
    use_our_heap(list, ls);
    frame f;
    f.list = list;
    f.width = w;
    f.height = h;
    const uint32_t c0[16] = {w, h};
    bool built = dispatch(f, pipeline(CSWaterHiZ0, sizeof(CSWaterHiZ0)), {view::from(INPUT_DEPTH)},
                          {view(), view::of(g_wpyr, 0)}, c0, (w + 7) / 8, (h + 7) / 8);
    uint32_t mw = w, mh = h;
    for (uint32_t m = 1; m < mips && built; ++m)
    {
        const uint32_t nw = std::max(mw / 2, 1u), nh = std::max(mh / 2, 1u);
        const uint32_t c[16] = {mw, mh, nw, nh, 0, 0, 0, 0, 0, 0, m == 1 ? 1u : 0u};
        built = dispatch(f, pipeline(CSWaterHiZDown, sizeof(CSWaterHiZDown)), {},
                         {view::of(g_wpyr, int(m - 1)), view::of(g_wpyr, int(m))}, c, (nw + 7) / 8, (nh + 7) / 8);
        mw = nw;
        mh = nh;
    }
    end_batch(list);
    g_retire.mark(list, g_present.load());
    g_inputs[INPUT_DEPTH] = saved;
    if (move)
    {
        const D3D12_RESOURCE_BARRIER b = transition(t4, s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s);
        list->ResourceBarrier(1, &b);
    }
    // A pyramid not built in full this frame: the plain copy and the game's compute state back. The game's tables come
    // back with its heaps (wpyr_draw).
    if (!built || g_broken)
    {
        restore(cmd, list, ls.wpyr_plain, false);
        ls.wpyr_bound = false;
        return "the pyramid could not be built this frame (our heap's slice is full or a pass failed)";
    }
    // The game's compute state back (its tables come back with its heaps after the draw), the pyramid copy and our
    // tables for the trace.
    restore(cmd, list, ls.wpyr, false);
    for (size_t k = 0; k < l.tables.size(); ++k)
        list->SetGraphicsRootDescriptorTable(l.tables[k].param, handles[k]);
    return nullptr;
}

void wpyr_draw(command_list *cmd, list_state &ls)
{
    const char *why = wpyr_bind(cmd, ls);
    if (why == nullptr)
    {
        ls.wpyr_bound = true;
        return;
    }
    log_once(std::string("water pyramid: ") + why + ". Those draws keep the plain copy");
    put_game_heaps(cmd, ls);
    if (ls.wpyr_bound && ls.wpyr_plain != 0)
        reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())
            ->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(ls.wpyr_plain));
    ls.wpyr_bound = false;
}

// ---------------------------------------------------------------- water's environment fallback, under g_record_lock
// The map of what the screen showed (ping-pong), the trace's rays and intensity and the trace's constants are made
// and filled at the trace draw (wenv_draw). The fill at the resolve reads them (wenv_fill).

texture g_wenv_map[2], g_wenv_dist[2], g_wenv_state[2], g_wenv_ray, g_wenv_rayi, g_wenv_rows;
texture g_wenv_color; // our copy of the trace's o0 for the resolve, filled where the map applies
int g_wenv_cur = 0;
uint64_t g_wenv_frame = 0, g_wenv_gather_frame = 0, g_wenv_gathers = 0; // present count + 1 of the last pass / gather
std::atomic<float> g_wenv_strength{0.0f}, g_wenv_smoothing{-1.0f}, g_wenv_dsmooth{-1.0f}, g_wenv_detail{0.01f};
std::atomic<bool> g_wenv_views{false}; // the past views too (Environment fallback 2)
// The map is centered at an anchor and ages by time. 4096 x 512 with the rows warped toward 10 degrees of latitude
// (strength 8). Most texels sit near the horizon, where water reflections look.
const uint32_t WENV_W = 4096, WENV_H = 512;
const float WENV_WARP = 8.0f, WENV_WARP_CENTER = 10.0f * 0.0174532925f;
const float WENV_TOLERANCE = 0.15f;         // the ray point within 15% of the stored surface distance
const float WENV_LEAST = 0.25f;             // least coverage that counts as a surface
const float WENV_FULL = 0.75f;              // coverage that counts as full confidence
const uint32_t WENV_BISECT = 6;             // bisections of the march
// The fallback's timing. Set from the window (wenv_life, wenv_tune) and from two hidden ini keys (water_tune_set).
struct water_tune
{
    std::atomic<float> half_life{60.0f};  // seconds for half the coverage of a direction off screen (memory)
    std::atomic<float> replace_color{0.5f}, replace_dist{0.25f}; // a revisit differing more replaces (L1, distance)
    std::atomic<float> blend{0.5f};       // a new on-screen value against the old one
    std::atomic<float> gap{10.0f};        // seconds without a gather that restart the map and the views
    std::atomic<float> recenter{0.0f};    // meters from the anchor that re-center the map (0: only a still camera)
    std::atomic<float> mv_angle{10.0f}, mv_dist{1.0f}; // a view joins when it differs by more (degrees, meters)
    std::atomic<float> mv_age_full{15.0f}, mv_age_fade{30.0f}; // seconds at full weight, then the fade (lifetime)
} g_tune;
const float WENV_RESET = 25.0f;             // meters from the anchor that start the map again at the camera
const float WENV_TAP_TOL = 3.14159265f / 1024.0f; // an anchored tap within one map texel of its direction
std::chrono::steady_clock::time_point g_wenv_last_gather{};
std::atomic<bool> g_wenv_restart{false};    // switched on again: what the map and the views hold is from before
// Multi-view (wmv.hlsl): a ring of MV_N past views at half the trace size plus this frame's view (slot MV_N). Also
// the views' constants and the resolve's input made from the fill's result. On wherever the environment fallback runs.
texture g_mv_color, g_mv_dist, g_mv_meta, g_wenv_mv;
uint64_t g_mv_frame = 0;           // present count + 1 of the last capture
uint32_t g_mv_hw = 0, g_mv_hh = 0; // the half size the atlas was made for
const uint32_t MV_N = 6;           // ring slots (wmv.hlsl MV_MAX_N is the most)
static_assert(MV_N <= 6, "wmv.hlsl sizes its pick arrays MV_MAX_N = 6");
const float MV_RATIO = 1.5f;       // views whose color scale differs by more (ratio) are dropped
const float MV_CLEAR = 25.0f;      // meters from the newest view that clear the ring (teleport, load, cut)
const float MV_CUT = 5.0f;         // a camera move since the previous traced frame (consecutive) that counts as a cut
const uint32_t MV_STEPS = 64;      // march steps per missed texel: a quarter linear to 2 m, the rest log
const float MV_VIEWS = 1.0f;       // the most views tested a texel (the one that sees most of the ray)
static_assert(MV_VIEWS <= 1.0f, "wmv.hlsl MV_PICK: CSMVFill keeps one view's state in registers");
const float MV_THICK = 0.3f, MV_THICK_PER = 0.03f; // accepted depth behind a stored surface: m + share of its distance
const uint32_t MV_TILE = 16;       // wmv.hlsl MV_TILE: the tile minimums' size and the capture's group
const uint32_t MV_ATLAS_MAX = 16384; // wmv.hlsl MV_ATLAS_MAX: slots wrap to more rows past this width
// CSMVFill: frustum intervals, tile minimums and the sample jump (wmv.hlsl P2.x 32 / 64 / 512), all exact (WARP:
// output byte-equal to the plain march); 1024: the views ranked by how much of the ray each sees.
const uint32_t MV_FILL_FLAGS = 1632u;

// The atlas for n slots of w x h: MV_ATLAS_MAX / w slots a row (wmv.hlsl mv_slot).
std::pair<uint32_t, uint32_t> mv_atlas_size(uint32_t w, uint32_t h, uint32_t n)
{
    const uint32_t cols = std::max(MV_ATLAS_MAX / std::max(w, 1u), 1u), rows = (n + cols - 1) / cols;
    return {w * std::min(n, cols), h * rows};
}
const std::chrono::steady_clock::time_point g_mv_start = std::chrono::steady_clock::now();
bool g_mv_clear = true;

float mv_seconds()
{
    return std::chrono::duration<float>(std::chrono::steady_clock::now() - g_mv_start).count();
}
// The rows buffer (4 KB): the trace's constants at 0, the map's state (its center) at byte 1536 (element 96). The fill
// reads the state there. The dispatch binds 7 SRVs (t7 is the camera block). So a state texture at t7 would never be
// bound.
const uint32_t WENV_ROWS_BYTES = 4096, WENV_STATE_AT = 1536;
static_assert(2048 + 256 * (MV_N + 2) <= WENV_ROWS_BYTES, "the views' meta (byte 2048) must fit in the rows buffer");
static_assert(WENV_STATE_AT + 16 <= 2048, "the map state must not overlap the views' meta");
const uint32_t WATER_CB1_ROWS = 77, WATER_CB2_ROWS = 17; // the trace's constants: CB1 rows 0..76, then CB2 rows 0..16

// A game resource's first subresource readable as a copy source on this list: the barrier there and back (none when it
// already is). False when its state is not known on this list or is a write state.
bool copy_source(list_state &ls, ID3D12Resource *src, std::vector<D3D12_RESOURCE_BARRIER> &to,
                 std::vector<D3D12_RESOURCE_BARRIER> &back)
{
    D3D12_HEAP_PROPERTIES props = {};
    D3D12_HEAP_FLAGS flags = D3D12_HEAP_FLAG_NONE;
    if (SUCCEEDED(src->GetHeapProperties(&props, &flags)) && props.Type == D3D12_HEAP_TYPE_UPLOAD)
        return true; // always in the generic read state
    uint32_t state = 0;
    if (!ls.state_of(reinterpret_cast<uint64_t>(src), state) || (state & WRITE_STATES) != 0)
        return false;
    if ((state & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0)
    {
        const auto s = D3D12_RESOURCE_STATES(state);
        D3D12_RESOURCE_BARRIER b = transition(src, s, s | D3D12_RESOURCE_STATE_COPY_SOURCE);
        b.Transition.Subresource = 0;
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    return true;
}

// The buffer behind a constant buffer register (root descriptor or table) of the bound graphics root signature.
bool game_cb(const scene_state::root_state &root, const std::vector<param_rec> &params, uint32_t space, uint32_t reg,
             ID3D12Resource *&res, uint64_t &offset, uint64_t &size)
{
    for (size_t i = 0; i < params.size() && i < root.param_count; ++i)
    {
        const param_rec &p = params[i];
        const scene_state::root_value &v = root.params[i];
        if (!p.table && p.type == descriptor_type::constant_buffer && p.reg == reg && p.space == space)
        {
            if (v.kind != scene_state::root_kind::buffer || v.buffer.buffer.handle == 0)
                return false;
            res = reinterpret_cast<ID3D12Resource *>(v.buffer.buffer.handle);
            offset = v.buffer.offset;
            size = v.buffer.size;
            return true;
        }
        for (const range_rec &r : p.ranges)
            if (p.table && r.type == descriptor_type::constant_buffer && r.space == space && reg >= r.reg &&
                (r.count == UINT32_MAX || reg - r.reg < r.count))
            {
                if (v.kind != scene_state::root_kind::table)
                    return false;
                descriptor_heap heap = {0};
                uint32_t base = 0;
                g_device->get_descriptor_heap_offset({v.table}, 0, 0, &heap, &base);
                const descriptor_tracker *tracker = descriptor_tracker::of(g_device);
                const buffer_range b =
                    tracker != nullptr ? tracker->buffer(heap, base + r.offset + (reg - r.reg)) : buffer_range{};
                if (b.buffer.handle == 0)
                    return false;
                res = reinterpret_cast<ID3D12Resource *>(b.buffer.handle);
                offset = b.offset;
                size = b.size;
                return true;
            }
    }
    return false;
}

// Our copy of the trace's color target: its format and size, with unordered access for the fill. False when it can't
// be made.
bool wenv_copy_texture(texture &t, ID3D12Resource *src, DXGI_FORMAT view)
{
    D3D12_RESOURCE_DESC d = src->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
        d.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN)
        return false;
    if (t.res != nullptr)
    {
        const D3D12_RESOURCE_DESC o = t.res->GetDesc();
        if (o.Format == d.Format && o.Width == d.Width && o.Height == d.Height && t.format == view)
            return true;
        // Lists recorded earlier may still use it: released once the GPU is done with them.
        g_retire.retire(t.res, g_present.load());
        t.res = nullptr;
    }
    d.Alignment = 0;
    d.MipLevels = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    t.format = view;
    t.width = uint32_t(d.Width);
    t.height = d.Height;
    t.mips = 1;
    t.output = true; // read by the resolve's pixel shader
    t.state = canonical(t);
    if (FAILED(g_native->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, t.state, nullptr, IID_PPV_ARGS(&t.res))))
    {
        t.res = nullptr;
        return false;
    }
    ledger_add(t.res);
    return true;
}

// Our rows buffer: the trace's CB1 rows 0..76, then its CB2 rows 0..16.
bool make_wenv_rows()
{
    if (g_wenv_rows.res != nullptr)
        return true;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = WENV_ROWS_BYTES;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    g_wenv_rows.buffer = true;
    g_wenv_rows.width = WENV_ROWS_BYTES / 16;
    g_wenv_rows.height = 1;
    g_wenv_rows.state = canonical(g_wenv_rows);
    if (FAILED(g_native->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, g_wenv_rows.state, nullptr,
                                                 IID_PPV_ARGS(&g_wenv_rows.res))))
        g_wenv_rows.res = nullptr;
    ledger_add(g_wenv_rows.res);
    return g_wenv_rows.res != nullptr;
}

// At a water trace draw: the trace's constants copied, the map updated from the scene color (once a frame) and the
// trace's rays written. nullptr when done, else why not. The pipeline the game's bind set is back on the list after.
// The heaps are ours: wpyr_draw always follows and binds its tables or puts the game's back.
const char *wenv_bind(command_list *cmd, list_state &ls)
{
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (list == nullptr || g_native == nullptr || g_device == nullptr || g_broken)
        return "the scene hook is off after an error (see the log)";
    if (!make_objects())
        return "our heap, root signature or camera block could not be made";
    const scene_state::root_state *root = scene_state::root_of(cmd, false);
    if (root == nullptr || root->layout == 0)
        return "the trace's root signature is not set at its draw";
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto it = g_layouts.find(root->layout);
        if (it != g_layouts.end())
            params = it->second;
    }
    if (params.empty())
        return "the trace's root signature was not seen";
    const scene_state::targets *tg = scene_state::targets_of(cmd);
    if (tg == nullptr || tg->count == 0 || tg->rtv[0].handle == 0)
        return "the trace's render target is not known";
    auto *target = reinterpret_cast<ID3D12Resource *>(g_device->get_resource_from_view(tg->rtv[0]).handle);
    if (target == nullptr)
        return "the trace's render target is not known";
    const D3D12_RESOURCE_DESC td = target->GetDesc();
    const uint32_t w = uint32_t(td.Width), h = td.Height;
    // Normal (s4 t0), color (s4 t2), T4 (s4 t3), surface (s4 t4), the intensity mask (s1 t13).
    const uint32_t spaces[5] = {4, 4, 4, 4, 1}, regs[5] = {0, 2, 3, 4, 13};
    ID3D12Resource *res[5] = {};
    DXGI_FORMAT format[5] = {};
    uint32_t state[5] = {};
    bool known[5] = {};
    for (int i = 0; i < 5; ++i)
    {
        if (!game_srv(*root, params, spaces[i], regs[i], res[i], format[i]))
            return "a texture of the trace was not found";
        const D3D12_RESOURCE_DESC d = res[i]->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1)
            return "a texture of the trace is not a plain 2D texture";
        // A state no barrier on this list recorded: the texture is bound to the trace's pixel shader at this draw.
        // So it is in a shader resource state (or promotes from common). It is read as it is, with no barrier.
        known[i] = ls.state_of(reinterpret_cast<uint64_t>(res[i]), state[i]);
        if (known[i] && (state[i] & WRITE_STATES) != 0)
            return "a texture of the trace is in a write state at the trace";
    }
    ID3D12Resource *cb[2] = {};
    uint64_t at[2] = {}, size[2] = {};
    const uint32_t cb_spaces[2] = {1, 6}, need[2] = {WATER_CB1_ROWS * 16, WATER_CB2_ROWS * 16};
    for (int i = 0; i < 2; ++i)
        if (!game_cb(*root, params, cb_spaces[i], 0, cb[i], at[i], size[i]) || (size[i] != 0 && size[i] < need[i]) ||
            at[i] + need[i] > cb[i]->GetDesc().Width)
            return "the trace's constants were not found or are too small";
    if (!make_wenv_rows())
        return "our constant copy could not be made";
    bool made = false;
    for (int i = 0; i < 2; ++i)
    {
        made |= make_texture(g_wenv_map[i], DXGI_FORMAT_R16G16B16A16_FLOAT, WENV_W, WENV_H, 1, false);
        made |= make_texture(g_wenv_dist[i], DXGI_FORMAT_R16G16_FLOAT, WENV_W, WENV_H, 1, false);
        made |= make_texture(g_wenv_state[i], DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, false);
    }
    make_texture(g_wenv_ray, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, false);
    make_texture(g_wenv_rayi, DXGI_FORMAT_R16_FLOAT, w, h, 1, false);
    if (g_broken || g_wenv_ray.res == nullptr || g_wenv_rayi.res == nullptr || g_wenv_map[0].res == nullptr ||
        g_wenv_map[1].res == nullptr)
        return "our map or ray textures could not be made";
    if (made)
        g_wenv_gathers = 0; // new maps hold nothing

    if (!ls.ours_bound)
        learn_game_heaps(cmd, ls);
    if (ls.game_heap_count == 0 || ls.game_heaps[0]->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        return "the game's view heap is not known at the trace";
    // The constants into our buffer.
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    for (int i = 0; i < 2; ++i)
        if (!copy_source(ls, cb[i], to, back))
            return "the trace's constants are not in a readable state on its list";
    to.push_back(transition(g_wenv_rows.res, g_wenv_rows.state, D3D12_RESOURCE_STATE_COPY_DEST));
    back.push_back(transition(g_wenv_rows.res, D3D12_RESOURCE_STATE_COPY_DEST, canonical(g_wenv_rows)));
    list->ResourceBarrier(UINT(to.size()), to.data());
    list->CopyBufferRegion(g_wenv_rows.res, 0, cb[0], at[0], need[0]);
    list->CopyBufferRegion(g_wenv_rows.res, need[0], cb[1], at[1], need[1]);
    list->ResourceBarrier(UINT(back.size()), back.data());
    g_wenv_rows.state = canonical(g_wenv_rows);
    // The trace's textures readable from compute (each resource once).
    std::vector<D3D12_RESOURCE_BARRIER> rto, rback;
    for (int i = 0; i < 5; ++i)
    {
        bool listed = false;
        for (int k = 0; k < i; ++k)
            listed |= res[k] == res[i];
        if (!listed && known[i] && (state[i] & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0)
        {
            const auto st = D3D12_RESOURCE_STATES(state[i]);
            rto.push_back(transition(res[i], st, st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            rback.push_back(transition(res[i], st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, st));
        }
    }
    if (!rto.empty())
        list->ResourceBarrier(UINT(rto.size()), rto.data());
    // Normal, color, T4, surface, mask in input slots for dispatch (put back after).
    const input slots[5] = {INPUT_MATERIAL, INPUT_DEPTH, INPUT_NORMAL, INPUT_ALBEDO, INPUT_AO};
    game_input saved[5];
    for (int i = 0; i < 5; ++i)
    {
        saved[i] = g_inputs[slots[i]];
        game_input in;
        in.create = true;
        in.res = res[i];
        in.desc.Format = format[i];
        in.desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        in.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        in.desc.Texture2D.MipLevels = 1;
        g_inputs[slots[i]] = in;
    }
    use_our_heap(list, ls);
    frame f;
    f.list = list;
    f.width = w;
    f.height = h;
    const uint64_t now = g_present.load() + 1;
    const bool gather = g_wenv_gather_frame != now;
    bool ok = true;
    const int next = gather ? 1 - g_wenv_cur : g_wenv_cur;
    if (gather)
    {
        // Coverage is kept by time: the seconds since the last gather (at most 0.25 s: a pause or a load costs little).
        const auto t = std::chrono::steady_clock::now();
        // The map ages only while gathering. After a gap, or once switched off and on, it may hold another time or
        // place (within WENV_RESET). It starts again and so do the views.
        if (g_wenv_restart.exchange(false) ||
            (g_wenv_gathers != 0 && std::chrono::duration<float>(t - g_wenv_last_gather).count() > g_tune.gap.load()))
        {
            g_wenv_gathers = 0;
            g_mv_clear = true;
        }
        const float dt = g_wenv_gathers == 0 ? 0.0f
                                              : std::clamp(std::chrono::duration<float>(t - g_wenv_last_gather).count(),
                                                           0.0f, 0.25f);
        g_wenv_last_gather = t;
        const float keep = std::exp2(-dt / g_tune.half_life.load()), blend = g_tune.blend.load(), tol = WENV_TAP_TOL,
                    reset = WENV_RESET, rc = g_tune.replace_color.load(), rd = g_tune.replace_dist.load();
        uint32_t c[16] = {WENV_W, WENV_H};
        memcpy(&c[2], &WENV_WARP_CENTER, 4);
        memcpy(&c[15], &WENV_WARP, 4);
        memcpy(&c[4], &keep, 4);
        memcpy(&c[6], &blend, 4);
        memcpy(&c[7], &tol, 4);
        c[9] = g_wenv_gathers == 0 ? 1u : 0u;
        c[10] = 1; // anchored
        c[11] = uint32_t(std::max(g_tune.recenter.load(), 0.0f) * 1000.0f + 0.5f); // mm, 0: still camera only
        memcpy(&c[12], &reset, 4);
        memcpy(&c[13], &rc, 4);
        memcpy(&c[14], &rd, 4);
        const int cur = g_wenv_cur;
        ok = dispatch(f, pipeline(CSEnvGather, sizeof(CSEnvGather)),
                      {view::from(INPUT_DEPTH), view::from(INPUT_NORMAL), view::of(g_wenv_rows),
                       view::of(g_wenv_map[cur]), view::of(g_wenv_dist[cur]), view::of(g_wenv_state[cur])},
                      {view::of(g_wenv_map[next], 0), view::of(g_wenv_dist[next], 0), view::of(g_wenv_state[next], 0)}, c,
                      (WENV_W + 7) / 8, (WENV_H + 7) / 8);
    }
    if (ok)
    {
        const float smoothing = g_wenv_smoothing.load(), ds = g_wenv_dsmooth.load(), detail = g_wenv_detail.load();
        uint32_t c[16] = {w, h};
        memcpy(&c[4], &smoothing, 4);
        memcpy(&c[5], &ds, 4);
        memcpy(&c[6], &detail, 4);
        ok = dispatch(f, pipeline(CSRayInfo, sizeof(CSRayInfo)),
                      {view::from(INPUT_MATERIAL), view::from(INPUT_ALBEDO), view::of(g_wenv_rows), view::from(INPUT_AO)},
                      {view::of(g_wenv_ray, 0), view::of(g_wenv_rayi, 0)}, c, (w + 7) / 8, (h + 7) / 8);
    }
    // Multi-view: once a frame, decide whether this view joins the ring, then capture it (and slot MV_N, this frame).
    bool mv_captured = false;
    if (ok && gather && g_wenv_views.load())
    {
        const uint32_t hw = (w + 1) / 2, hh = (h + 1) / 2;
        bool made = false;
        const auto [aw, ah] = mv_atlas_size(hw, hh, MV_N + 1);
        made |= make_texture(g_mv_color, DXGI_FORMAT_R11G11B10_FLOAT, aw, ah, 1, false);
        // below the slots each slot's tile minimums (wmv.hlsl mv_tile_at)
        made |= make_texture(g_mv_dist, DXGI_FORMAT_R16_FLOAT, aw, ah + ah / hh * ((hh + MV_TILE - 1) / MV_TILE), 1,
                             false);
        made |= make_texture(g_mv_meta, DXGI_FORMAT_R32_FLOAT, 32, MV_N + 2, 1, false);
        if (!g_broken && g_mv_color.res != nullptr && g_mv_dist.res != nullptr && g_mv_meta.res != nullptr)
        {
            const bool clear = g_mv_clear || made;
            g_mv_clear = false;
            const float angle = g_tune.mv_angle.load() * 0.0174532925f, dist = g_tune.mv_dist.load(), now_s = mv_seconds(),
                        ratio = MV_RATIO, jump = MV_CLEAR;
            uint32_t c[16] = {MV_N};
            memcpy(&c[4], &angle, 4);
            memcpy(&c[5], &dist, 4);
            memcpy(&c[6], &now_s, 4);
            memcpy(&c[7], &ratio, 4);
            const float expire = g_tune.mv_age_full.load() + g_tune.mv_age_fade.load(), cut = MV_CUT;
            c[8] = uint32_t(now);
            c[9] = clear ? 1u : 0u;
            memcpy(&c[12], &jump, 4);
            memcpy(&c[13], &expire, 4);
            memcpy(&c[14], &cut, 4);
            mv_captured = dispatch(f, pipeline(CSMVDecide, sizeof(CSMVDecide)),
                                   {view::from(INPUT_DEPTH), view::from(INPUT_NORMAL), view::of(g_wenv_rows)},
                                   {view::of(g_mv_meta, 0)}, c, 1, 1);
            uint32_t k[16] = {MV_N, hw, hh};
            mv_captured = mv_captured &&
                          dispatch(f, pipeline(CSMVCapture, sizeof(CSMVCapture)),
                                   {view::from(INPUT_DEPTH), view::from(INPUT_NORMAL), view::of(g_wenv_rows)},
                                   {view::of(g_mv_meta, 0), view::of(g_mv_color, 0), view::of(g_mv_dist, 0)}, k,
                                   (hw + MV_TILE - 1) / MV_TILE, (hh + MV_TILE - 1) / MV_TILE);
            if (mv_captured)
            {
                g_mv_hw = hw;
                g_mv_hh = hh;
            }
            else
                g_mv_clear = true; // decide may have marked a slot whose capture did not run: start again
        }
    }
    end_batch(list);
    // The gather's state into the rows buffer, where the fill reads it.
    if (ok && mv_captured)
    {
        // the views' meta (R32_FLOAT 32 x 8) at byte 2048, one 256-byte row a slot (wmv.hlsl reads it there)
        const D3D12_RESOURCE_BARRIER to[2] = {
            transition(g_mv_meta.res, g_mv_meta.state, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(g_wenv_rows.res, g_wenv_rows.state, D3D12_RESOURCE_STATE_COPY_DEST)};
        const D3D12_RESOURCE_BARRIER back[2] = {
            transition(g_mv_meta.res, D3D12_RESOURCE_STATE_COPY_SOURCE, g_mv_meta.state),
            transition(g_wenv_rows.res, D3D12_RESOURCE_STATE_COPY_DEST, g_wenv_rows.state)};
        list->ResourceBarrier(2, to);
        D3D12_TEXTURE_COPY_LOCATION from = {}, into = {};
        from.pResource = g_mv_meta.res;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        into.pResource = g_wenv_rows.res;
        into.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        into.PlacedFootprint.Offset = 2048;
        into.PlacedFootprint.Footprint = {g_mv_meta.format, g_mv_meta.width, g_mv_meta.height, 1, 256};
        list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
        list->ResourceBarrier(2, back);
    }
    if (ok && gather)
    {
        texture &st = g_wenv_state[next];
        const D3D12_RESOURCE_BARRIER to[2] = {
            transition(st.res, st.state, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(g_wenv_rows.res, g_wenv_rows.state, D3D12_RESOURCE_STATE_COPY_DEST)};
        const D3D12_RESOURCE_BARRIER back[2] = {
            transition(st.res, D3D12_RESOURCE_STATE_COPY_SOURCE, st.state),
            transition(g_wenv_rows.res, D3D12_RESOURCE_STATE_COPY_DEST, g_wenv_rows.state)};
        list->ResourceBarrier(2, to);
        D3D12_TEXTURE_COPY_LOCATION from = {}, into = {};
        from.pResource = st.res;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        into.pResource = g_wenv_rows.res;
        into.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        into.PlacedFootprint.Offset = WENV_STATE_AT;
        into.PlacedFootprint.Footprint = {st.format, st.width, st.height, 1, 256};
        list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
        list->ResourceBarrier(2, back);
    }
    for (int i = 0; i < 5; ++i)
        g_inputs[slots[i]] = saved[i];
    if (!rback.empty())
        list->ResourceBarrier(UINT(rback.size()), rback.data());
    g_retire.mark(list, g_present.load());
    // The game's compute state and the graphics pipeline its bind set (wpyr_draw swaps in the pyramid copy).
    restore(cmd, list, ls.wpyr_plain, false);
    if (!ok)
        return "a pass could not be recorded (our heap's slice is full or its pipeline failed)";
    if (gather)
    {
        g_wenv_gather_frame = now;
        g_wenv_cur = next;
        ++g_wenv_gathers;
    }
    if (mv_captured)
        g_mv_frame = now;
    g_wenv_frame = now;
    return nullptr;
}

void wenv_draw(command_list *cmd, list_state &ls)
{
    if (const char *why = wenv_bind(cmd, ls); why != nullptr)
        log_once(std::string("water environment fallback: ") + why + ". Those frames keep the game's probe");
}

// The resolve's view tables and where s4 t3 is in them. Cached per layout.
struct wenv_layout
{
    const char *why = nullptr;
    where color;
    std::vector<table_param> tables;
};
std::unordered_map<uint64_t, wenv_layout> g_wenv_layouts;

wenv_layout wenv_analyze(uint64_t layout)
{
    const auto it = g_wenv_layouts.find(layout);
    if (it != g_wenv_layouts.end())
        return it->second;
    wenv_layout l;
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto p = g_layouts.find(layout);
        if (p != g_layouts.end())
            params = p->second;
    }
    l.color = find_srv(params, 4, 3);
    bool unbounded = false, mixed = false;
    uint32_t size = 0;
    for (size_t i = 0; i < params.size(); ++i)
    {
        const param_rec &p = params[i];
        if (!p.table)
            continue;
        table_param tp;
        tp.param = uint32_t(i);
        int samplers = 0;
        for (const range_rec &r : p.ranges)
        {
            if (r.count == UINT32_MAX)
                unbounded = true;
            else
                tp.size = std::max(tp.size, r.offset + r.count);
            samplers += r.type == descriptor_type::sampler;
        }
        tp.sampler = samplers != 0;
        mixed |= samplers != 0 && size_t(samplers) != p.ranges.size();
        if (!tp.sampler)
            size += tp.size;
        l.tables.push_back(tp);
    }
    if (params.empty())
        l.why = "the resolve's root signature was not seen";
    else if (!l.color.table)
        l.why = "the resolve's s4 t3 is not in a descriptor table";
    else if (unbounded || mixed)
        l.why = "a table of the resolve is unbounded or mixes samplers with views";
    else if (size > 2048)
        l.why = "the resolve's tables are too large to copy";
    g_wenv_layouts[layout] = l;
    return l;
}

// At the water resolve: copies the trace's color, fills it from the map and binds the resolve's tables with our copy.
// nullptr when done, else why not. Only with this frame's map and rays at the trace's size.
const char *wenv_fill(command_list *cmd, list_state &ls)
{
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    if (list == nullptr || g_native == nullptr || g_device == nullptr || g_broken)
        return "the scene hook is off after an error (see the log)";
    if (g_wenv_frame != g_present.load() + 1)
        return "no map this frame (the trace's pass did not run)";
    if (!make_objects())
        return "our heap, root signature or camera block could not be made";
    const scene_state::root_state *root = scene_state::root_of(cmd, false);
    if (root == nullptr || root->layout == 0)
        return "the resolve's root signature is not set at its draw";
    const wenv_layout l = wenv_analyze(root->layout);
    if (l.why != nullptr)
        return l.why;
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto it = g_layouts.find(root->layout);
        if (it != g_layouts.end())
            params = it->second;
    }
    ID3D12Resource *src = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    if (!game_srv(*root, params, 4, 3, src, format))
        return "the resolve's s4 t3 view was not found";
    if (format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return "the trace's color target is not RGBA16F";
    const D3D12_RESOURCE_DESC d0 = src->GetDesc();
    const uint32_t w = uint32_t(d0.Width), h = d0.Height;
    if (g_wenv_ray.res == nullptr || g_wenv_ray.width != w || g_wenv_ray.height != h)
        return "the trace's rays are not at this size";
    uint32_t state = 0;
    if (!ls.state_of(reinterpret_cast<uint64_t>(src), state) || (state & WRITE_STATES) != 0)
        return "the state of the trace's color is not known on the resolve's list, or a write state";
    for (const table_param &t : l.tables)
        if (t.param >= root->param_count || root->params[t.param].kind != scene_state::root_kind::table)
            return "a table of the resolve is not set at its draw";
    if (!wenv_copy_texture(g_wenv_color, src, format))
        return "our copy of the trace's color could not be made";
    // Multi-view: this frame's views are captured at this size. Then the resolve reads g_wenv_mv. CSMVFill writes
    // it from the fill's result in full.
    const bool mv_now = g_wenv_views.load() && g_mv_frame == g_present.load() + 1 && g_mv_hw == (w + 1) / 2 &&
                        g_mv_hh == (h + 1) / 2 && g_mv_meta.res != nullptr;
    if (mv_now)
    {
        make_texture(g_wenv_mv, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, true);
        if (g_broken || g_wenv_mv.res == nullptr)
            return "our multi-view output could not be made";
    }

    if (!ls.ours_bound)
        learn_game_heaps(cmd, ls);
    if (ls.game_heap_count == 0 || ls.game_heaps[0]->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        return "the game's view heap is not known at the resolve";
    // The resolve's tables in our heap, s4 t3 with our copy. Made before anything is recorded.
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> handles(l.tables.size());
    for (size_t k = 0; k < l.tables.size(); ++k)
    {
        const table_param &t = l.tables[k];
        const uint64_t game = root->params[t.param].table;
        handles[k] = {game};
        if (t.sampler)
            continue;
        span copy;
        if (!allocate(t.size, copy))
            return "our heap's slice for this frame is full";
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({game}, 0, 0, &heap, &base);
        for (uint32_t slot = 0; slot < t.size; ++slot)
            if (long(t.param) == l.color.param && slot == l.color.offset)
                texture_srv(mv_now ? g_wenv_mv : g_wenv_color, -1, copy.cpu_at(slot));
            else
                g_native->CopyDescriptorsSimple(1, copy.cpu_at(slot), game_slot(heap, base + slot),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        handles[k] = copy.gpu;
    }
    // Our copy starts as the trace's bytes: texels the map does not reach stay bit for bit.
    {
        std::vector<D3D12_RESOURCE_BARRIER> to, back;
        if (!copy_source(ls, src, to, back))
            return "the trace's color can't be copied on the resolve's list";
        to.push_back(transition(g_wenv_color.res, g_wenv_color.state, D3D12_RESOURCE_STATE_COPY_DEST));
        back.push_back(transition(g_wenv_color.res, D3D12_RESOURCE_STATE_COPY_DEST, canonical(g_wenv_color)));
        list->ResourceBarrier(UINT(to.size()), to.data());
        D3D12_TEXTURE_COPY_LOCATION from = {}, into = {};
        from.pResource = src;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        into.pResource = g_wenv_color.res;
        into.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
        list->ResourceBarrier(UINT(back.size()), back.data());
        g_wenv_color.state = canonical(g_wenv_color);
    }
    // The trace's color readable from compute for the pass.
    const auto s = D3D12_RESOURCE_STATES(state);
    const bool move = (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    if (move)
    {
        const D3D12_RESOURCE_BARRIER b = transition(src, s, s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &b);
    }
    game_input in;
    in.create = true;
    in.res = src;
    in.desc.Format = format;
    in.desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    in.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    in.desc.Texture2D.MipLevels = 1;
    const game_input saved = g_inputs[INPUT_DEPTH];
    g_inputs[INPUT_DEPTH] = in;
    use_our_heap(list, ls);
    frame f;
    f.list = list;
    f.width = w;
    f.height = h;
    const float strength = g_wenv_strength.load(), tolerance = WENV_TOLERANCE, least = WENV_LEAST, full = WENV_FULL;
    uint32_t c[16] = {w, h};
    memcpy(&c[6], &strength, 4);
    memcpy(&c[7], &tolerance, 4);
    c[11] = WENV_BISECT;
    memcpy(&c[10], &WENV_WARP_CENTER, 4);
    memcpy(&c[12], &least, 4);
    memcpy(&c[13], &full, 4);
    memcpy(&c[14], &WENV_WARP, 4);
    const int e = g_wenv_cur;
    const bool filled = dispatch(f, pipeline(CSEnvFill, sizeof(CSEnvFill)),
                                 {view::from(INPUT_DEPTH), view(), view::of(g_wenv_map[e]), view::of(g_wenv_dist[e]),
                                  view::of(g_wenv_ray), view::of(g_wenv_rayi), view::of(g_wenv_rows)},
                                 {view::of(g_wenv_color, 0)}, c, (w + 7) / 8, (h + 7) / 8);
    // Multi-view after the fill: every texel of g_wenv_mv from g_wenv_color, missed ones through the stored views.
    bool mv_done = false;
    if (filled && mv_now)
    {
        const float hhf = float(g_mv_hh), now_s = mv_seconds(), thick = MV_THICK, per = MV_THICK_PER,
                    full_age = g_tune.mv_age_full.load(), fade = g_tune.mv_age_fade.load();
        uint32_t m[16] = {w, h, MV_N, g_mv_hw};
        memcpy(&m[4], &hhf, 4);
        memcpy(&m[5], &now_s, 4);
        memcpy(&m[6], &thick, 4);
        memcpy(&m[7], &per, 4);
        m[8] = MV_FILL_FLAGS;
        m[11] = MV_STEPS;
        memcpy(&m[12], &full_age, 4);
        memcpy(&m[13], &fade, 4);
        memcpy(&m[14], &MV_VIEWS, 4);
        mv_done = dispatch(f, pipeline(CSMVFill, sizeof(CSMVFill)),
                           {view::from(INPUT_DEPTH), view::of(g_wenv_color), view::of(g_wenv_rows), view::of(g_mv_color),
                            view::of(g_mv_dist), view::of(g_wenv_ray), view::of(g_wenv_rayi)},
                           {view::of(g_wenv_mv, 0)}, m, (w + 7) / 8, (h + 7) / 8);
    }
    end_batch(list);
    g_retire.mark(list, g_present.load());
    g_inputs[INPUT_DEPTH] = saved;
    if (move)
    {
        const D3D12_RESOURCE_BARRIER b = transition(src, s | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s);
        list->ResourceBarrier(1, &b);
    }
    // The resolve's pipeline back (our pass replaced it) with the game's compute state. Without the pass the resolve
    // reads the game's target (wenv_fill_draw puts the game's heaps back).
    restore(cmd, list, ls.wenv_resolve, false);
    if (!filled || g_broken || (mv_now && !mv_done))
        return "the fill could not be recorded (our heap's slice is full or its pipeline failed)";
    for (size_t k = 0; k < l.tables.size(); ++k)
        list->SetGraphicsRootDescriptorTable(l.tables[k].param, handles[k]);
    return nullptr;
}

void wenv_fill_draw(command_list *cmd, list_state &ls)
{
    if (const char *why = wenv_fill(cmd, ls); why != nullptr)
    {
        log_once(std::string("water environment fallback: ") + why + ". Those resolves read the game's target");
        put_game_heaps(cmd, ls);
    }
}

// Before any other GPU work on a list that has our heap, the game's heaps and tables go back.
void game_work(command_list *cmd)
{
    if (g_lists_on_ours.load(std::memory_order_relaxed) == 0)
        return;
    if (list_state *ls = cmd->get_private_data<list_state>(); ls != nullptr && ls->ours_bound)
        put_game_heaps(cmd, *ls);
}

bool on_draw(command_list *cmd, uint32_t, uint32_t, uint32_t, uint32_t)
{
    if (g_route_gen.load(std::memory_order_relaxed) != 0)
        if (list_state *ls = cmd->get_private_data<list_state>(); ls != nullptr && ls->wpyr != 0)
        {
            std::lock_guard lock(g_record_lock);
            if (ls->route_gen == g_route_gen.load() && g_wpyr_on.load())
            {
                if (g_wenv_on.load())
                    wenv_draw(cmd, *ls);
                wpyr_draw(cmd, *ls);
                return false; // a water trace draw: nothing else of the hook applies
            }
            // The route switched since the trace was bound: the plain copy with the game's heaps.
            put_game_heaps(cmd, *ls);
            if (ls->wpyr_bound && ls->wpyr_plain != 0)
                reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())
                    ->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(ls->wpyr_plain));
            ls->wpyr = ls->wpyr_plain = 0;
            ls->wpyr_bound = false;
        }
    if (g_wenv_on.load(std::memory_order_relaxed))
        if (list_state *ls = cmd->get_private_data<list_state>(); ls != nullptr && ls->wenv_resolve != 0)
        {
            if (ls->route_gen == g_route_gen.load() && g_wpyr_on.load())
            {
                std::lock_guard lock(g_record_lock);
                wenv_fill_draw(cmd, *ls);
                return false; // the water resolve: nothing else of the hook applies
            }
            ls->wenv_resolve = 0;
        }
    if (g_on.load(std::memory_order_relaxed))
    {
        list_state &ls = state_of(cmd);
        if (ls.lighting != 0)
        {
            std::lock_guard lock(g_record_lock);
            lighting_draw(cmd, ls);
            return false;
        }
    }
    game_work(cmd);
    return false;
}

bool on_draw_indexed(command_list *cmd, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
    return on_draw(cmd, 0, 0, 0, 0);
}

void ao_foliage(command_list *cmd);

bool on_indirect(command_list *cmd, indirect_command type, resource, uint64_t, uint32_t, uint32_t)
{
    if (type == indirect_command::dispatch)
    {
        game_work(cmd);
        ao_foliage(cmd);
        return false;
    }
    return on_draw(cmd, 0, 0, 0, 0);
}

// At the game's AO history pass, the target it reads its motion vectors from at space-4 t4.
void find_motion(command_list *cmd)
{
    const scene_state::root_state *root = scene_state::root_of(cmd, true);
    uint64_t hash = 0;
    if (root == nullptr || root->pipeline == 0 || !scene_state::compute_hash(root->pipeline, hash) || hash != AO_HISTORY_PASS)
        return;
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto it = g_layouts.find(root->layout);
        if (it != g_layouts.end())
            params = it->second;
    }
    const where w = find_srv(params, 4, 4);
    if (!w.table || uint32_t(w.param) >= root->param_count || root->params[w.param].kind != scene_state::root_kind::table)
    {
        log_once("the AO history pass has no motion vector table where expected");
        return;
    }
    descriptor_heap heap = {0};
    uint32_t base = 0;
    g_device->get_descriptor_heap_offset({root->params[w.param].table}, 0, 0, &heap, &base);
    ID3D12Resource *res = resource_of_slot(heap, base + w.offset);
    if (res == nullptr)
        return;
    if (g_motion_res.exchange(reinterpret_cast<uint64_t>(res)) != reinterpret_cast<uint64_t>(res))
    {
        const D3D12_RESOURCE_DESC d = res->GetDesc();
        char text[160];
        snprintf(text, sizeof(text), "the game's motion vectors: %llux%u, DXGI format %d", static_cast<unsigned long long>(d.Width),
                 d.Height, int(d.Format));
        log_once(text, false);
    }
    g_motion_seen = g_present.load();
}

// ---------------------------------------------------------------- foliage thickness (ao.cpp), part 2
// The AO pass's space-4 t1 (normals), t2 and t3 and its tables. t2 gets the albedo. t3 keeps the game's slot (the
// copy declares it but never reads it). Under g_analysis_lock.
struct fl_layout
{
    const char *why = nullptr; // nullptr: usable
    where normal, t2;
    std::vector<table_param> tables;
};
std::unordered_map<uint64_t, fl_layout> g_fl_layouts;

fl_layout fl_analyze(uint64_t layout)
{
    {
        std::lock_guard lock(g_analysis_lock);
        const auto it = g_fl_layouts.find(layout);
        if (it != g_fl_layouts.end())
            return it->second;
    }
    fl_layout l;
    std::vector<param_rec> params;
    {
        std::shared_lock lock(g_layouts_lock);
        const auto it = g_layouts.find(layout);
        if (it != g_layouts.end())
            params = it->second;
    }
    l.normal = find_srv(params, 4, 1);
    l.t2 = find_srv(params, 4, 2);
    bool unbounded = false, mixed = false;
    uint32_t size = 0;
    for (size_t i = 0; i < params.size(); ++i)
    {
        const param_rec &p = params[i];
        if (!p.table)
            continue;
        table_param tp;
        tp.param = uint32_t(i);
        int samplers = 0;
        for (const range_rec &r : p.ranges)
        {
            if (r.count == UINT32_MAX)
                unbounded = true;
            else
                tp.size = std::max(tp.size, r.offset + r.count);
            samplers += r.type == descriptor_type::sampler;
        }
        tp.sampler = samplers != 0;
        mixed |= samplers != 0 && size_t(samplers) != p.ranges.size();
        if (!tp.sampler)
            size += tp.size;
        l.tables.push_back(tp);
    }
    if (params.empty())
        l.why = "the AO pass's root signature was not seen";
    else if (!l.t2.table || !l.normal.table)
        l.why = "the AO pass has no space-4 t1 and t2 in descriptor tables";
    else if (unbounded || mixed)
        l.why = "a table of the AO pass is unbounded or mixes samplers with views";
    else if (size > 2048)
        l.why = "the AO pass's tables are too large to copy";
    std::lock_guard lock(g_analysis_lock);
    g_fl_layouts[layout] = l;
    return l;
}

// The foliage copy bound with our tables, or why not (the caller then binds the plain copy). Under g_record_lock.
const char *fl_bind(command_list *cmd, const scene_state::root_state &root, uint64_t foliage)
{
    if (g_heap == nullptr || g_fl_cpu == nullptr || g_fl_res == nullptr)
        return "the G-buffer albedo was not taken from the lighting yet";
    if (g_present.load() + 1 - g_fl_taken > 2)
        return "the G-buffer albedo was not seen at the lighting in the last two frames";
    const fl_layout l = fl_analyze(root.layout);
    if (l.why != nullptr)
        return l.why;
    // The AO's normals are the G-buffer's: a size that differs from the albedo held means a resize since.
    if (uint32_t(l.normal.param) >= root.param_count || root.params[l.normal.param].kind != scene_state::root_kind::table)
        return "the AO pass's normal table is not set";
    {
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({root.params[l.normal.param].table}, 0, 0, &heap, &base);
        ID3D12Resource *n = resource_of_slot(heap, base + l.normal.offset);
        if (n == nullptr)
            return "the AO pass's normals are not known to the descriptor tracker";
        const D3D12_RESOURCE_DESC d = n->GetDesc();
        if (uint32_t(d.Width) != g_fl_width || d.Height != g_fl_height)
            return "the AO pass's normals and the G-buffer albedo differ in size";
    }
    list_state &ls = state_of(cmd);
    {
        uint32_t state = 0;
        if (ls.state_of(reinterpret_cast<uint64_t>(g_fl_res), state) &&
            (state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                      D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_DEPTH_WRITE)) != 0)
            return "the G-buffer albedo is in a write state at the AO pass";
    }
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> handles(l.tables.size());
    const D3D12_CPU_DESCRIPTOR_HANDLE ours_cpu = g_fl_cpu->GetCPUDescriptorHandleForHeapStart();
    for (size_t k = 0; k < l.tables.size(); ++k)
    {
        const table_param &t = l.tables[k];
        if (t.param >= root.param_count || root.params[t.param].kind != scene_state::root_kind::table)
            return "a table of the AO pass is not set at its dispatch";
        const uint64_t game = root.params[t.param].table;
        handles[k] = {game};
        if (t.sampler)
            continue;
        span copy;
        if (!allocate(t.size, copy))
            return "our heap's slice for this frame is full";
        descriptor_heap heap = {0};
        uint32_t base = 0;
        g_device->get_descriptor_heap_offset({game}, 0, 0, &heap, &base);
        for (uint32_t slot = 0; slot < t.size; ++slot)
        {
            const bool two = long(t.param) == l.t2.param && slot == l.t2.offset;
            g_native->CopyDescriptorsSimple(1, copy.cpu_at(slot), two ? ours_cpu : game_slot(heap, base + slot),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        handles[k] = copy.gpu;
    }
    if (!ls.ours_bound)
        learn_game_heaps(cmd, ls);
    if (ls.game_heap_count == 0 || ls.game_heaps[0]->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        return "the game's view heap is not known at the AO pass";
    auto *list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
    use_our_heap(list, ls);
    for (size_t k = 0; k < l.tables.size(); ++k)
        list->SetComputeRootDescriptorTable(l.tables[k].param, handles[k]);
    list->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(foliage));
    return nullptr;
}

// At every dispatch (after the game's heaps are back): the game's AO pipeline with a foliage copy gets it with our
// tables. Otherwise it gets the plain copy again (the foliage copy may still be set from an earlier dispatch on this
// list).
void ao_foliage(command_list *cmd)
{
    if ((g_users.load(std::memory_order_relaxed) & (1u << USER_AO)) == 0 || g_broken)
        return;
    const scene_state::root_state *root = scene_state::root_of(cmd, true);
    if (root == nullptr || root->pipeline == 0 || root->layout == 0)
        return;
    uint64_t plain = 0;
    const uint64_t foliage = ao_foliage_copy(root->pipeline, &plain);
    if (foliage == 0)
        return;
    std::lock_guard lock(g_record_lock);
    const char *why = fl_bind(cmd, *root, foliage);
    if (why == nullptr)
        return;
    log_once((std::string("foliage thickness: the AO pass keeps the full thickness this time: ") + why).c_str(), false);
    reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())
        ->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(plain));
}

bool on_dispatch(command_list *cmd, uint32_t, uint32_t, uint32_t)
{
    if (g_on.load(std::memory_order_relaxed))
        find_motion(cmd);
    game_work(cmd);
    ao_foliage(cmd);
    return false;
}

// The game set a table or root signature while our heap was on the list. Its heaps go back first, then all tables.
void on_bind_tables(command_list *cmd, shader_stage, pipeline_layout, uint32_t, uint32_t, const descriptor_table *,
                    uint32_t, const uint32_t *)
{
    game_work(cmd);
}

bool on_clear_uav_uint(command_list *cmd, resource_view, const uint32_t[4], uint32_t, const rect *)
{
    game_work(cmd);
    return false;
}

bool on_clear_uav_float(command_list *cmd, resource_view, const float[4], uint32_t, const rect *)
{
    game_work(cmd);
    return false;
}

void on_barrier(command_list *cmd, uint32_t count, const resource *resources, const resource_usage *,
                const resource_usage *after)
{
    if (!g_on.load(std::memory_order_relaxed) && !g_wpyr_on.load(std::memory_order_relaxed) &&
        !g_wenv_on.load(std::memory_order_relaxed))
        return;
    list_state &ls = state_of(cmd);
    for (uint32_t i = 0; i < count; ++i)
    {
        uint32_t s = 0;
        if (d3d12_state(after[i], s))
            ls.set_state(resources[i].handle, s);
    }
}

void on_bind_targets(command_list *cmd, uint32_t count, const resource_view *rtvs, resource_view)
{
    if (!g_on.load(std::memory_order_relaxed))
        return;
    list_state &ls = state_of(cmd);
    if (!ls.lit)
        return;
    for (uint32_t i = 0; i < count; ++i)
        if (rtvs != nullptr && rtvs[i].handle != 0 && g_device->get_resource_from_view(rtvs[i]).handle == ls.lit_target)
            return;
    std::lock_guard lock(g_record_lock);
    capture(cmd, ls);
}

void on_close(command_list *cmd)
{
    if (!g_on.load(std::memory_order_relaxed))
    {
        game_work(cmd);
        return;
    }
    list_state &ls = state_of(cmd);
    if (ls.lit)
    {
        std::lock_guard lock(g_record_lock);
        capture(cmd, ls);
    }
    game_work(cmd);
}

void on_reset(command_list *cmd)
{
    if (list_state *s = cmd->get_private_data<list_state>())
    {
        if (s->ours_bound)
            --g_lists_on_ours;
        s->lighting = s->ssr = s->fallback = s->current = 0;
        s->ssr_bound = s->lit = s->ours_bound = s->wpyr_bound = false;
        s->wpyr = s->wpyr_plain = s->wenv_resolve = 0;
        s->states.clear();
    }
}

// After the frame's lists, before ReShade's present work: the frame's fence (retire.h), while anything waits.
void on_queue_present(command_queue *queue, swapchain *, const rect *, const rect *, uint32_t, const rect *)
{
    if (!g_broken && queue != nullptr && g_retire.held() != 0)
        g_retire.signal(reinterpret_cast<ID3D12CommandQueue *>(queue->get_native()), g_present.load());
}

// Off for DROP_AFTER presents in a row, only textures no frame reads before it writes them again (scene_inject.h
// drop_texture). The capture and the past views keep content across an off period and stay. So do the environment
// maps with their state and rows.
idle_count g_shared_idle;
void shared_idle(uint64_t)
{
    // The hook comes back with g_first (enable_for): history reads are skipped. The rest is written by CSPrepare,
    // CSDepthHalf and CSPyramidDown first. The previous gloss is read only with FLAG_GLOSS. g_first clears it.
    if (g_shared_idle.step(g_users.load() == 0))
        for (texture *t : {&g_depth[0], &g_depth[1], &g_normals, &g_pyramid, &g_motion, &g_gloss[0], &g_gloss[1]})
            drop_texture(*t);
}

idle_count g_wpyr_idle, g_wenv_idle, g_mv_idle;
void water_idle(uint64_t)
{
    // Built in full at every trace draw before the trace reads it.
    if (g_wpyr_idle.step(!g_wpyr_on.load()))
        drop_texture(g_wpyr);
    // Rays and the color copy: written in full in the frame the resolve reads them (wenv_fill needs this frame's
    // pass. It binds them only when its copy and fill were recorded).
    const bool wenv = g_wenv_on.load();
    if (g_wenv_idle.step(!wenv))
        for (texture *t : {&g_wenv_ray, &g_wenv_rayi, &g_wenv_color})
            drop_texture(*t);
    // The multi-view output: written in full by CSMVFill in the frame it is read. The ring stays.
    if (g_mv_idle.step(!wenv || !g_wenv_views.load()))
        drop_texture(g_wenv_mv);
}

void on_destroy_list(command_list *cmd)
{
    if (list_state *s = cmd->get_private_data<list_state>(); s != nullptr && s->ours_bound)
        --g_lists_on_ours;
    cmd->destroy_private_data<list_state>();
}
} // namespace

void register_events()
{
    reshade::register_event<reshade::addon_event::init_device>(on_init_device);
    reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<reshade::addon_event::init_pipeline_layout>(on_init_layout);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::register_event<reshade::addon_event::bind_descriptor_tables>(on_bind_tables);
    reshade::register_event<reshade::addon_event::barrier>(on_barrier);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_targets);
    reshade::register_event<reshade::addon_event::draw>(on_draw);
    reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_indirect);
    reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
    reshade::register_event<reshade::addon_event::clear_unordered_access_view_uint>(on_clear_uav_uint);
    reshade::register_event<reshade::addon_event::clear_unordered_access_view_float>(on_clear_uav_float);
    reshade::register_event<reshade::addon_event::close_command_list>(on_close);
    reshade::register_event<reshade::addon_event::reset_command_list>(on_reset);
    reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_list);
    reshade::register_event<reshade::addon_event::present>(on_queue_present);
}

void unregister_events()
{
    g_on = false;
    g_wpyr_on = false;
    g_wenv_on = false;
    reshade::unregister_event<reshade::addon_event::present>(on_queue_present);
    reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_list);
    reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset);
    reshade::unregister_event<reshade::addon_event::close_command_list>(on_close);
    reshade::unregister_event<reshade::addon_event::clear_unordered_access_view_float>(on_clear_uav_float);
    reshade::unregister_event<reshade::addon_event::clear_unordered_access_view_uint>(on_clear_uav_uint);
    reshade::unregister_event<reshade::addon_event::dispatch>(on_dispatch);
    reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_indirect);
    reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::unregister_event<reshade::addon_event::draw>(on_draw);
    reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_targets);
    reshade::unregister_event<reshade::addon_event::barrier>(on_barrier);
    reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(on_bind_tables);
    reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::unregister_event<reshade::addon_event::init_pipeline_layout>(on_init_layout);
    reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
}

bool g_fl_user = false; // USER_AO is on (present only)

void present()
{
    uint64_t now;
    {
        // allocate() reads both under the lock: a list recording now must not mix this frame's slice and the old count.
        std::lock_guard lock(g_record_lock);
        g_used = 0;
        now = g_present.fetch_add(1) + 1;
    }
    // Foliage thickness: the hook runs while the AO has a foliage copy. Held textures go some frames after their
    // replacement, and all of them when it is off.
    if (const bool want = ao_foliage_wanted(); want != g_fl_user)
    {
        g_fl_user = want;
        enable_for(USER_AO, want);
    }
    {
        std::lock_guard lock(g_record_lock);
        if (!g_fl_user && g_fl_res != nullptr)
        {
            g_fl_release.push_back({g_fl_res, now + FL_RELEASE_FRAMES});
            g_fl_res = nullptr;
            g_fl_taken = 0;
        }
        for (size_t i = 0; i < g_fl_release.size();)
            if (g_fl_release[i].second <= now)
            {
                g_fl_release[i].first->Release();
                g_fl_release.erase(g_fl_release.begin() + long(i));
            }
            else
                ++i;
    }
    if (g_broken)
        return;
    {
        std::lock_guard lock(g_record_lock); // no record of ours runs while textures go
        shared_idle(now);
        water_idle(now);
        for (idle_fn fn : g_idle)
            fn(now);
    }
    g_retire.release(now, ledger_remove);
    uint64_t held;
    {
        std::lock_guard lock(g_ledger_lock);
        held = g_ledger_bytes;
    }
    if ((held > g_ledger_logged ? held - g_ledger_logged : g_ledger_logged - held) > 16ull * 1048576)
    {
        g_ledger_logged = held;
        char text[96];
        snprintf(text, sizeof(text), "scene hook: our textures hold %.0f MB", held / 1048576.0);
        dd_log(reshade::log::level::info, text);
    }
}

void enable(bool on)
{
    enable_for(USER_SSR2, on);
}

void enable_for(uint32_t user, bool on)
{
    const uint32_t bit = 1u << user;
    const uint32_t before = on ? g_users.fetch_or(bit) : g_users.fetch_and(~bit);
    const uint32_t after = on ? before | bit : before & ~bit;
    g_on = after != 0;
    // The gloss export is relearned whenever the surface reflections switch, or the hook as a whole does.
    if (user == USER_SSR2 || before == 0 || after == 0)
        g_gloss_state = 0;
    if (on && (user == USER_SSR2 || before == 0))
    {
        std::lock_guard lock(g_record_lock); // a run in progress clears it at its end
        g_first = true;
    }
}

bool enabled()
{
    return g_on.load() && !g_broken.load();
}

void wpyr_enable(bool on)
{
    if (g_wpyr_on.exchange(on) != on)
    {
        ++g_route_gen;
        dd_log(reshade::log::level::info, on ? "scene hook: water pyramid route on" : "scene hook: water pyramid route off");
    }
}

const water_tune_key WATER_TUNE_KEYS[WATER_TUNE_COUNT] = {{"TuneRecenter", 0.0f, 0.0f, 25.0f},
                                                          {"TuneGap", 10.0f, 1.0f, 3600.0f}};

void water_tune_set(int i, float v)
{
    std::atomic<float> *at[WATER_TUNE_COUNT] = {&g_tune.recenter, &g_tune.gap};
    if (i >= 0 && i < WATER_TUNE_COUNT)
        at[i]->store(std::clamp(v, WATER_TUNE_KEYS[i].min, WATER_TUNE_KEYS[i].max));
}

void wenv_life(float memory, float view_life)
{
    g_tune.half_life = memory;
    g_tune.mv_age_full = view_life / 3.0f;
    g_tune.mv_age_fade = view_life - view_life / 3.0f;
}

void wenv_tune(float update, float replace_color, float replace_distance, float view_angle, float view_distance)
{
    g_tune.blend = update;
    g_tune.replace_color = replace_color;
    g_tune.replace_dist = replace_distance;
    g_tune.mv_angle = view_angle;
    g_tune.mv_dist = view_distance;
}

void wenv_set(float strength, float smoothing, bool views, float distance_smoothing, float far_detail)
{
    g_wenv_strength = strength;
    g_wenv_smoothing = smoothing;
    g_wenv_dsmooth = distance_smoothing;
    g_wenv_detail = far_detail;
    if (g_wenv_views.exchange(views) != views)
    {
        if (views)
            g_wenv_restart = true;
        dd_log(reshade::log::level::info, views ? "scene hook: water environment fallback past views on"
                                                : "scene hook: water environment fallback past views off");
    }
    const bool on = strength > 0.0f;
    if (g_wenv_on.exchange(on) != on)
    {
        if (on)
            g_wenv_restart = true;
        ++g_route_gen;
        dd_log(reshade::log::level::info, on ? "scene hook: water environment fallback on"
                                             : "scene hook: water environment fallback off");
    }
}
} // namespace scene
