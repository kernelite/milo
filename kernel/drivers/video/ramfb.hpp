// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/firmware/fw_cfg.hpp"
#include "drivers/video/framebuffer.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Video {

inline constexpr const char* RAMFB_FW_CFG_NAME = "etc/ramfb";
inline constexpr uint32_t RAMFB_DEFAULT_WIDTH = 1024U;
inline constexpr uint32_t RAMFB_DEFAULT_HEIGHT = 768U;
inline constexpr uint32_t RAMFB_DEFAULT_FLAGS = 0U;

// QEMU hw/display/ramfb.c 28-byte Big-Endian configuration structure
struct [[gnu::packed]] RamfbConfigRaw {
    uint64_t addr_be{0ULL};
    uint32_t fourcc_be{0U};
    uint32_t flags_be{0U};
    uint32_t width_be{0U};
    uint32_t height_be{0U};
    uint32_t stride_be{0U};
};
static_assert(sizeof(RamfbConfigRaw) == 28U, "RamfbConfigRaw must be 28 bytes");

enum class RamfbError : int8_t {
    Ok = 0,
    InvalidArg = -22,
    FwCfgNotReady = -19,
    NotPresent = -2,
    InvalidConfigSize = -5,
    AllocFailed = -12,
    DmaFailed = -5,
};

// Encodes host framebuffer geometry and physical base address into wire-format big-endian RAMFBCfg.
[[nodiscard]] bool encode_ramfb_config(uintptr_t fb_paddr, const FramebufferGeometry& geom,
                                       RamfbConfigRaw& out_raw, uint32_t flags = 0U) noexcept;

class RamfbDevice final {
  public:
    constexpr RamfbDevice() noexcept = default;
    ~RamfbDevice() noexcept;

    RamfbDevice(const RamfbDevice&) = delete;
    RamfbDevice& operator=(const RamfbDevice&) = delete;
    RamfbDevice(RamfbDevice&&) = delete;
    RamfbDevice& operator=(RamfbDevice&&) = delete;

    // Discovers `etc/ramfb` on `fw_cfg`, allocates backing framebuffer pages, and commits config
    // via DMA.
    [[nodiscard]] RamfbError init(Firmware::FwCfgDevice& fw_cfg,
                                  uint32_t width = RAMFB_DEFAULT_WIDTH,
                                  uint32_t height = RAMFB_DEFAULT_HEIGHT,
                                  PixelFormat format = PixelFormat::XRGB8888,
                                  uint32_t custom_stride = 0U) noexcept;

    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] uint16_t selector() const noexcept { return m_selector; }
    [[nodiscard]] Framebuffer& framebuffer() noexcept { return m_framebuffer; }
    [[nodiscard]] const Framebuffer& framebuffer() const noexcept { return m_framebuffer; }

  private:
    Framebuffer m_framebuffer;
    uint16_t m_selector{0U};
    bool m_initialized{false};
};

} // namespace Kernel::Drivers::Video