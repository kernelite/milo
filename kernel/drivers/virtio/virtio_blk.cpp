// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/virtio_blk.hpp"

#include "hal/cpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "sync/SpinLock.hpp"

#include <cerrno>
#include <cstring>

#ifndef EIO
#define EIO 5
#endif
#ifndef EBUSY
#define EBUSY 16
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef ENOTSUP
#define ENOTSUP 95
#endif

namespace Kernel::Drivers::Virtio {

namespace {
constinit Sync::IrqSpinLock g_virtio_blk_lock{};
} // namespace

VirtioBlkDevice::~VirtioBlkDevice() noexcept {
    shutdown();
}

bool VirtioBlkDevice::bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept {
    auto* const self = static_cast<VirtioBlkDevice*>(context);
    if (self == nullptr) {
        return false;
    }
    return self->bind(slot);
}

bool VirtioBlkDevice::bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size) noexcept {
    if (m_initialized) {
        shutdown();
    }

    if (!slot.is_present() || slot.device_id() != VIRTIO_DEV_ID_BLK) {
        return false;
    }

    if (!slot.begin_binding(VIRTIO_F_VERSION_1)) {
        return false;
    }

    if (!slot.configure_queue(0U, m_queue, preferred_queue_size)) {
        slot.fail_binding();
        return false;
    }

    m_dma_paddr = Kernel::MM::alloc_frame();
    if (m_dma_paddr == 0U) {
        m_queue.destroy();
        slot.fail_binding();
        return false;
    }
    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(m_dma_paddr)), 0,
                HAL::get_platform_info().page_size);

    // Read 64-bit sector capacity from Virtio-MMIO device config space (0x100)
    const uint32_t cap_lo = slot.transport().read_config32(0U);
    const uint32_t cap_hi = slot.transport().read_config32(4U);
    m_capacity_sectors = (static_cast<uint64_t>(cap_hi) << 32U) | static_cast<uint64_t>(cap_lo);
    if (m_capacity_sectors == 0ULL) {
        Kernel::MM::free_frame(m_dma_paddr);
        m_dma_paddr = 0U;
        m_queue.destroy();
        slot.fail_binding();
        return false;
    }

    for (size_t i = 0U; i < VIRTQ_MAX_SIZE; ++i) {
        m_in_flight[i] = nullptr;
    }

    if (slot.spi_irq() >= IRQ::MIN_SPI_IRQ) {
        if (!slot.register_irq(&VirtioBlkDevice::irq_trampoline, this)) {
            Kernel::MM::free_frame(m_dma_paddr);
            m_dma_paddr = 0U;
            m_queue.destroy();
            slot.fail_binding();
            return false;
        }
    }

    m_slot = &slot;
    m_dma_busy = false;
    slot.complete_binding();
    m_initialized = true;
    return true;
}

