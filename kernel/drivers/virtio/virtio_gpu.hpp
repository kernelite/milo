// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/irq/gicv2.hpp"
#include "drivers/video/framebuffer.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Virtio {

// VirtIO GPU virtqueue indices (VirtIO Spec v1.2, Section 5.7.2)
inline constexpr uint32_t VIRTIO_GPU_CONTROLQ_IDX = 0U;
inline constexpr uint32_t VIRTIO_GPU_CURSORQ_IDX = 1U;

inline constexpr uint32_t VIRTIO_GPU_MAX_SCANOUTS = 16U;
inline constexpr uint32_t VIRTIO_GPU_DEFAULT_WIDTH = 1024U;
inline constexpr uint32_t VIRTIO_GPU_DEFAULT_HEIGHT = 768U;
inline constexpr uint32_t VIRTIO_GPU_DEFAULT_RESOURCE_ID = 1U;
inline constexpr uint32_t VIRTIO_GPU_DEFAULT_SCANOUT_ID = 0U;

// VirtIO GPU 2D pixel formats (VirtIO Spec v1.2, Section 5.7.5)
inline constexpr uint32_t VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM = 1U;
inline constexpr uint32_t VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2U;

// VirtIO GPU command types (VirtIO Spec v1.2, Section 5.7.6)
inline constexpr uint32_t VIRTIO_GPU_CMD_GET_DISPLAY_INFO = 0x0100U;
inline constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_CREATE_2D = 0x0101U;
inline constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_UNREF = 0x0102U;
inline constexpr uint32_t VIRTIO_GPU_CMD_SET_SCANOUT = 0x0103U;
inline constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_FLUSH = 0x0104U;
inline constexpr uint32_t VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D = 0x0105U;
inline constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING = 0x0106U;
inline constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING = 0x0107U;

// VirtIO GPU response types (VirtIO Spec v1.2, Section 5.7.6)
inline constexpr uint32_t VIRTIO_GPU_RESP_OK_NODATA = 0x1100U;
inline constexpr uint32_t VIRTIO_GPU_RESP_OK_DISPLAY_INFO = 0x1101U;
inline constexpr uint32_t VIRTIO_GPU_RESP_ERR_UNSPEC = 0x1200U;
inline constexpr uint32_t VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY = 0x1201U;
inline constexpr uint32_t VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID = 0x1202U;
inline constexpr uint32_t VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID = 0x1203U;
inline constexpr uint32_t VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER = 0x1205U;

struct [[gnu::packed]] virtio_gpu_ctrl_hdr {
    uint32_t type{0U};
    uint32_t flags{0U};
    uint64_t fence_id{0ULL};
    uint32_t ctx_id{0U};
    uint8_t ring_idx{0U};
    uint8_t padding[3]{0U, 0U, 0U};
};
static_assert(sizeof(virtio_gpu_ctrl_hdr) == 24U, "virtio_gpu_ctrl_hdr must be 24 bytes");

struct [[gnu::packed]] virtio_gpu_rect {
    uint32_t x{0U};
    uint32_t y{0U};
    uint32_t width{0U};
    uint32_t height{0U};
};
static_assert(sizeof(virtio_gpu_rect) == 16U, "virtio_gpu_rect must be 16 bytes");

struct [[gnu::packed]] virtio_gpu_display_one {
    virtio_gpu_rect r{};
    uint32_t enabled{0U};
    uint32_t flags{0U};
};
static_assert(sizeof(virtio_gpu_display_one) == 24U, "virtio_gpu_display_one must be 24 bytes");

struct [[gnu::packed]] virtio_gpu_resp_display_info {
    virtio_gpu_ctrl_hdr hdr{};
    virtio_gpu_display_one pmodes[VIRTIO_GPU_MAX_SCANOUTS]{};
};
static_assert(sizeof(virtio_gpu_resp_display_info) == 408U,
              "virtio_gpu_resp_display_info must be 408 bytes");

struct [[gnu::packed]] virtio_gpu_resource_create_2d {
    virtio_gpu_ctrl_hdr hdr{};
    uint32_t resource_id{0U};
    uint32_t format{0U};
    uint32_t width{0U};
    uint32_t height{0U};
};
static_assert(sizeof(virtio_gpu_resource_create_2d) == 40U,
              "virtio_gpu_resource_create_2d must be 40 bytes");

