// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/firmware/fw_cfg.hpp"

#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "sync/SpinLock.hpp"

#include <cstring>

namespace Kernel::Drivers::Firmware {

namespace {

constinit Sync::IrqSpinLock g_fw_cfg_lock{};

[[nodiscard]] constexpr uint16_t bswap16(uint16_t val) noexcept {
    const auto hi = static_cast<uint16_t>(val >> 8U);
    const auto lo = static_cast<uint16_t>(val << 8U);
    return static_cast<uint16_t>(hi | lo);
}

[[nodiscard]] constexpr uint32_t bswap32(uint32_t val) noexcept {
    return ((val & 0x000000FFU) << 24U) | ((val & 0x0000FF00U) << 8U) |
           ((val & 0x00FF0000U) >> 8U) | ((val & 0xFF000000U) >> 24U);
}

[[nodiscard]] constexpr uint64_t bswap64(uint64_t val) noexcept {
    return (static_cast<uint64_t>(bswap32(static_cast<uint32_t>(val & 0xFFFFFFFFULL))) << 32U) |
           static_cast<uint64_t>(bswap32(static_cast<uint32_t>(val >> 32U)));
}

[[nodiscard]] constexpr uint16_t host_to_be16(uint16_t val) noexcept {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return bswap16(val);
#else
    return val;
#endif
}

[[nodiscard]] constexpr uint32_t host_to_be32(uint32_t val) noexcept {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return bswap32(val);
#else
    return val;
#endif
}

[[nodiscard]] constexpr uint32_t be32_to_host(uint32_t val) noexcept {
    return host_to_be32(val);
}

[[nodiscard]] constexpr uint16_t be16_to_host(uint16_t val) noexcept {
    return host_to_be16(val);
}

[[nodiscard]] constexpr uint64_t host_to_be64(uint64_t val) noexcept {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return bswap64(val);
#else
    return val;
#endif
}

bool map_fw_cfg_mmio(uintptr_t base_paddr, size_t region_size) noexcept {
    if (base_paddr == 0U || region_size == 0U) {
        return false;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t start_paddr = base_paddr & ~page_mask;
    const uintptr_t end_paddr = (base_paddr + region_size + page_mask) & ~page_mask;
    const HAL::PageFlags dev_rw =
        HAL::PageFlags::Read | HAL::PageFlags::Write | HAL::PageFlags::Device;

    for (uintptr_t paddr = start_paddr; paddr < end_paddr; paddr += page_size) {
        const uintptr_t vaddr = Kernel::MM::phys_to_virt(paddr);
        if (!HAL::get_mmu().map(vaddr, paddr, dev_rw)) {
            return false;
        }
    }
    return true;
}

bool is_valid_dma_phys_range(uintptr_t paddr, uint32_t len) noexcept {
    if (paddr == 0U || len == 0U) {
        return false;
    }
    if ((paddr & 0x7U) != 0U) {
        return false;
    }
    if (paddr > UINTPTR_MAX - static_cast<uintptr_t>(len)) {
        return false;
    }

    const auto platform = HAL::get_platform_info();
    const uintptr_t ram_start = platform.ram_base;
    const uintptr_t ram_end = platform.ram_base + platform.ram_size;
    const uintptr_t end_paddr = paddr + static_cast<uintptr_t>(len);

    if (ram_end > ram_start) {
        if (paddr < ram_start || end_paddr > ram_end) {
            return false;
        }
    }
    return true;
}

bool cstr_eq_bounded(const char* lhs, const char* rhs, size_t max_len) noexcept {
    if (lhs == nullptr || rhs == nullptr) {
        return false;
    }
    for (size_t idx = 0U; idx < max_len; ++idx) {
        if (lhs[idx] != rhs[idx]) {
            return false;
        }
        if (lhs[idx] == '\0') {
            return true;
        }
    }
    return rhs[max_len] == '\0';
}

} // namespace

FwCfgDevice::~FwCfgDevice() noexcept {
    shutdown();
}

uint8_t FwCfgDevice::read_data8() const noexcept {
#if defined(HOST_TEST)
    if (m_host_mmio_cb != nullptr) {
        return static_cast<uint8_t>(m_host_mmio_cb(m_host_last_selector, 1U, m_host_ctx) & 0xFFU);
    }
#endif
    const auto* const reg =
        reinterpret_cast<const volatile uint8_t*>(m_virt_base + FW_CFG_DATA_OFFSET);
    return *reg;
}

uint32_t FwCfgDevice::read_data32() const noexcept {
#if defined(HOST_TEST)
    if (m_host_mmio_cb != nullptr) {
        return static_cast<uint32_t>(m_host_mmio_cb(m_host_last_selector, 4U, m_host_ctx) &
                                     0xFFFFFFFFULL);
    }
#endif
    const auto* const reg =
        reinterpret_cast<const volatile uint32_t*>(m_virt_base + FW_CFG_DATA_OFFSET);
    return *reg;
}

uint64_t FwCfgDevice::read_data64() const noexcept {
#if defined(HOST_TEST)
    if (m_host_mmio_cb != nullptr) {
        return m_host_mmio_cb(m_host_last_selector, 8U, m_host_ctx);
    }
#endif
    const auto* const reg =
        reinterpret_cast<const volatile uint64_t*>(m_virt_base + FW_CFG_DATA_OFFSET);
    return *reg;
}

void FwCfgDevice::write_selector_be16(uint16_t selector) const noexcept {
#if defined(HOST_TEST)
    m_host_last_selector = selector;
    if (m_host_select_cb != nullptr) {
        m_host_select_cb(selector, m_host_ctx);
    }
#endif
    auto* const reg = reinterpret_cast<volatile uint16_t*>(m_virt_base + FW_CFG_SELECTOR_OFFSET);
    *reg = host_to_be16(selector);
    fw_cfg_mb();
}

void FwCfgDevice::write_dma_be64(uint64_t desc_paddr) const noexcept {
    auto* const reg = reinterpret_cast<volatile uint64_t*>(m_virt_base + FW_CFG_DMA_OFFSET);
    fw_cfg_mb();
    *reg = host_to_be64(desc_paddr);
    fw_cfg_mb();
}

bool FwCfgDevice::init(uintptr_t base_paddr, size_t region_size) noexcept {
    if (m_initialized) {
        shutdown();
    }

    const size_t effective_size = (region_size >= FW_CFG_MMIO_MIN_SIZE) ? region_size : 0x1000U;
    if (!map_fw_cfg_mmio(base_paddr, effective_size)) {
        return false;
    }

    m_base_paddr = base_paddr;
    m_virt_base = Kernel::MM::phys_to_virt(base_paddr);
    m_region_size = effective_size;

    // Verify "QEMU" signature on selector 0x0000
    write_selector_be16(FW_CFG_SIGNATURE);
    uint8_t sig_bytes[4]{};
    for (unsigned char& byte_slot : sig_bytes) {
        byte_slot = read_data8();
    }
    uint32_t sig_word = 0U;
    std::memcpy(&sig_word, sig_bytes, sizeof(sig_word));
    if (sig_word != FW_CFG_QEMU_SIGNATURE) {
        m_virt_base = 0U;
        m_base_paddr = 0U;
        m_region_size = 0U;
        return false;
    }

    // Query feature bitmap on selector 0x0001 (little-endian 32-bit value)
    write_selector_be16(FW_CFG_ID);
    uint8_t id_bytes[4]{};
    for (unsigned char& byte_slot : id_bytes) {
        byte_slot = read_data8();
    }
    uint32_t id_val = 0U;
    std::memcpy(&id_val, id_bytes, sizeof(id_val));
    m_id_features = id_val;

    m_dma_ctrl_paddr = Kernel::MM::alloc_frame();
    if (m_dma_ctrl_paddr == 0U) {
        m_virt_base = 0U;
        m_base_paddr = 0U;
        m_region_size = 0U;
        m_id_features = 0U;
        return false;
    }

    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(m_dma_ctrl_paddr)), 0,
                HAL::get_platform_info().page_size);
    m_initialized = true;
    return true;
}

