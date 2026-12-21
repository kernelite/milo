// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/virtio_net.hpp"

#include "hal/cpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "sync/SpinLock.hpp"

#include <cerrno>
#include <cstring>

#ifndef EIO
#define EIO 5
#endif
#ifndef EBUSY
#define EBUSY 16
#endif
#ifndef ENODEV
#define ENODEV 19
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef ENOSPC
#define ENOSPC 28
#endif
#ifndef EMSGSIZE
#define EMSGSIZE 90
#endif

namespace Kernel::Drivers::Virtio {

namespace {

constinit Sync::IrqSpinLock g_virtio_net_lock{};

inline size_t align_up_page(size_t bytes) noexcept {
    const size_t page = HAL::get_platform_info().page_size;
    return (bytes + (page - 1U)) & ~(page - 1U);
}

} // namespace

VirtioNetDevice::~VirtioNetDevice() noexcept {
    shutdown();
}

bool VirtioNetDevice::bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept {
    auto* const self = static_cast<VirtioNetDevice*>(context);
    if (self == nullptr) {
        return false;
    }
    return self->bind(slot);
}

void VirtioNetDevice::read_mac_from_config() noexcept {
    m_mac = VIRTIO_NET_FALLBACK_MAC;
    if (!m_has_mac_feature || m_slot == nullptr || !m_slot->transport().is_valid()) {
        return;
    }

    Kernel::Net::MacAddress cfg_mac{};
    for (size_t idx = 0U; idx < Kernel::Net::ETH_ALEN; ++idx) {
        cfg_mac.bytes[idx] = m_slot->transport().read_config8(VIRTIO_NET_CFG_MAC_OFFSET + idx);
    }

    if (!cfg_mac.is_zero() && !cfg_mac.is_multicast()) {
        m_mac = cfg_mac;
    }
}

void VirtioNetDevice::read_link_status() noexcept {
    if (m_slot == nullptr || !m_slot->transport().is_valid()) {
        m_link_up = false;
        return;
    }
    if ((m_slot->negotiated_features() & VIRTIO_NET_F_STATUS) != 0ULL) {
        const uint8_t lo = m_slot->transport().read_config8(VIRTIO_NET_CFG_STATUS_OFFSET);
        const uint8_t hi = m_slot->transport().read_config8(VIRTIO_NET_CFG_STATUS_OFFSET + 1U);
        const auto status_word =
            static_cast<uint16_t>((static_cast<uint32_t>(hi) << 8U) | static_cast<uint32_t>(lo));
        m_link_up = (status_word & VIRTIO_NET_S_LINK_UP) != 0U;
    } else {
        m_link_up = true;
    }
}

bool VirtioNetDevice::replenish_rx_desc(size_t rx_idx) noexcept {
    if (rx_idx >= m_rx_buf_count || !m_rx_queue.is_initialized()) {
        return false;
    }

    const RxSlot& rx = m_rx_slots[rx_idx];
    if (rx.paddr == 0U || rx.kva == nullptr) {
        return false;
    }

    std::memset(rx.kva, 0, sizeof(VirtioNetHdr));
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(rx.kva),
                                      sizeof(VirtioNetHdr) + Kernel::Net::ETH_MAX_FRAME_LEN);

    const VirtqBuffer buf_desc{
        .paddr = rx.paddr,
        .len = static_cast<uint32_t>(VIRTIO_NET_RX_SLOT_SIZE),
        .device_writable = true,
    };

    uint16_t head_idx = VRING_INVALID_DESC;
    if (!m_rx_queue.submit_chain(&buf_desc, 1U, &head_idx) || head_idx >= VIRTQ_MAX_SIZE) {
        return false;
    }

    m_desc_to_rx_idx[head_idx] = static_cast<uint16_t>(rx_idx);
    return true;
}

void VirtioNetDevice::release_rx_pool() noexcept {
    if (m_rx_pool_paddr != 0U && m_rx_pool_pages > 0U) {
        Kernel::MM::free_frames(m_rx_pool_paddr, m_rx_pool_pages);
    }
    m_rx_pool_paddr = 0U;
    m_rx_pool_pages = 0U;
    m_rx_buf_count = 0U;
    for (auto& slot : m_rx_slots) {
        slot = RxSlot{};
    }
    for (uint16_t& idx : m_desc_to_rx_idx) {
        idx = VRING_INVALID_DESC;
    }
}

