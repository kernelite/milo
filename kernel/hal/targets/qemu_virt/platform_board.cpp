// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/platform.hpp"
#include "hal/targets/qemu_virt/fw_cfg.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"
#include "hal/targets/qemu_virt/timer.hpp"

#include <cstddef>
#include <cstdint>

namespace HAL::Platform {

void init_irq_controller() noexcept {
    HAL::QemuVirt::init_gicv2();
}

bool irq_is_initialized() noexcept {
    return HAL::QemuVirt::GicV2::is_initialized();
}

void irq_enable(uint32_t irq) noexcept {
    HAL::QemuVirt::GicV2::enable_irq(irq);
}

void irq_disable(uint32_t irq) noexcept {
    HAL::QemuVirt::GicV2::disable_irq(irq);
}

bool irq_is_enabled(uint32_t irq) noexcept {
    return HAL::QemuVirt::GicV2::is_irq_enabled(irq);
}

bool irq_has_handler(uint32_t irq) noexcept {
    return HAL::QemuVirt::GicV2::has_handler(irq);
}

bool irq_register_handler(uint32_t irq, Kernel::Drivers::IRQ::IrqHandler handler, void* context,
                          Kernel::Drivers::IRQ::IrqTriggerMode mode) noexcept {
    return HAL::QemuVirt::GicV2::register_spi_handler(irq, handler, context, mode);
}

bool irq_unregister_handler(uint32_t irq) noexcept {
    return HAL::QemuVirt::GicV2::unregister_spi_handler(irq);
}

bool irq_dispatch(uint32_t irq) noexcept {
    return HAL::QemuVirt::GicV2::dispatch_irq(irq);
}

bool is_delegatable_mmio_range(uintptr_t paddr, size_t size) noexcept {
    if (paddr == 0U || size == 0U || size > (UINTPTR_MAX - paddr)) {
        return false;
    }
    const uintptr_t end = paddr + size;

    // Allow QEMU VirtIO-MMIO bus window (32 x 512 B slots spanning 4 x 4 KiB pages)
    const uintptr_t virtio_base = HAL::QemuVirt::VIRTIO_MMIO_BASE;
    const uintptr_t virtio_end =
        virtio_base + (HAL::QemuVirt::VIRTIO_MMIO_SLOTS * HAL::QemuVirt::VIRTIO_MMIO_STRIDE);
    if (paddr >= virtio_base && end <= virtio_end) {
        return true;
    }

    // Allow QEMU fw_cfg MMIO window (1 x 4 KiB page)
    const uintptr_t fwcfg_base = HAL::QemuVirt::FW_CFG_MMIO_BASE;
    const uintptr_t fwcfg_end = fwcfg_base + 4096U;
    return paddr >= fwcfg_base && end <= fwcfg_end;
}

uint32_t timer_irq_id() noexcept {
    return HAL::QemuVirt::TIMER_PPI_IRQ;
}

uint32_t probe_spi_irq_id() noexcept {
    // Unused SPI outside QEMU virt's Virtio-MMIO range (INTIDs 48..79)
    return 96U;
}

void enable_timer_irq() noexcept {
    HAL::QemuVirt::GicV2::enable_irq(HAL::QemuVirt::TIMER_PPI_IRQ);
}

void disable_timer_irq() noexcept {
    HAL::QemuVirt::GicV2::disable_irq(HAL::QemuVirt::TIMER_PPI_IRQ);
}

void init_periodic_timer(uint32_t hz) noexcept {
    HAL::QemuVirt::GenericTimer::init(hz);
}

void disable_periodic_timer() noexcept {
    HAL::QemuVirt::GenericTimer::disable();
}

void default_fw_cfg_mmio(uintptr_t& out_base_paddr, size_t& out_size) noexcept {
    out_base_paddr = HAL::QemuVirt::FW_CFG_MMIO_BASE;
    out_size = HAL::QemuVirt::FW_CFG_MMIO_SIZE;
}

void default_virtio_mmio_layout(size_t& out_slot_count, uintptr_t& out_base_paddr,
                                size_t& out_stride, uint32_t& out_first_spi_irq) noexcept {
    out_slot_count = HAL::QemuVirt::VIRTIO_MMIO_SLOTS;
    out_base_paddr = HAL::QemuVirt::VIRTIO_MMIO_BASE;
    out_stride = HAL::QemuVirt::VIRTIO_MMIO_STRIDE;
    out_first_spi_irq = HAL::QemuVirt::VIRTIO_FIRST_SPI_IRQ;
}

} // namespace HAL::Platform