struct [[gnu::packed]] virtio_gpu_mem_entry {
    uint64_t addr{0ULL};
    uint32_t length{0U};
    uint32_t padding{0U};
};
static_assert(sizeof(virtio_gpu_mem_entry) == 16U, "virtio_gpu_mem_entry must be 16 bytes");

struct [[gnu::packed]] virtio_gpu_resource_attach_backing {
    virtio_gpu_ctrl_hdr hdr{};
    uint32_t resource_id{0U};
    uint32_t nr_entries{0U};
};
static_assert(sizeof(virtio_gpu_resource_attach_backing) == 32U,
              "virtio_gpu_resource_attach_backing must be 32 bytes");

struct [[gnu::packed]] virtio_gpu_resource_detach_backing {
    virtio_gpu_ctrl_hdr hdr{};
    uint32_t resource_id{0U};
    uint32_t padding{0U};
};
static_assert(sizeof(virtio_gpu_resource_detach_backing) == 32U,
              "virtio_gpu_resource_detach_backing must be 32 bytes");

struct [[gnu::packed]] virtio_gpu_resource_unref {
    virtio_gpu_ctrl_hdr hdr{};
    uint32_t resource_id{0U};
    uint32_t padding{0U};
};
static_assert(sizeof(virtio_gpu_resource_unref) == 32U,
              "virtio_gpu_resource_unref must be 32 bytes");

struct [[gnu::packed]] virtio_gpu_set_scanout {
    virtio_gpu_ctrl_hdr hdr{};
    virtio_gpu_rect r{};
    uint32_t scanout_id{0U};
    uint32_t resource_id{0U};
};
static_assert(sizeof(virtio_gpu_set_scanout) == 48U, "virtio_gpu_set_scanout must be 48 bytes");

struct [[gnu::packed]] virtio_gpu_transfer_to_host_2d {
    virtio_gpu_ctrl_hdr hdr{};
    virtio_gpu_rect r{};
    uint64_t offset{0ULL};
    uint32_t resource_id{0U};
    uint32_t padding{0U};
};
static_assert(sizeof(virtio_gpu_transfer_to_host_2d) == 56U,
              "virtio_gpu_transfer_to_host_2d must be 56 bytes");

struct [[gnu::packed]] virtio_gpu_resource_flush {
    virtio_gpu_ctrl_hdr hdr{};
    virtio_gpu_rect r{};
    uint32_t resource_id{0U};
    uint32_t padding{0U};
};
static_assert(sizeof(virtio_gpu_resource_flush) == 48U,
              "virtio_gpu_resource_flush must be 48 bytes");

class VirtioGpuDevice final {
  public:
    static constexpr uint32_t MAX_BACKING_ENTRIES = 1024U;

    constexpr VirtioGpuDevice() noexcept = default;
    ~VirtioGpuDevice() noexcept;

    VirtioGpuDevice(const VirtioGpuDevice&) = delete;
    VirtioGpuDevice& operator=(const VirtioGpuDevice&) = delete;
    VirtioGpuDevice(VirtioGpuDevice&&) = delete;
    VirtioGpuDevice& operator=(VirtioGpuDevice&&) = delete;

    // Binds this driver instance to a discovered `VIRTIO_DEV_ID_GPU` (16) bus slot.
    [[nodiscard]] bool bind(VirtioMmioSlot& slot, uint16_t preferred_queue_size = 64U) noexcept;

    // Convenience callback for `VirtioMmioBus::bind_device`.
    [[nodiscard]] static bool bind_from_bus(VirtioMmioSlot& slot, void* context) noexcept;

    // Standalone initialization from raw MMIO physical address (used by direct host tests).
    [[nodiscard]] bool init(uintptr_t base_paddr, uint32_t spi_irq = 0U,
                            size_t region_size = 0x200U, uint16_t preferred_queue_size = 64U,
                            IRQ::IrqTriggerMode trigger = IRQ::IrqTriggerMode::EdgeRising) noexcept;

    void shutdown() noexcept;

