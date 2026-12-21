// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/cpu.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Process {
class Process;
} // namespace Kernel::Process

namespace Kernel::Scheduler {

inline constexpr uint32_t DEFAULT_TIMESLICE_TICKS = 4U;

class Runqueue final {
  public:
    constexpr Runqueue() noexcept = default;
    ~Runqueue() = default;

    Runqueue(const Runqueue&) = delete;
    Runqueue& operator=(const Runqueue&) = delete;
    Runqueue(Runqueue&&) = default;
    Runqueue& operator=(Runqueue&&) = default;

    void enqueue(Process::Process* proc) noexcept;
    Process::Process* dequeue() noexcept;
    void remove(Process::Process* proc) noexcept;

    [[nodiscard]] constexpr bool empty() const noexcept { return m_head == nullptr; }
    [[nodiscard]] constexpr size_t size() const noexcept { return m_count; }

  private:
    Process::Process* m_head{nullptr};
    Process::Process* m_tail{nullptr};
    size_t m_count{0U};
};

void init() noexcept;
void enqueue(Process::Process* proc) noexcept;
void remove(Process::Process* proc) noexcept;
void yield() noexcept;
void sleep_until_ns(uint64_t deadline_ns) noexcept;
void sleep_for_poll(const void* poll_ep = nullptr) noexcept;
void wake_poll_waiters() noexcept;
void wake_poll_waiters_for(const void* poll_key) noexcept;
void wake_expired_timer_waiters(uint64_t now_ns) noexcept;
void park_timer_waiter(Process::Process* proc, uint64_t deadline_ns) noexcept;
void park_poll_waiter(Process::Process* proc) noexcept;
[[nodiscard]] bool has_ready_processes() noexcept;
[[nodiscard]] bool is_in_atomic_context() noexcept;
void schedule() noexcept;
void finish_switch() noexcept;
void on_timer_tick(bool from_user) noexcept;
[[nodiscard]] uint64_t timer_ticks() noexcept;
void run_until_idle() noexcept;
void run_until_quiescent() noexcept;
[[noreturn]] void secondary_idle_loop() noexcept;
void stop_other_cpus() noexcept;
[[nodiscard]] HAL::KernelContext* idle_context() noexcept;

} // namespace Kernel::Scheduler