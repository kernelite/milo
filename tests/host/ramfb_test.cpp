// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/firmware/fw_cfg.hpp"
#include "drivers/video/framebuffer.hpp"
#include "drivers/video/ramfb.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>
#include <vector>

namespace {

using namespace Kernel::Drivers::Firmware;
using namespace Kernel::Drivers::Video;

constexpr uint16_t bswap16_host(uint16_t val) noexcept {
    const auto hi = static_cast<uint16_t>(val >> 8U);
    const auto lo = static_cast<uint16_t>(val << 8U);
    return static_cast<uint16_t>(hi | lo);
}

constexpr uint32_t bswap32_host(uint32_t val) noexcept {
    return ((val & 0x000000FFU) << 24U) | ((val & 0x0000FF00U) << 8U) |
           ((val & 0x00FF0000U) >> 8U) | ((val & 0xFF000000U) >> 24U);
}

constexpr uint64_t bswap64_host(uint64_t val) noexcept {
    return (static_cast<uint64_t>(bswap32_host(static_cast<uint32_t>(val & 0xFFFFFFFFULL)))
            << 32U) |
           static_cast<uint64_t>(bswap32_host(static_cast<uint32_t>(val >> 32U)));
}

void init_video_test_pfa() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + Arch::AArch64::PAGE_SIZE, 0U, 0U, 0U, 0U,
                         nullptr);
}

class SimulatedRamfbFwCfgBackend final {
  public:
    SimulatedRamfbFwCfgBackend() : m_mmio_paddr(Kernel::MM::alloc_frame()) {
        REQUIRE(m_mmio_paddr != 0U);
        set_selector_payload(FW_CFG_SIGNATURE, {'Q', 'E', 'M', 'U'});
        set_selector_u32_le(FW_CFG_ID, FW_CFG_VERSION_BASE | FW_CFG_VERSION_DMA);
    }

    ~SimulatedRamfbFwCfgBackend() noexcept {
        if (m_mmio_paddr != 0U) {
            Kernel::MM::free_frame(m_mmio_paddr);
        }
    }

    SimulatedRamfbFwCfgBackend(const SimulatedRamfbFwCfgBackend&) = delete;
    SimulatedRamfbFwCfgBackend& operator=(const SimulatedRamfbFwCfgBackend&) = delete;
    SimulatedRamfbFwCfgBackend(SimulatedRamfbFwCfgBackend&&) = delete;
    SimulatedRamfbFwCfgBackend& operator=(SimulatedRamfbFwCfgBackend&&) = delete;

    void attach(FwCfgDevice& dev) noexcept {
        dev.set_host_callbacks(&SimulatedRamfbFwCfgBackend::on_dma,
                               &SimulatedRamfbFwCfgBackend::on_mmio_read,
                               &SimulatedRamfbFwCfgBackend::on_select, this);
    }

    [[nodiscard]] uintptr_t mmio_paddr() const noexcept { return m_mmio_paddr; }

    void set_selector_payload(uint16_t sel, std::vector<uint8_t> data) {
        m_channels[sel] = std::move(data);
        m_stream_offset = 0U;
    }

    void set_selector_u32_le(uint16_t sel, uint32_t val) {
        std::vector<uint8_t> bytes(4U);
        std::memcpy(bytes.data(), &val, sizeof(val));
        set_selector_payload(sel, std::move(bytes));
    }

    void register_ramfb_file(uint16_t select, uint32_t entry_size = sizeof(RamfbConfigRaw)) {
        FWCfgFileRaw raw{};
        raw.size_be = bswap32_host(entry_size);
        raw.select_be = bswap16_host(select);
        std::memcpy(raw.name, RAMFB_FW_CFG_NAME, std::strlen(RAMFB_FW_CFG_NAME) + 1U);

        const uint32_t count = 1U;
        const uint32_t count_be = bswap32_host(count);
        std::vector<uint8_t> dir_blob(sizeof(uint32_t) + sizeof(FWCfgFileRaw), 0U);
        std::memcpy(dir_blob.data(), &count_be, sizeof(count_be));
        std::memcpy(dir_blob.data() + sizeof(uint32_t), &raw, sizeof(raw));

        m_channels[FW_CFG_FILE_DIR] = std::move(dir_blob);
        m_channels[select].assign(entry_size, 0U);
    }

