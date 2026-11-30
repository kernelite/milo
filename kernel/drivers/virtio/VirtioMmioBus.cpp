// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/VirtioMmioBus.hpp"

#include "boot/fdt.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"
#include "sync/IrqGuard.hpp"

namespace Kernel::Drivers::Virtio {

namespace {

uint16_t select_power_of_two_queue_size(uint32_t device_max, uint16_t preferred) noexcept {
    if (device_max == 0U || preferred == 0U) {
        return 0U;
    }
    uint32_t capped = device_max;
    if (capped > VIRTQ_MAX_SIZE) {
        capped = VIRTQ_MAX_SIZE;
    }
    if (capped > preferred) {
        capped = preferred;
    }
    uint16_t size = 1U;
    while ((static_cast<uint32_t>(size) << 1U) <= capped) {
        size = static_cast<uint16_t>(size << 1U);
    }
    return size;
}

VirtioMmioBus g_virtio_mmio_bus{};

} // namespace

bool VirtioMmioSlot::probe_slot(const VirtioMmioSlotConfig& cfg) noexcept {
    reset_slot();
    m_slot_index = cfg.slot_index;
    m_base_paddr = cfg.base_paddr;
    m_region_size = (cfg.region_size > 0U) ? cfg.region_size : DEFAULT_VIRTIO_MMIO_STRIDE;
    m_spi_irq = cfg.spi_irq;
    m_irq_trigger = cfg.irq_trigger;

    if (!m_transport.probe(m_base_paddr, m_region_size)) {
        return false;
    }

    // Leave newly discovered device cleanly reset until a driver claims & binds it
    m_transport.reset();
    m_present = true;
    return true;
}

void VirtioMmioSlot::reset_slot() noexcept {
    unbind();
    m_transport = VirtioMmioTransport{};
    m_slot_index = 0U;
    m_base_paddr = 0U;
    m_region_size = DEFAULT_VIRTIO_MMIO_STRIDE;
    m_spi_irq = 0U;
    m_irq_trigger = IRQ::IrqTriggerMode::EdgeRising;
    m_present = false;
}

bool VirtioMmioSlot::begin_binding(uint64_t driver_supported_features) noexcept {
    if (!m_present || m_bound || !m_transport.is_valid()) {
        return false;
    }
    if (!m_transport.negotiate_features(driver_supported_features)) {
        return false;
    }
    m_bound = true;
    return true;
}

bool VirtioMmioSlot::configure_queue(uint32_t queue_idx, SplitVirtqueue& vq,
                                     uint16_t preferred_queue_size) noexcept {
    if (!m_present || !m_bound || !m_transport.is_valid()) {
        return false;
    }
    const uint32_t dev_max = m_transport.max_queue_size(queue_idx);
    const uint16_t q_size = select_power_of_two_queue_size(dev_max, preferred_queue_size);
    if (q_size == 0U || !vq.init(q_size)) {
        return false;
    }
    if (!m_transport.setup_queue(queue_idx, vq)) {
        vq.destroy();
        return false;
    }
    return true;
}

bool VirtioMmioSlot::register_irq(IRQ::IrqHandler handler, void* context,
                                  uint8_t priority) noexcept {
    if (!m_present || !m_bound || handler == nullptr || m_spi_irq < IRQ::MIN_SPI_IRQ) {
        return false;
    }
    if (m_irq_registered) {
        unregister_irq();
    }
    if (!IRQ::GicV2::register_spi_handler(m_spi_irq, handler, context, m_irq_trigger, priority)) {
        return false;
    }
    IRQ::GicV2::enable_irq(m_spi_irq);
    m_irq_registered = true;
    return true;
}

void VirtioMmioSlot::unregister_irq() noexcept {
    if (m_irq_registered && m_spi_irq >= IRQ::MIN_SPI_IRQ) {
        IRQ::GicV2::disable_irq(m_spi_irq);
        (void)IRQ::GicV2::unregister_spi_handler(m_spi_irq);
    }
    m_irq_registered = false;
}

void VirtioMmioSlot::complete_binding() noexcept {
    if (m_present && m_bound && m_transport.is_valid()) {
        m_transport.set_driver_ok();
    }
}

void VirtioMmioSlot::fail_binding() noexcept {
    unregister_irq();
    if (m_transport.is_valid()) {
        m_transport.set_failed();
    }
    m_bound = false;
}

void VirtioMmioSlot::unbind() noexcept {
    unregister_irq();
    if (m_transport.is_valid()) {
        m_transport.reset();
    }
    m_bound = false;
}

VirtioMmioBus& VirtioMmioBus::instance() noexcept {
    return g_virtio_mmio_bus;
}

void VirtioMmioBus::reset() noexcept {
    const Sync::IrqGuard irq_guard{};
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        m_slots[idx].reset_slot();
    }
    m_slot_count = 0U;
    m_discovered = false;
}

bool VirtioMmioBus::register_slot(const VirtioMmioSlotConfig& cfg) noexcept {
    const Sync::IrqGuard irq_guard{};
    if (cfg.base_paddr == 0U || m_slot_count >= MAX_VIRTIO_MMIO_SLOTS) {
        return false;
    }
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        if (m_slots[idx].base_paddr() == cfg.base_paddr) {
            return m_slots[idx].is_present();
        }
    }

    VirtioMmioSlotConfig indexed_cfg = cfg;
    indexed_cfg.slot_index = m_slot_count;
    if (!m_slots[m_slot_count].probe_slot(indexed_cfg)) {
        return false;
    }
    ++m_slot_count;
    return true;
}