bool VirtioBlkDevice::init(uintptr_t base_paddr, uint32_t spi_irq, size_t region_size,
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

void VirtioBlkDevice::shutdown() noexcept {
    if (m_slot != nullptr) {
        m_slot->unbind();
    }

    if (m_queue.is_initialized()) {
        m_queue.destroy();
    }

    if (m_dma_paddr != 0U) {
        Kernel::MM::free_frame(m_dma_paddr);
        m_dma_paddr = 0U;
    }

    for (size_t i = 0U; i < VIRTQ_MAX_SIZE; ++i) {
        m_in_flight[i] = nullptr;
    }

    if (m_slot == &m_owned_slot) {
        m_owned_slot.reset_slot();
    }
    m_slot = &m_owned_slot;
    m_capacity_sectors = 0ULL;
    m_dma_busy = false;
    m_initialized = false;
}

int VirtioBlkDevice::read_sectors(uint64_t lba, size_t count, void* dst) noexcept {
    if (!m_initialized || count == 0U || dst == nullptr || lba > m_capacity_sectors ||
        count > (m_capacity_sectors - lba)) {
        return -EINVAL;
    }

    auto* out_bytes = static_cast<uint8_t*>(dst);
    size_t remaining = count;
    uint64_t cur_lba = lba;

    while (remaining > 0U) {
        const size_t chunk =
            (remaining > MAX_SECTORS_PER_CHUNK) ? MAX_SECTORS_PER_CHUNK : remaining;
        const int rc = submit_chunk(VIRTIO_BLK_T_IN, cur_lba, out_bytes, chunk);
        if (rc != 0) {
            return rc;
        }
        out_bytes += chunk * sector_size();
        cur_lba += chunk;
        remaining -= chunk;
    }
    return 0;
}

int VirtioBlkDevice::write_sectors(uint64_t lba, size_t count, const void* src) noexcept {
    if (!m_initialized || count == 0U || src == nullptr || lba > m_capacity_sectors ||
        count > (m_capacity_sectors - lba)) {
        return -EINVAL;
    }

    const auto* in_bytes = static_cast<const uint8_t*>(src);
    size_t remaining = count;
    uint64_t cur_lba = lba;

    while (remaining > 0U) {
        const size_t chunk =
            (remaining > MAX_SECTORS_PER_CHUNK) ? MAX_SECTORS_PER_CHUNK : remaining;
        const int rc =
            submit_chunk(VIRTIO_BLK_T_OUT, cur_lba, const_cast<uint8_t*>(in_bytes), chunk);
        if (rc != 0) {
            return rc;
        }
        in_bytes += chunk * sector_size();
        cur_lba += chunk;
        remaining -= chunk;
    }
    return 0;
}

int VirtioBlkDevice::flush() noexcept {
    if (!m_initialized) {
        return -EINVAL;
    }
    return submit_chunk(VIRTIO_BLK_T_FLUSH, 0ULL, nullptr, 0U);
}

int VirtioBlkDevice::submit_chunk(uint32_t type, uint64_t lba, void* buf,
                                  size_t sector_count) noexcept {
    VirtioBlkRequest req{};
    req.completed.store(false, std::memory_order_relaxed);
    req.status = VIRTIO_BLK_S_UNSET;
    if (auto* const proc = Process::Process::current(); proc != nullptr) {
        req.waiter_pid = proc->pid();
    }

    while (true) {
        {
            const Sync::IrqSpinLockGuard guard(g_virtio_blk_lock);
            if (!m_dma_busy) {
                m_dma_busy = true;
                break;
            }
        }
        m_dma_waiters.sleep_if(
            [](void* ctx) noexcept -> bool {
                const Sync::IrqSpinLockGuard guard(g_virtio_blk_lock);
                return static_cast<VirtioBlkDevice*>(ctx)->m_dma_busy;
            },
            this);
    }

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const hdr = reinterpret_cast<VirtioBlkReqHdr*>(dma_kva + DMA_HDR_OFFSET);
    auto* const status_ptr = reinterpret_cast<volatile uint8_t*>(dma_kva + DMA_STATUS_OFFSET);
    auto* const data_kva = reinterpret_cast<uint8_t*>(dma_kva + DMA_DATA_OFFSET);

    hdr->type = type;
    hdr->reserved = 0U;
    hdr->sector = lba;
    *status_ptr = VIRTIO_BLK_S_UNSET;

    const size_t byte_len = sector_count * sector_size();
    if (type == VIRTIO_BLK_T_OUT && byte_len > 0U) {
        std::memcpy(data_kva, buf, byte_len);
    }

    HAL::get_cpu().flush_dcache_range(dma_kva, HAL::get_platform_info().page_size);

    VirtqBuffer buffers[3]{};
    size_t desc_count = 0U;

    if (type == VIRTIO_BLK_T_FLUSH) {
        buffers[0] = VirtqBuffer{
            .paddr = m_dma_paddr + DMA_HDR_OFFSET,
            .len = sizeof(VirtioBlkReqHdr),
            .device_writable = false,
        };
        buffers[1] = VirtqBuffer{
            .paddr = m_dma_paddr + DMA_STATUS_OFFSET,
            .len = sizeof(uint8_t),
            .device_writable = true,
        };
        desc_count = 2U;
    } else {
        // 3-descriptor Virtio block request chain using physical RAM addresses:
        //   [0] Device-readable 16-byte VirtioBlkReqHdr
        //   [1] Data buffer (VRING_DESC_F_WRITE set for reads, clear for writes)
        //   [2] Device-writable 1-byte status field
        buffers[0] = VirtqBuffer{
            .paddr = m_dma_paddr + DMA_HDR_OFFSET,
            .len = sizeof(VirtioBlkReqHdr),
            .device_writable = false,
        };
        buffers[1] = VirtqBuffer{
            .paddr = m_dma_paddr + DMA_DATA_OFFSET,
            .len = static_cast<uint32_t>(byte_len),
            .device_writable = (type == VIRTIO_BLK_T_IN),
        };
        buffers[2] = VirtqBuffer{
            .paddr = m_dma_paddr + DMA_STATUS_OFFSET,
            .len = sizeof(uint8_t),
            .device_writable = true,
        };
        desc_count = 3U;
    }

    uint16_t head_idx = VRING_INVALID_DESC;
    bool submitted = false;
    {
        const Sync::IrqSpinLockGuard guard(g_virtio_blk_lock);
        if (m_queue.submit_chain(buffers, desc_count, &head_idx) && head_idx < VIRTQ_MAX_SIZE) {
            m_in_flight[head_idx] = &req;
            virtio_wmb();
            m_slot->transport().notify_queue(0U);
            submitted = true;
        } else {
            m_dma_busy = false;
        }
    }
    if (!submitted) {
        m_dma_waiters.wake_one();
        return -EBUSY;
    }

#if defined(HOST_TEST)
    if (m_host_notify_cb != nullptr) {
        m_host_notify_cb(*this, m_host_notify_ctx);
    }
#endif

    while (!req.completed.load(std::memory_order_acquire)) {
        m_sleep_count.fetch_add(1ULL, std::memory_order_relaxed);
        if (Process::Process::current() != nullptr) {
            req.wait_queue.sleep_if(
                [](void* ctx) noexcept -> bool {
                    return !static_cast<const VirtioBlkRequest*>(ctx)->completed.load(
                        std::memory_order_acquire);
                },
                &req);
        } else {
            // Early boot / shell context without a scheduled process: briefly unmask IRQs
            // so GICv2 delivers the VirtIO SPI through the exception vector without hanging
            // in WFI if the edge/level interrupt already fired during notify_queue().
            HAL::get_cpu().poll_interrupts_once();
            if (!req.completed.load(std::memory_order_acquire) &&
                m_slot->transport().read_interrupt_status() != 0U) {
                handle_irq();
            }
        }
    }

    HAL::get_cpu().flush_dcache_range(dma_kva, HAL::get_platform_info().page_size);

    const uint8_t final_status = *status_ptr;
    if (type == VIRTIO_BLK_T_IN && final_status == VIRTIO_BLK_S_OK && byte_len > 0U) {
        std::memcpy(buf, data_kva, byte_len);
    }

    {
        const Sync::IrqSpinLockGuard guard(g_virtio_blk_lock);
        m_dma_busy = false;
    }
    m_dma_waiters.wake_one();

    return translate_status(final_status);
}

void VirtioBlkDevice::handle_irq() noexcept {
    if (m_slot == nullptr) {
        return;
    }
    VirtioBlkRequest* completed_reqs[16]{};
    size_t completed_count = 0U;
    {
        const Sync::IrqSpinLockGuard guard(g_virtio_blk_lock);
        const uint32_t isr = m_slot->transport().read_interrupt_status();
        if (isr == 0U) {
            return;
        }

        m_slot->transport().ack_interrupt(isr);

        if ((isr & VIRTIO_MMIO_INT_VRING) == 0U) {
            return;
        }

        virtio_rmb();

        uint16_t head_idx = VRING_INVALID_DESC;
        uint32_t written_len = 0U;
        while (m_queue.pop_used(head_idx, written_len, /*auto_free=*/true)) {
            if (head_idx < VIRTQ_MAX_SIZE && m_in_flight[head_idx] != nullptr) {
                VirtioBlkRequest* const req = m_in_flight[head_idx];
                m_in_flight[head_idx] = nullptr;

                m_irq_completions.fetch_add(1ULL, std::memory_order_relaxed);
                m_last_woken_pid.store(req->waiter_pid, std::memory_order_relaxed);

                req->completed.store(true, std::memory_order_release);
                if (completed_count < 16U) {
                    completed_reqs[completed_count++] = req;
                } else {
                    req->wait_queue.wake_one();
                }
            }
        }
    }
    for (size_t i = 0U; i < completed_count; ++i) {
        completed_reqs[i]->wait_queue.wake_one();
    }
}

void VirtioBlkDevice::irq_trampoline(uint32_t irq, void* context) noexcept {
    (void)irq;
    auto* const dev = static_cast<VirtioBlkDevice*>(context);
    if (dev != nullptr) {
        dev->handle_irq();
    }
}

int VirtioBlkDevice::translate_status(uint8_t status) noexcept {
    switch (status) {
    case VIRTIO_BLK_S_OK:
        return 0;
    case VIRTIO_BLK_S_IOERR:
        return -EIO;
    case VIRTIO_BLK_S_UNSUPP:
        return -ENOTSUP;
    default:
        return -EIO;
    }
}

} // namespace Kernel::Drivers::Virtio