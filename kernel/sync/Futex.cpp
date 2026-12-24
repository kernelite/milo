// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "sync/Futex.hpp"

#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "process/wait_queue.hpp"
#include "sync/SpinLock.hpp"
#include "time/Duration.hpp"
#include "uapi/errno.hpp"
#include "uapi/sys.hpp"

namespace Kernel::Sync {

namespace {

constexpr size_t kFutexBuckets = 64U;
constexpr size_t kMaxFutexWaiters = 512U;
constexpr uint64_t kNsPerSec = 1000000000ULL;

struct FutexWaiter {
    bool active{false};
    bool woken{false};
    uint32_t bitset{Kernel::UAPI::FUTEX_BITSET_MATCH_ANY};
    uintptr_t key_paddr{0U};
    Kernel::Process::Process* proc{nullptr};
};

FutexWaiter g_futex_waiters[kMaxFutexWaiters]{};
Kernel::Process::WaitQueue g_futex_buckets[kFutexBuckets]{};

[[nodiscard]] size_t futex_bucket_index(uintptr_t key_paddr) noexcept {
    return (key_paddr >> 2U) % kFutexBuckets;
}

[[nodiscard]] uint64_t monotonic_now_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    if (freq == 0ULL) {
        return 0ULL;
    }
    const uint64_t secs = ticks / freq;
    const uint64_t rem = ticks % freq;
    return (secs * kNsPerSec) + ((rem * kNsPerSec) / freq);
}

[[nodiscard]] bool resolve_futex_key(Kernel::MM::AddressSpace& as, uintptr_t uaddr,
                                     uintptr_t& out_paddr) noexcept {
    out_paddr = 0U;
    if ((uaddr & 3U) != 0U || uaddr >= Kernel::MM::user_addr_space_limit()) {
        return false;
    }
    const uintptr_t root = as.root_paddr();
    if (root == 0U) {
        return false;
    }
    HAL::PageFlags flags = HAL::PageFlags::None;
    if (as.query_user_page(uaddr, out_paddr, flags)) {
        return true;
    }
    if (HAL::AddressSpaceBackend::resolve_demand_zero_page(root, uaddr, false, out_paddr)) {
        return true;
    }
    return Kernel::MM::AddressSpace::resolve_file_backed_page(root, uaddr, false, false, out_paddr);
}

} // namespace

constinit IrqSpinLock g_futex_lock{};

void futex_reset() noexcept {
    {
        const IrqSpinLockGuard irq_guard(g_futex_lock);
        for (auto& slot : g_futex_waiters) {
            slot = FutexWaiter{};
        }
    }
    for (auto& bucket : g_futex_buckets) {
        bucket.wake_all();
    }
}

int64_t futex_wake_bitset_in_as(Kernel::MM::AddressSpace& as, uintptr_t uaddr, uint32_t max_wake,
                                uint32_t bitset) noexcept {
    if ((uaddr & 3U) != 0U || bitset == 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if (uaddr >= Kernel::MM::user_addr_space_limit()) {
        return Kernel::UAPI::ERR_EFAULT;
    }
    if (max_wake == 0U) {
        return 0;
    }

    uintptr_t key_paddr = 0U;
    if (!resolve_futex_key(as, uaddr, key_paddr)) {
        return Kernel::UAPI::ERR_EFAULT;
    }

    uint32_t woken_count = 0U;
    Kernel::Process::Process* woken_procs[kMaxFutexWaiters]{};
    {
        const IrqSpinLockGuard irq_guard(g_futex_lock);
        for (auto& waiter : g_futex_waiters) {
            if (woken_count >= max_wake) {
                break;
            }
            if (waiter.active && !waiter.woken && waiter.key_paddr == key_paddr &&
                (waiter.bitset & bitset) != 0U) {
                waiter.woken = true;
                woken_procs[woken_count] = waiter.proc;
                ++woken_count;
            }
        }
    }

    if (woken_count > 0U) {
        for (uint32_t idx = 0U; idx < woken_count; ++idx) {
            if (woken_procs[idx] != nullptr) {
                Kernel::Scheduler::enqueue(woken_procs[idx]);
            }
        }
        g_futex_buckets[futex_bucket_index(key_paddr)].wake_all();
    }

    return static_cast<int64_t>(woken_count);
}

int64_t futex_wake_in_as(Kernel::MM::AddressSpace& as, uintptr_t uaddr,
                         uint32_t max_wake) noexcept {
    return futex_wake_bitset_in_as(as, uaddr, max_wake, Kernel::UAPI::FUTEX_BITSET_MATCH_ANY);
}

int64_t futex_wake_bitset(uintptr_t uaddr, uint32_t max_wake, uint32_t bitset) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    return futex_wake_bitset_in_as(proc->address_space(), uaddr, max_wake, bitset);
}

int64_t futex_wake(uintptr_t uaddr, uint32_t max_wake) noexcept {
    return futex_wake_bitset(uaddr, max_wake, Kernel::UAPI::FUTEX_BITSET_MATCH_ANY);
}

