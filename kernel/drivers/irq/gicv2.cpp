// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/irq/gicv2.hpp"

#include "mm/AddressSpace.hpp"
#include "sync/SpinLock.hpp"

namespace Kernel::Drivers::IRQ {

namespace {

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
constexpr uintptr_t GICD_SGIR_OFF = 0xF00U;

constexpr uintptr_t GICC_CTLR_OFF = 0x000U;
constexpr uintptr_t GICC_PMR_OFF = 0x004U;
constexpr uintptr_t GICC_IAR_OFF = 0x00CU;
constexpr uintptr_t GICC_EOIR_OFF = 0x010U;

constexpr uint32_t GICD_CTLR_ENABLE = 1U;
constexpr uint32_t GICC_CTLR_ENABLE = 1U;
constexpr uint32_t GICC_PMR_UNMASK_ALL = 0xF0U;
constexpr uint32_t GICC_IAR_INTID_MASK = 0x3FFU;
constexpr uint32_t GICC_IAR_RAW_MASK = 0x1FFFU;
constexpr uint32_t MAX_SGI_IRQ = 15U;

struct IrqSlot {
    IrqHandler handler{nullptr};
    void* context{nullptr};
};

constinit Sync::IrqSpinLock g_gic_lock{};

uintptr_t g_gicd_phys_base = 0U;
uintptr_t g_gicc_phys_base = 0U;
uintptr_t g_gicd_virt_base = 0U;
uintptr_t g_gicc_virt_base = 0U;
uint32_t g_supported_lines = MAX_IRQ_LINES;
bool g_initialized = false;
IrqSlot g_irq_handlers[MAX_IRQ_LINES]{};

[[nodiscard]] uintptr_t gicd_base() noexcept {
    if (g_gicd_virt_base != 0U) {
        return g_gicd_virt_base;
    }
    return (g_gicd_phys_base != 0U) ? Kernel::MM::phys_to_virt(g_gicd_phys_base) : 0U;
}

[[nodiscard]] uintptr_t gicc_base() noexcept {
    if (g_gicc_virt_base != 0U) {
        return g_gicc_virt_base;
    }
    return (g_gicc_phys_base != 0U) ? Kernel::MM::phys_to_virt(g_gicc_phys_base) : 0U;
}

void write_byte_in_word(uintptr_t reg_addr, uint32_t byte_index, uint8_t value) noexcept {
    auto* const reg = reinterpret_cast<volatile uint32_t*>(reg_addr);
    const uint32_t shift = (byte_index & 0x3U) * 8U;
    const uint32_t mask = 0xFFU << shift;
    uint32_t current = *reg;
    current = (current & ~mask) | (static_cast<uint32_t>(value) << shift);
    *reg = current;
}

void enable_irq_locked(uint32_t irq) noexcept {
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return;
    }
    auto* const isenabler = reinterpret_cast<volatile uint32_t*>(
        gicd + GICD_ISENABLER_OFF + (static_cast<uintptr_t>(irq / 32U) * 4U));
    *isenabler = 1U << (irq % 32U);
}

void disable_irq_locked(uint32_t irq) noexcept {
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return;
    }
    auto* const icenabler = reinterpret_cast<volatile uint32_t*>(
        gicd + GICD_ICENABLER_OFF + (static_cast<uintptr_t>(irq / 32U) * 4U));
    *icenabler = 1U << (irq % 32U);
}

void set_irq_priority_locked(uint32_t irq, uint8_t priority) noexcept {
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return;
    }
    const uintptr_t aligned_off = static_cast<uintptr_t>(irq & ~3U);
    write_byte_in_word(gicd + GICD_IPRIORITYR_OFF + aligned_off, irq & 3U, priority);
}

void set_spi_target_locked(uint32_t irq, uint8_t cpu_mask) noexcept {
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return;
    }
    const uintptr_t aligned_off = static_cast<uintptr_t>(irq & ~3U);
    write_byte_in_word(gicd + GICD_ITARGETSR_OFF + aligned_off, irq & 3U, cpu_mask);
}

