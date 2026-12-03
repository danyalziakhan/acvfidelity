#pragma once

// The pass capacity P the game works with, from the record consumers' instance stream (lod_stream.cpp).
// Pure logic, tested with fake bindings.
//
// The record consumers read each instance's record index from an R32_UINT per-instance stream, and E6CA starts a draw
// up to P instances in. An instance past the stream's last entry reads outside it. So P is the smaller of ours (the
// startup maximum the buffers were made for) and the entries of the smallest stream view seen (SizeInBytes / stride
// as IASetVertexBuffers set it). Until a view was read, or when none can be, P is the game's own 131,072.
//
// P only goes down once set: a later, smaller view lowers it; a larger one never raises it (raising detail limits in
// place crashed the game 3 of 3 times in the debug runs).

#include <algorithm>
#include <cstdint>

class pass_policy
{
public:
    static const uint32_t GAME = 131072;
    // Frames after the first readable view before P is applied (more consumer draws are seen meanwhile), and frames
    // after start with no readable view before the stream counts as unreadable.
    static const uint32_t SETTLE = 120;
    static const uint32_t TIMEOUT = 3600;

    enum state_t
    {
        waiting,
        measured,
        unreadable
    };

    explicit pass_policy(uint32_t ours) : m_ours(ours) {}

    // A consumer draw's stream view. A view with no size or stride is not readable and is ignored.
    void view(uint64_t size_bytes, uint32_t stride)
    {
        if (size_bytes == 0 || stride == 0)
        {
            ++m_unreadable_views;
            return;
        }
        const uint64_t e = size_bytes / stride;
        const uint32_t entries = uint32_t(std::min<uint64_t>(e, 0xFFFFFFFFu));
        if (entries < m_min)
            m_min = entries;
        if (m_first_view < 0)
            m_first_view = int64_t(m_frames);
    }

    // Once a frame. Returns true when P changed this frame.
    bool frame()
    {
        ++m_frames;
        if (m_state == waiting)
        {
            if (m_first_view >= 0 && m_frames - uint64_t(m_first_view) >= SETTLE)
                m_state = measured;
            else if (m_first_view < 0 && m_frames >= TIMEOUT)
                m_state = unreadable;
        }
        const uint32_t now = p();
        const bool changed = now != m_applied;
        m_applied = now;
        return changed;
    }

    uint32_t p() const
    {
        return m_state == measured ? std::min(m_ours, m_min) : GAME;
    }
    state_t state() const { return m_state; }
    uint32_t smallest_view() const { return m_min; }
    uint32_t unreadable_views() const { return m_unreadable_views; }
    // Detail above the game's may rise once P is decided either way.
    bool decided() const { return m_state != waiting; }

private:
    uint32_t m_ours;
    uint32_t m_min = 0xFFFFFFFFu;
    uint32_t m_applied = GAME; // P as of the last frame()
    uint64_t m_frames = 0;
    int64_t m_first_view = -1;
    uint32_t m_unreadable_views = 0;
    state_t m_state = waiting;
};