void FwCfgDevice::shutdown() noexcept {
    if (m_dma_ctrl_paddr != 0U) {
        Kernel::MM::free_frame(m_dma_ctrl_paddr);
        m_dma_ctrl_paddr = 0U;
    }
    m_base_paddr = 0U;
    m_virt_base = 0U;
    m_region_size = 0U;
    m_id_features = 0U;
    m_initialized = false;
}

void FwCfgDevice::select(uint16_t selector) const noexcept {
    if (!m_initialized) {
        return;
    }
    write_selector_be16(selector);
}

FwCfgError FwCfgDevice::read_mmio(uint16_t selector, void* dst, size_t len) const noexcept {
    if (!m_initialized) {
        return FwCfgError::NotInitialized;
    }
    if (len == 0U) {
        return FwCfgError::Ok;
    }
    if (dst == nullptr) {
        return FwCfgError::InvalidArg;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_fw_cfg_lock);
    write_selector_be16(selector);

    auto* out = static_cast<uint8_t*>(dst);
    size_t idx = 0U;

    while ((idx + sizeof(uint64_t)) <= len) {
        const uint64_t word = read_data64();
        std::memcpy(out + idx, &word, sizeof(uint64_t));
        idx += sizeof(uint64_t);
    }
    while ((idx + sizeof(uint32_t)) <= len) {
        const uint32_t word = read_data32();
        std::memcpy(out + idx, &word, sizeof(uint32_t));
        idx += sizeof(uint32_t);
    }
    while (idx < len) {
        out[idx++] = read_data8();
    }

    return FwCfgError::Ok;
}

