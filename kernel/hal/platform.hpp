// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once
#include "drivers/irq/gicv2.hpp"
#include "drivers/uart/pl011.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Boot {
struct CpuTopology;
} // namespace Kernel::Boot

namespace Kernel::Drivers::Block {
class BlockDevice;
} // namespace Kernel::Drivers::Block

namespace Kernel::Drivers::Video {
class Framebuffer;
} // namespace Kernel::Drivers::Video

namespace Kernel::Net {
class NetworkDevice;
} // namespace Kernel::Net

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

// Monotonic hardware timer accessors.
[[nodiscard]] uint64_t timer_frequency_hz() noexcept;
[[nodiscard]] uint64_t timer_counter_ticks() noexcept;

// IRQ controller & periodic timer lifecycle
void init_irq_controller() noexcept;
[[nodiscard]] bool irq_is_initialized() noexcept;
void irq_enable(uint32_t irq) noexcept;
void irq_disable(uint32_t irq) noexcept;
[[nodiscard]] bool irq_is_enabled(uint32_t irq) noexcept;
[[nodiscard]] bool irq_has_handler(uint32_t irq) noexcept;
[[nodiscard]] bool irq_register_handler(uint32_t irq, Kernel::Drivers::IRQ::IrqHandler handler,
                                        void* context,
                                        Kernel::Drivers::IRQ::IrqTriggerMode mode) noexcept;
[[nodiscard]] bool irq_unregister_handler(uint32_t irq) noexcept;
[[nodiscard]] bool irq_dispatch(uint32_t irq) noexcept;
[[nodiscard]] bool is_delegatable_mmio_range(uintptr_t paddr, size_t size) noexcept;
[[nodiscard]] uint32_t timer_irq_id() noexcept;
[[nodiscard]] uint32_t probe_spi_irq_id() noexcept;
void enable_timer_irq() noexcept;
void disable_timer_irq() noexcept;
void init_periodic_timer(uint32_t hz) noexcept;
void disable_periodic_timer() noexcept;

// Brings secondary CPUs online using the FDT CPU topology and PSCI.
// Returns total online CPU count (including BSP CPU 0).
size_t boot_secondary_cpus(const Kernel::Boot::CpuTopology& topo) noexcept;

// Platform default MMIO fallbacks (when FDT nodes are absent)
void default_fw_cfg_mmio(uintptr_t& out_base_paddr, size_t& out_size) noexcept;
void default_virtio_mmio_layout(size_t& out_slot_count, uintptr_t& out_base_paddr,
                                size_t& out_stride, uint32_t& out_first_spi_irq) noexcept;

} // namespace HAL::Platform
