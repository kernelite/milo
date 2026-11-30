// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "hal/cpu.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"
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

    assert_test(HAL::QemuVirt::GicV2::is_initialized() &&
                    HAL::QemuVirt::GicV2::is_irq_enabled(HAL::QemuVirt::TIMER_PPI_IRQ),
                "GICv2 initialized with Timer PPI 30 enabled");

    // Verify synthetic SPI registration, software dispatch, and clean unregistration on an unused
    // SPI outside QEMU virt's Virtio-MMIO range (INTIDs 48..79)
    constexpr uint32_t PROBE_SPI_IRQ = 96U;
    uint32_t dispatched_irq = 0U;
    const bool initially_free = !HAL::QemuVirt::GicV2::has_handler(PROBE_SPI_IRQ);
    const bool reg_ok =
        initially_free && HAL::QemuVirt::GicV2::register_spi_handler(
                              PROBE_SPI_IRQ, &dummy_spi_probe_handler, &dispatched_irq,
                              Kernel::Drivers::IRQ::IrqTriggerMode::LevelHigh);
    const bool disp_ok = reg_ok && HAL::QemuVirt::GicV2::dispatch_irq(PROBE_SPI_IRQ) &&
                         (dispatched_irq == PROBE_SPI_IRQ);
    const bool unreg_ok = HAL::QemuVirt::GicV2::unregister_spi_handler(PROBE_SPI_IRQ) &&
                          !HAL::QemuVirt::GicV2::has_handler(PROBE_SPI_IRQ);
    assert_test(reg_ok && disp_ok && unreg_ok,
                "GICv2 SPI registration, dispatch, and unregistration round-trip succeeded");
}

} // namespace Kernel::Shell::Tests