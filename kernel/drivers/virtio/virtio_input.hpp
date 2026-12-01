// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "input/InputEvent.hpp"
#include "input/InputQueue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Virtio {

// VirtIO Input configuration selectors (VirtIO Spec v1.2, Section 5.8.2)
inline constexpr uint8_t VIRTIO_INPUT_CFG_UNSET = 0x00U;
inline constexpr uint8_t VIRTIO_INPUT_CFG_ID_NAME = 0x01U;
inline constexpr uint8_t VIRTIO_INPUT_CFG_ID_SERIAL = 0x02U;
inline constexpr uint8_t VIRTIO_INPUT_CFG_ID_DEVIDS = 0x03U;
inline constexpr uint8_t VIRTIO_INPUT_CFG_PROP_BITS = 0x10U;
inline constexpr uint8_t VIRTIO_INPUT_CFG_EV_BITS = 0x11U;
inline constexpr uint8_t VIRTIO_INPUT_CFG_ABS_INFO = 0x12U;

// VirtIO Input virtqueue indices
inline constexpr uint32_t VIRTIO_INPUT_EVENTQ_IDX = 0U;
inline constexpr uint32_t VIRTIO_INPUT_STATUSQ_IDX = 1U;

// VirtIO Input config space offsets (relative to MMIO 0x100)
inline constexpr size_t VIRTIO_INPUT_CFG_SELECT_OFF = 0x00U;
inline constexpr size_t VIRTIO_INPUT_CFG_SUBSEL_OFF = 0x01U;
inline constexpr size_t VIRTIO_INPUT_CFG_SIZE_OFF = 0x02U;
inline constexpr size_t VIRTIO_INPUT_CFG_DATA_OFF = 0x08U;
inline constexpr size_t VIRTIO_INPUT_CFG_MAX_DATA = 128U;

// On-wire VirtIO input event payload (8 bytes, VirtIO Spec v1.2, Section 5.8.6)
struct [[gnu::packed]] VirtioInputEvent {
    uint16_t type{0U};
    uint16_t code{0U};
    uint32_t value{0U};
};
static_assert(sizeof(VirtioInputEvent) == 8U, "VirtioInputEvent must be 8 bytes");

struct [[gnu::packed]] VirtioInputAbsInfo {
    uint32_t min{0U};
    uint32_t max{0U};
    uint32_t fuzz{0U};
    uint32_t flat{0U};
    uint32_t res{0U};
};
static_assert(sizeof(VirtioInputAbsInfo) == 20U, "VirtioInputAbsInfo must be 20 bytes");

struct [[gnu::packed]] VirtioInputDevIds {
    uint16_t bustype{0U};
    uint16_t vendor{0U};
    uint16_t product{0U};
    uint16_t version{0U};
};
static_assert(sizeof(VirtioInputDevIds) == 8U, "VirtioInputDevIds must be 8 bytes");

class VirtioInputDevice final {
  public:
    static constexpr size_t MAX_NAME_LEN = 64U;
    static constexpr size_t MAX_EVENT_BUFFERS = 64U;

    constexpr VirtioInputDevice() noexcept = default;
    ~VirtioInputDevice() noexcept;

    VirtioInputDevice(const VirtioInputDevice&) = delete;
    VirtioInputDevice& operator=(const VirtioInputDevice&) = delete;
    VirtioInputDevice(VirtioInputDevice&&) = delete;
    VirtioInputDevice& operator=(VirtioInputDevice&&) = delete;

