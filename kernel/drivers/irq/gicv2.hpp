// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::IRQ {

inline constexpr uint32_t MAX_SGI_PPI_IRQ = 31U;
inline constexpr uint32_t MIN_SPI_IRQ = 32U;
inline constexpr uint32_t MAX_SPI_IRQ = 1019U;
inline constexpr uint32_t MAX_IRQ_LINES = 1020U;
inline constexpr uint32_t SPURIOUS_IRQ_THRESHOLD = 1020U;

inline constexpr uint8_t DEFAULT_IRQ_PRIORITY = 0x80U;
inline constexpr uint8_t DEFAULT_CPU_TARGET_MASK = 0x01U;

enum class IrqTriggerMode : uint8_t {
    LevelHigh = 0U,
    EdgeRising = 1U,
};

using IrqHandler = void (*)(uint32_t irq, void* context) noexcept;

class GicV2 {
  public:
    static void init(uintptr_t gicd_phys_base, uintptr_t gicc_phys_base) noexcept;
    static void init_secondary_cpu() noexcept;
    static void set_mmio_bases(uintptr_t gicd_virt_base, uintptr_t gicc_virt_base) noexcept;
    static void on_mmu_enabled() noexcept;
    static void reset_handlers() noexcept;

    [[nodiscard]] static bool is_initialized() noexcept;
    [[nodiscard]] static uint32_t supported_irq_lines() noexcept;

    static void enable_irq(uint32_t irq) noexcept;
    static void disable_irq(uint32_t irq) noexcept;
    [[nodiscard]] static bool is_irq_enabled(uint32_t irq) noexcept;

    static void set_irq_priority(uint32_t irq, uint8_t priority) noexcept;
    static void set_spi_target(uint32_t irq, uint8_t cpu_mask) noexcept;
    static void set_irq_trigger(uint32_t irq, IrqTriggerMode mode) noexcept;

    [[nodiscard]] static bool
    register_ppi_handler(uint32_t irq, IrqHandler handler, void* context = nullptr,
                         uint8_t priority = DEFAULT_IRQ_PRIORITY) noexcept;
    static bool unregister_ppi_handler(uint32_t irq) noexcept;

    [[nodiscard]] static bool
    register_spi_handler(uint32_t irq, IrqHandler handler, void* context = nullptr,
                         IrqTriggerMode trigger = IrqTriggerMode::LevelHigh,
                         uint8_t priority = DEFAULT_IRQ_PRIORITY,
                         uint8_t cpu_target_mask = DEFAULT_CPU_TARGET_MASK) noexcept;
    static bool unregister_spi_handler(uint32_t irq) noexcept;

    [[nodiscard]] static bool has_handler(uint32_t irq) noexcept;
    static bool dispatch_irq(uint32_t irq) noexcept;

    [[nodiscard]] static uint32_t acknowledge_irq() noexcept;
    [[nodiscard]] static uint32_t acknowledge_irq_raw() noexcept;
    static void end_of_interrupt(uint32_t irq) noexcept;
    static void end_of_interrupt_raw(uint32_t raw_iar) noexcept;
    static void send_sgi(uint8_t sgi_id, uint8_t target_cpu_mask) noexcept;
};

} // namespace Kernel::Drivers::IRQ