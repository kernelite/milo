// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/virtio_gpu.hpp"

#include "hal/cpu.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "sync/IrqGuard.hpp"

#include <cstring>
#include <new>

namespace Kernel::Drivers::Virtio {

namespace {

[[nodiscard]] bool is_valid_display_mode(const virtio_gpu_display_one& mode) noexcept {
    if (mode.enabled == 0U) {
        return false;
    }
    if (mode.r.width == 0U || mode.r.height == 0U) {
        return false;
    }
    if (mode.r.width > Video::Framebuffer::MAX_DIMENSION ||
        mode.r.height > Video::Framebuffer::MAX_DIMENSION) {
        return false;
    }
    return true;
}

} // namespace

VirtioGpuDevice::~VirtioGpuDevice() noexcept {
    shutdown();
}

bool VirtioGpuDevice::bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept {
    auto* const self = static_cast<VirtioGpuDevice*>(context);
    if (self == nullptr) {
        return false;
    }
    return self->bind(slot);
}

void VirtioGpuDevice::framebuffer_flush_hook(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w,
                                             uint32_t rect_h, void* ctx) noexcept {
    auto* const self = static_cast<VirtioGpuDevice*>(ctx);
    if (self != nullptr && self->m_initialized) {
        (void)self->flush_rect(x_pos, y_pos, rect_w, rect_h);
    }
}

bool VirtioGpuDevice::submit_control_chain(const VirtqBuffer* buffers, size_t count,
                                           uint32_t expected_resp_type) noexcept {
    if (m_slot == nullptr || !m_control_queue.is_initialized() || buffers == nullptr ||
        count == 0U) {
        return false;
    }

    const Sync::IrqGuard irq_guard{};

    uint16_t head_idx = VRING_INVALID_DESC;
    if (!m_control_queue.submit_chain(buffers, count, &head_idx) || head_idx >= VIRTQ_MAX_SIZE) {
        return false;
    }

    virtio_wmb();
    m_slot->transport().notify_queue(VIRTIO_GPU_CONTROLQ_IDX);

#if defined(HOST_TEST)
    if (m_host_notify_cb != nullptr) {
        m_host_notify_cb(*this, VIRTIO_GPU_CONTROLQ_IDX, m_host_ctx);
    }
#endif

    uint16_t popped_head = VRING_INVALID_DESC;
    uint32_t written_len = 0U;
    bool completed = false;

    for (size_t attempt = 0U; attempt < CMD_POLL_LIMIT; ++attempt) {
        if (m_control_queue.pop_used(popped_head, written_len, /*auto_free=*/true)) {
            if (popped_head == head_idx) {
                completed = true;
                break;
            }
        }
#if defined(__aarch64__) && !defined(HOST_TEST)
        asm volatile("msr daifclr, #2\n\t"
                     "isb\n\t"
                     "nop\n\t"
                     "msr daifset, #2\n\t"
                     "isb"
                     :
                     :
                     : "memory");
        if (m_slot->transport().read_interrupt_status() != 0U) {
            handle_irq();
        }
#endif
    }

    (void)written_len;
    if (!completed) {
        return false;
    }

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    HAL::get_cpu().flush_dcache_range(dma_kva + DMA_RESP_OFFSET, sizeof(virtio_gpu_ctrl_hdr));
    const auto* const resp_hdr =
        reinterpret_cast<const virtio_gpu_ctrl_hdr*>(dma_kva + DMA_RESP_OFFSET);
    return resp_hdr->type == expected_resp_type;
}

bool VirtioGpuDevice::query_display_info(uint32_t& out_width, uint32_t& out_height) noexcept {
    out_width = VIRTIO_GPU_DEFAULT_WIDTH;
    out_height = VIRTIO_GPU_DEFAULT_HEIGHT;

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const cmd = new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET)) virtio_gpu_ctrl_hdr{};
    auto* const resp =
        new (reinterpret_cast<void*>(dma_kva + DMA_RESP_OFFSET)) virtio_gpu_resp_display_info{};
    cmd->type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*resp)),
            .device_writable = true,
        },
    };

    if (!submit_control_chain(chain, 2U, VIRTIO_GPU_RESP_OK_DISPLAY_INFO)) {
        return false;
    }

    HAL::get_cpu().flush_dcache_range(dma_kva + DMA_RESP_OFFSET, sizeof(*resp));
    if (is_valid_display_mode(resp->pmodes[0])) {
        out_width = resp->pmodes[0].r.width;
        out_height = resp->pmodes[0].r.height;
    }
    return true;
}

