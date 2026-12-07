// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/virtio_gpu.hpp"
#include "hal/platform.hpp"

#include <cstddef>
#include <cstdint>

namespace {

Kernel::Drivers::Virtio::VirtioGpuDevice g_primary_virtio_gpu{};
Kernel::Drivers::Video::Framebuffer* g_primary_fb = nullptr;
bool g_gpu_probed = false;

} // namespace

namespace HAL::Platform {

Kernel::Drivers::Video::Framebuffer* primary_framebuffer() noexcept {
    return g_primary_fb;
}

void set_primary_framebuffer(Kernel::Drivers::Video::Framebuffer* fb) noexcept {
    g_primary_fb = fb;
}

void init_gpu_devices(uintptr_t dtb_paddr) noexcept {
    if (g_gpu_probed) {
        return;
    }
    g_gpu_probed = true;

    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    if (!bus.is_discovered()) {
        (void)bus.discover(dtb_paddr);
    }

    if (bus.bind_device(Kernel::Drivers::Virtio::VIRTIO_DEV_ID_GPU,
                        &Kernel::Drivers::Virtio::VirtioGpuDevice::bind_from_bus,
                        &g_primary_virtio_gpu) &&
        g_primary_virtio_gpu.is_initialized() &&
        g_primary_virtio_gpu.framebuffer().is_initialized()) {
        set_primary_framebuffer(&g_primary_virtio_gpu.framebuffer());
    }
}

Kernel::Drivers::Virtio::VirtioGpuDevice* primary_gpu_device() noexcept {
    return g_primary_virtio_gpu.is_initialized() ? &g_primary_virtio_gpu : nullptr;
}

} // namespace HAL::Platform