void VirtioNetDevice::release_pending_tx() noexcept {
    for (auto& tx : m_pending_tx) {
        if (tx.active && tx.frame_paddr != 0U && tx.frame_pages > 0U) {
            Kernel::MM::free_frames(tx.frame_paddr, tx.frame_pages);
        }
        tx = PendingTx{};
    }
}

bool VirtioNetDevice::bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size) noexcept {
    if (m_initialized) {
        shutdown();
    }

    if (!slot.is_present() || slot.device_id() != VIRTIO_DEV_ID_NET) {
        return false;
    }

    const uint64_t supported = VIRTIO_F_VERSION_1 | VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS;
    if (!slot.begin_binding(supported)) {
        return false;
    }

    m_slot = &slot;
    m_has_mac_feature = (slot.negotiated_features() & VIRTIO_NET_F_MAC) != 0ULL;
    read_mac_from_config();
    read_link_status();

    auto abort_bind = [&]() noexcept {
        release_pending_tx();
        release_rx_pool();
        if (m_tx_ctrl_paddr != 0U) {
            Kernel::MM::free_frame(m_tx_ctrl_paddr);
            m_tx_ctrl_paddr = 0U;
        }
        m_tx_queue.destroy();
        m_rx_queue.destroy();
        m_slot = &m_owned_slot;
        slot.fail_binding();
        return false;
    };

    const uint16_t capped_q = (preferred_queue_size > VIRTIO_NET_MAX_RX_BUFFERS)
                                  ? static_cast<uint16_t>(VIRTIO_NET_MAX_RX_BUFFERS)
                                  : preferred_queue_size;

    if (!slot.configure_queue(VIRTIO_NET_RX_QUEUE_IDX, m_rx_queue, capped_q)) {
        return abort_bind();
    }
#if defined(HOST_TEST)
    if (m_host_qsetup_cb != nullptr) {
        m_host_qsetup_cb(*this, VIRTIO_NET_RX_QUEUE_IDX, m_host_ctx);
    }
#endif
    if (!slot.configure_queue(VIRTIO_NET_TX_QUEUE_IDX, m_tx_queue, preferred_queue_size)) {
        return abort_bind();
    }
#if defined(HOST_TEST)
    if (m_host_qsetup_cb != nullptr) {
        m_host_qsetup_cb(*this, VIRTIO_NET_TX_QUEUE_IDX, m_host_ctx);
    }
#endif

    m_tx_ctrl_paddr = Kernel::MM::alloc_frame();
    if (m_tx_ctrl_paddr == 0U) {
        return abort_bind();
    }
    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(m_tx_ctrl_paddr)), 0,
                HAL::get_platform_info().page_size);

    size_t target_rx = m_rx_queue.queue_size();
    if (target_rx > VIRTIO_NET_MAX_RX_BUFFERS) {
        target_rx = VIRTIO_NET_MAX_RX_BUFFERS;
    }
    if (target_rx == 0U) {
        return abort_bind();
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const size_t pool_bytes = align_up_page(target_rx * VIRTIO_NET_RX_SLOT_SIZE);
    m_rx_pool_pages = pool_bytes / page_size;
    m_rx_pool_paddr = Kernel::MM::alloc_frames(m_rx_pool_pages);
    if (m_rx_pool_paddr == 0U) {
        return abort_bind();
    }

    auto* const pool_kva = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(m_rx_pool_paddr));
    std::memset(pool_kva, 0, pool_bytes);

    m_rx_buf_count = target_rx;
    for (size_t idx = 0U; idx < m_rx_buf_count; ++idx) {
        const size_t slot_off = idx * VIRTIO_NET_RX_SLOT_SIZE;
        m_rx_slots[idx] = RxSlot{
            .paddr = m_rx_pool_paddr + slot_off,
            .kva = pool_kva + slot_off,
        };
    }

    for (uint16_t& entry : m_desc_to_rx_idx) {
        entry = VRING_INVALID_DESC;
    }
    for (auto& tx : m_pending_tx) {
        tx = PendingTx{};
    }

    for (size_t idx = 0U; idx < m_rx_buf_count; ++idx) {
        if (!replenish_rx_desc(idx)) {
            return abort_bind();
        }
    }

    if (slot.spi_irq() >= IRQ::MIN_SPI_IRQ) {
        if (!slot.register_irq(&VirtioNetDevice::irq_trampoline, this)) {
            return abort_bind();
        }
    }

    m_ready_head = 0U;
    m_ready_tail = 0U;
    m_ready_count = 0U;
    m_rx_packets.store(0ULL, std::memory_order_relaxed);
    m_rx_bytes.store(0ULL, std::memory_order_relaxed);
    m_rx_dropped.store(0ULL, std::memory_order_relaxed);
    m_tx_packets.store(0ULL, std::memory_order_relaxed);
    m_tx_bytes.store(0ULL, std::memory_order_relaxed);
    m_tx_dropped.store(0ULL, std::memory_order_relaxed);
    m_irq_count.store(0ULL, std::memory_order_relaxed);

    slot.complete_binding();
    m_initialized = true;

    virtio_wmb();
    slot.transport().notify_queue(VIRTIO_NET_RX_QUEUE_IDX);
