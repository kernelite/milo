// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/virtio_blk.hpp"
#include "hal/platform.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"

#include <cstddef>
#include <cstdint>

namespace {

Kernel::Drivers::Virtio::VirtioBlkDevice g_primary_virtio_blk{};
Kernel::Drivers::Block::BlockDevice* g_primary_block_dev = nullptr;

} // namespace

namespace HAL::Platform {

void init_block_devices(uintptr_t dtb_paddr) noexcept {
    if (g_primary_block_dev != nullptr) {
        return;
    }

    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    if (!bus.is_discovered()) {
        (void)bus.discover(dtb_paddr);
    }

    if (bus.bind_device(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_BLK,
                        &Kernel::Drivers::Virtio::VirtioBlkDevice::bind_from_bus,
                        &g_primary_virtio_blk) &&
        g_primary_virtio_blk.is_initialized()) {
        g_primary_block_dev = &g_primary_virtio_blk;
        return;
    }

    const Kernel::Boot::VirtioMmioList mmio_list =
        Kernel::Boot::find_virtio_mmio_devices(dtb_paddr);
    for (size_t idx = 0U; idx < mmio_list.count; ++idx) {
        const Kernel::Boot::VirtioMmioDevice& dev = mmio_list.devices[idx];
        const uint32_t spi_irq = dev.has_irq ? dev.irq_intid : 0U;
        const auto trigger = ((dev.irq_trigger & 0x3U) != 0U)
                                 ? Kernel::Drivers::IRQ::IrqTriggerMode::EdgeRising
                                 : Kernel::Drivers::IRQ::IrqTriggerMode::LevelHigh;
        const size_t region_size = (dev.size > 0U) ? dev.size : HAL::QemuVirt::VIRTIO_MMIO_STRIDE;

        if (g_primary_virtio_blk.init(dev.base_paddr, spi_irq, region_size, 128U, trigger)) {
            g_primary_block_dev = &g_primary_virtio_blk;
            return;
        }
    }

    for (size_t slot = 0U; slot < HAL::QemuVirt::VIRTIO_MMIO_SLOTS; ++slot) {
        const uintptr_t mmio_base =
            HAL::QemuVirt::VIRTIO_MMIO_BASE + (slot * HAL::QemuVirt::VIRTIO_MMIO_STRIDE);
        const uint32_t spi_irq = HAL::QemuVirt::VIRTIO_FIRST_SPI_IRQ + static_cast<uint32_t>(slot);

        if (g_primary_virtio_blk.init(mmio_base, spi_irq, HAL::QemuVirt::VIRTIO_MMIO_STRIDE, 128U,
                                      Kernel::Drivers::IRQ::IrqTriggerMode::EdgeRising)) {
            g_primary_block_dev = &g_primary_virtio_blk;
            return;
        }
    }
}

Kernel::Drivers::Block::BlockDevice* primary_block_device() noexcept {
    return g_primary_block_dev;
}

} // namespace HAL::Platform