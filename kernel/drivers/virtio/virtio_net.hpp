// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "net/NetworkDevice.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Virtio {

// VirtIO Network feature bits (VirtIO Spec v1.2, Section 5.1.3)
inline constexpr uint64_t VIRTIO_NET_F_CSUM = 1ULL << 0U;
inline constexpr uint64_t VIRTIO_NET_F_GUEST_CSUM = 1ULL << 1U;
inline constexpr uint64_t VIRTIO_NET_F_MAC = 1ULL << 5U;
inline constexpr uint64_t VIRTIO_NET_F_STATUS = 1ULL << 16U;

// VirtIO Network virtqueue indices (VirtIO Spec v1.2, Section 5.1.2)
inline constexpr uint32_t VIRTIO_NET_RX_QUEUE_IDX = 0U;
inline constexpr uint32_t VIRTIO_NET_TX_QUEUE_IDX = 1U;

// VirtIO Network config offsets (relative to MMIO 0x100)
inline constexpr size_t VIRTIO_NET_CFG_MAC_OFFSET = 0x00U;
inline constexpr size_t VIRTIO_NET_CFG_STATUS_OFFSET = 0x06U;
inline constexpr uint16_t VIRTIO_NET_S_LINK_UP = 1U;

// Modern (VIRTIO_F_VERSION_1) 12-byte virtio_net_hdr (VirtIO Spec v1.2, Section 5.1.6)
struct [[gnu::packed]] VirtioNetHdr {
    uint8_t flags{0U};
    uint8_t gso_type{0U};
    uint16_t hdr_len{0U};
    uint16_t gso_size{0U};
    uint16_t csum_start{0U};
    uint16_t csum_offset{0U};
    uint16_t num_buffers{1U};
};
static_assert(sizeof(VirtioNetHdr) == 12U, "VirtioNetHdr must be 12 bytes");

inline constexpr size_t VIRTIO_NET_RX_SLOT_SIZE = 2048U;
inline constexpr size_t VIRTIO_NET_RX_FRAME_OFFSET = sizeof(VirtioNetHdr);
inline constexpr size_t VIRTIO_NET_RX_MAX_FRAME_LEN =
    VIRTIO_NET_RX_SLOT_SIZE - VIRTIO_NET_RX_FRAME_OFFSET;
inline constexpr size_t VIRTIO_NET_MAX_RX_BUFFERS = 32U;

inline constexpr Kernel::Net::MacAddress VIRTIO_NET_FALLBACK_MAC{
    .bytes = {0x02U, 0x56U, 0x49U, 0x52U, 0x54U, 0x4FU},
};

class VirtioNetDevice final : public Kernel::Net::NetworkDevice {
  public:
    constexpr VirtioNetDevice() noexcept = default;
    ~VirtioNetDevice() noexcept override;

    VirtioNetDevice(const VirtioNetDevice&) = delete;
    VirtioNetDevice& operator=(const VirtioNetDevice&) = delete;
    VirtioNetDevice(VirtioNetDevice&&) = delete;
    VirtioNetDevice& operator=(VirtioNetDevice&&) = delete;

    // Binds this driver instance to a discovered `VIRTIO_DEV_ID_NET` (1) bus slot.
    [[nodiscard]] bool bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size = 64U) noexcept;

    // Convenience callback for `VirtioMmioBus::bind_device` / `bind_all`.
    [[nodiscard]] static bool bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept;

    // Standalone initialization from raw MMIO physical address (used by direct host tests).
    [[nodiscard]] bool init(uintptr_t base_paddr, uint32_t spi_irq = 0U,
                            size_t region_size = 0x200U, uint16_t preferred_queue_size = 64U,
                            IRQ::IrqTriggerMode trigger = IRQ::IrqTriggerMode::EdgeRising) noexcept;

    void shutdown() noexcept;

    [[nodiscard]] Kernel::Net::MacAddress mac_address() const noexcept override { return m_mac; }
    [[nodiscard]] bool link_up() const noexcept override { return m_initialized && m_link_up; }
    [[nodiscard]] size_t mtu() const noexcept override { return Kernel::Net::ETH_DEFAULT_MTU; }

    [[nodiscard]] int send_frame(const void* frame, size_t len) noexcept override;
    [[nodiscard]] int receive_frame(void* dst_buf, size_t max_len) noexcept override;
    size_t poll() noexcept override;
    [[nodiscard]] Kernel::Net::NetStats stats() const noexcept override;

    void handle_irq() noexcept;
    static void irq_trampoline(uint32_t irq, void* context) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] uint32_t spi_irq() const noexcept {
        return (m_slot != nullptr) ? m_slot->spi_irq() : 0U;
    }
    [[nodiscard]] bool has_mac_feature() const noexcept { return m_has_mac_feature; }
    [[nodiscard]] size_t rx_buffer_count() const noexcept { return m_rx_buf_count; }
    [[nodiscard]] SplitVirtqueue& rx_queue() noexcept { return m_rx_queue; }
    [[nodiscard]] SplitVirtqueue& tx_queue() noexcept { return m_tx_queue; }

