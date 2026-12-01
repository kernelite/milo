// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/virtio_input.hpp"
#include "fs/devfs/devfs.hpp"
#include "hal/platform.hpp"

#include <cstddef>
#include <cstdint>

namespace {

constexpr size_t MAX_PLATFORM_INPUT_DEVICES = 4U;

Kernel::Drivers::Virtio::VirtioInputDevice g_input_devices[MAX_PLATFORM_INPUT_DEVICES]{};
size_t g_input_device_count = 0U;

bool bind_next_input_slot(Kernel::Drivers::Virtio::VirtioMmioSlot& slot,
                          void* /*context*/) noexcept {
    if (g_input_device_count >= MAX_PLATFORM_INPUT_DEVICES) {
        return false;
    }
    const auto idx = static_cast<uint32_t>(g_input_device_count);
    auto* const dev = &g_input_devices[g_input_device_count];
    if (dev->bind(slot)) {
        (void)Kernel::FS::devfs_register_input_event(idx, dev);
        ++g_input_device_count;
        return true;
    }
    return false;
}

} // namespace

namespace HAL::Platform {

size_t init_input_devices(uintptr_t dtb_paddr) noexcept {
    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    if (!bus.is_discovered()) {
        (void)bus.discover(dtb_paddr);
    }

    (void)bus.bind_all(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_INPUT, &bind_next_input_slot,
                       nullptr);
    return g_input_device_count;
}

size_t input_device_count() noexcept {
    return g_input_device_count;
}

Kernel::Drivers::Virtio::VirtioInputDevice* input_device(size_t index) noexcept {
    return (index < g_input_device_count) ? &g_input_devices[index] : nullptr;
}

} // namespace HAL::Platform