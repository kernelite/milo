// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Firmware {

// QEMU fw_cfg MMIO Register Offsets (all registers are Big-Endian on MMIO)
inline constexpr size_t FW_CFG_DATA_OFFSET = 0x00U;     // 64/32/16/8-bit data stream
inline constexpr size_t FW_CFG_SELECTOR_OFFSET = 0x08U; // 16-bit big-endian selector
inline constexpr size_t FW_CFG_DMA_OFFSET = 0x10U;      // 64-bit big-endian DMA descriptor PA
inline constexpr size_t FW_CFG_MMIO_MIN_SIZE = 0x18U;

// Standard QEMU fw_cfg Selectors
inline constexpr uint16_t FW_CFG_SIGNATURE = 0x0000U; // Returns "QEMU" (4 bytes)
inline constexpr uint16_t FW_CFG_ID = 0x0001U;        // Returns 32-bit LE feature bitmap
inline constexpr uint16_t FW_CFG_UUID = 0x0002U;
inline constexpr uint16_t FW_CFG_RAM_SIZE = 0x0003U;
inline constexpr uint16_t FW_CFG_NOGRAPHIC = 0x0004U;
inline constexpr uint16_t FW_CFG_NB_CPUS = 0x0005U;
inline constexpr uint16_t FW_CFG_FILE_DIR = 0x0019U; // Directory of named fw_cfg files
inline constexpr uint16_t FW_CFG_FILE_FIRST = 0x0020U;
inline constexpr uint16_t FW_CFG_WRITE_CHANNEL = 0x4000U;

// Feature flags returned by FW_CFG_ID (0x0001)
inline constexpr uint32_t FW_CFG_VERSION_BASE = 1U << 0U;
inline constexpr uint32_t FW_CFG_VERSION_DMA = 1U << 1U;

// DMA Control Flags (big-endian inside FWCfgDmaAccess::control)
inline constexpr uint32_t FW_CFG_DMA_CTL_ERROR = 0x01U;
inline constexpr uint32_t FW_CFG_DMA_CTL_READ = 0x02U;
inline constexpr uint32_t FW_CFG_DMA_CTL_SKIP = 0x04U;
inline constexpr uint32_t FW_CFG_DMA_CTL_SELECT = 0x08U;
inline constexpr uint32_t FW_CFG_DMA_CTL_WRITE = 0x10U;

inline constexpr size_t FW_CFG_MAX_FILE_NAME = 56U;
inline constexpr size_t FW_CFG_MAX_DIR_ENTRIES = 128U;
inline constexpr uint32_t FW_CFG_QEMU_SIGNATURE = 0x554D4551U; // "QEMU" in LE bytes

// On-wire Big-Endian DMA Descriptor (16 bytes, must be 8-byte aligned in physical RAM)
struct [[gnu::packed]] FWCfgDmaAccess {
    uint32_t control_be{0U};
    uint32_t length_be{0U};
    uint64_t address_be{0ULL};
};
static_assert(sizeof(FWCfgDmaAccess) == 16U, "FWCfgDmaAccess must be 16 bytes");

// On-wire Big-Endian Directory File Entry (64 bytes)
struct [[gnu::packed]] FWCfgFileRaw {
    uint32_t size_be{0U};
    uint16_t select_be{0U};
    uint16_t reserved_be{0U};
    char name[FW_CFG_MAX_FILE_NAME]{};
};
static_assert(sizeof(FWCfgFileRaw) == 64U, "FWCfgFileRaw must be 64 bytes");

// Decoded host-endian fw_cfg file metadata
struct FwCfgFileEntry {
    uint32_t size{0U};
    uint16_t select{0U};
    char name[FW_CFG_MAX_FILE_NAME]{};
};

enum class FwCfgError : int8_t {
    Ok = 0,
    InvalidArg = -22,
    NotInitialized = -19,
    InvalidSignature = -5,
    NotFound = -2,
    DmaUnsupported = -95,
    DmaError = -5,
    DmaTimeout = -110,
    BoundsError = -14,
};