    void set_force_dma_error(bool force_err) noexcept { m_force_dma_error = force_err; }
    [[nodiscard]] const std::vector<uint8_t>& channel_data(uint16_t sel) const {
        return m_channels[sel];
    }

  private:
    static void on_select(uint16_t selector, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedRamfbFwCfgBackend*>(ctx);
        self->m_active_selector = selector;
        self->m_stream_offset = 0U;
    }

    static uint64_t on_mmio_read(uint16_t active_selector, size_t byte_width, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedRamfbFwCfgBackend*>(ctx);
        if (active_selector >= self->m_channels.size()) {
            return 0ULL;
        }
        const auto& chan = self->m_channels[active_selector];
        uint64_t result = 0ULL;
        for (size_t idx = 0U; idx < byte_width; ++idx) {
            const uint8_t b =
                (self->m_stream_offset < chan.size()) ? chan[self->m_stream_offset++] : 0U;
            result |= static_cast<uint64_t>(b) << (idx * 8U);
        }
        return result;
    }

    static void on_dma(FwCfgDevice& /*dev*/, uintptr_t desc_paddr, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedRamfbFwCfgBackend*>(ctx);
        auto* const desc = reinterpret_cast<FWCfgDmaAccess*>(Kernel::MM::phys_to_virt(desc_paddr));
        const uint32_t ctrl = bswap32_host(desc->control_be);
        const uint32_t len = bswap32_host(desc->length_be);
        const auto buf_paddr = static_cast<uintptr_t>(bswap64_host(desc->address_be));

        if ((ctrl & FW_CFG_DMA_CTL_SELECT) != 0U) {
            self->m_active_selector = static_cast<uint16_t>(ctrl >> 16U);
            self->m_stream_offset = 0U;
        }

        if (self->m_force_dma_error || self->m_active_selector >= self->m_channels.size()) {
            desc->control_be = bswap32_host(FW_CFG_DMA_CTL_ERROR);
            return;
        }

        auto& chan = self->m_channels[self->m_active_selector];
        const auto* const buf_kva =
            reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(buf_paddr));
        if ((ctrl & FW_CFG_DMA_CTL_WRITE) != 0U) {
            if (self->m_stream_offset + len > chan.size()) {
                chan.resize(self->m_stream_offset + len, 0U);
            }
            std::memcpy(chan.data() + self->m_stream_offset, buf_kva, len);
            self->m_stream_offset += len;
        }
        desc->control_be = 0U;
    }

    uintptr_t m_mmio_paddr{0U};
    std::array<std::vector<uint8_t>, 64> m_channels{};
    uint16_t m_active_selector{0U};
    size_t m_stream_offset{0U};
    bool m_force_dma_error{false};
};

} // namespace

