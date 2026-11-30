// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/irq/gicv2.hpp"

#include <cstddef>
#include <cstdint>

namespace HAL::QemuVirt {

// QEMU virt machine GICv2 MMIO bases and interrupt assignments
inline constexpr uintptr_t GICD_BASE = 0x08000000ULL;
inline constexpr uintptr_t GICC_BASE = 0x08010000ULL;
inline constexpr uint32_t TIMER_PPI_IRQ = 30U;

// QEMU virt Virtio-MMIO bus: 32 slots mapped to SPIs 16..47 (GIC INTIDs 48..79)
inline constexpr uintptr_t VIRTIO_MMIO_BASE = 0x0A000000ULL;
inline constexpr size_t VIRTIO_MMIO_STRIDE = 0x200U;
inline constexpr size_t VIRTIO_MMIO_SLOTS = 32U;
inline constexpr uint32_t VIRTIO_FIRST_SPI_IRQ = Kernel::Drivers::IRQ::MIN_SPI_IRQ + 16U;

using GicV2 = Kernel::Drivers::IRQ::GicV2;

inline void init_gicv2() noexcept {
    GicV2::init(GICD_BASE, GICC_BASE);
}

} // namespace HAL::QemuVirt