FwCfgError FwCfgDevice::execute_dma(uint32_t control_flags, uint16_t selector, uintptr_t buf_paddr,
                                    uint32_t len) noexcept {
    if (!m_initialized) {
        return FwCfgError::NotInitialized;
    }
    if (!has_dma()) {
        return FwCfgError::DmaUnsupported;
    }
    if (len == 0U) {
        return FwCfgError::Ok;
    }
    if (!is_valid_dma_phys_range(buf_paddr, len)) {
        return FwCfgError::BoundsError;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_fw_cfg_lock);

    const uintptr_t desc_kva = Kernel::MM::phys_to_virt(m_dma_ctrl_paddr);
    auto* const desc = reinterpret_cast<volatile FWCfgDmaAccess*>(desc_kva);

    const uint32_t full_control =
        (static_cast<uint32_t>(selector) << 16U) | FW_CFG_DMA_CTL_SELECT | control_flags;
    desc->control_be = host_to_be32(full_control);
    desc->length_be = host_to_be32(len);
    desc->address_be = host_to_be64(static_cast<uint64_t>(buf_paddr));

    HAL::get_cpu().flush_dcache_range(desc_kva, sizeof(FWCfgDmaAccess));
    if ((control_flags & FW_CFG_DMA_CTL_WRITE) != 0U) {
        HAL::get_cpu().flush_dcache_range(Kernel::MM::phys_to_virt(buf_paddr), len);
    }

    write_dma_be64(static_cast<uint64_t>(m_dma_ctrl_paddr));

#if defined(HOST_TEST)
    if (m_host_dma_cb != nullptr) {
        m_host_dma_cb(*this, m_dma_ctrl_paddr, m_host_ctx);
    }
#endif

    for (size_t attempt = 0U; attempt < DMA_POLL_LIMIT; ++attempt) {
        fw_cfg_mb();
        const uint32_t status = be32_to_host(desc->control_be);
        if (status == 0U) {
            if ((control_flags & FW_CFG_DMA_CTL_READ) != 0U) {
                HAL::get_cpu().flush_dcache_range(Kernel::MM::phys_to_virt(buf_paddr), len);
            }
            return FwCfgError::Ok;
        }
        if ((status & FW_CFG_DMA_CTL_ERROR) != 0U) {
            return FwCfgError::DmaError;
        }
    }

    return FwCfgError::DmaTimeout;
}

FwCfgError FwCfgDevice::dma_read_phys(uint16_t selector, uintptr_t dst_paddr,
                                      uint32_t len) noexcept {
    return execute_dma(FW_CFG_DMA_CTL_READ, selector, dst_paddr, len);
}

