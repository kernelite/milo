// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/virtio_input.hpp"

#include "hal/platform.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "sync/SpinLock.hpp"
#include "time/Duration.hpp"
#include "uapi/input.hpp"

#include <cstring>

namespace Kernel::Drivers::Virtio {

namespace {

constinit Sync::IrqSpinLock g_virtio_input_lock{};

uint64_t read_event_timestamp_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    return Time::Duration::from_ticks(ticks, freq).nanoseconds();
}

} // namespace

VirtioInputDevice::~VirtioInputDevice() noexcept {
    shutdown();
}

bool VirtioInputDevice::bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept {
    auto* const self = static_cast<VirtioInputDevice*>(context);
    if (self == nullptr) {
        return false;
    }
    return self->bind(slot);
}

uint8_t VirtioInputDevice::query_config_blob(uint8_t select, uint8_t subsel, void* out_buf,
                                             size_t max_len) noexcept {
    if (m_slot == nullptr || !m_slot->transport().is_valid()) {
        return 0U;
    }

    auto& transport = m_slot->transport();
    transport.write_config8(VIRTIO_INPUT_CFG_SELECT_OFF, select);
    transport.write_config8(VIRTIO_INPUT_CFG_SUBSEL_OFF, subsel);

#if defined(HOST_TEST)
    if (m_host_cfg_cb != nullptr) {
        m_host_cfg_cb(transport, select, subsel, m_host_ctx);
    }
#endif

    const uint8_t payload_size = transport.read_config8(VIRTIO_INPUT_CFG_SIZE_OFF);
    if (payload_size == 0U || out_buf == nullptr || max_len == 0U) {
        return payload_size;
    }

    const size_t capped_avail =
        (payload_size < VIRTIO_INPUT_CFG_MAX_DATA) ? payload_size : VIRTIO_INPUT_CFG_MAX_DATA;
    const size_t copy_len = (capped_avail < max_len) ? capped_avail : max_len;
    auto* const dst = static_cast<uint8_t*>(out_buf);
    for (size_t idx = 0U; idx < copy_len; ++idx) {
        dst[idx] = transport.read_config8(VIRTIO_INPUT_CFG_DATA_OFF + idx);
    }

    // Reset selector cleanly after reading
    transport.write_config8(VIRTIO_INPUT_CFG_SELECT_OFF, VIRTIO_INPUT_CFG_UNSET);
    transport.write_config8(VIRTIO_INPUT_CFG_SUBSEL_OFF, 0U);
    return payload_size;
}

void VirtioInputDevice::probe_device_capabilities() noexcept {
    std::memset(m_name, 0, sizeof(m_name));
    m_dev_ids = VirtioInputDevIds{};
    m_abs_x = VirtioInputAbsInfo{};
    m_abs_y = VirtioInputAbsInfo{};
    m_ev_types_mask = 0U;

    const uint8_t name_len =
        query_config_blob(VIRTIO_INPUT_CFG_ID_NAME, 0U, m_name, sizeof(m_name) - 1U);
    if (name_len > 0U) {
        const size_t term_idx = (name_len < sizeof(m_name)) ? name_len : (sizeof(m_name) - 1U);
        m_name[term_idx] = '\0';
    } else {
        std::memcpy(m_name, "virtio-input", 13U);
    }

    (void)query_config_blob(VIRTIO_INPUT_CFG_ID_DEVIDS, 0U, &m_dev_ids, sizeof(m_dev_ids));

    uint8_t ev_bitmap[32]{};
    for (uint8_t ev_type = 0U; ev_type <= Kernel::UAPI::EV_MAX; ++ev_type) {
        std::memset(ev_bitmap, 0, sizeof(ev_bitmap));
        const uint8_t sz =
            query_config_blob(VIRTIO_INPUT_CFG_EV_BITS, ev_type, ev_bitmap, sizeof(ev_bitmap));
        if (sz > 0U) {
            m_ev_types_mask |= (1U << ev_type);
        }
    }

    const bool has_abs = supports_ev_type(Kernel::UAPI::EV_ABS);
    const bool has_rel = supports_ev_type(Kernel::UAPI::EV_REL);
    const bool has_key = supports_ev_type(Kernel::UAPI::EV_KEY);

    if (has_abs) {
        m_device_kind = Input::InputDeviceKind::Tablet;
        (void)query_config_blob(VIRTIO_INPUT_CFG_ABS_INFO,
                                static_cast<uint8_t>(Kernel::UAPI::ABS_X), &m_abs_x,
                                sizeof(m_abs_x));
        (void)query_config_blob(VIRTIO_INPUT_CFG_ABS_INFO,
                                static_cast<uint8_t>(Kernel::UAPI::ABS_Y), &m_abs_y,
                                sizeof(m_abs_y));
    } else if (has_rel) {
        m_device_kind = Input::InputDeviceKind::Mouse;
    } else if (has_key) {
        m_device_kind = Input::InputDeviceKind::Keyboard;
    } else {
        m_device_kind = Input::InputDeviceKind::Unknown;
    }
}