bool VirtioGpuDevice::create_resource_2d(uint32_t res_id, uint32_t format, uint32_t width,
                                         uint32_t height) noexcept {
    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const cmd =
        new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET)) virtio_gpu_resource_create_2d{};

    cmd->hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    cmd->resource_id = res_id;
    cmd->format = format;
    cmd->width = width;
    cmd->height = height;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    return submit_control_chain(chain, 2U, VIRTIO_GPU_RESP_OK_NODATA);
}

bool VirtioGpuDevice::attach_backing(uint32_t res_id, uintptr_t fb_phys_base,
                                     size_t fb_size_bytes) noexcept {
    const size_t page_size = Arch::AArch64::PAGE_SIZE;
    const size_t num_pages = (fb_size_bytes + (page_size - 1U)) / page_size;
    if (num_pages == 0U || num_pages > MAX_BACKING_ENTRIES || m_entries_paddr == 0U) {
        return false;
    }

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    const uintptr_t entries_kva = Kernel::MM::phys_to_virt(m_entries_paddr);
    auto* const cmd = new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET))
        virtio_gpu_resource_attach_backing{};
    auto* const entries = reinterpret_cast<virtio_gpu_mem_entry*>(entries_kva);

    for (size_t idx = 0U; idx < num_pages; ++idx) {
        new (&entries[idx]) virtio_gpu_mem_entry{};
    }

    cmd->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    cmd->resource_id = res_id;
    cmd->nr_entries = static_cast<uint32_t>(num_pages);

    size_t remaining = fb_size_bytes;
    for (size_t idx = 0U; idx < num_pages; ++idx) {
        const size_t chunk = (remaining < page_size) ? remaining : page_size;
        entries[idx] = virtio_gpu_mem_entry{
            .addr = static_cast<uint64_t>(fb_phys_base + (idx * page_size)),
            .length = static_cast<uint32_t>(chunk),
            .padding = 0U,
        };
        remaining -= chunk;
    }

    const size_t entries_bytes = num_pages * sizeof(virtio_gpu_mem_entry);
    HAL::get_cpu().flush_dcache_range(dma_kva, page_size);
    HAL::get_cpu().flush_dcache_range(entries_kva, entries_bytes);

    const VirtqBuffer chain[3]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_entries_paddr,
            .len = static_cast<uint32_t>(entries_bytes),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    if (!submit_control_chain(chain, 3U, VIRTIO_GPU_RESP_OK_NODATA)) {
        return false;
    }

    m_backing_attached = true;
    return true;
}

bool VirtioGpuDevice::set_scanout(uint32_t scanout_id, uint32_t res_id, uint32_t width,
                                  uint32_t height) noexcept {
    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const cmd =
        new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET)) virtio_gpu_set_scanout{};

    cmd->hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    cmd->r = virtio_gpu_rect{
        .x = 0U,
        .y = 0U,
        .width = width,
        .height = height,
    };
    cmd->scanout_id = scanout_id;
    cmd->resource_id = res_id;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    if (!submit_control_chain(chain, 2U, VIRTIO_GPU_RESP_OK_NODATA)) {
        return false;
    }

    m_scanout_id = scanout_id;
    m_scanout_configured = true;
    return true;
}

bool VirtioGpuDevice::detach_backing(uint32_t res_id) noexcept {
    if (!m_backing_attached || res_id == 0U || m_dma_paddr == 0U) {
        return true;
    }

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const cmd = new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET))
        virtio_gpu_resource_detach_backing{};

    cmd->hdr.type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING;
    cmd->resource_id = res_id;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    const bool ok = submit_control_chain(chain, 2U, VIRTIO_GPU_RESP_OK_NODATA);
    m_backing_attached = false;
    return ok;
}

bool VirtioGpuDevice::unref_resource(uint32_t res_id) noexcept {
    if (res_id == 0U || m_dma_paddr == 0U) {
        return true;
    }

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const cmd =
        new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET)) virtio_gpu_resource_unref{};

    cmd->hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
    cmd->resource_id = res_id;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    return submit_control_chain(chain, 2U, VIRTIO_GPU_RESP_OK_NODATA);
}