void set_irq_trigger_locked(uint32_t irq, IrqTriggerMode mode) noexcept {
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return;
    }
    const uintptr_t reg_off = static_cast<uintptr_t>(irq / 16U) * 4U;
    auto* const icfgr = reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICFGR_OFF + reg_off);

    const uint32_t bit_shift = (irq % 16U) * 2U;
    const uint32_t field_mask = 0x3U << bit_shift;
    const uint32_t encoded = (mode == IrqTriggerMode::EdgeRising) ? (0x2U << bit_shift) : 0U;

    uint32_t current = *icfgr;
    current = (current & ~field_mask) | encoded;
    *icfgr = current;
}

} // namespace

void GicV2::set_mmio_bases(uintptr_t gicd_virt_base, uintptr_t gicc_virt_base) noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    g_gicd_virt_base = gicd_virt_base;
    g_gicc_virt_base = gicc_virt_base;
}

void GicV2::on_mmu_enabled() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    if (g_gicd_phys_base != 0U) {
        g_gicd_virt_base = Kernel::MM::phys_to_virt(g_gicd_phys_base);
    }
    if (g_gicc_phys_base != 0U) {
        g_gicc_virt_base = Kernel::MM::phys_to_virt(g_gicc_phys_base);
    }
}

void GicV2::reset_handlers() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    for (auto& slot : g_irq_handlers) {
        slot = IrqSlot{};
    }
}

bool GicV2::is_initialized() noexcept {
    return g_initialized;
}

uint32_t GicV2::supported_irq_lines() noexcept {
    return g_supported_lines;
}

void GicV2::init(uintptr_t gicd_phys_base, uintptr_t gicc_phys_base) noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);

    if (gicd_phys_base != 0U) {
        g_gicd_phys_base = gicd_phys_base;
        g_gicd_virt_base = Kernel::MM::phys_to_virt(gicd_phys_base);
    }
    if (gicc_phys_base != 0U) {
        g_gicc_phys_base = gicc_phys_base;
        g_gicc_virt_base = Kernel::MM::phys_to_virt(gicc_phys_base);
    }

    const uintptr_t gicd = gicd_base();
    const uintptr_t gicc = gicc_base();
    if (gicd == 0U || gicc == 0U) {
        g_initialized = false;
        return;
    }

    auto* const gicc_ctlr = reinterpret_cast<volatile uint32_t*>(gicc + GICC_CTLR_OFF);
    *gicc_ctlr = 0U; // Disable CPU interface during reconfiguration

    auto* const gicd_ctlr = reinterpret_cast<volatile uint32_t*>(gicd + GICD_CTLR_OFF);
    *gicd_ctlr = 0U; // Disable distributor during configuration

    const uint32_t typer = *reinterpret_cast<volatile uint32_t*>(gicd + GICD_TYPER_OFF);
    const uint32_t it_lines = typer & 0x1FU;
    uint32_t max_lines = (it_lines + 1U) * 32U;
    if (max_lines < 256U) {
        max_lines = 256U;
    }
    if (max_lines > MAX_IRQ_LINES) {
        max_lines = MAX_IRQ_LINES;
    }
    g_supported_lines = max_lines;

    // Disable all interrupts, clear pending/active states, and assign Group 0
    for (uint32_t irq = 0U; irq < max_lines; irq += 32U) {
        const uintptr_t bank_off = static_cast<uintptr_t>(irq / 32U) * 4U;

        auto* const igroupr =
            reinterpret_cast<volatile uint32_t*>(gicd + GICD_IGROUPR_OFF + bank_off);
        *igroupr = 0U;

        auto* const icenabler =
            reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICENABLER_OFF + bank_off);
        *icenabler = 0xFFFFFFFFU;

        auto* const icpendr =
            reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICPENDR_OFF + bank_off);
        *icpendr = 0xFFFFFFFFU;

        auto* const icactiver =
            reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICACTIVER_OFF + bank_off);
        *icactiver = 0xFFFFFFFFU;
    }

    // Set default priority (0x80) across all interrupt lines
    for (uint32_t irq = 0U; irq < max_lines; irq += 4U) {
        auto* const ipriorityr =
            reinterpret_cast<volatile uint32_t*>(gicd + GICD_IPRIORITYR_OFF + irq);
        *ipriorityr = 0x80808080U;
    }

    // Route all SPIs (IRQs 32..max_lines) to CPU 0 by default
    for (uint32_t irq = MIN_SPI_IRQ; irq < max_lines; irq += 4U) {
        auto* const itargetsr =
            reinterpret_cast<volatile uint32_t*>(gicd + GICD_ITARGETSR_OFF + irq);
        *itargetsr = 0x01010101U;
    }

    for (auto& slot : g_irq_handlers) {
        slot = IrqSlot{};
    }

    *gicd_ctlr = GICD_CTLR_ENABLE;

    auto* const gicc_pmr = reinterpret_cast<volatile uint32_t*>(gicc + GICC_PMR_OFF);
    *gicc_pmr = GICC_PMR_UNMASK_ALL;

    *gicc_ctlr = GICC_CTLR_ENABLE;
    g_initialized = true;
}