FwCfgError FwCfgDevice::dma_write_phys(uint16_t selector, uintptr_t src_paddr,
                                       uint32_t len) noexcept {
    return execute_dma(FW_CFG_DMA_CTL_WRITE, selector, src_paddr, len);
}

FwCfgError FwCfgDevice::read_selector(uint16_t selector, void* dst_kva, size_t len) noexcept {
    if (!m_initialized) {
        return FwCfgError::NotInitialized;
    }
    if (len == 0U) {
        return FwCfgError::Ok;
    }
    if (dst_kva == nullptr) {
        return FwCfgError::InvalidArg;
    }

    if (has_dma() && len <= UINT32_MAX) {
        const auto dst_vaddr = reinterpret_cast<uintptr_t>(dst_kva);
        const uintptr_t hh_offset = HAL::get_platform_info().higher_half_offset;
        if (dst_vaddr >= hh_offset) {
            const uintptr_t dst_paddr = Kernel::MM::virt_to_phys(dst_vaddr);
            if (is_valid_dma_phys_range(dst_paddr, static_cast<uint32_t>(len))) {
                return dma_read_phys(selector, dst_paddr, static_cast<uint32_t>(len));
            }
        }
    }

    return read_mmio(selector, dst_kva, len);
}

FwCfgError FwCfgDevice::find_file(const char* name, FwCfgFileEntry& out_entry) noexcept {
    out_entry = FwCfgFileEntry{};
    if (!m_initialized) {
        return FwCfgError::NotInitialized;
    }
    if (name == nullptr || name[0] == '\0') {
        return FwCfgError::InvalidArg;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_fw_cfg_lock);
    write_selector_be16(FW_CFG_FILE_DIR);

    uint8_t count_bytes[4]{};
    for (unsigned char& byte_slot : count_bytes) {
        byte_slot = read_data8();
    }
    uint32_t raw_count_be = 0U;
    std::memcpy(&raw_count_be, count_bytes, sizeof(raw_count_be));
    const uint32_t file_count = be32_to_host(raw_count_be);
    const uint32_t capped_count =
        (file_count > FW_CFG_MAX_DIR_ENTRIES) ? FW_CFG_MAX_DIR_ENTRIES : file_count;

    for (uint32_t idx = 0U; idx < capped_count; ++idx) {
        FWCfgFileRaw raw_entry{};
        auto* const raw_bytes = reinterpret_cast<uint8_t*>(&raw_entry);
        for (size_t b_idx = 0U; b_idx < sizeof(FWCfgFileRaw); ++b_idx) {
            raw_bytes[b_idx] = read_data8();
        }
        raw_entry.name[FW_CFG_MAX_FILE_NAME - 1U] = '\0';

        if (cstr_eq_bounded(raw_entry.name, name, FW_CFG_MAX_FILE_NAME - 1U)) {
            out_entry.size = be32_to_host(raw_entry.size_be);
            out_entry.select = be16_to_host(raw_entry.select_be);
            std::memcpy(out_entry.name, raw_entry.name, FW_CFG_MAX_FILE_NAME);
            return FwCfgError::Ok;
        }
    }

    return FwCfgError::NotFound;
}

FwCfgError FwCfgDevice::read_file(const char* name, void* dst_kva, size_t max_len,
                                  size_t* out_bytes_read) noexcept {
    if (out_bytes_read != nullptr) {
        *out_bytes_read = 0U;
    }
    if (!m_initialized) {
        return FwCfgError::NotInitialized;
    }
    if (name == nullptr || (max_len > 0U && dst_kva == nullptr)) {
        return FwCfgError::InvalidArg;
    }

    FwCfgFileEntry entry{};
    const FwCfgError find_rc = find_file(name, entry);
    if (find_rc != FwCfgError::Ok) {
        return find_rc;
    }

    if (entry.size > max_len) {
        return FwCfgError::BoundsError;
    }

    const FwCfgError read_rc = read_selector(entry.select, dst_kva, entry.size);
    if (read_rc == FwCfgError::Ok && out_bytes_read != nullptr) {
        *out_bytes_read = entry.size;
    }
    return read_rc;
}

} // namespace Kernel::Drivers::Firmware