    // Binds this driver instance to a discovered `VIRTIO_DEV_ID_INPUT` (18) bus slot.
    [[nodiscard]] bool bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size = 64U,
                            Input::InputQueue* target_queue = nullptr,
                            bool bind_status_queue = true) noexcept;

    // Convenience callback for `VirtioMmioBus::bind_device` / `bind_all`.
    [[nodiscard]] static bool bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept;

    // Standalone initialization from raw MMIO physical address (used by direct host tests).
    [[nodiscard]] bool init(uintptr_t base_paddr, uint32_t spi_irq = 0U,
                            size_t region_size = 0x200U, uint16_t preferred_queue_size = 64U,
                            IRQ::IrqTriggerMode trigger = IRQ::IrqTriggerMode::EdgeRising,
                            Input::InputQueue* target_queue = nullptr) noexcept;

    void shutdown() noexcept;

    // Drains completed eventq buffers, translates them to Kernel::Input::InputEvent,
    // pushes them to the target InputQueue, and replenishes eventq descriptors.
    size_t poll_events() noexcept;
    void handle_irq() noexcept;
    static void irq_trampoline(uint32_t irq, void* context) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] uint32_t spi_irq() const noexcept {
        return (m_slot != nullptr) ? m_slot->spi_irq() : 0U;
    }
    [[nodiscard]] Input::InputDeviceKind device_kind() const noexcept { return m_device_kind; }
    [[nodiscard]] const char* device_name() const noexcept { return m_name; }
    [[nodiscard]] const VirtioInputDevIds& device_ids() const noexcept { return m_dev_ids; }
    [[nodiscard]] const VirtioInputAbsInfo& abs_x_info() const noexcept { return m_abs_x; }
    [[nodiscard]] const VirtioInputAbsInfo& abs_y_info() const noexcept { return m_abs_y; }
    [[nodiscard]] bool supports_ev_type(uint16_t ev_type) const noexcept;
    [[nodiscard]] size_t event_buffer_count() const noexcept { return m_num_buffers; }
    [[nodiscard]] uintptr_t event_buffer_paddr(size_t index) const noexcept;
    [[nodiscard]] VirtioInputEvent* event_buffer_kva(size_t index) const noexcept;
    [[nodiscard]] SplitVirtqueue& event_queue() noexcept { return m_event_queue; }
    [[nodiscard]] SplitVirtqueue& status_queue() noexcept { return m_status_queue; }
    [[nodiscard]] Input::InputQueue& event_stream_queue() noexcept {
        return (m_target_queue != nullptr) ? *m_target_queue : m_device_queue;
    }
    [[nodiscard]] const Input::InputQueue& event_stream_queue() const noexcept {
        return (m_target_queue != nullptr) ? *m_target_queue : m_device_queue;
    }
    [[nodiscard]] uint64_t irq_count() const noexcept {
        return m_irq_count.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t events_processed() const noexcept {
        return m_events_processed.load(std::memory_order_relaxed);
    }

#if defined(HOST_TEST)
    using HostConfigSelectCallback = void (*)(VirtioMmioTransport& transport, uint8_t select,
                                              uint8_t subsel, void* ctx) noexcept;
    using HostNotifyCallback = void (*)(VirtioInputDevice& dev, uint32_t queue_idx,
                                        void* ctx) noexcept;
    void set_host_callbacks(HostConfigSelectCallback cfg_cb, HostNotifyCallback notify_cb,
                            void* ctx) noexcept {
        m_host_cfg_cb = cfg_cb;
        m_host_notify_cb = notify_cb;
        m_host_ctx = ctx;
    }
#endif

  private:
    [[nodiscard]] uint8_t query_config_blob(uint8_t select, uint8_t subsel, void* out_buf,
                                            size_t max_len) noexcept;
    void probe_device_capabilities() noexcept;
    [[nodiscard]] bool replenish_buffer(size_t buf_idx) noexcept;

    VirtioMmioSlot* m_slot{&m_owned_slot};
    Input::InputQueue m_device_queue;
    Input::InputQueue* m_target_queue{nullptr};
    uintptr_t m_event_buf_paddr{0U};
    size_t m_num_buffers{0U};
    std::atomic<uint64_t> m_irq_count{0ULL};
    std::atomic<uint64_t> m_events_processed{0ULL};

    VirtioMmioSlot m_owned_slot;
    SplitVirtqueue m_event_queue;
    SplitVirtqueue m_status_queue;

    uint32_t m_ev_types_mask{0U};
    uint16_t m_desc_to_buf[VIRTQ_MAX_SIZE]{};
    Input::InputDeviceKind m_device_kind{Input::InputDeviceKind::Unknown};
    bool m_initialized{false};

    VirtioInputDevIds m_dev_ids{};
    VirtioInputAbsInfo m_abs_x{};
    VirtioInputAbsInfo m_abs_y{};
    char m_name[MAX_NAME_LEN]{};

#if defined(HOST_TEST)
    HostConfigSelectCallback m_host_cfg_cb{nullptr};
    HostNotifyCallback m_host_notify_cb{nullptr};
    void* m_host_ctx{nullptr};
#endif
};

} // namespace Kernel::Drivers::Virtio