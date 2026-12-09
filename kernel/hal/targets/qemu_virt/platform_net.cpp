// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/virtio_net.hpp"
#include "hal/platform.hpp"
#if MILO_ENABLE_AF_UNIX
#include "net/Ipv4Stack.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <new>

namespace {

alignas(Kernel::Drivers::Virtio::VirtioNetDevice) unsigned char g_net_devs_storage
    [sizeof(Kernel::Drivers::Virtio::VirtioNetDevice) *
     Kernel::Drivers::Virtio::MAX_VIRTIO_MMIO_SLOTS]{};
Kernel::Drivers::Virtio::VirtioNetDevice* g_net_devs = nullptr;
size_t g_net_dev_count = 0U;

Kernel::Drivers::Virtio::VirtioNetDevice* net_dev_at(size_t idx) noexcept {
    if (g_net_devs == nullptr) {
        g_net_devs =
            reinterpret_cast<Kernel::Drivers::Virtio::VirtioNetDevice*>(g_net_devs_storage);
        for (size_t i = 0U; i < Kernel::Drivers::Virtio::MAX_VIRTIO_MMIO_SLOTS; ++i) {
            new (&g_net_devs[i]) Kernel::Drivers::Virtio::VirtioNetDevice{};
        }
    }
    return &g_net_devs[idx];
}

bool bind_net_slot(Kernel::Drivers::Virtio::VirtioMmioSlot& slot, void* context) noexcept {
    auto* const count_ptr = static_cast<size_t*>(context);
    if (count_ptr == nullptr || *count_ptr >= Kernel::Drivers::Virtio::MAX_VIRTIO_MMIO_SLOTS) {
        return false;
    }
    auto* const dev = net_dev_at(*count_ptr);
    if (!dev->bind(slot)) {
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
#if MILO_ENABLE_AF_UNIX
    if (g_net_dev_count > 0U) {
        Kernel::Net::Ipv4Stack::instance().set_nic(net_dev_at(0U));
    }
#endif
}

Kernel::Net::NetworkDevice* primary_network_device() noexcept {
    return (g_net_dev_count > 0U) ? net_dev_at(0U) : nullptr;
}

size_t network_device_count() noexcept {
    return g_net_dev_count;
}

Kernel::Drivers::Virtio::VirtioNetDevice* network_device(size_t index) noexcept {
    if (index >= g_net_dev_count) {
        return nullptr;
    }
    return net_dev_at(index);
}

} // namespace HAL::Platform