TEST_CASE("Framebuffer geometry validation, pixel drawing, and PFA frame lifecycle",
          "[drivers][video][framebuffer]") {
    init_video_test_pfa();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    // Reject invalid dimensions and undersized strides
    Framebuffer fb{};
    CHECK_FALSE(fb.init(0U, 480U));
    CHECK_FALSE(fb.init(640U, 0U));
    CHECK_FALSE(fb.init(640U, 480U, PixelFormat::Unknown));
    CHECK_FALSE(fb.init(640U, 480U, PixelFormat::XRGB8888, 640U * 4U - 4U));
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

    // Initialize 64x32 XRGB8888 framebuffer (8192 bytes = 2 PFA pages)
    REQUIRE(fb.init(64U, 32U, PixelFormat::XRGB8888));
    CHECK(fb.is_initialized());
    CHECK(fb.width() == 64U);
    CHECK(fb.height() == 32U);
    CHECK(fb.stride() == 256U);
    CHECK(fb.size_bytes() == 8192U);
    CHECK(fb.allocated_pages() == 2U);
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free - 2U);

    fb.clear(0x00112233U);
    fb.put_pixel(10U, 5U, 0x00AABBCCU);
    fb.fill_rect(20U, 10U, 4U, 3U, 0x00FFEEDDU);
    // Out-of-bounds writes must clip safely without memory corruption
    fb.put_pixel(64U, 32U, 0xFFFFFFFFU);
    fb.fill_rect(62U, 30U, 10U, 10U, 0x00445566U);
    fb.flush();

    const auto* const base = reinterpret_cast<const uint32_t*>(fb.virt_base());
    CHECK(base[0] == 0x00112233U);
    CHECK(base[(5U * 64U) + 10U] == 0x00AABBCCU);
    CHECK(base[(10U * 64U) + 20U] == 0x00FFEEDDU);
    CHECK(base[(12U * 64U) + 23U] == 0x00FFEEDDU);
    CHECK(base[(31U * 64U) + 63U] == 0x00445566U);

    fb.destroy();
    CHECK_FALSE(fb.is_initialized());
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("RamfbDevice encodes big-endian payload, commits via fw_cfg DMA, and cleans up",
          "[drivers][video][ramfb]") {
    init_video_test_pfa();

    SimulatedRamfbFwCfgBackend backend{};
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    FwCfgDevice fw_cfg{};
    backend.attach(fw_cfg);
    REQUIRE(fw_cfg.init(backend.mmio_paddr()));

    // Missing `etc/ramfb` returns NotPresent cleanly with zero leaked frames
    RamfbDevice ramfb{};
    CHECK(ramfb.init(fw_cfg, 320U, 240U) == RamfbError::NotPresent);
    CHECK_FALSE(ramfb.is_initialized());

    // Register `etc/ramfb` on selector 0x0027 and initialize 320x240 XRGB8888 display
    constexpr uint16_t RAMFB_SEL = 0x0027U;
    backend.register_ramfb_file(RAMFB_SEL);

    REQUIRE(ramfb.init(fw_cfg, 320U, 240U, PixelFormat::XRGB8888) == RamfbError::Ok);
    REQUIRE(ramfb.is_initialized());
    CHECK(ramfb.selector() == RAMFB_SEL);

    const Framebuffer& fb = ramfb.framebuffer();
    CHECK(fb.width() == 320U);
    CHECK(fb.height() == 240U);
    CHECK(fb.stride() == 320U * 4U);

    // Inspect committed 28-byte big-endian RAMFBCfg wire payload written to fw_cfg channel
    const auto& wire = backend.channel_data(RAMFB_SEL);
    REQUIRE(wire.size() == sizeof(RamfbConfigRaw));
    RamfbConfigRaw committed{};
    std::memcpy(&committed, wire.data(), sizeof(committed));

    CHECK(bswap64_host(committed.addr_be) == static_cast<uint64_t>(fb.phys_base()));
    CHECK(bswap32_host(committed.fourcc_be) == static_cast<uint32_t>(PixelFormat::XRGB8888));
    CHECK(bswap32_host(committed.flags_be) == 0U);
    CHECK(bswap32_host(committed.width_be) == 320U);
    CHECK(bswap32_host(committed.height_be) == 240U);
    CHECK(bswap32_host(committed.stride_be) == 320U * 4U);

    // DMA failure rolls back backing framebuffer frames cleanly
    ramfb.shutdown();
    backend.set_force_dma_error(true);
    CHECK(ramfb.init(fw_cfg, 320U, 240U) == RamfbError::DmaFailed);
    CHECK_FALSE(ramfb.is_initialized());

    fw_cfg.shutdown();
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}