void GicV2::enable_irq(uint32_t irq) noexcept {
    if (irq >= MAX_IRQ_LINES) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    enable_irq_locked(irq);
}

void GicV2::disable_irq(uint32_t irq) noexcept {
    if (irq >= MAX_IRQ_LINES) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    disable_irq_locked(irq);
}

bool GicV2::is_irq_enabled(uint32_t irq) noexcept {
    if (irq >= MAX_IRQ_LINES) {
        return false;
    }
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return false;
    }
    const auto* const isenabler = reinterpret_cast<const volatile uint32_t*>(
        gicd + GICD_ISENABLER_OFF + (static_cast<uintptr_t>(irq / 32U) * 4U));
    return (*isenabler & (1U << (irq % 32U))) != 0U;
}

void GicV2::set_irq_priority(uint32_t irq, uint8_t priority) noexcept {
    if (irq >= MAX_IRQ_LINES) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    set_irq_priority_locked(irq, priority);
}

void GicV2::set_spi_target(uint32_t irq, uint8_t cpu_mask) noexcept {
    if (irq < MIN_SPI_IRQ || irq > MAX_SPI_IRQ) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    set_spi_target_locked(irq, cpu_mask);
}

void GicV2::set_irq_trigger(uint32_t irq, IrqTriggerMode mode) noexcept {
    if (irq < MIN_SPI_IRQ || irq > MAX_SPI_IRQ) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    set_irq_trigger_locked(irq, mode);
}

bool GicV2::register_ppi_handler(uint32_t irq, IrqHandler handler, void* context,
                                 uint8_t priority) noexcept {
    if (irq > MAX_SGI_PPI_IRQ || handler == nullptr) {
        return false;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return false;
    }

    disable_irq_locked(irq);
    set_irq_priority_locked(irq, priority);

    auto* const icpendr = reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICPENDR_OFF);
    *icpendr = 1U << irq;

    g_irq_handlers[irq] = IrqSlot{
        .handler = handler,
        .context = context,
    };

    enable_irq_locked(irq);
    return true;
}