bool VirtioGpuDevice::bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size) noexcept {
    if (m_initialized) {
        shutdown();
    }

    if (!slot.is_present() || slot.device_id() != VIRTIO_DEV_ID_GPU) {
        return false;
    }

    if (!slot.begin_binding(VIRTIO_F_VERSION_1)) {
        return false;
    }

    auto abort_bind = [&]() noexcept {
        m_framebuffer.set_flush_callback(nullptr, nullptr);
        m_framebuffer.destroy();
        if (m_entries_paddr != 0U) {
            Kernel::MM::free_frames(m_entries_paddr, DMA_ENTRIES_PAGES);
            m_entries_paddr = 0U;
        }
        if (m_dma_paddr != 0U) {
            Kernel::MM::free_frames(m_dma_paddr, DMA_CTRL_PAGES);
            m_dma_paddr = 0U;
        }
        m_cursor_queue.destroy();
        m_control_queue.destroy();
        m_slot = &m_owned_slot;
        m_resource_id = 0U;
        m_backing_attached = false;
        m_scanout_configured = false;
        m_initialized = false;
        slot.fail_binding();
        return false;
    };

    if (!slot.configure_queue(VIRTIO_GPU_CONTROLQ_IDX, m_control_queue, preferred_queue_size)) {
        return abort_bind();
    }
#if defined(HOST_TEST)
    if (m_host_qsetup_cb != nullptr) {
        m_host_qsetup_cb(*this, VIRTIO_GPU_CONTROLQ_IDX, m_host_ctx);
    }
#endif

    if (slot.transport().max_queue_size(VIRTIO_GPU_CURSORQ_IDX) > 0U) {
        if (!slot.configure_queue(VIRTIO_GPU_CURSORQ_IDX, m_cursor_queue, 8U)) {
            return abort_bind();
        }
#if defined(HOST_TEST)
        if (m_host_qsetup_cb != nullptr) {
            m_host_qsetup_cb(*this, VIRTIO_GPU_CURSORQ_IDX, m_host_ctx);
        }
#endif
    }

    m_dma_paddr = Kernel::MM::alloc_frames(DMA_CTRL_PAGES);
    if (m_dma_paddr == 0U) {
        return abort_bind();
    }
    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(m_dma_paddr)), 0,
                DMA_CTRL_PAGES * Arch::AArch64::PAGE_SIZE);

    m_entries_paddr = Kernel::MM::alloc_frames(DMA_ENTRIES_PAGES);
    if (m_entries_paddr == 0U) {
        return abort_bind();
    }
    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(m_entries_paddr)), 0,
                DMA_ENTRIES_PAGES * Arch::AArch64::PAGE_SIZE);

    if (slot.spi_irq() >= IRQ::MIN_SPI_IRQ) {
        if (!slot.register_irq(&VirtioGpuDevice::irq_trampoline, this)) {
            return abort_bind();
        }
    }

    m_slot = &slot;
    m_resource_id = VIRTIO_GPU_DEFAULT_RESOURCE_ID;
    m_scanout_id = VIRTIO_GPU_DEFAULT_SCANOUT_ID;
    m_backing_attached = false;
    m_scanout_configured = false;
    m_irq_count.store(0ULL, std::memory_order_relaxed);
    m_flushes_completed.store(0ULL, std::memory_order_relaxed);

    slot.complete_binding();
    m_initialized = true;

    uint32_t display_w = VIRTIO_GPU_DEFAULT_WIDTH;
    uint32_t display_h = VIRTIO_GPU_DEFAULT_HEIGHT;
    if (!query_display_info(display_w, display_h)) {
        return abort_bind();
    }

    if (!m_framebuffer.init(display_w, display_h, Video::PixelFormat::XRGB8888)) {
        return abort_bind();
    }

    if (!create_resource_2d(m_resource_id, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, display_w,
                            display_h)) {
        return abort_bind();
    }

    if (!attach_backing(m_resource_id, m_framebuffer.phys_base(), m_framebuffer.size_bytes())) {
        return abort_bind();
    }

    if (!set_scanout(m_scanout_id, m_resource_id, display_w, display_h)) {
        return abort_bind();
    }

    m_framebuffer.set_flush_callback(&VirtioGpuDevice::framebuffer_flush_hook, this);
    m_framebuffer.flush();
    return true;
}