inline void fw_cfg_mb() noexcept {
#if defined(__aarch64__) && !defined(HOST_TEST)
    asm volatile("dsb sy" ::: "memory");
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

class FwCfgDevice final {
  public:
    constexpr FwCfgDevice() noexcept = default;
    ~FwCfgDevice() noexcept;

    FwCfgDevice(const FwCfgDevice&) = delete;
    FwCfgDevice& operator=(const FwCfgDevice&) = delete;
    FwCfgDevice(FwCfgDevice&&) = delete;
    FwCfgDevice& operator=(FwCfgDevice&&) = delete;

    // Probes MMIO region, verifies "QEMU" signature and FW_CFG_ID, and allocates DMA control frame.
    [[nodiscard]] bool init(uintptr_t base_paddr, size_t region_size = 0x1000U) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool has_dma() const noexcept {
        return (m_id_features & FW_CFG_VERSION_DMA) != 0U;
    }
    [[nodiscard]] uintptr_t base_paddr() const noexcept { return m_base_paddr; }
    [[nodiscard]] uintptr_t virt_base() const noexcept { return m_virt_base; }
    [[nodiscard]] uint32_t id_features() const noexcept { return m_id_features; }

    // Selects a 16-bit fw_cfg channel (big-endian write to selector register).
    void select(uint16_t selector) const noexcept;

    // Reads `len` bytes from the currently selected channel via MMIO data register.
    [[nodiscard]] FwCfgError read_mmio(uint16_t selector, void* dst, size_t len) const noexcept;

    // Executes a validated DMA read into physical destination buffer `dst_paddr`.
    [[nodiscard]] FwCfgError dma_read_phys(uint16_t selector, uintptr_t dst_paddr,
                                           uint32_t len) noexcept;

    // Executes a validated DMA write from physical source buffer `src_paddr`.
    [[nodiscard]] FwCfgError dma_write_phys(uint16_t selector, uintptr_t src_paddr,
                                            uint32_t len) noexcept;

    // Reads a named or standard selector into a kernel virtual buffer (uses DMA when available,
    // falling back to MMIO stream read).
    [[nodiscard]] FwCfgError read_selector(uint16_t selector, void* dst_kva, size_t len) noexcept;

    // Enumerates `FW_CFG_FILE_DIR` (0x0019) and searches for `name` (e.g. "etc/ramfb").
    [[nodiscard]] FwCfgError find_file(const char* name, FwCfgFileEntry& out_entry) noexcept;

    // Convenience helper: locates `name` in `FW_CFG_FILE_DIR` and reads its payload into `dst_kva`.
    [[nodiscard]] FwCfgError read_file(const char* name, void* dst_kva, size_t max_len,
                                       size_t* out_bytes_read = nullptr) noexcept;

#if defined(HOST_TEST)
    using HostDmaCallback = void (*)(FwCfgDevice& dev, uintptr_t desc_paddr, void* ctx) noexcept;
    using HostMmioStreamCallback = uint64_t (*)(uint16_t active_selector, size_t byte_width,
                                                void* ctx) noexcept;
    using HostSelectCallback = void (*)(uint16_t selector, void* ctx) noexcept;
    void set_host_callbacks(HostDmaCallback dma_cb, HostMmioStreamCallback mmio_cb,
                            HostSelectCallback select_cb, void* ctx) noexcept {
        m_host_dma_cb = dma_cb;
        m_host_mmio_cb = mmio_cb;
        m_host_select_cb = select_cb;
        m_host_ctx = ctx;
    }
#endif

  private:
    static constexpr size_t DMA_POLL_LIMIT = 100000U;

    [[nodiscard]] FwCfgError execute_dma(uint32_t control_flags, uint16_t selector,
                                         uintptr_t buf_paddr, uint32_t len) noexcept;

    [[nodiscard]] uint8_t read_data8() const noexcept;
    [[nodiscard]] uint32_t read_data32() const noexcept;
    [[nodiscard]] uint64_t read_data64() const noexcept;
    void write_selector_be16(uint16_t selector) const noexcept;
    void write_dma_be64(uint64_t desc_paddr) const noexcept;

    uintptr_t m_base_paddr{0U};
    uintptr_t m_virt_base{0U};
    size_t m_region_size{0U};
    uintptr_t m_dma_ctrl_paddr{0U};
    uint32_t m_id_features{0U};
    bool m_initialized{false};

#if defined(HOST_TEST)
    mutable uint16_t m_host_last_selector{0U};
    HostDmaCallback m_host_dma_cb{nullptr};
    HostMmioStreamCallback m_host_mmio_cb{nullptr};
    HostSelectCallback m_host_select_cb{nullptr};
    void* m_host_ctx{nullptr};
#endif
};

} // namespace Kernel::Drivers::Firmware