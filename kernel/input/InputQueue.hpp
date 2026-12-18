// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "input/InputEvent.hpp"
#include "process/wait_queue.hpp"
#include "sync/SpinLock.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Input {

inline constexpr size_t INPUT_QUEUE_CAPACITY = 256U;

class InputQueue final {
  public:
    constexpr InputQueue() noexcept = default;
    ~InputQueue() noexcept = default;

    InputQueue(const InputQueue&) = delete;
    InputQueue& operator=(const InputQueue&) = delete;
    InputQueue(InputQueue&&) = delete;
    InputQueue& operator=(InputQueue&&) = delete;

    [[nodiscard]] static InputQueue& instance() noexcept;

    void reset() noexcept;

    // Enqueues an event (safe from IRQ context). If full, drops the oldest event and
    // increments the overflow drop counter so recent hardware state is never stalled.
    void push(const InputEvent& event) noexcept;

    // Non-blocking pop of the oldest queued event. Returns false if empty.
    [[nodiscard]] bool pop(InputEvent& out_event) noexcept;

    // Drains up to `max_events` into `out_events`. Returns number of events popped.
    [[nodiscard]] size_t drain(InputEvent* out_events, size_t max_events) noexcept;

    // Blocks the current process on the input WaitQueue until at least one event arrives
    // (or returns immediately if `nonblock` is true and queue is empty).
    [[nodiscard]] bool pop_blocking(InputEvent& out_event, bool nonblock = false) noexcept;

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] size_t size() const noexcept;
    [[nodiscard]] uint64_t total_pushed() const noexcept {
        return m_total_pushed.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t dropped_count() const noexcept {
        return m_dropped_count.load(std::memory_order_relaxed);
    }

  private:
    mutable Sync::IrqSpinLock m_lock;
    InputEvent m_ring[INPUT_QUEUE_CAPACITY]{};
    size_t m_head{0U};
    size_t m_tail{0U};
    size_t m_count{0U};
    Process::WaitQueue m_waiters;
    std::atomic<uint64_t> m_total_pushed{0ULL};
    std::atomic<uint64_t> m_dropped_count{0ULL};
};

} // namespace Kernel::Input