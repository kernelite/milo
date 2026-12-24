// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "process/wait_queue.hpp"

namespace Kernel::Sync {

// Sleeping mutual-exclusion lock backed by Process::WaitQueue.
// Must only be acquired in sleepable process/syscall context (never in IRQ handlers
// or while holding an IrqSpinLock / SpinLock).
class Mutex final {
  public:
    constexpr Mutex() noexcept = default;
    ~Mutex() noexcept = default;

    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    Mutex(Mutex&&) = delete;
    Mutex& operator=(Mutex&&) = delete;

    void lock() noexcept {
        while (__atomic_exchange_n(&m_locked, true, __ATOMIC_ACQUIRE)) {
            m_wq.sleep_if(
                [](void* ctx) noexcept -> bool {
                    const auto* self = static_cast<const Mutex*>(ctx);
                    return __atomic_load_n(&self->m_locked, __ATOMIC_ACQUIRE);
                },
                this);
        }
    }

    [[nodiscard]] bool try_lock() noexcept {
        return !__atomic_exchange_n(&m_locked, true, __ATOMIC_ACQUIRE);
    }

    void unlock() noexcept {
        __atomic_store_n(&m_locked, false, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        m_wq.wake_all();
    }

    [[nodiscard]] bool is_locked() const noexcept {
        return __atomic_load_n(&m_locked, __ATOMIC_RELAXED);
    }

  private:
    bool m_locked{false};
    Process::WaitQueue m_wq;
};

// RAII guard for Mutex.
class MutexGuard final {
  public:
    explicit MutexGuard(Mutex& lock) noexcept : m_lock(lock) { m_lock.lock(); }
    ~MutexGuard() noexcept { m_lock.unlock(); }

    MutexGuard(const MutexGuard&) = delete;
    MutexGuard& operator=(const MutexGuard&) = delete;
    MutexGuard(MutexGuard&&) = delete;
    MutexGuard& operator=(MutexGuard&&) = delete;

  private:
    Mutex& m_lock;
};

} // namespace Kernel::Sync