bool VirtioInputDevice::supports_ev_type(uint16_t ev_type) const noexcept {
    if (ev_type > Kernel::UAPI::EV_MAX) {
        return false;
    }
    return (m_ev_types_mask & (1U << ev_type)) != 0U;
}

uintptr_t VirtioInputDevice::event_buffer_paddr(size_t index) const noexcept {
    if (m_event_buf_paddr == 0U || index >= m_num_buffers) {
        return 0U;
    }
    return m_event_buf_paddr + (index * sizeof(VirtioInputEvent));
}

VirtioInputEvent* VirtioInputDevice::event_buffer_kva(size_t index) const noexcept {
    const uintptr_t paddr = event_buffer_paddr(index);
    if (paddr == 0U) {
        return nullptr;
    }
    return reinterpret_cast<VirtioInputEvent*>(Kernel::MM::phys_to_virt(paddr));
}

bool VirtioInputDevice::replenish_buffer(size_t buf_idx) noexcept {
    if (buf_idx >= m_num_buffers || !m_event_queue.is_initialized()) {
        return false;
    }

    VirtioInputEvent* const slot_kva = event_buffer_kva(buf_idx);
    if (slot_kva != nullptr) {
        *slot_kva = VirtioInputEvent{};
    }

    const VirtqBuffer buf_desc{
        .paddr = event_buffer_paddr(buf_idx),
        .len = sizeof(VirtioInputEvent),
        .device_writable = true,
    };

    uint16_t head_idx = VRING_INVALID_DESC;
    if (!m_event_queue.submit_chain(&buf_desc, 1U, &head_idx) || head_idx >= VIRTQ_MAX_SIZE) {
        return false;
    }

    m_desc_to_buf[head_idx] = static_cast<uint16_t>(buf_idx);
    return true;
}

bool VirtioInputDevice::bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size,
                             Input::InputQueue* target_queue, bool bind_status_queue) noexcept {
    if (m_initialized) {
        shutdown();
    }

    if (!slot.is_present() || slot.device_id() != VIRTIO_DEV_ID_INPUT) {
        return false;
    }

    if (!slot.begin_binding(VIRTIO_F_VERSION_1)) {
        return false;
    }

    m_device_queue.reset();
    m_slot = &slot;
    probe_device_capabilities();

    const uint16_t capped_pref =
        (preferred_queue_size > MAX_EVENT_BUFFERS) ? MAX_EVENT_BUFFERS : preferred_queue_size;
    if (!slot.configure_queue(VIRTIO_INPUT_EVENTQ_IDX, m_event_queue, capped_pref)) {
        m_slot = &m_owned_slot;
        slot.fail_binding();
        return false;
    }

    // Configure statusq (queue 1) if requested and exposed by the device
    if (bind_status_queue && slot.transport().max_queue_size(VIRTIO_INPUT_STATUSQ_IDX) > 0U) {
        if (!slot.configure_queue(VIRTIO_INPUT_STATUSQ_IDX, m_status_queue, 8U)) {
            m_event_queue.destroy();
            m_slot = &m_owned_slot;
            slot.fail_binding();
            return false;
        }
    }

    m_event_buf_paddr = Kernel::MM::alloc_frame();
    if (m_event_buf_paddr == 0U) {
        m_status_queue.destroy();
        m_event_queue.destroy();
        m_slot = &m_owned_slot;
        slot.fail_binding();
        return false;
    }
    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(m_event_buf_paddr)), 0,
                Arch::AArch64::PAGE_SIZE);

    for (uint16_t& entry : m_desc_to_buf) {
        entry = VRING_INVALID_DESC;
    }

    const size_t max_in_page = Arch::AArch64::PAGE_SIZE / sizeof(VirtioInputEvent);
    size_t target_buffers = m_event_queue.queue_size();
    if (target_buffers > MAX_EVENT_BUFFERS) {
        target_buffers = MAX_EVENT_BUFFERS;
    }
    if (target_buffers > max_in_page) {
        target_buffers = max_in_page;
    }
    m_num_buffers = target_buffers;

    for (size_t idx = 0U; idx < m_num_buffers; ++idx) {
        if (!replenish_buffer(idx)) {
            Kernel::MM::free_frame(m_event_buf_paddr);
            m_event_buf_paddr = 0U;
            m_num_buffers = 0U;
            m_status_queue.destroy();
            m_event_queue.destroy();
            m_slot = &m_owned_slot;
            slot.fail_binding();
            return false;
        }
    }

    if (slot.spi_irq() >= IRQ::MIN_SPI_IRQ) {
        if (!slot.register_irq(&VirtioInputDevice::irq_trampoline, this)) {
            Kernel::MM::free_frame(m_event_buf_paddr);
            m_event_buf_paddr = 0U;
            m_num_buffers = 0U;
            m_status_queue.destroy();
            m_event_queue.destroy();
            m_slot = &m_owned_slot;
            slot.fail_binding();
            return false;
        }
    }

    m_target_queue = (target_queue != nullptr) ? target_queue : &m_device_queue;
    slot.complete_binding();
    m_initialized = true;

    virtio_wmb();
    slot.transport().notify_queue(VIRTIO_INPUT_EVENTQ_IDX);
