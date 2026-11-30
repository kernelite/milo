// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/video/ramfb.hpp"

#include "hal/cpu.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"

#include <cstring>

namespace Kernel::Drivers::Video {

namespace {

[[nodiscard]] constexpr uint32_t bswap32(uint32_t val) noexcept {
    return ((val & 0x000000FFU) << 24U) | ((val & 0x0000FF00U) << 8U) |
           ((val & 0x00FF0000U) >> 8U) | ((val & 0xFF000000U) >> 24U);
}

[[nodiscard]] constexpr uint64_t bswap64(uint64_t val) noexcept {
    return (static_cast<uint64_t>(bswap32(static_cast<uint32_t>(val & 0xFFFFFFFFULL))) << 32U) |
           static_cast<uint64_t>(bswap32(static_cast<uint32_t>(val >> 32U)));
}

[[nodiscard]] constexpr uint32_t host_to_be32(uint32_t val) noexcept {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return bswap32(val);
#else
    return val;
#endif
}

[[nodiscard]] constexpr uint64_t host_to_be64(uint64_t val) noexcept {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return bswap64(val);
#else
    return val;
#endif
}

} // namespace

bool encode_ramfb_config(uintptr_t fb_paddr, const FramebufferGeometry& geom,
                         RamfbConfigRaw& out_raw, uint32_t flags) noexcept {
    out_raw = RamfbConfigRaw{};
    if (fb_paddr == 0U || (fb_paddr & 0x7U) != 0U || !geom.is_valid()) {
        return false;
    }

    out_raw.addr_be = host_to_be64(static_cast<uint64_t>(fb_paddr));
    out_raw.fourcc_be = host_to_be32(static_cast<uint32_t>(geom.format));
    out_raw.flags_be = host_to_be32(flags);
    out_raw.width_be = host_to_be32(geom.width);
    out_raw.height_be = host_to_be32(geom.height);
    out_raw.stride_be = host_to_be32(geom.stride);
    return true;
}

RamfbDevice::~RamfbDevice() noexcept {
    shutdown();
}

RamfbError RamfbDevice::init(Firmware::FwCfgDevice& fw_cfg, uint32_t width, uint32_t height,
                             PixelFormat format, uint32_t custom_stride) noexcept {
    if (m_initialized) {
        shutdown();
    }

    if (!fw_cfg.is_initialized() || !fw_cfg.has_dma()) {
        return RamfbError::FwCfgNotReady;
    }

    Firmware::FwCfgFileEntry entry{};
    const Firmware::FwCfgError find_rc = fw_cfg.find_file(RAMFB_FW_CFG_NAME, entry);
    if (find_rc == Firmware::FwCfgError::NotFound) {
        return RamfbError::NotPresent;
    }
    if (find_rc != Firmware::FwCfgError::Ok) {
        return RamfbError::DmaFailed;
    }
    if (entry.size != sizeof(RamfbConfigRaw)) {
        return RamfbError::InvalidConfigSize;
    }

    if (!m_framebuffer.init(width, height, format, custom_stride)) {
        return RamfbError::AllocFailed;
    }

    RamfbConfigRaw cfg_raw{};
    if (!encode_ramfb_config(m_framebuffer.phys_base(), m_framebuffer.geometry(), cfg_raw,
                             RAMFB_DEFAULT_FLAGS)) {
        m_framebuffer.destroy();
        return RamfbError::InvalidArg;
    }

    // Allocate an 8-byte aligned physical DMA staging page for the 28-byte RAMFBCfg payload
    const uintptr_t staging_paddr = Kernel::MM::alloc_frame();
    if (staging_paddr == 0U) {
        m_framebuffer.destroy();
        return RamfbError::AllocFailed;
    }

    const uintptr_t staging_kva = Kernel::MM::phys_to_virt(staging_paddr);
    std::memset(reinterpret_cast<void*>(staging_kva), 0, Arch::AArch64::PAGE_SIZE);
    std::memcpy(reinterpret_cast<void*>(staging_kva), &cfg_raw, sizeof(RamfbConfigRaw));
    HAL::get_cpu().flush_dcache_range(staging_kva, sizeof(RamfbConfigRaw));

    const Firmware::FwCfgError dma_rc =
        fw_cfg.dma_write_phys(entry.select, staging_paddr, sizeof(RamfbConfigRaw));
    Kernel::MM::free_frame(staging_paddr);

    if (dma_rc != Firmware::FwCfgError::Ok) {
        m_framebuffer.destroy();
        return RamfbError::DmaFailed;
    }

    m_selector = entry.select;
    m_initialized = true;
    return RamfbError::Ok;
}

void RamfbDevice::shutdown() noexcept {
    m_framebuffer.destroy();
    m_selector = 0U;
    m_initialized = false;
}

} // namespace Kernel::Drivers::Video