bool GicV2::unregister_ppi_handler(uint32_t irq) noexcept {
    if (irq > MAX_SGI_PPI_IRQ) {
        return false;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    disable_irq_locked(irq);
    g_irq_handlers[irq] = IrqSlot{};
    return true;
}

bool GicV2::register_spi_handler(uint32_t irq, IrqHandler handler, void* context,
                                 IrqTriggerMode trigger, uint8_t priority,
                                 uint8_t cpu_target_mask) noexcept {
    if (irq < MIN_SPI_IRQ || irq > MAX_SPI_IRQ || handler == nullptr || cpu_target_mask == 0U) {
        return false;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return false;
    }

    disable_irq_locked(irq);
    set_spi_target_locked(irq, cpu_target_mask);
    set_irq_priority_locked(irq, priority);
    set_irq_trigger_locked(irq, trigger);

    // Clear any stale pending interrupt before enabling
    auto* const icpendr = reinterpret_cast<volatile uint32_t*>(
        gicd + GICD_ICPENDR_OFF + (static_cast<uintptr_t>(irq / 32U) * 4U));
    *icpendr = 1U << (irq % 32U);

    g_irq_handlers[irq] = IrqSlot{
        .handler = handler,
        .context = context,
    };

    enable_irq_locked(irq);
    return true;
}

bool GicV2::unregister_spi_handler(uint32_t irq) noexcept {
    if (irq < MIN_SPI_IRQ || irq > MAX_SPI_IRQ) {
        return false;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    disable_irq_locked(irq);
    g_irq_handlers[irq] = IrqSlot{};
    return true;
}

bool GicV2::has_handler(uint32_t irq) noexcept {
    if (irq >= MAX_IRQ_LINES) {
        return false;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    return g_irq_handlers[irq].handler != nullptr;
}

bool GicV2::dispatch_irq(uint32_t irq) noexcept {
    if (irq >= MAX_IRQ_LINES) {
        return false;
    }

    IrqSlot slot{};
    {
        const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
        slot = g_irq_handlers[irq];
    }

    if (slot.handler == nullptr) {
        return false;
    }
    slot.handler(irq, slot.context);
    return true;
}

uint32_t GicV2::acknowledge_irq_raw() noexcept {
    const uintptr_t gicc = gicc_base();
    if (gicc == 0U) {
        return SPURIOUS_IRQ_THRESHOLD;
    }
    const auto* const gicc_iar = reinterpret_cast<const volatile uint32_t*>(gicc + GICC_IAR_OFF);
    return *gicc_iar & GICC_IAR_RAW_MASK;
}

uint32_t GicV2::acknowledge_irq() noexcept {
    return acknowledge_irq_raw() & GICC_IAR_INTID_MASK;
}

void GicV2::end_of_interrupt_raw(uint32_t raw_iar) noexcept {
    if ((raw_iar & GICC_IAR_INTID_MASK) >= SPURIOUS_IRQ_THRESHOLD) {
        return;
    }
    const uintptr_t gicc = gicc_base();
    if (gicc == 0U) {
        return;
    }
    auto* const gicc_eoir = reinterpret_cast<volatile uint32_t*>(gicc + GICC_EOIR_OFF);
    *gicc_eoir = raw_iar & GICC_IAR_RAW_MASK;
}

void GicV2::end_of_interrupt(uint32_t irq) noexcept {
    end_of_interrupt_raw(irq & GICC_IAR_INTID_MASK);
}

void GicV2::init_secondary_cpu() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_gic_lock);
    const uintptr_t gicd = gicd_base();
    const uintptr_t gicc = gicc_base();
    if (gicd == 0U || gicc == 0U || !g_initialized) {
        return;
    }

    // Configure banked per-CPU SGI/PPI registers (INTIDs 0..31) without touching global GICD_CTLR
    *reinterpret_cast<volatile uint32_t*>(gicd + GICD_IGROUPR_OFF) = 0U;
    *reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICENABLER_OFF) = 0xFFFF0000U; // Disable PPIs
    *reinterpret_cast<volatile uint32_t*>(gicd + GICD_ISENABLER_OFF) = 0x0000FFFFU; // Enable SGIs
    *reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICPENDR_OFF) = 0xFFFFFFFFU;
    *reinterpret_cast<volatile uint32_t*>(gicd + GICD_ICACTIVER_OFF) = 0xFFFFFFFFU;

    const uint32_t prio_word = (static_cast<uint32_t>(DEFAULT_IRQ_PRIORITY) << 24U) |
                               (static_cast<uint32_t>(DEFAULT_IRQ_PRIORITY) << 16U) |
                               (static_cast<uint32_t>(DEFAULT_IRQ_PRIORITY) << 8U) |
                               static_cast<uint32_t>(DEFAULT_IRQ_PRIORITY);
    for (uint32_t word_off = 0U; word_off < 32U; word_off += 4U) {
        *reinterpret_cast<volatile uint32_t*>(gicd + GICD_IPRIORITYR_OFF + word_off) = prio_word;
    }

    *reinterpret_cast<volatile uint32_t*>(gicc + GICC_PMR_OFF) = GICC_PMR_UNMASK_ALL;
    *reinterpret_cast<volatile uint32_t*>(gicc + GICC_CTLR_OFF) = GICC_CTLR_ENABLE;
}

void GicV2::send_sgi(uint8_t sgi_id, uint8_t target_cpu_mask) noexcept {
    if (sgi_id > MAX_SGI_IRQ || target_cpu_mask == 0U || !g_initialized) {
        return;
    }
    const uintptr_t gicd = gicd_base();
    if (gicd == 0U) {
        return;
    }
    HAL::get_cpu().write_barrier();
    const uint32_t sgir =
        (static_cast<uint32_t>(target_cpu_mask) << 16U) | static_cast<uint32_t>(sgi_id);
    *reinterpret_cast<volatile uint32_t*>(gicd + GICD_SGIR_OFF) = sgir;
}

} // namespace Kernel::Drivers::IRQ