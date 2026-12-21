// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Process {

class Process;

class WaitQueue {
  public:
    constexpr WaitQueue() = default;

    void sleep() noexcept;
    void sleep_if(bool (*should_sleep)(void* ctx) noexcept, void* ctx) noexcept;
    void park(Process* proc) noexcept;
    void wake_one() noexcept;
    void wake_all() noexcept;
    void wake_if(bool (*predicate)(const Process&, uint64_t) noexcept, uint64_t ctx) noexcept;
    void remove(Process* proc) noexcept;
    void reset() noexcept {
        const Sync::IrqSpinLockGuard guard(m_lock);
        m_head = nullptr;
        m_tail = nullptr;
        m_count = 0U;
    }

    [[nodiscard]] bool empty() const noexcept { return m_head == nullptr; }
    [[nodiscard]] size_t size() const noexcept { return m_count; }

  private:
    mutable Sync::IrqSpinLock m_lock;
    Process* m_head{nullptr};
    Process* m_tail{nullptr};
    size_t m_count{0U};

    void enqueue(Process* proc) noexcept;
    Process* dequeue() noexcept;
};

} // namespace Kernel::Process