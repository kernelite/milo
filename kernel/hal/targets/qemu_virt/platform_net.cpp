// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/virtio_net.hpp"
#include "hal/platform.hpp"

#include <cstddef>
#include <cstdint>

namespace {

Kernel::Drivers::Virtio::VirtioNetDevice
    g_net_devs[Kernel::Drivers::Virtio::MAX_VIRTIO_MMIO_SLOTS]{};
size_t g_net_dev_count = 0U;

bool bind_net_slot(Kernel::Drivers::Virtio::VirtioMmioSlot& slot, void* context) noexcept {
    auto* const count_ptr = static_cast<size_t*>(context);
    if (count_ptr == nullptr || *count_ptr >= Kernel::Drivers::Virtio::MAX_VIRTIO_MMIO_SLOTS) {
        return false;
    }
    auto& dev = g_net_devs[*count_ptr];
    if (!dev.bind(slot)) {
        return false;
    }
    ++(*count_ptr);
    return true;
}

} // namespace

namespace HAL::Platform {

void init_network_devices(uintptr_t dtb_paddr) noexcept {
    if (g_net_dev_count > 0U) {
        return;
    }

    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    if (!bus.is_discovered()) {
        (void)bus.discover(dtb_paddr);
    }

    (void)bus.bind_all(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_NET, &bind_net_slot,
                       &g_net_dev_count);
}

Kernel::Net::NetworkDevice* primary_network_device() noexcept {
    return (g_net_dev_count > 0U) ? &g_net_devs[0] : nullptr;
}

size_t network_device_count() noexcept {
    return g_net_dev_count;
}

Kernel::Drivers::Virtio::VirtioNetDevice* network_device(size_t index) noexcept {
    if (index >= g_net_dev_count) {
        return nullptr;
    }
    return &g_net_devs[index];
}

} // namespace HAL::Platform