#if defined(HOST_TEST)
    if (m_host_notify_cb != nullptr) {
        m_host_notify_cb(*this, VIRTIO_INPUT_EVENTQ_IDX, m_host_ctx);
    }
#endif
    return true;
}

bool VirtioInputDevice::init(uintptr_t base_paddr, uint32_t spi_irq, size_t region_size,
                             uint16_t preferred_queue_size, IRQ::IrqTriggerMode trigger,
                             Input::InputQueue* target_queue) noexcept {
    if (m_initialized) {
        shutdown();
    }

    const VirtioMmioSlotConfig cfg{
        .slot_index = 0U,
        .base_paddr = base_paddr,
        .region_size = region_size,
        .spi_irq = spi_irq,
        .irq_trigger = trigger,
    };
    if (!m_owned_slot.probe_slot(cfg)) {
        return false;
    }
    if (!bind(m_owned_slot, preferred_queue_size, target_queue)) {
        m_owned_slot.reset_slot();
        return false;
    }
    return true;
}

void VirtioInputDevice::shutdown() noexcept {
    if (m_slot != nullptr) {
        m_slot->unbind();
    }

    if (m_status_queue.is_initialized()) {
        m_status_queue.destroy();
    }
    if (m_event_queue.is_initialized()) {
        m_event_queue.destroy();
    }

    if (m_event_buf_paddr != 0U) {
        Kernel::MM::free_frame(m_event_buf_paddr);
        m_event_buf_paddr = 0U;
    }

    for (uint16_t& entry : m_desc_to_buf) {
        entry = VRING_INVALID_DESC;
    }

    if (m_slot == &m_owned_slot) {
        m_owned_slot.reset_slot();
    }
    m_slot = &m_owned_slot;
    m_device_queue.reset();
    m_target_queue = nullptr;
    m_num_buffers = 0U;
    m_device_kind = Input::InputDeviceKind::Unknown;
    std::memset(m_name, 0, sizeof(m_name));
    m_dev_ids = VirtioInputDevIds{};
    m_abs_x = VirtioInputAbsInfo{};
    m_abs_y = VirtioInputAbsInfo{};
    m_ev_types_mask = 0U;
    m_initialized = false;
}

size_t VirtioInputDevice::poll_events() noexcept {
    if (!m_initialized || m_slot == nullptr) {
        return 0U;
    }

    Input::InputQueue& out_queue = event_stream_queue();
    const Sync::IrqSpinLockGuard irq_guard(g_virtio_input_lock);
    virtio_rmb();

    size_t drained = 0U;
    uint16_t head_idx = VRING_INVALID_DESC;
    uint32_t written_len = 0U;

    while (m_event_queue.pop_used(head_idx, written_len, /*auto_free=*/true)) {
        if (head_idx >= VIRTQ_MAX_SIZE) {
            continue;
        }
        const uint16_t buf_idx = m_desc_to_buf[head_idx];
        m_desc_to_buf[head_idx] = VRING_INVALID_DESC;

        if (buf_idx < m_num_buffers) {
            if (written_len >= sizeof(VirtioInputEvent)) {
                const VirtioInputEvent* const raw_ev = event_buffer_kva(buf_idx);
                if (raw_ev != nullptr) {
                    const Input::InputEvent translated{
                        .timestamp_ns = read_event_timestamp_ns(),
                        .device_id = static_cast<uint32_t>(m_slot->slot_index()),
                        .device_kind = m_device_kind,
                        .kind = Input::classify_evdev_type(raw_ev->type),
                        .raw_type = raw_ev->type,
                        .code = raw_ev->code,
                        .value = static_cast<int32_t>(raw_ev->value),
                    };
                    out_queue.push(translated);
                    m_events_processed.fetch_add(1ULL, std::memory_order_relaxed);
                    ++drained;
                }
            }
            (void)replenish_buffer(buf_idx);
        }
    }

    if (drained > 0U && m_event_queue.should_notify()) {
        virtio_wmb();
        m_slot->transport().notify_queue(VIRTIO_INPUT_EVENTQ_IDX);
#if defined(HOST_TEST)
        if (m_host_notify_cb != nullptr) {
            m_host_notify_cb(*this, VIRTIO_INPUT_EVENTQ_IDX, m_host_ctx);
        }
#endif
    }

    return drained;
}

void VirtioInputDevice::handle_irq() noexcept {
    if (!m_initialized || m_slot == nullptr) {
        return;
    }

    const uint32_t isr = m_slot->transport().read_interrupt_status();
    if (isr == 0U) {
        return;
    }

    m_slot->transport().ack_interrupt(isr);
    m_irq_count.fetch_add(1ULL, std::memory_order_relaxed);

    if ((isr & VIRTIO_MMIO_INT_VRING) != 0U) {
        (void)poll_events();
    }
}

void VirtioInputDevice::irq_trampoline(uint32_t irq, void* context) noexcept {
    (void)irq;
    auto* const dev = static_cast<VirtioInputDevice*>(context);
    if (dev != nullptr) {
        dev->handle_irq();
    }
}

} // namespace Kernel::Drivers::Virtio