#if defined(HOST_TEST)
    if (m_host_notify_cb != nullptr) {
        m_host_notify_cb(*this, VIRTIO_NET_RX_QUEUE_IDX, m_host_ctx);
    }
#endif
    return true;
}

bool VirtioNetDevice::init(uintptr_t base_paddr, uint32_t spi_irq, size_t region_size,
                           uint16_t preferred_queue_size, IRQ::IrqTriggerMode trigger) noexcept {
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
    if (!bind(m_owned_slot, preferred_queue_size)) {
        m_owned_slot.reset_slot();
        return false;
    }
    return true;
}

void VirtioNetDevice::shutdown() noexcept {
    if (m_slot != nullptr) {
        m_slot->unbind();
    }

    release_pending_tx();
    release_rx_pool();

    if (m_tx_ctrl_paddr != 0U) {
        Kernel::MM::free_frame(m_tx_ctrl_paddr);
        m_tx_ctrl_paddr = 0U;
    }

    if (m_tx_queue.is_initialized()) {
        m_tx_queue.destroy();
    }
    if (m_rx_queue.is_initialized()) {
        m_rx_queue.destroy();
    }

    if (m_slot == &m_owned_slot) {
        m_owned_slot.reset_slot();
    }
    m_slot = &m_owned_slot;
    m_ready_head = 0U;
    m_ready_tail = 0U;
    m_ready_count = 0U;
    m_mac = VIRTIO_NET_FALLBACK_MAC;
    m_has_mac_feature = false;
    m_link_up = false;
    m_initialized = false;
}

