// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "input/InputQueue.hpp"

#include "process/Process.hpp"
#include "sync/SpinLock.hpp"

namespace Kernel::Input {

namespace {

InputQueue g_global_input_queue{};

} // namespace

InputQueue& InputQueue::instance() noexcept {
    return g_global_input_queue;
}

void InputQueue::reset() noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    m_head = 0U;
    m_tail = 0U;
    m_count = 0U;
    m_total_pushed.store(0ULL, std::memory_order_relaxed);
    m_dropped_count.store(0ULL, std::memory_order_relaxed);
}

void InputQueue::push(const InputEvent& event) noexcept {
    {
        const Sync::IrqSpinLockGuard guard(m_lock);

        if (m_count == INPUT_QUEUE_CAPACITY) {
            m_head = (m_head + 1U) % INPUT_QUEUE_CAPACITY;
            --m_count;
            m_dropped_count.fetch_add(1ULL, std::memory_order_relaxed);
        }

        m_ring[m_tail] = event;
        m_tail = (m_tail + 1U) % INPUT_QUEUE_CAPACITY;
        ++m_count;
        m_total_pushed.fetch_add(1ULL, std::memory_order_relaxed);
    }
    m_waiters.wake_all();
}

bool InputQueue::pop(InputEvent& out_event) noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (m_count == 0U) {
        return false;
    }

    out_event = m_ring[m_head];
    m_head = (m_head + 1U) % INPUT_QUEUE_CAPACITY;
    --m_count;
    return true;
}

size_t InputQueue::drain(InputEvent* out_events, size_t max_events) noexcept {
    if (out_events == nullptr || max_events == 0U) {
        return 0U;
    }

    const Sync::IrqSpinLockGuard guard(m_lock);
    size_t popped = 0U;
    while (popped < max_events && m_count > 0U) {
        out_events[popped++] = m_ring[m_head];
        m_head = (m_head + 1U) % INPUT_QUEUE_CAPACITY;
        --m_count;
    }
    return popped;
}

bool InputQueue::pop_blocking(InputEvent& out_event, bool nonblock) noexcept {
    while (true) {
        {
            const Sync::IrqSpinLockGuard guard(m_lock);
            if (m_count > 0U) {
                out_event = m_ring[m_head];
                m_head = (m_head + 1U) % INPUT_QUEUE_CAPACITY;
                --m_count;
                return true;
            }
            if (nonblock || Process::Process::current() == nullptr) {
                return false;
            }
            const auto* const cur = Process::Process::current();
            if (Process::has_unblocked_pending_signal(*cur)) {
                return false;
            }
        }
        m_waiters.sleep();
    }
}

bool InputQueue::empty() const noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    return m_count == 0U;
}

size_t InputQueue::size() const noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    return m_count;
}

} // namespace Kernel::Input