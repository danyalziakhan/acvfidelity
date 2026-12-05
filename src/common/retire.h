#pragma once

// Our textures that were replaced while the game runs (a new size or format). Lists recorded before the replacement
// may still read the old texture on the GPU, so it is released only once the GPU has finished a list recorded MARGIN
// frames after it was replaced, and at least MIN_FRAMES presents later.
//
// Each record of our passes ends with a WriteBufferImmediate MARKER_OUT of its frame count + 1 into a mapped readback
// word. MARKER_OUT writes after every earlier command of that list, and the game's lists run in order on its queue.
// Nothing is released before a marker lands. Without ID3D12GraphicsCommandList2 or the readback word nothing ever is
// (as before: kept until the device goes). Tested on WARP.
//
// signal() at each present puts a fence of the frame count + 1 on the present queue, after every list of that frame.
// It counts as that frame's marker, so textures dropped while none of our passes record are still released.

#include <d3d12.h>

#include <cstdint>
#include <mutex>
#include <vector>

class retire_list
{
public:
    static const uint64_t MARGIN = 3;
    static const uint64_t MIN_FRAMES = 8;

    bool init(ID3D12Device *device)
    {
        if (m_buffer != nullptr)
            return true;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 256;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void *p = nullptr;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&m_buffer))) ||
            FAILED(m_buffer->Map(0, nullptr, &p)))
        {
            if (m_buffer != nullptr)
                m_buffer->Release();
            m_buffer = nullptr;
            return false;
        }
        m_word = static_cast<volatile uint32_t *>(p);
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
            m_fence = nullptr;
        return true;
    }

    // At a present of frame `frame` (presents so far), on the queue that presents.
    void signal(ID3D12CommandQueue *queue, uint64_t frame)
    {
        if (m_fence != nullptr && queue != nullptr)
            queue->Signal(m_fence, frame + 1);
    }

    // At the end of a record of our passes on `list`, recorded during frame `frame` (presents so far).
    void mark(ID3D12GraphicsCommandList *list, uint64_t frame)
    {
        if (m_buffer == nullptr || list == nullptr)
            return;
        ID3D12GraphicsCommandList2 *list2 = nullptr;
        if (FAILED(list->QueryInterface(IID_PPV_ARGS(&list2))) || list2 == nullptr)
            return;
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p = {m_buffer->GetGPUVirtualAddress(), uint32_t(frame + 1)};
        const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        list2->WriteBufferImmediate(1, &p, &mode);
        list2->Release();
    }

    // A texture no new list will use from frame `frame` on.
    void retire(ID3D12Resource *res, uint64_t frame)
    {
        if (res == nullptr)
            return;
        std::lock_guard lock(m_lock);
        m_list.push_back({res, frame});
    }

    // Once a frame: releases what the GPU is done with. Returns how many were released. `before` sees each one right
    // before its release (for a ledger), when given.
    uint32_t release(uint64_t now, void (*before)(ID3D12Resource *) = nullptr)
    {
        const uint64_t done = this->done(); // frame + 1 of the newest finished marker
        if (done == 0)
            return 0;
        std::lock_guard lock(m_lock);
        uint32_t n = 0;
        for (size_t i = 0; i < m_list.size();)
        {
            const entry &e = m_list[i];
            if (done - 1 >= e.frame + MARGIN && now >= e.frame + MIN_FRAMES)
            {
                if (before != nullptr)
                    before(e.res);
                e.res->Release();
                m_list[i] = m_list.back();
                m_list.pop_back();
                ++n;
            }
            else
                ++i;
        }
        return n;
    }

    // The newest finished marker or fence (frame + 1), 0 before the first.
    uint64_t done() const
    {
        const uint64_t word = m_word != nullptr ? uint64_t(*m_word) : 0;
        const uint64_t fence = m_fence != nullptr ? m_fence->GetCompletedValue() : 0;
        return fence == UINT64_MAX ? word : (word > fence ? word : fence); // UINT64_MAX: device removed
    }
    size_t held()
    {
        std::lock_guard lock(m_lock);
        return m_list.size();
    }

private:
    struct entry
    {
        ID3D12Resource *res;
        uint64_t frame;
    };
    ID3D12Resource *m_buffer = nullptr;
    volatile uint32_t *m_word = nullptr;
    ID3D12Fence *m_fence = nullptr;
    std::mutex m_lock;
    std::vector<entry> m_list;
};
