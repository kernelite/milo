// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/irq/gicv2.hpp"
#include "hal/cpu.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::Drivers::IRQ;

constexpr uintptr_t GICD_CTLR_OFF = 0x000U;
constexpr uintptr_t GICD_TYPER_OFF = 0x004U;
constexpr uintptr_t GICD_IGROUPR_OFF = 0x080U;
constexpr uintptr_t GICD_ISENABLER_OFF = 0x100U;
constexpr uintptr_t GICD_ICENABLER_OFF = 0x180U;
constexpr uintptr_t GICD_ICPENDR_OFF = 0x280U;
constexpr uintptr_t GICD_ICACTIVER_OFF = 0x380U;
constexpr uintptr_t GICD_IPRIORITYR_OFF = 0x400U;
constexpr uintptr_t GICD_ITARGETSR_OFF = 0x800U;
constexpr uintptr_t GICD_ICFGR_OFF = 0xC00U;

constexpr uintptr_t GICC_CTLR_OFF = 0x000U;
constexpr uintptr_t GICC_PMR_OFF = 0x004U;
constexpr uintptr_t GICC_IAR_OFF = 0x00CU;
constexpr uintptr_t GICC_EOIR_OFF = 0x010U;

struct SimulatedGicMmio {
    alignas(16) std::array<uint32_t, 0x1000U / sizeof(uint32_t)> gicd{};
    alignas(16) std::array<uint32_t, 0x1000U / sizeof(uint32_t)> gicc{};

    [[nodiscard]] uintptr_t gicd_addr() noexcept {
        return reinterpret_cast<uintptr_t>(gicd.data());
    }

    [[nodiscard]] uintptr_t gicc_addr() noexcept {
        return reinterpret_cast<uintptr_t>(gicc.data());
    }

    [[nodiscard]] uint32_t read_gicd(uintptr_t offset) const noexcept {
        return gicd[offset / sizeof(uint32_t)];
    }

    void write_gicd(uintptr_t offset, uint32_t val) noexcept {
        gicd[offset / sizeof(uint32_t)] = val;
    }

    [[nodiscard]] uint32_t read_gicc(uintptr_t offset) const noexcept {
        return gicc[offset / sizeof(uint32_t)];
    }

    void write_gicc(uintptr_t offset, uint32_t val) noexcept {
        gicc[offset / sizeof(uint32_t)] = val;
    }
};

struct HandlerAudit {
    uint32_t call_count{0U};
    uint32_t last_irq{0U};
    bool irqs_enabled_during_callback{false};
};

void record_irq_callback(uint32_t irq, void* context) noexcept {
    auto* const audit = static_cast<HandlerAudit*>(context);
    if (audit != nullptr) {
        ++audit->call_count;
        audit->last_irq = irq;
        audit->irqs_enabled_during_callback = HAL::get_cpu().interrupts_enabled();
    }
}

} // namespace

TEST_CASE("GicV2 initializes distributor and CPU interface cleanly", "[irq][gicv2]") {
    HostTest::reset_host_hal();
    SimulatedGicMmio mmio{};

    // ITLinesNumber = 7 -> (7 + 1) * 32 = 256 supported IRQ lines
    mmio.write_gicd(GICD_TYPER_OFF, 7U);
    mmio.write_gicd(GICD_IGROUPR_OFF, 0xFFFFFFFFU);
    mmio.write_gicd(GICD_IGROUPR_OFF + 4U, 0xFFFFFFFFU);

    GicV2::set_mmio_bases(mmio.gicd_addr(), mmio.gicc_addr());
    GicV2::init(0U, 0U);

    CHECK(GicV2::is_initialized());
    CHECK(GicV2::supported_irq_lines() == 256U);
    CHECK(mmio.read_gicd(GICD_CTLR_OFF) == 1U);
    CHECK(mmio.read_gicc(GICC_CTLR_OFF) == 1U);
    CHECK(mmio.read_gicc(GICC_PMR_OFF) == 0xF0U);

    // Bank 0 & Bank 1 disabled, pending/active cleared, Group 0 assigned
    CHECK(mmio.read_gicd(GICD_IGROUPR_OFF) == 0U);
    CHECK(mmio.read_gicd(GICD_IGROUPR_OFF + 4U) == 0U);
    CHECK(mmio.read_gicd(GICD_ICENABLER_OFF) == 0xFFFFFFFFU);
    CHECK(mmio.read_gicd(GICD_ICPENDR_OFF) == 0xFFFFFFFFU);
    CHECK(mmio.read_gicd(GICD_ICACTIVER_OFF) == 0xFFFFFFFFU);

    // Default priorities (0x80) and CPU 0 target routing for SPIs
    CHECK(mmio.read_gicd(GICD_IPRIORITYR_OFF + 32U) == 0x80808080U);
    CHECK(mmio.read_gicd(GICD_ITARGETSR_OFF + 32U) == 0x01010101U);
}