bool VirtioGpuDevice::init(uintptr_t base_paddr, uint32_t spi_irq, size_t region_size,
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

void VirtioGpuDevice::shutdown() noexcept {
    m_framebuffer.set_flush_callback(nullptr, nullptr);

    if (m_initialized && m_resource_id != 0U) {
        if (m_scanout_configured) {
            (void)set_scanout(m_scanout_id, 0U, 0U, 0U);
            m_scanout_configured = false;
        }
        (void)detach_backing(m_resource_id);
        (void)unref_resource(m_resource_id);
    }

    m_initialized = false;
    m_resource_id = 0U;
    m_scanout_id = VIRTIO_GPU_DEFAULT_SCANOUT_ID;
    m_backing_attached = false;
    m_scanout_configured = false;

    m_framebuffer.destroy();

    if (m_slot != nullptr) {
        m_slot->unbind();
    }

    if (m_cursor_queue.is_initialized()) {
        m_cursor_queue.destroy();
    }
    if (m_control_queue.is_initialized()) {
        m_control_queue.destroy();
    }

    if (m_entries_paddr != 0U) {
        Kernel::MM::free_frames(m_entries_paddr, DMA_ENTRIES_PAGES);
        m_entries_paddr = 0U;
    }
    if (m_dma_paddr != 0U) {
        Kernel::MM::free_frames(m_dma_paddr, DMA_CTRL_PAGES);
        m_dma_paddr = 0U;
    }

    if (m_slot == &m_owned_slot) {
        m_owned_slot.reset_slot();
    }
    m_slot = &m_owned_slot;
}

bool VirtioGpuDevice::flush_rect(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w,
                                 uint32_t rect_h) noexcept {
    if (!m_initialized || !m_framebuffer.is_initialized() || m_resource_id == 0U ||
        m_dma_paddr == 0U || rect_w == 0U || rect_h == 0U) {
        return false;
    }

    const uint32_t fb_w = m_framebuffer.width();
    const uint32_t fb_h = m_framebuffer.height();
    if (x_pos >= fb_w || y_pos >= fb_h) {
        return false;
    }

    const uint32_t max_w = fb_w - x_pos;
    const uint32_t max_h = fb_h - y_pos;
    const uint32_t clamped_w = (rect_w < max_w) ? rect_w : max_w;
    const uint32_t clamped_h = (rect_h < max_h) ? rect_h : max_h;

    const uint32_t stride = m_framebuffer.stride();
    const uint64_t transfer_offset =
        (static_cast<uint64_t>(y_pos) * static_cast<uint64_t>(stride)) +
        (static_cast<uint64_t>(x_pos) * sizeof(uint32_t));

    const uintptr_t fb_virt = m_framebuffer.virt_base();
    const size_t dirty_span_bytes =
        (static_cast<size_t>(clamped_h - 1U) * static_cast<size_t>(stride)) +
        (static_cast<size_t>(clamped_w) * sizeof(uint32_t));
    HAL::get_cpu().flush_dcache_range(fb_virt + static_cast<uintptr_t>(transfer_offset),
                                      dirty_span_bytes);

    const uintptr_t dma_kva = Kernel::MM::phys_to_virt(m_dma_paddr);
    auto* const xfer_cmd =
        new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET)) virtio_gpu_transfer_to_host_2d{};

    xfer_cmd->hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer_cmd->r = virtio_gpu_rect{
        .x = x_pos,
        .y = y_pos,
        .width = clamped_w,
        .height = clamped_h,
    };
    xfer_cmd->offset = transfer_offset;
    xfer_cmd->resource_id = m_resource_id;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer xfer_chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*xfer_cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    if (!submit_control_chain(xfer_chain, 2U, VIRTIO_GPU_RESP_OK_NODATA)) {
        return false;
    }

    auto* const flush_cmd =
        new (reinterpret_cast<void*>(dma_kva + DMA_CMD_OFFSET)) virtio_gpu_resource_flush{};

    flush_cmd->hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    flush_cmd->r = virtio_gpu_rect{
        .x = x_pos,
        .y = y_pos,
        .width = clamped_w,
        .height = clamped_h,
    };
    flush_cmd->resource_id = m_resource_id;

    HAL::get_cpu().flush_dcache_range(dma_kva, Arch::AArch64::PAGE_SIZE);

    const VirtqBuffer flush_chain[2]{
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_CMD_OFFSET,
            .len = static_cast<uint32_t>(sizeof(*flush_cmd)),
            .device_writable = false,
        },
        VirtqBuffer{
            .paddr = m_dma_paddr + DMA_RESP_OFFSET,
            .len = static_cast<uint32_t>(sizeof(virtio_gpu_ctrl_hdr)),
            .device_writable = true,
        },
    };

    if (!submit_control_chain(flush_chain, 2U, VIRTIO_GPU_RESP_OK_NODATA)) {
        return false;
    }

    m_flushes_completed.fetch_add(1ULL, std::memory_order_relaxed);
    return true;
}

void VirtioGpuDevice::handle_irq() noexcept {
    if (m_slot == nullptr) {
        return;
    }
    const uint32_t isr = m_slot->transport().read_interrupt_status();
    if (isr == 0U) {
        return;
    }

    m_slot->transport().ack_interrupt(isr);
    m_irq_count.fetch_add(1ULL, std::memory_order_relaxed);
}

void VirtioGpuDevice::irq_trampoline(uint32_t irq, void* context) noexcept {
    (void)irq;
    auto* const dev = static_cast<VirtioGpuDevice*>(context);
    if (dev != nullptr) {
        dev->handle_irq();
    }
}

} // namespace Kernel::Drivers::Virtio