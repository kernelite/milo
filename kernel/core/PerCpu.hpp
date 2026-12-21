// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::Process {
class Process;
} // namespace Kernel::Process

namespace Kernel::Core {

constexpr uint32_t MAX_CPUS = 8U;

// Cache-line-aligned per-CPU execution state, bound to the current core via HAL::CpuControl
// (TPIDR_EL1 on AArch64, thread-local pointer in host tests).
class alignas(64) PerCpu final {
  public:
    constexpr PerCpu() noexcept = default;
    ~PerCpu() noexcept = default;

    PerCpu(const PerCpu&) = delete;
    PerCpu& operator=(const PerCpu&) = delete;
    PerCpu(PerCpu&&) = delete;
    PerCpu& operator=(PerCpu&&) = delete;

    static void init_bsp(uint64_t mpidr) noexcept;
    static PerCpu* init_secondary(uint32_t cpu_id, uint64_t mpidr, uintptr_t kstack_top) noexcept;
    static void bind_current(PerCpu* cpu) noexcept;

    [[nodiscard]] static PerCpu& current() noexcept;
    [[nodiscard]] static PerCpu* try_current() noexcept;
    [[nodiscard]] static PerCpu* by_id(uint32_t cpu_id) noexcept;
    [[nodiscard]] static uint32_t online_count() noexcept;
    [[nodiscard]] static uint32_t current_cpu_id() noexcept;
    static void reset_for_test() noexcept;

    [[nodiscard]] uint32_t cpu_id() const noexcept { return m_cpu_id; }
    [[nodiscard]] uint64_t mpidr() const noexcept { return m_mpidr; }

    [[nodiscard]] bool is_online() const noexcept {
        return __atomic_load_n(&m_online, __ATOMIC_ACQUIRE);
    }
    void set_online(bool online) noexcept;

    [[nodiscard]] Process::Process* current_process() const noexcept { return m_current_process; }
    void set_current_process(Process::Process* proc) noexcept { m_current_process = proc; }

    [[nodiscard]] Process::Process* idle_process() const noexcept { return m_idle_process; }
    void set_idle_process(Process::Process* proc) noexcept { m_idle_process = proc; }

    [[nodiscard]] uintptr_t kernel_stack_top() const noexcept { return m_kernel_stack_top; }
    void set_kernel_stack_top(uintptr_t top) noexcept { m_kernel_stack_top = top; }

    [[nodiscard]] bool is_idle() const noexcept {
        return __atomic_load_n(&m_is_idle, __ATOMIC_ACQUIRE);
    }
    void set_idle(bool idle) noexcept { __atomic_store_n(&m_is_idle, idle, __ATOMIC_RELEASE); }

    [[nodiscard]] bool in_schedule() const noexcept { return m_in_schedule; }
    void set_in_schedule(bool active) noexcept { m_in_schedule = active; }

    [[nodiscard]] bool holds_sched_lock() const noexcept { return m_holds_sched_lock; }
    void set_holds_sched_lock(bool held) noexcept { m_holds_sched_lock = held; }

    [[nodiscard]] Process::Process* prev_switched_out() const noexcept {
        return m_prev_switched_out;
    }
    void set_prev_switched_out(Process::Process* proc) noexcept { m_prev_switched_out = proc; }

    [[nodiscard]] uint32_t irq_depth() const noexcept { return m_irq_depth; }
    void enter_irq() noexcept { ++m_irq_depth; }
    void exit_irq() noexcept {
        if (m_irq_depth > 0U) {
            --m_irq_depth;
        }
    }
    [[nodiscard]] bool in_irq() const noexcept { return m_irq_depth > 0U; }

    [[nodiscard]] uint32_t preempt_depth() const noexcept { return m_preempt_depth; }
    void preempt_disable() noexcept { ++m_preempt_depth; }
    void preempt_enable() noexcept {
        if (m_preempt_depth > 0U) {
            --m_preempt_depth;
        }
    }

    void inc_timer_ticks() noexcept {
        (void)__atomic_add_fetch(&m_timer_ticks, 1ULL, __ATOMIC_RELAXED);
    }
    [[nodiscard]] uint64_t timer_ticks() const noexcept {
        return __atomic_load_n(&m_timer_ticks, __ATOMIC_RELAXED);
    }

    void inc_ipi_count() noexcept {
        (void)__atomic_add_fetch(&m_ipi_count, 1ULL, __ATOMIC_RELAXED);
    }
    [[nodiscard]] uint64_t ipi_count() const noexcept {
        return __atomic_load_n(&m_ipi_count, __ATOMIC_RELAXED);
    }

  private:
    void reset_slot(uint32_t id, uint64_t hw_mpidr, uintptr_t kstack_top, bool online) noexcept;

    uint64_t m_mpidr{0ULL};
    Process::Process* m_current_process{nullptr};
    Process::Process* m_idle_process{nullptr};
    Process::Process* m_prev_switched_out{nullptr};
    uintptr_t m_kernel_stack_top{0U};
    uint64_t m_timer_ticks{0ULL};
    uint64_t m_ipi_count{0ULL};
    uint32_t m_cpu_id{0U};
    uint32_t m_irq_depth{0U};
    uint32_t m_preempt_depth{0U};
    bool m_online{false};
    bool m_is_idle{false};
    bool m_in_schedule{false};
    bool m_holds_sched_lock{false};
};

} // namespace Kernel::Core