TEST_CASE("GicV2 SPI/PPI registration, trigger modes, dispatch, and EOI guards", "[irq][gicv2]") {
    HostTest::reset_host_hal();
    SimulatedGicMmio mmio{};
    mmio.write_gicd(GICD_TYPER_OFF, 7U);

    GicV2::set_mmio_bases(mmio.gicd_addr(), mmio.gicc_addr());
    GicV2::init(0U, 0U);

    // Enable CPU IRQs prior to registration to verify IrqGuard preserves prior IRQ state
    HAL::get_cpu().enable_interrupts();
    REQUIRE(HAL::get_cpu().interrupts_enabled());

    HandlerAudit virtio_audit{};
    HandlerAudit timer_audit{};

    // Reject invalid registrations
    CHECK_FALSE(GicV2::register_spi_handler(30U, &record_irq_callback, &virtio_audit));
    CHECK_FALSE(GicV2::register_spi_handler(1020U, &record_irq_callback, &virtio_audit));
    CHECK_FALSE(GicV2::register_spi_handler(48U, nullptr, &virtio_audit));
    CHECK_FALSE(GicV2::register_spi_handler(48U, &record_irq_callback, &virtio_audit,
                                            IrqTriggerMode::LevelHigh, 0x80U, 0U));
    CHECK_FALSE(GicV2::register_ppi_handler(32U, &record_irq_callback, &timer_audit));
    CHECK_FALSE(GicV2::register_ppi_handler(30U, nullptr, &timer_audit));
    CHECK(HAL::get_cpu().interrupts_enabled());

    // Register VirtIO-MMIO SPI 48 (EdgeRising, priority 0x40, CPU target 0x01)
    REQUIRE(GicV2::register_spi_handler(48U, &record_irq_callback, &virtio_audit,
                                        IrqTriggerMode::EdgeRising, 0x40U, 0x01U));
    CHECK(GicV2::has_handler(48U));
    CHECK(GicV2::is_irq_enabled(48U));
    CHECK(HAL::get_cpu().interrupts_enabled());

    // Verify bank 1 bit 16 (48 % 32 == 16) enabled & cleared pending
    CHECK((mmio.read_gicd(GICD_ISENABLER_OFF + 4U) & (1U << 16U)) != 0U);
    CHECK((mmio.read_gicd(GICD_ICPENDR_OFF + 4U) & (1U << 16U)) != 0U);

    // Verify priority byte 0 at offset 48 == 0x40 and edge-rising ICFGR bits [1:0] == 0b10
    CHECK((mmio.read_gicd(GICD_IPRIORITYR_OFF + 48U) & 0xFFU) == 0x40U);
    const uintptr_t icfgr_48_off = GICD_ICFGR_OFF + (static_cast<uintptr_t>(48U / 16U) * 4U);
    CHECK((mmio.read_gicd(icfgr_48_off) & 0x3U) == 0x2U);

    // Register Timer PPI 30 (priority 0x20)
    REQUIRE(GicV2::register_ppi_handler(30U, &record_irq_callback, &timer_audit, 0x20U));
    CHECK(GicV2::has_handler(30U));
    CHECK(GicV2::is_irq_enabled(30U));
    CHECK((mmio.read_gicd(GICD_ISENABLER_OFF) & (1U << 30U)) != 0U);

    // Simulate acknowledge -> dispatch -> EOI for SPI 48
    mmio.write_gicc(GICC_IAR_OFF, 48U | (1U << 10U)); // CPUID bits masked out by acknowledge_irq()
    const uint32_t acked = GicV2::acknowledge_irq();
    CHECK(acked == 48U);
    CHECK(GicV2::dispatch_irq(acked));
    CHECK(virtio_audit.call_count == 1U);
    CHECK(virtio_audit.last_irq == 48U);
    CHECK(virtio_audit.irqs_enabled_during_callback);

    GicV2::end_of_interrupt(acked);
    CHECK(mmio.read_gicc(GICC_EOIR_OFF) == 48U);

    // Spurious INTID (1023) must not write EOIR
    mmio.write_gicc(GICC_EOIR_OFF, 0U);
    GicV2::end_of_interrupt(1023U);
    CHECK(mmio.read_gicc(GICC_EOIR_OFF) == 0U);

    // Unregister SPI 48 and verify dispatch returns false cleanly
    CHECK(GicV2::unregister_spi_handler(48U));
    CHECK_FALSE(GicV2::has_handler(48U));
    CHECK_FALSE(GicV2::dispatch_irq(48U));
    CHECK((mmio.read_gicd(GICD_ICENABLER_OFF + 4U) & (1U << 16U)) != 0U);

    CHECK(GicV2::unregister_ppi_handler(30U));
    CHECK_FALSE(GicV2::has_handler(30U));
}

