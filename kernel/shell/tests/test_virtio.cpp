// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "hal/platform.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

namespace {

bool reject_probe_bind_fn(Kernel::Drivers::Virtio::VirtioMmioSlot& /*slot*/,
                          void* /*context*/) noexcept {
    return true;
}

} // namespace

void cmd_test_virtio() noexcept {
    Kernel::Log::info(kTestTag, "Running VirtIO-MMIO Bus Discovery & Slot Binding Suite...");

    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    assert_test(bus.is_discovered(), "VirtioMmioBus discovered slots during boot");
    assert_test(bus.active_device_count() >= 1U,
                "At least one active VirtIO-MMIO v1.0+ slot enumerated");

    bool all_slots_valid = true;
    size_t bound_blk_slots = 0U;
    for (size_t idx = 0U; idx < bus.slot_count(); ++idx) {
        const auto* const slot = bus.slot_at(idx);
        if (slot == nullptr || !slot->is_present()) {
            all_slots_valid = false;
            break;
        }
        const bool has_v1 =
            (slot->device_features() & Kernel::Drivers::Virtio::VIRTIO_F_VERSION_1) != 0ULL;
        if (!has_v1 || slot->device_id() == Kernel::Drivers::Virtio::VIRTIO_DEV_ID_INVALID) {
            all_slots_valid = false;
            break;
        }
        if (slot->device_id() == Kernel::Drivers::Virtio::VIRTIO_DEV_ID_BLK && slot->is_bound()) {
            ++bound_blk_slots;
        }
        Kernel::Log::info(kTestTag, "  slot[{}] base={:x} dev_id={} ({}) irq={} bound={}", idx,
                          Kernel::Log::hex(slot->base_paddr()), slot->device_id(),
                          Kernel::Drivers::Virtio::virtio_device_id_name(slot->device_id()),
                          slot->spi_irq(), slot->is_bound());
    }
    assert_test(all_slots_valid,
                "Every enumerated VirtIO-MMIO slot advertises VIRTIO_F_VERSION_1 and valid ID");

#if MILO_ENABLE_VIRTIO_BLK
    const auto* const blk = HAL::Platform::primary_block_device();
    assert_test(blk != nullptr, "Primary block device bound via VirtioMmioBus");
    const size_t blk_count = bus.count_devices(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_BLK);
    assert_test(blk_count >= 1U && bound_blk_slots == blk_count && bus.bound_device_count() >= 1U,
                "All VirtIO block slots are marked bound on VirtioMmioBus");

    // Non-mutating verification: every block slot is already claimed so find_unbound & bind_device
    // must refuse to hand out an already-bound slot without touching live hardware.
    assert_test(bus.find_unbound_by_device_id(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_BLK) ==
                        nullptr &&
                    !bus.bind_device(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_BLK,
                                     &reject_probe_bind_fn, nullptr),
                "VirtioMmioBus refuses double-binding an already claimed slot");

    // Verify primary block device SPI handler remains intact on GICv2
    for (size_t idx = 0U; idx < bus.slot_count(); ++idx) {
        const auto* const slot = bus.slot_at(idx);
        if (slot != nullptr && slot->is_bound() &&
            slot->device_id() == Kernel::Drivers::Virtio::VIRTIO_DEV_ID_BLK &&
            slot->spi_irq() >= Kernel::Drivers::IRQ::MIN_SPI_IRQ) {
            assert_test(
                slot->has_irq_registered() &&
                    Kernel::Drivers::IRQ::GicV2::has_handler(slot->spi_irq()) &&
                    (slot->transport().status() &
                     Kernel::Drivers::Virtio::VIRTIO_STATUS_DRIVER_OK) != 0U,
                "Bound VirtIO block slot has DRIVER_OK status and active GICv2 SPI handler");
            break;
        }
    }
#else
    (void)bound_blk_slots;
    (void)&reject_probe_bind_fn;
#endif
}

} // namespace Kernel::Shell::Tests