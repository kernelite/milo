// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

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
}

} // namespace Kernel::Shell::Tests