TEST_CASE("GicV2 out-of-range IRQ lines and null MMIO base guards", "[irq][gicv2][edge]") {
    SimulatedGicMmio mmio{};
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

    // Null MMIO bases
    GicV2::set_mmio_bases(0U, 0U);
    GicV2::init(0U, 0U);
    GicV2::enable_irq(48U);
    GicV2::disable_irq(48U);
    CHECK_FALSE(GicV2::is_irq_enabled(48U));
    GicV2::set_irq_priority(48U, 0x80U);
    GicV2::set_spi_target(48U, 0x01U);
    GicV2::set_irq_trigger(48U, IrqTriggerMode::LevelHigh);
    CHECK_FALSE(GicV2::register_ppi_handler(30U, &record_irq_callback, nullptr));
    CHECK_FALSE(GicV2::register_spi_handler(48U, &record_irq_callback, nullptr));
    CHECK(GicV2::acknowledge_irq() == SPURIOUS_IRQ_THRESHOLD);
    GicV2::end_of_interrupt(48U);

    // Out-of-range IRQ lines
    GicV2::set_mmio_bases(mmio.gicd_addr(), mmio.gicc_addr());
    GicV2::init(0U, 0U);
    GicV2::enable_irq(MAX_IRQ_LINES);
    GicV2::disable_irq(MAX_IRQ_LINES);
    CHECK_FALSE(GicV2::is_irq_enabled(MAX_IRQ_LINES));
    GicV2::set_irq_priority(MAX_IRQ_LINES, 0x80U);
    GicV2::set_spi_target(MIN_SPI_IRQ - 1U, 0x01U);
    GicV2::set_irq_trigger(MAX_SPI_IRQ + 1U, IrqTriggerMode::LevelHigh);
    CHECK_FALSE(GicV2::unregister_ppi_handler(MAX_SGI_PPI_IRQ + 1U));
    CHECK_FALSE(GicV2::unregister_spi_handler(MIN_SPI_IRQ - 1U));
    CHECK_FALSE(GicV2::has_handler(MAX_IRQ_LINES));
    CHECK_FALSE(GicV2::dispatch_irq(MAX_IRQ_LINES));

    // Re-registering SPI with LevelHigh trigger
    HandlerAudit audit{};
    REQUIRE(GicV2::register_spi_handler(49U, &record_irq_callback, &audit,
                                        IrqTriggerMode::LevelHigh, 0x60U, 0x01U));
    CHECK(GicV2::unregister_spi_handler(49U));
}

TEST_CASE("GicV2 secondary CPU init, SGI IPI generation, and raw IAR EOI", "[irq][gicv2][smp]") {
    using namespace Kernel::Drivers::IRQ;

    HostTest::reset_host_hal();
    SimulatedGicMmio mmio{};
    GicV2::set_mmio_bases(mmio.gicd_addr(), mmio.gicc_addr());
    GicV2::init(0U, 0U);

    // Secondary CPU banked init enables SGIs, disables PPIs, and configures GICC
    mmio.write_gicc(GICC_CTLR_OFF, 0U);
    mmio.write_gicc(GICC_PMR_OFF, 0U);
    GicV2::init_secondary_cpu();
    CHECK(mmio.read_gicd(GICD_ISENABLER_OFF) == 0x0000FFFFU);
    CHECK(mmio.read_gicc(GICC_PMR_OFF) == 0xF0U);
    CHECK(mmio.read_gicc(GICC_CTLR_OFF) == 1U);

    // SGI write to GICD_SGIR (0xF00)
    constexpr uintptr_t GICD_SGIR_OFF = 0xF00U;
    GicV2::send_sgi(2U, 0x0EU); // SGI #2 -> CPUs 1, 2, 3
    CHECK(mmio.read_gicd(GICD_SGIR_OFF) == ((0x0EU << 16U) | 2U));

    // Invalid SGI id or zero mask must not overwrite GICD_SGIR
    GicV2::send_sgi(16U, 0x0EU);
    GicV2::send_sgi(1U, 0x00U);
    CHECK(mmio.read_gicd(GICD_SGIR_OFF) == ((0x0EU << 16U) | 2U));

    // Raw IAR preserves CPUID bits [12:10] for SGI EOI
    const uint32_t sgi_iar = (3U << 10U) | 2U; // SGI #2 from CPU 3
    mmio.write_gicc(GICC_IAR_OFF, sgi_iar);
    const uint32_t raw = GicV2::acknowledge_irq_raw();
    CHECK(raw == sgi_iar);
    GicV2::end_of_interrupt_raw(raw);
    CHECK(mmio.read_gicc(GICC_EOIR_OFF) == sgi_iar);
}