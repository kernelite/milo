// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once
#include "drivers/block/block_device.hpp"
#include "drivers/uart/pl011.hpp"
#include "drivers/video/framebuffer.hpp"
#include "net/NetworkDevice.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Virtio {
class VirtioGpuDevice;
class VirtioInputDevice;
class VirtioNetDevice;
} // namespace Kernel::Drivers::Virtio

namespace HAL {
void init_platform();
void send_uart_char(char chr);
void ack_interrupt(uint32_t irq_id);
void console_on_mmu_enabled() noexcept;
} // namespace HAL

namespace HAL::Platform {

// Discovers and initializes platform block storage devices and wires their
// interrupts into the platform interrupt controller.
void init_block_devices(uintptr_t dtb_paddr = 0U) noexcept;

// Returns the primary system BlockDevice, or nullptr if no block device is present.
[[nodiscard]] Kernel::Drivers::Block::BlockDevice* primary_block_device() noexcept;

// Discovers and initializes VirtIO Ethernet network devices (`VIRTIO_DEV_ID_NET`).
void init_network_devices(uintptr_t dtb_paddr = 0U) noexcept;

// Returns the primary system NetworkDevice, or nullptr if no NIC is bound.
[[nodiscard]] Kernel::Net::NetworkDevice* primary_network_device() noexcept;

// Returns the total number of bound VirtIO Ethernet network devices.
[[nodiscard]] size_t network_device_count() noexcept;

// Returns the `index`-th bound VirtIO network device, or nullptr if out of range.
[[nodiscard]] Kernel::Drivers::Virtio::VirtioNetDevice* network_device(size_t index) noexcept;

// Discovers and initializes VirtIO HID input devices (`VIRTIO_DEV_ID_INPUT`).
size_t init_input_devices(uintptr_t dtb_paddr = 0U) noexcept;

// Returns the number of bound VirtIO HID input devices.
[[nodiscard]] size_t input_device_count() noexcept;

// Returns the `index`-th bound VirtIO input device, or nullptr if out of range.
[[nodiscard]] Kernel::Drivers::Virtio::VirtioInputDevice* input_device(size_t index) noexcept;

// Discovers and initializes VirtIO 2D GPU devices (`VIRTIO_DEV_ID_GPU`) and registers
// its scanout framebuffer as the preferred primary framebuffer when present.
void init_gpu_devices(uintptr_t dtb_paddr = 0U) noexcept;

// Returns the bound VirtIO GPU device, or nullptr if none is attached.
[[nodiscard]] Kernel::Drivers::Virtio::VirtioGpuDevice* primary_gpu_device() noexcept;

// Returns the primary system Framebuffer (VirtIO GPU or fallback ramfb), or nullptr if unavailable.
[[nodiscard]] Kernel::Drivers::Video::Framebuffer* primary_framebuffer() noexcept;
void set_primary_framebuffer(Kernel::Drivers::Video::Framebuffer* fb) noexcept;

// Returns the primary PL011 UART controller backing HAL::get_console().
[[nodiscard]] Kernel::Drivers::UART::Pl011Uart& primary_uart() noexcept;

} // namespace HAL::Platform