int64_t futex_wait_bitset(uintptr_t uaddr, uint32_t expected_val, uint32_t bitset, bool has_timeout,
                          uint64_t timeout_ns, bool abs_timeout, bool clock_realtime) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if ((uaddr & 3U) != 0U || bitset == 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    uintptr_t key_paddr = 0U;
    if (!resolve_futex_key(proc->address_space(), uaddr, key_paddr)) {
        return Kernel::UAPI::ERR_EFAULT;
    }

    uint32_t cur_val = 0U;
    if (Kernel::MM::copy_from_user(proc->address_space(), &cur_val, uaddr, sizeof(cur_val)) < 0) {
        return Kernel::UAPI::ERR_EFAULT;
    }
    if (cur_val != expected_val) {
        return Kernel::UAPI::ERR_EAGAIN;
    }

    uint64_t deadline_ns = 0ULL;
    if (has_timeout) {
        if (abs_timeout) {
            if (clock_realtime) {
                constexpr uint64_t wall_offset_ns =
                    Kernel::Time::DEFAULT_WALL_EPOCH_SECS * Kernel::Time::Duration::NS_PER_SEC;
                deadline_ns = (timeout_ns > wall_offset_ns) ? (timeout_ns - wall_offset_ns) : 0ULL;
            } else {
                deadline_ns = timeout_ns;
            }
        } else {
            deadline_ns = monotonic_now_ns() + timeout_ns;
        }
    }

    size_t waiter_idx = kMaxFutexWaiters;
    {
        const IrqSpinLockGuard irq_guard(g_futex_lock);
        // Re-check atomically under IrqGuard before enqueuing
        const auto* const word_kva =
            reinterpret_cast<const volatile uint32_t*>(Kernel::MM::phys_to_virt(key_paddr));
        if (*word_kva != expected_val) {
            return Kernel::UAPI::ERR_EAGAIN;
        }
        for (size_t idx = 0U; idx < kMaxFutexWaiters; ++idx) {
            if (!g_futex_waiters[idx].active) {
                g_futex_waiters[idx] = FutexWaiter{
                    .active = true,
                    .woken = false,
                    .bitset = bitset,
                    .key_paddr = key_paddr,
                    .proc = proc,
                };
                waiter_idx = idx;
                break;
            }
        }
    }

    if (waiter_idx >= kMaxFutexWaiters) {
        return Kernel::UAPI::ERR_ENOMEM;
    }

    int64_t result = 0;

    while (true) {
        uintptr_t current_key_paddr = 0U;
        {
            const IrqSpinLockGuard irq_guard(g_futex_lock);
            if (g_futex_waiters[waiter_idx].woken) {
                g_futex_waiters[waiter_idx] = FutexWaiter{};
                result = 0;
                break;
            }
            if (has_timeout && monotonic_now_ns() >= deadline_ns) {
                g_futex_waiters[waiter_idx] = FutexWaiter{};
                result = Kernel::UAPI::ERR_ETIMEDOUT;
                break;
            }
            if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
                g_futex_waiters[waiter_idx] = FutexWaiter{};
                result = Kernel::UAPI::ERR_EINTR;
                break;
            }
            current_key_paddr = g_futex_waiters[waiter_idx].key_paddr;
        }
        if (has_timeout) {
            Kernel::Scheduler::sleep_until_ns(deadline_ns);
        } else {
            g_futex_buckets[futex_bucket_index(current_key_paddr)].sleep();
        }
    }

    return result;
}

int64_t futex_wait(uintptr_t uaddr, uint32_t expected_val, bool has_timeout, uint64_t timeout_ns,
                   bool abs_timeout) noexcept {
    return futex_wait_bitset(uaddr, expected_val, Kernel::UAPI::FUTEX_BITSET_MATCH_ANY, has_timeout,
                             timeout_ns, abs_timeout, false);
}

int64_t futex_requeue(uintptr_t uaddr1, uintptr_t uaddr2, uint32_t max_wake, uint32_t max_requeue,
                      bool has_cmp_val, uint32_t cmp_val) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if ((uaddr1 & 3U) != 0U || (uaddr2 & 3U) != 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if (uaddr1 >= Kernel::MM::user_addr_space_limit() ||
        uaddr2 >= Kernel::MM::user_addr_space_limit()) {
        return Kernel::UAPI::ERR_EFAULT;
    }

    uintptr_t key1_paddr = 0U;
    uintptr_t key2_paddr = 0U;
    if (!resolve_futex_key(proc->address_space(), uaddr1, key1_paddr) ||
        !resolve_futex_key(proc->address_space(), uaddr2, key2_paddr)) {
        return Kernel::UAPI::ERR_EFAULT;
    }

    uint32_t woken_count = 0U;
    uint32_t requeued_count = 0U;
    Kernel::Process::Process* woken_procs[kMaxFutexWaiters]{};
    {
        const IrqSpinLockGuard irq_guard(g_futex_lock);
        if (has_cmp_val) {
            const auto* const word_kva =
                reinterpret_cast<const volatile uint32_t*>(Kernel::MM::phys_to_virt(key1_paddr));
            if (*word_kva != cmp_val) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
        }

        for (auto& waiter : g_futex_waiters) {
            if (!waiter.active || waiter.woken || waiter.key_paddr != key1_paddr) {
                continue;
            }
            if (woken_count < max_wake) {
                waiter.woken = true;
                woken_procs[woken_count] = waiter.proc;
                ++woken_count;
            } else if (requeued_count < max_requeue) {
                waiter.key_paddr = key2_paddr;
                ++requeued_count;
            } else {
                break;
            }
        }
    }

    if (woken_count > 0U || requeued_count > 0U) {
        for (uint32_t idx = 0U; idx < woken_count; ++idx) {
            if (woken_procs[idx] != nullptr) {
                Kernel::Scheduler::enqueue(woken_procs[idx]);
            }
        }
        g_futex_buckets[futex_bucket_index(key1_paddr)].wake_all();
    }

    return static_cast<int64_t>(woken_count) + static_cast<int64_t>(requeued_count);
}

} // namespace Kernel::Sync