    // Transfers dirty rectangle `(x, y, w, h)` to host and flushes scanout resource.
    [[nodiscard]] bool flush_rect(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w,
                                  uint32_t rect_h) noexcept;

    void handle_irq() noexcept;
    static void irq_trampoline(uint32_t irq, void* context) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] uint32_t spi_irq() const noexcept {
        return (m_slot != nullptr) ? m_slot->spi_irq() : 0U;
    }
    [[nodiscard]] uint32_t resource_id() const noexcept { return m_resource_id; }
    [[nodiscard]] uint32_t scanout_id() const noexcept { return m_scanout_id; }
    [[nodiscard]] Video::Framebuffer& framebuffer() noexcept { return m_framebuffer; }
    [[nodiscard]] const Video::Framebuffer& framebuffer() const noexcept { return m_framebuffer; }
    [[nodiscard]] SplitVirtqueue& control_queue() noexcept { return m_control_queue; }
    [[nodiscard]] SplitVirtqueue& cursor_queue() noexcept { return m_cursor_queue; }
    [[nodiscard]] uint64_t irq_count() const noexcept {
        return m_irq_count.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t flushes_completed() const noexcept {
        return m_flushes_completed.load(std::memory_order_relaxed);
    }

#if defined(HOST_TEST)
    using HostQueueSetupCallback = void (*)(VirtioGpuDevice& dev, uint32_t queue_idx,
                                            void* ctx) noexcept;
    using HostNotifyCallback = void (*)(VirtioGpuDevice& dev, uint32_t queue_idx,
                                        void* ctx) noexcept;
    void set_host_callbacks(HostQueueSetupCallback qsetup_cb, HostNotifyCallback notify_cb,
                            void* ctx) noexcept {
        m_host_qsetup_cb = qsetup_cb;
        m_host_notify_cb = notify_cb;
        m_host_ctx = ctx;
    }
#endif

  private:
    static constexpr size_t DMA_CMD_OFFSET = 0x000U;
    static constexpr size_t DMA_RESP_OFFSET = 0x400U;
    static constexpr size_t DMA_CTRL_PAGES = 1U;
    static constexpr size_t DMA_ENTRIES_PAGES = 4U;
    static constexpr size_t CMD_POLL_LIMIT = 100000U;

    static void framebuffer_flush_hook(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w,
                                       uint32_t rect_h, void* ctx) noexcept;

    [[nodiscard]] bool submit_control_chain(const VirtqBuffer* buffers, size_t count,
                                            uint32_t expected_resp_type) noexcept;
    [[nodiscard]] bool query_display_info(uint32_t& out_width, uint32_t& out_height) noexcept;
    [[nodiscard]] bool create_resource_2d(uint32_t res_id, uint32_t format, uint32_t width,
                                          uint32_t height) noexcept;
    [[nodiscard]] bool attach_backing(uint32_t res_id, uintptr_t fb_phys_base,
                                      size_t fb_size_bytes) noexcept;
    [[nodiscard]] bool set_scanout(uint32_t scanout_id, uint32_t res_id, uint32_t width,
                                   uint32_t height) noexcept;
    [[nodiscard]] bool detach_backing(uint32_t res_id) noexcept;
    [[nodiscard]] bool unref_resource(uint32_t res_id) noexcept;

    VirtioMmioSlot m_owned_slot;
    VirtioMmioSlot* m_slot{&m_owned_slot};
    SplitVirtqueue m_control_queue;
    SplitVirtqueue m_cursor_queue;
    Video::Framebuffer m_framebuffer;

    uintptr_t m_dma_paddr{0U};
    uintptr_t m_entries_paddr{0U};
    uint32_t m_resource_id{0U};
    uint32_t m_scanout_id{VIRTIO_GPU_DEFAULT_SCANOUT_ID};
    bool m_backing_attached{false};
    bool m_scanout_configured{false};
    bool m_initialized{false};

    std::atomic<uint64_t> m_irq_count{0ULL};
    std::atomic<uint64_t> m_flushes_completed{0ULL};

#if defined(HOST_TEST)
    HostQueueSetupCallback m_host_qsetup_cb{nullptr};
    HostNotifyCallback m_host_notify_cb{nullptr};
    void* m_host_ctx{nullptr};
#endif
};

} // namespace Kernel::Drivers::Virtio