int VirtioNetDevice::send_frame(const void* frame, size_t len) noexcept {
    if (!m_initialized || m_slot == nullptr || !m_tx_queue.is_initialized()) {
        return -ENODEV;
    }
    if (frame == nullptr || len < Kernel::Net::ETH_HEADER_LEN) {
        return -EINVAL;
    }
    if (len > Kernel::Net::ETH_MAX_FRAME_LEN || len > TX_MAX_FRAME_LEN) {
        m_tx_dropped.fetch_add(1ULL, std::memory_order_relaxed);
        return -EMSGSIZE;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_virtio_net_lock);
    (void)drain_tx_queue_locked();

    const size_t page_size = HAL::get_platform_info().page_size;
    const size_t frame_pages = align_up_page(len) / page_size;
    const uintptr_t frame_paddr = Kernel::MM::alloc_frames(frame_pages);
    if (frame_paddr == 0U) {
        m_tx_dropped.fetch_add(1ULL, std::memory_order_relaxed);
        return -ENOSPC;
    }

    const uintptr_t ctrl_kva = Kernel::MM::phys_to_virt(m_tx_ctrl_paddr);
    auto* const net_hdr = reinterpret_cast<VirtioNetHdr*>(ctrl_kva + TX_HDR_OFFSET);
    *net_hdr = VirtioNetHdr{.num_buffers = 1U};
    HAL::get_cpu().flush_dcache_range(ctrl_kva + TX_HDR_OFFSET, sizeof(VirtioNetHdr));

    auto* const frame_kva = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(frame_paddr));
    std::memcpy(frame_kva, frame, len);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(frame_kva),
                                      frame_pages * page_size);

    const VirtqBuffer chain[2]{
        VirtqBuffer{
            .paddr = m_tx_ctrl_paddr + TX_HDR_OFFSET,
            .len = static_cast<uint32_t>(sizeof(VirtioNetHdr)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = frame_paddr,
            .len = static_cast<uint32_t>(len),
            .device_writable = false,
        },
    };

    uint16_t head_idx = VRING_INVALID_DESC;
    if (!m_tx_queue.submit_chain(chain, 2U, &head_idx) || head_idx >= VIRTQ_MAX_SIZE) {
        Kernel::MM::free_frames(frame_paddr, frame_pages);
        m_tx_dropped.fetch_add(1ULL, std::memory_order_relaxed);
        return -EBUSY;
    }

    m_pending_tx[head_idx] = PendingTx{
        .frame_paddr = frame_paddr,
        .frame_pages = frame_pages,
        .frame_len = len,
        .active = true,
    };

    virtio_wmb();
    m_slot->transport().notify_queue(VIRTIO_NET_TX_QUEUE_IDX);
#if defined(HOST_TEST)
    if (m_host_notify_cb != nullptr) {
        m_host_notify_cb(*this, VIRTIO_NET_TX_QUEUE_IDX, m_host_ctx);
    }
#endif

    // Reclaim synchronously completed TX descriptors right away
    (void)drain_tx_queue_locked();
    return 0;
}

size_t VirtioNetDevice::drain_rx_queue_locked() noexcept {
    if (!m_initialized || m_slot == nullptr || !m_rx_queue.is_initialized()) {
        return 0U;
    }

    virtio_rmb();
    size_t drained = 0U;
    uint16_t head_idx = VRING_INVALID_DESC;
    uint32_t written_len = 0U;

    while (m_rx_queue.pop_used(head_idx, written_len, /*auto_free=*/true)) {
        if (head_idx >= VIRTQ_MAX_SIZE) {
            continue;
        }
        const uint16_t rx_idx = m_desc_to_rx_idx[head_idx];
        m_desc_to_rx_idx[head_idx] = VRING_INVALID_DESC;
        if (rx_idx >= m_rx_buf_count) {
            continue;
        }

        const RxSlot& rx = m_rx_slots[rx_idx];
        HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(rx.kva),
                                          VIRTIO_NET_RX_SLOT_SIZE);

        if (written_len > sizeof(VirtioNetHdr)) {
            const size_t raw_frame_len = static_cast<size_t>(written_len) - sizeof(VirtioNetHdr);
            if (raw_frame_len >= Kernel::Net::ETH_HEADER_LEN &&
                raw_frame_len <= Kernel::Net::ETH_MAX_FRAME_LEN) {
                if (m_ready_count < RX_RING_CAPACITY) {
                    ReadyRxFrame& out = m_ready_rx[m_ready_tail];
                    out.len = raw_frame_len;
                    std::memcpy(out.data, rx.kva + VIRTIO_NET_RX_FRAME_OFFSET, raw_frame_len);
                    m_ready_tail = (m_ready_tail + 1U) % RX_RING_CAPACITY;
                    ++m_ready_count;
                    m_rx_packets.fetch_add(1ULL, std::memory_order_relaxed);
                    m_rx_bytes.fetch_add(raw_frame_len, std::memory_order_relaxed);
                } else {
                    m_rx_dropped.fetch_add(1ULL, std::memory_order_relaxed);
                }
            } else {
                m_rx_dropped.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }

        (void)replenish_rx_desc(rx_idx);
        ++drained;
    }

    if (drained > 0U && m_rx_queue.should_notify()) {
        virtio_wmb();
        m_slot->transport().notify_queue(VIRTIO_NET_RX_QUEUE_IDX);
#if defined(HOST_TEST)
        if (m_host_notify_cb != nullptr) {
            m_host_notify_cb(*this, VIRTIO_NET_RX_QUEUE_IDX, m_host_ctx);
        }
#endif
    }

    return drained;
}

