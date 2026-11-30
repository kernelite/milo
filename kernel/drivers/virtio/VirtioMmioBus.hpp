// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Virtio {

inline constexpr size_t MAX_VIRTIO_MMIO_SLOTS = 32U;
inline constexpr size_t DEFAULT_VIRTIO_MMIO_STRIDE = 0x200U;

struct VirtioMmioSlotConfig {
    size_t slot_index{0U};
    uintptr_t base_paddr{0U};
    size_t region_size{DEFAULT_VIRTIO_MMIO_STRIDE};
    uint32_t spi_irq{0U};
    IRQ::IrqTriggerMode irq_trigger{IRQ::IrqTriggerMode::EdgeRising};
};

class VirtioMmioSlot final {
  public:
    constexpr VirtioMmioSlot() noexcept = default;

    [[nodiscard]] bool probe_slot(const VirtioMmioSlotConfig& cfg) noexcept;
    void reset_slot() noexcept;

    [[nodiscard]] bool
    begin_binding(uint64_t driver_supported_features = VIRTIO_F_VERSION_1) noexcept;
    [[nodiscard]] bool configure_queue(uint32_t queue_idx, SplitVirtqueue& vq,
                                       uint16_t preferred_queue_size) noexcept;
    [[nodiscard]] bool register_irq(IRQ::IrqHandler handler, void* context,
                                    uint8_t priority = IRQ::DEFAULT_IRQ_PRIORITY) noexcept;
    void unregister_irq() noexcept;
    void complete_binding() noexcept;
    void fail_binding() noexcept;
    void unbind() noexcept;

    [[nodiscard]] bool is_present() const noexcept { return m_present; }
    [[nodiscard]] bool is_bound() const noexcept { return m_bound; }
    [[nodiscard]] bool has_irq_registered() const noexcept { return m_irq_registered; }
    [[nodiscard]] size_t slot_index() const noexcept { return m_slot_index; }
    [[nodiscard]] uintptr_t base_paddr() const noexcept { return m_base_paddr; }
    [[nodiscard]] size_t region_size() const noexcept { return m_region_size; }
    [[nodiscard]] uint32_t spi_irq() const noexcept { return m_spi_irq; }
    [[nodiscard]] IRQ::IrqTriggerMode irq_trigger() const noexcept { return m_irq_trigger; }
    [[nodiscard]] uint32_t device_id() const noexcept { return m_transport.device_id(); }
    [[nodiscard]] uint32_t vendor_id() const noexcept { return m_transport.vendor_id(); }
    [[nodiscard]] uint64_t device_features() const noexcept {
        return m_transport.device_features();
    }
    [[nodiscard]] uint64_t negotiated_features() const noexcept {
        return m_transport.negotiated_features();
    }
    [[nodiscard]] VirtioMmioTransport& transport() noexcept { return m_transport; }
    [[nodiscard]] const VirtioMmioTransport& transport() const noexcept { return m_transport; }

  private:
    VirtioMmioTransport m_transport;
    size_t m_slot_index{0U};
    uintptr_t m_base_paddr{0U};
    size_t m_region_size{DEFAULT_VIRTIO_MMIO_STRIDE};
    uint32_t m_spi_irq{0U};
    IRQ::IrqTriggerMode m_irq_trigger{IRQ::IrqTriggerMode::EdgeRising};
    bool m_present{false};
    bool m_bound{false};
    bool m_irq_registered{false};
};

using VirtioSlotBindFn = bool (*)(VirtioMmioSlot& slot, void* context) noexcept;

class VirtioMmioBus final {
  public:
    constexpr VirtioMmioBus() noexcept = default;

    [[nodiscard]] static VirtioMmioBus& instance() noexcept;

    void reset() noexcept;

    // Discovers VirtIO-MMIO v2 devices from FDT (`virtio,mmio`), falling back to scanning the
    // 32 QEMU virt slots (`0x0A000000`..`0x0A003E00`, SPIs `48`..`79`) when no FDT nodes exist.
    size_t discover(uintptr_t dtb_paddr = 0U) noexcept;

    // Registers an explicit slot descriptor (useful for synthetic/host multi-slot tests).
    [[nodiscard]] bool register_slot(const VirtioMmioSlotConfig& cfg) noexcept;

    // Finds the first unbound slot matching `device_id` and invokes `bind_fn(slot, context)`.
    // On success, the slot remains bound to the driver; on failure, the slot is rolled back.
    [[nodiscard]] bool bind_device(uint32_t device_id, VirtioSlotBindFn bind_fn,
                                   void* context = nullptr) noexcept;

    // Binds all unbound slots matching `device_id` using `bind_fn(slot, context)`.
    size_t bind_all(uint32_t device_id, VirtioSlotBindFn bind_fn, void* context = nullptr) noexcept;

    [[nodiscard]] bool is_discovered() const noexcept { return m_discovered; }
    [[nodiscard]] size_t slot_count() const noexcept { return m_slot_count; }
    [[nodiscard]] size_t active_device_count() const noexcept;
    [[nodiscard]] size_t bound_device_count() const noexcept;
    [[nodiscard]] size_t count_devices(uint32_t device_id) const noexcept;

    [[nodiscard]] VirtioMmioSlot* slot_at(size_t index) noexcept;
    [[nodiscard]] const VirtioMmioSlot* slot_at(size_t index) const noexcept;
    [[nodiscard]] VirtioMmioSlot* find_slot_by_paddr(uintptr_t base_paddr) noexcept;
    [[nodiscard]] VirtioMmioSlot* find_unbound_by_device_id(uint32_t device_id) noexcept;

  private:
    VirtioMmioSlot m_slots[MAX_VIRTIO_MMIO_SLOTS]{};
    size_t m_slot_count{0U};
    bool m_discovered{false};
};

[[nodiscard]] const char* virtio_device_id_name(uint32_t device_id) noexcept;

} // namespace Kernel::Drivers::Virtio