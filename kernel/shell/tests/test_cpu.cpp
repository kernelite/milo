// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/PerCpu.hpp"
#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstdint>

namespace {

void dummy_spi_probe_handler(uint32_t irq, void* context) noexcept {
    auto* const observed_irq = static_cast<uint32_t*>(context);
    if (observed_irq != nullptr) {
        *observed_irq = irq;
    }
}

} // namespace

namespace Kernel::Shell::Tests {

void cmd_test_cpu() noexcept {
    Kernel::Log::info(kTestTag, "Testing CPU HAL Interrupt Management & GICv2...");
    const bool initial_state = HAL::get_cpu().interrupts_enabled();

    HAL::get_cpu().disable_interrupts();
    assert_test(!HAL::get_cpu().interrupts_enabled(), "Interrupts disabled via HAL");

    HAL::get_cpu().enable_interrupts();
    assert_test(HAL::get_cpu().interrupts_enabled(), "Interrupts enabled via HAL");

    if (!initial_state) {
        HAL::get_cpu().disable_interrupts();
    }

    assert_test(HAL::Platform::irq_is_initialized() &&
                    HAL::Platform::irq_is_enabled(HAL::Platform::timer_irq_id()),
                "GICv2 initialized with Timer PPI 30 enabled");

    const uint32_t probe_spi_irq = HAL::Platform::probe_spi_irq_id();
    uint32_t dispatched_irq = 0U;
    const bool initially_free = !HAL::Platform::irq_has_handler(probe_spi_irq);
    const bool reg_ok =
        initially_free && HAL::Platform::irq_register_handler(
                              probe_spi_irq, &dummy_spi_probe_handler, &dispatched_irq,
                              Kernel::Drivers::IRQ::IrqTriggerMode::LevelHigh);
    const bool disp_ok =
        reg_ok && HAL::Platform::irq_dispatch(probe_spi_irq) && (dispatched_irq == probe_spi_irq);
    const bool unreg_ok = HAL::Platform::irq_unregister_handler(probe_spi_irq) &&
                          !HAL::Platform::irq_has_handler(probe_spi_irq);
    assert_test(reg_ok && disp_ok && unreg_ok,
                "GICv2 SPI registration, dispatch, and unregistration round-trip succeeded");

    const uint32_t online = Kernel::Core::PerCpu::online_count();
    assert_test(online >= 1U && Kernel::Core::PerCpu::current_cpu_id() == 0U,
                "BSP PerCpu online with cpu_id=0");

    if (online > 1U) {
        bool all_ipi_ok = true;
        bool all_timer_ok = true;
        for (uint32_t cpu = 1U; cpu < online; ++cpu) {
            const auto* const slot = Kernel::Core::PerCpu::by_id(cpu);
            if (slot == nullptr || !slot->is_online()) {
                all_ipi_ok = false;
                all_timer_ok = false;
                continue;
            }
            const uint64_t before_ipi = slot->ipi_count();
            HAL::get_cpu().send_ipi(1U << cpu, HAL::IpiVector::Reschedule);
            for (uint32_t spin = 0U; spin < 2000000U; ++spin) {
                if (slot->ipi_count() > before_ipi) {
                    break;
                }
                HAL::get_cpu().cpu_relax();
            }
            if (slot->ipi_count() <= before_ipi) {
                all_ipi_ok = false;
            }
            for (uint32_t spin = 0U; spin < 5000000U; ++spin) {
                if (slot->timer_ticks() > 0ULL) {
                    break;
                }
                HAL::get_cpu().cpu_relax();
            }
            if (slot->timer_ticks() == 0ULL) {
                all_timer_ok = false;
            }
        }
        assert_test(all_ipi_ok, "GICv2 SGI IPI delivered to all online secondary CPUs");
        assert_test(all_timer_ok, "Per-CPU PPI timer ticks observed on all online secondary CPUs");
    }
}

} // namespace Kernel::Shell::Tests