#if defined(HOST_TEST)
    using HostNotifyCallback = void (*)(VirtioNetDevice& dev, uint32_t queue_idx,
                                        void* ctx) noexcept;
    using HostQueueSetupCallback = void (*)(VirtioNetDevice& dev, uint32_t queue_idx,
                                            void* ctx) noexcept;
    void set_host_notify_callback(HostNotifyCallback cb, void* ctx) noexcept {
        m_host_notify_cb = cb;
        m_host_ctx = ctx;
    }
    void set_host_queue_setup_callback(HostQueueSetupCallback cb, void* ctx) noexcept {
        m_host_qsetup_cb = cb;
        m_host_ctx = ctx;
    }
#endif

  private:
    static constexpr size_t RX_RING_CAPACITY = 64U;
    static constexpr size_t TX_HDR_OFFSET = 0x000U;
    static constexpr size_t TX_FRAME_OFFSET = 0x040U;
    static constexpr size_t TX_MAX_FRAME_LEN = 4096U - TX_FRAME_OFFSET;

    struct RxSlot {
        uintptr_t paddr{0U};
        uint8_t* kva{nullptr};
    };

    struct PendingTx {
        uintptr_t frame_paddr{0U};
        size_t frame_pages{0U};
        size_t frame_len{0U};
        bool active{false};
    };

    struct ReadyRxFrame {
        size_t len{0U};
        uint8_t data[Kernel::Net::ETH_MAX_FRAME_LEN]{};
    };

    void read_mac_from_config() noexcept;
    void read_link_status() noexcept;
    [[nodiscard]] bool replenish_rx_desc(size_t rx_idx) noexcept;
    size_t drain_rx_queue_locked() noexcept;
    size_t drain_tx_queue_locked() noexcept;
    void release_rx_pool() noexcept;
    void release_pending_tx() noexcept;

    VirtioMmioSlot m_owned_slot;
    VirtioMmioSlot* m_slot{&m_owned_slot};
    SplitVirtqueue m_rx_queue;
    SplitVirtqueue m_tx_queue;

    uintptr_t m_rx_pool_paddr{0U};
    size_t m_rx_pool_pages{0U};
    size_t m_rx_buf_count{0U};
    RxSlot m_rx_slots[VIRTIO_NET_MAX_RX_BUFFERS]{};
    uint16_t m_desc_to_rx_idx[VIRTQ_MAX_SIZE]{};

    uintptr_t m_tx_ctrl_paddr{0U};
    PendingTx m_pending_tx[VIRTQ_MAX_SIZE]{};

    ReadyRxFrame m_ready_rx[RX_RING_CAPACITY]{};
    size_t m_ready_head{0U};
    size_t m_ready_tail{0U};
    size_t m_ready_count{0U};

    Kernel::Net::MacAddress m_mac{VIRTIO_NET_FALLBACK_MAC};
    bool m_has_mac_feature{false};
    bool m_link_up{false};
    bool m_initialized{false};

    std::atomic<uint64_t> m_rx_packets{0ULL};
    std::atomic<uint64_t> m_rx_bytes{0ULL};
    std::atomic<uint64_t> m_rx_dropped{0ULL};
    std::atomic<uint64_t> m_tx_packets{0ULL};
    std::atomic<uint64_t> m_tx_bytes{0ULL};
    std::atomic<uint64_t> m_tx_dropped{0ULL};
    std::atomic<uint64_t> m_irq_count{0ULL};

#if defined(HOST_TEST)
    HostNotifyCallback m_host_notify_cb{nullptr};
    HostQueueSetupCallback m_host_qsetup_cb{nullptr};
    void* m_host_ctx{nullptr};
#endif
};

} // namespace Kernel::Drivers::Virtio