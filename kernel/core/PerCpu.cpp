// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/PerCpu.hpp"

#include "hal/cpu.hpp"

namespace Kernel::Core {

namespace {
PerCpu g_per_cpu[MAX_CPUS]{};
uint32_t g_online_cpus = 0U;
} // namespace

void PerCpu::reset_slot(uint32_t id, uint64_t hw_mpidr, uintptr_t kstack_top,
                        bool online) noexcept {
    m_cpu_id = id;
    m_mpidr = hw_mpidr;
    m_current_process = nullptr;
    m_idle_process = nullptr;
    m_prev_switched_out = nullptr;
    m_kernel_stack_top = kstack_top;
    m_irq_depth = 0U;
    m_preempt_depth = 0U;
    m_in_schedule = false;
    m_holds_sched_lock = false;
    __atomic_store_n(&m_is_idle, false, __ATOMIC_RELAXED);
    __atomic_store_n(&m_timer_ticks, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&m_ipi_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&m_online, online, __ATOMIC_RELEASE);
}

void PerCpu::init_bsp(uint64_t mpidr) noexcept {
    for (uint32_t i = 0U; i < MAX_CPUS; ++i) {
        g_per_cpu[i].reset_slot(i, 0ULL, 0U, false);
    }
    g_per_cpu[0].reset_slot(0U, mpidr, 0U, true);
    __atomic_store_n(&g_online_cpus, 1U, __ATOMIC_RELEASE);
    bind_current(&g_per_cpu[0]);
}

PerCpu* PerCpu::init_secondary(uint32_t cpu_id, uint64_t mpidr, uintptr_t kstack_top) noexcept {
    if (cpu_id == 0U || cpu_id >= MAX_CPUS) {
        return nullptr;
    }
    PerCpu& slot = g_per_cpu[cpu_id];
    const bool was_online = slot.is_online();
    slot.reset_slot(cpu_id, mpidr, kstack_top, true);
    if (!was_online) {
        (void)__atomic_add_fetch(&g_online_cpus, 1U, __ATOMIC_ACQ_REL);
    }
    return &slot;
}

void PerCpu::bind_current(PerCpu* cpu) noexcept {
    HAL::get_cpu().set_per_cpu_pointer(reinterpret_cast<uintptr_t>(cpu));
}

PerCpu* PerCpu::try_current() noexcept {
    const uintptr_t ptr = HAL::get_cpu().get_per_cpu_pointer();
    return reinterpret_cast<PerCpu*>(ptr);
}

PerCpu& PerCpu::current() noexcept {
    PerCpu* const cur = try_current();
    if (cur != nullptr) {
        return *cur;
    }
    return g_per_cpu[0];
}

PerCpu* PerCpu::by_id(uint32_t cpu_id) noexcept {
    if (cpu_id >= MAX_CPUS) {
        return nullptr;
    }
    return &g_per_cpu[cpu_id];
}

uint32_t PerCpu::online_count() noexcept {
    const uint32_t count = __atomic_load_n(&g_online_cpus, __ATOMIC_ACQUIRE);
    return (count > 0U) ? count : 1U;
}

uint32_t PerCpu::current_cpu_id() noexcept {
    const PerCpu* const cur = try_current();
    if (cur != nullptr) {
        return cur->cpu_id();
    }
    return HAL::get_cpu().cpu_id();
}

void PerCpu::set_online(bool online) noexcept {
    const bool prev = __atomic_exchange_n(&m_online, online, __ATOMIC_ACQ_REL);
    if (!prev && online) {
        (void)__atomic_add_fetch(&g_online_cpus, 1U, __ATOMIC_ACQ_REL);
    } else if (prev && !online) {
        const uint32_t cur = __atomic_load_n(&g_online_cpus, __ATOMIC_RELAXED);
        if (cur > 0U) {
            (void)__atomic_sub_fetch(&g_online_cpus, 1U, __ATOMIC_ACQ_REL);
        }
    }
}

void PerCpu::reset_for_test() noexcept {
    for (uint32_t i = 0U; i < MAX_CPUS; ++i) {
        g_per_cpu[i].reset_slot(i, 0ULL, 0U, false);
    }
    __atomic_store_n(&g_online_cpus, 0U, __ATOMIC_RELEASE);
    bind_current(nullptr);
}

} // namespace Kernel::Core