size_t VirtioNetDevice::drain_tx_queue_locked() noexcept {
    if (!m_initialized || !m_tx_queue.is_initialized()) {
        return 0U;
    }

    virtio_rmb();
    size_t completed = 0U;
    uint16_t head_idx = VRING_INVALID_DESC;
    uint32_t written_len = 0U;

    while (m_tx_queue.pop_used(head_idx, written_len, /*auto_free=*/true)) {
        (void)written_len;
        if (head_idx < VIRTQ_MAX_SIZE && m_pending_tx[head_idx].active) {
            PendingTx& tx = m_pending_tx[head_idx];
            m_tx_packets.fetch_add(1ULL, std::memory_order_relaxed);
            m_tx_bytes.fetch_add(tx.frame_len, std::memory_order_relaxed);
            if (tx.frame_paddr != 0U && tx.frame_pages > 0U) {
                Kernel::MM::free_frames(tx.frame_paddr, tx.frame_pages);
            }
            tx = PendingTx{};
            ++completed;
        }
    }

    return completed;
}

int VirtioNetDevice::receive_frame(void* dst_buf, size_t max_len) noexcept {
    if (!m_initialized) {
        return -ENODEV;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_virtio_net_lock);
    (void)drain_rx_queue_locked();

    if (m_ready_count == 0U) {
        return 0;
    }

    const ReadyRxFrame& front = m_ready_rx[m_ready_head];
    if (dst_buf == nullptr || max_len < front.len) {
        return -EMSGSIZE;
    }

    std::memcpy(dst_buf, front.data, front.len);
    const auto out_len = static_cast<int>(front.len);
    m_ready_head = (m_ready_head + 1U) % RX_RING_CAPACITY;
    --m_ready_count;
    return out_len;
}

size_t VirtioNetDevice::poll() noexcept {
    if (!m_initialized) {
        return 0U;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_virtio_net_lock);
    read_link_status();
    const size_t rx_events = drain_rx_queue_locked();
    const size_t tx_events = drain_tx_queue_locked();
    return rx_events + tx_events;
}

Kernel::Net::NetStats VirtioNetDevice::stats() const noexcept {
    return Kernel::Net::NetStats{
        .rx_packets = m_rx_packets.load(std::memory_order_relaxed),
        .rx_bytes = m_rx_bytes.load(std::memory_order_relaxed),
        .rx_dropped = m_rx_dropped.load(std::memory_order_relaxed),
        .tx_packets = m_tx_packets.load(std::memory_order_relaxed),
        .tx_bytes = m_tx_bytes.load(std::memory_order_relaxed),
        .tx_dropped = m_tx_dropped.load(std::memory_order_relaxed),
        .irq_count = m_irq_count.load(std::memory_order_relaxed),
    };
}

void VirtioNetDevice::handle_irq() noexcept {
    if (!m_initialized || m_slot == nullptr) {
        return;
    }

    const uint32_t isr = m_slot->transport().read_interrupt_status();
    if (isr == 0U) {
        return;
    }

    m_slot->transport().ack_interrupt(isr);
    m_irq_count.fetch_add(1ULL, std::memory_order_relaxed);

    if ((isr & VIRTIO_MMIO_INT_CONFIG) != 0U) {
        read_link_status();
    }
    if ((isr & VIRTIO_MMIO_INT_VRING) != 0U) {
        (void)drain_rx_queue_locked();
        (void)drain_tx_queue_locked();
    }
}

void VirtioNetDevice::irq_trampoline(uint32_t irq, void* context) noexcept {
    (void)irq;
    auto* const dev = static_cast<VirtioNetDevice*>(context);
    if (dev != nullptr) {
        dev->handle_irq();
    }
}

} // namespace Kernel::Drivers::Virtio