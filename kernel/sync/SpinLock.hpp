// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/cpu.hpp"

#include <cstdint>

namespace Kernel::Sync {

// SMP Lock-Ordering Invariants (Epic #509):
//   1. Always acquire IrqSpinLock (masking local IRQs before spinning) for any lock
//      that may be taken in an interrupt handler or syscall/IRQ-shared path.
//   2. Outer-to-inner lock order: Process/VFS -> AddressSpace/PageCache -> Scheduler -> PFA/Heap ->
//      Console/Driver. Never acquire an outer lock while holding an inner lock.
//   3. Ticket SpinLock is strictly non-recursive; re-acquiring on the same CPU deadlocks.

// Fair FIFO ticket spinlock using portable compiler atomic builtins.
class SpinLock final {
  public:
    constexpr SpinLock() noexcept = default;
    ~SpinLock() noexcept = default;

    SpinLock(const SpinLock&) = delete;
    SpinLock& operator=(const SpinLock&) = delete;
    SpinLock(SpinLock&&) = delete;
    SpinLock& operator=(SpinLock&&) = delete;

    void lock() noexcept {
        const uint32_t my_ticket = __atomic_fetch_add(&m_next_ticket, 1U, __ATOMIC_RELAXED);
        while (__atomic_load_n(&m_serving_ticket, __ATOMIC_ACQUIRE) != my_ticket) {
            HAL::get_cpu().cpu_relax();
        }
    }

    [[nodiscard]] bool try_lock() noexcept {
        uint32_t expected = __atomic_load_n(&m_serving_ticket, __ATOMIC_RELAXED);
        const uint32_t next = __atomic_load_n(&m_next_ticket, __ATOMIC_RELAXED);
        if (expected != next) {
            return false;
        }
        return __atomic_compare_exchange_n(&m_next_ticket, &expected, expected + 1U, false,
                                           __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }

    void unlock() noexcept {
        const uint32_t next_serving = __atomic_load_n(&m_serving_ticket, __ATOMIC_RELAXED) + 1U;
        __atomic_store_n(&m_serving_ticket, next_serving, __ATOMIC_RELEASE);
        HAL::get_cpu().send_event();
    }

    [[nodiscard]] bool is_locked() const noexcept {
        const uint32_t serving = __atomic_load_n(&m_serving_ticket, __ATOMIC_RELAXED);
        const uint32_t next = __atomic_load_n(&m_next_ticket, __ATOMIC_RELAXED);
        return serving != next;
    }

  private:
    uint32_t m_next_ticket{0U};
    uint32_t m_serving_ticket{0U};
};

// RAII guard for SpinLock (does not alter local IRQ mask state).
class SpinLockGuard final {
  public:
    explicit SpinLockGuard(SpinLock& lock) noexcept : m_lock(lock) { m_lock.lock(); }
    ~SpinLockGuard() noexcept { m_lock.unlock(); }

    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;
    SpinLockGuard(SpinLockGuard&&) = delete;
    SpinLockGuard& operator=(SpinLockGuard&&) = delete;

  private:
    SpinLock& m_lock;
};

// IRQ-safe spinlock: disables local IRQs before acquiring the underlying SpinLock
// and restores prior IRQ state after releasing it.
class IrqSpinLock final {
  public:
    constexpr IrqSpinLock() noexcept = default;
    ~IrqSpinLock() noexcept = default;

    IrqSpinLock(const IrqSpinLock&) = delete;
    IrqSpinLock& operator=(const IrqSpinLock&) = delete;
    IrqSpinLock(IrqSpinLock&&) = delete;
    IrqSpinLock& operator=(IrqSpinLock&&) = delete;

    [[nodiscard]] bool lock_irqsave() noexcept {
        const bool irq_was_enabled = HAL::get_cpu().interrupts_enabled();
        HAL::get_cpu().disable_interrupts();
        m_lock.lock();
        return irq_was_enabled;
    }

    [[nodiscard]] bool try_lock_irqsave(bool& out_irq_was_enabled) noexcept {
        const bool irq_was_enabled = HAL::get_cpu().interrupts_enabled();
        HAL::get_cpu().disable_interrupts();
        if (m_lock.try_lock()) {
            out_irq_was_enabled = irq_was_enabled;
            return true;
        }
        if (irq_was_enabled) {
            HAL::get_cpu().enable_interrupts();
        }
        return false;
    }

    void unlock_irqrestore(bool irq_was_enabled) noexcept {
        m_lock.unlock();
        if (irq_was_enabled) {
            HAL::get_cpu().enable_interrupts();
        }
    }

    [[nodiscard]] bool is_locked() const noexcept { return m_lock.is_locked(); }

  private:
    SpinLock m_lock{};
};

// RAII guard for IrqSpinLock.
class IrqSpinLockGuard final {
  public:
    explicit IrqSpinLockGuard(IrqSpinLock& lock) noexcept
        : m_lock(lock), m_irq_was_enabled(m_lock.lock_irqsave()) {}

    ~IrqSpinLockGuard() noexcept { m_lock.unlock_irqrestore(m_irq_was_enabled); }

    IrqSpinLockGuard(const IrqSpinLockGuard&) = delete;
    IrqSpinLockGuard& operator=(const IrqSpinLockGuard&) = delete;
    IrqSpinLockGuard(IrqSpinLockGuard&&) = delete;
    IrqSpinLockGuard& operator=(IrqSpinLockGuard&&) = delete;

  private:
    IrqSpinLock& m_lock;
    bool m_irq_was_enabled{false};
};

} // namespace Kernel::Sync