size_t VirtioMmioBus::discover(uintptr_t dtb_paddr) noexcept {
    const Sync::IrqGuard irq_guard{};
    if (m_discovered) {
        return active_device_count();
    }

    const Boot::VirtioMmioList mmio_list = Boot::find_virtio_mmio_devices(dtb_paddr);
    if (mmio_list.count > 0U) {
        for (size_t idx = 0U; idx < mmio_list.count; ++idx) {
            const Boot::VirtioMmioDevice& dev = mmio_list.devices[idx];
            const auto trigger = ((dev.irq_trigger & 0x3U) != 0U) ? IRQ::IrqTriggerMode::EdgeRising
                                                                  : IRQ::IrqTriggerMode::LevelHigh;
            const VirtioMmioSlotConfig cfg{
                .slot_index = m_slot_count,
                .base_paddr = dev.base_paddr,
                .region_size = (dev.size > 0U) ? dev.size : DEFAULT_VIRTIO_MMIO_STRIDE,
                .spi_irq = dev.has_irq ? dev.irq_intid : 0U,
                .irq_trigger = trigger,
            };
            (void)register_slot(cfg);
        }
    } else {
        for (size_t slot = 0U; slot < HAL::QemuVirt::VIRTIO_MMIO_SLOTS; ++slot) {
            const uintptr_t mmio_base =
                HAL::QemuVirt::VIRTIO_MMIO_BASE + (slot * HAL::QemuVirt::VIRTIO_MMIO_STRIDE);
            const uint32_t spi_irq =
                HAL::QemuVirt::VIRTIO_FIRST_SPI_IRQ + static_cast<uint32_t>(slot);
            const VirtioMmioSlotConfig cfg{
                .slot_index = m_slot_count,
                .base_paddr = mmio_base,
                .region_size = HAL::QemuVirt::VIRTIO_MMIO_STRIDE,
                .spi_irq = spi_irq,
                .irq_trigger = IRQ::IrqTriggerMode::EdgeRising,
            };
            (void)register_slot(cfg);
        }
    }

    m_discovered = true;
    return active_device_count();
}

bool VirtioMmioBus::bind_device(uint32_t device_id, VirtioSlotBindFn bind_fn,
                                void* context) noexcept {
    if (device_id == VIRTIO_DEV_ID_INVALID || bind_fn == nullptr) {
        return false;
    }

    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        VirtioMmioSlot& slot = m_slots[idx];
        if (!slot.is_present() || slot.is_bound() || slot.device_id() != device_id) {
            continue;
        }
        if (bind_fn(slot, context)) {
            return true;
        }
        slot.unbind();
    }
    return false;
}

size_t VirtioMmioBus::bind_all(uint32_t device_id, VirtioSlotBindFn bind_fn,
                               void* context) noexcept {
    if (device_id == VIRTIO_DEV_ID_INVALID || bind_fn == nullptr) {
        return 0U;
    }

    size_t bound_count = 0U;
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        VirtioMmioSlot& slot = m_slots[idx];
        if (!slot.is_present() || slot.is_bound() || slot.device_id() != device_id) {
            continue;
        }
        if (bind_fn(slot, context)) {
            ++bound_count;
        } else {
            slot.unbind();
        }
    }
    return bound_count;
}

size_t VirtioMmioBus::active_device_count() const noexcept {
    size_t count = 0U;
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        if (m_slots[idx].is_present()) {
            ++count;
        }
    }
    return count;
}

size_t VirtioMmioBus::bound_device_count() const noexcept {
    size_t count = 0U;
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        if (m_slots[idx].is_present() && m_slots[idx].is_bound()) {
            ++count;
        }
    }
    return count;
}

size_t VirtioMmioBus::count_devices(uint32_t device_id) const noexcept {
    size_t count = 0U;
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        if (m_slots[idx].is_present() && m_slots[idx].device_id() == device_id) {
            ++count;
        }
    }
    return count;
}

VirtioMmioSlot* VirtioMmioBus::slot_at(size_t index) noexcept {
    return (index < m_slot_count) ? &m_slots[index] : nullptr;
}

const VirtioMmioSlot* VirtioMmioBus::slot_at(size_t index) const noexcept {
    return (index < m_slot_count) ? &m_slots[index] : nullptr;
}

VirtioMmioSlot* VirtioMmioBus::find_slot_by_paddr(uintptr_t base_paddr) noexcept {
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        if (m_slots[idx].is_present() && m_slots[idx].base_paddr() == base_paddr) {
            return &m_slots[idx];
        }
    }
    return nullptr;
}

VirtioMmioSlot* VirtioMmioBus::find_unbound_by_device_id(uint32_t device_id) noexcept {
    for (size_t idx = 0U; idx < m_slot_count; ++idx) {
        if (m_slots[idx].is_present() && !m_slots[idx].is_bound() &&
            m_slots[idx].device_id() == device_id) {
            return &m_slots[idx];
        }
    }
    return nullptr;
}

const char* virtio_device_id_name(uint32_t device_id) noexcept {
    switch (device_id) {
    case VIRTIO_DEV_ID_NET:
        return "virtio-net";
    case VIRTIO_DEV_ID_BLK:
        return "virtio-blk";
    case VIRTIO_DEV_ID_CONSOLE:
        return "virtio-console";
    case VIRTIO_DEV_ID_RNG:
        return "virtio-rng";
    case VIRTIO_DEV_ID_GPU:
        return "virtio-gpu";
    case VIRTIO_DEV_ID_INPUT:
        return "virtio-input";
    default:
        return "virtio-unknown";
    }
}

} // namespace Kernel::Drivers::Virtio