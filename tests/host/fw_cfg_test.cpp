// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "drivers/firmware/fw_cfg.hpp"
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

void init_fw_cfg_test_pfa() noexcept {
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
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
}

class SimulatedFwCfgBackend final {
  public:
    SimulatedFwCfgBackend() : m_mmio_paddr(Kernel::MM::alloc_frame()) {
        REQUIRE(m_mmio_paddr != 0U);
        m_mmio_regs = reinterpret_cast<volatile uint8_t*>(Kernel::MM::phys_to_virt(m_mmio_paddr));
        std::memset(const_cast<uint8_t*>(m_mmio_regs), 0, HostTest::SIM_PAGE_SIZE);

        set_selector_payload(FW_CFG_SIGNATURE, {'Q', 'E', 'M', 'U'});
        set_selector_u32_le(FW_CFG_ID, FW_CFG_VERSION_BASE | FW_CFG_VERSION_DMA);
    }

    ~SimulatedFwCfgBackend() noexcept {
        if (m_mmio_paddr != 0U) {
            Kernel::MM::free_frame(m_mmio_paddr);
        }
    }

    SimulatedFwCfgBackend(const SimulatedFwCfgBackend&) = delete;
    SimulatedFwCfgBackend& operator=(const SimulatedFwCfgBackend&) = delete;
    SimulatedFwCfgBackend(SimulatedFwCfgBackend&&) = delete;
    SimulatedFwCfgBackend& operator=(SimulatedFwCfgBackend&&) = delete;

    void attach(FwCfgDevice& dev) noexcept {
        dev.set_host_callbacks(&SimulatedFwCfgBackend::on_dma, &SimulatedFwCfgBackend::on_mmio_read,
                               &SimulatedFwCfgBackend::on_select, this);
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

    void add_directory_file(uint16_t select, std::string_view name, std::vector<uint8_t> payload) {
        FWCfgFileRaw raw{};
        raw.size_be = bswap32_host(static_cast<uint32_t>(payload.size()));
        raw.select_be = bswap16_host(select);
        const size_t copy_len =
            (name.size() < FW_CFG_MAX_FILE_NAME - 1U) ? name.size() : (FW_CFG_MAX_FILE_NAME - 1U);
        std::memcpy(raw.name, name.data(), copy_len);
        raw.name[copy_len] = '\0';

        m_dir_entries.push_back(raw);
        m_channels[select] = std::move(payload);
        rebuild_directory_channel();
    }

    void set_force_dma_error(bool force_err) noexcept { m_force_dma_error = force_err; }
    [[nodiscard]] const std::vector<uint8_t>& channel_data(uint16_t sel) const {
        return m_channels[sel];
    }

  private:
    void rebuild_directory_channel() {
        const auto count = static_cast<uint32_t>(m_dir_entries.size());
        const uint32_t count_be = bswap32_host(count);
        std::vector<uint8_t> dir_blob(sizeof(uint32_t) + (count * sizeof(FWCfgFileRaw)), 0U);
        std::memcpy(dir_blob.data(), &count_be, sizeof(count_be));
        if (count > 0U) {
            std::memcpy(dir_blob.data() + sizeof(uint32_t), m_dir_entries.data(),
                        count * sizeof(FWCfgFileRaw));
        }
        m_channels[FW_CFG_FILE_DIR] = std::move(dir_blob);
        m_stream_offset = 0U;
    }

    static void on_select(uint16_t selector, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedFwCfgBackend*>(ctx);
        self->m_active_selector = selector;
        self->m_stream_offset = 0U;
    }

    static uint64_t on_mmio_read(uint16_t active_selector, size_t byte_width, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedFwCfgBackend*>(ctx);
        return self->handle_mmio_read(active_selector, byte_width);
    }

    uint64_t handle_mmio_read(uint16_t active_selector, size_t byte_width) noexcept {
        if (active_selector >= m_channels.size()) {
            return 0ULL;
        }
        const auto& chan = m_channels[active_selector];
        uint64_t result = 0ULL;
        for (size_t idx = 0U; idx < byte_width; ++idx) {
            const uint8_t b = (m_stream_offset < chan.size()) ? chan[m_stream_offset++] : 0U;
            result |= static_cast<uint64_t>(b) << (idx * 8U);
        }
        return result;
    }

    static void on_dma(FwCfgDevice& /*dev*/, uintptr_t desc_paddr, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedFwCfgBackend*>(ctx);
        self->handle_dma(desc_paddr);
    }

    void handle_dma(uintptr_t desc_paddr) noexcept {
        auto* const desc = reinterpret_cast<FWCfgDmaAccess*>(Kernel::MM::phys_to_virt(desc_paddr));
        const uint32_t ctrl = bswap32_host(desc->control_be);
        const uint32_t len = bswap32_host(desc->length_be);
        const auto buf_paddr = static_cast<uintptr_t>(bswap64_host(desc->address_be));

        if ((ctrl & FW_CFG_DMA_CTL_SELECT) != 0U) {
            m_active_selector = static_cast<uint16_t>(ctrl >> 16U);
            m_stream_offset = 0U;
        }

        if (m_force_dma_error || m_active_selector >= m_channels.size()) {
            desc->control_be = bswap32_host(FW_CFG_DMA_CTL_ERROR);
            return;
        }

        auto& chan = m_channels[m_active_selector];
        auto* const buf_kva = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(buf_paddr));

        if ((ctrl & FW_CFG_DMA_CTL_READ) != 0U) {
            for (uint32_t i = 0U; i < len; ++i) {
                buf_kva[i] = (m_stream_offset < chan.size()) ? chan[m_stream_offset++] : 0U;
            }
        } else if ((ctrl & FW_CFG_DMA_CTL_WRITE) != 0U) {
            if (m_stream_offset + len > chan.size()) {
                chan.resize(m_stream_offset + len, 0U);
            }
            std::memcpy(chan.data() + m_stream_offset, buf_kva, len);
            m_stream_offset += len;
        }

        desc->control_be = 0U;
    }

    uintptr_t m_mmio_paddr{0U};
    volatile uint8_t* m_mmio_regs{nullptr};
    std::array<std::vector<uint8_t>, 64> m_channels{};
    std::vector<FWCfgFileRaw> m_dir_entries;
    uint16_t m_active_selector{0U};
    size_t m_stream_offset{0U};
    bool m_force_dma_error{false};
};

} // namespace

TEST_CASE("FwCfgDevice validates signature, directory lookup, DMA bounds, and transfers",
          "[drivers][fw_cfg][dma]") {
    init_fw_cfg_test_pfa();

    SimulatedFwCfgBackend backend{};
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    FwCfgDevice dev{};
    backend.attach(dev);

    // Reject invalid signature
    backend.set_selector_payload(FW_CFG_SIGNATURE, {'B', 'A', 'D', '!'});
    CHECK_FALSE(dev.init(backend.mmio_paddr()));
    CHECK_FALSE(dev.is_initialized());
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

    // Restore valid "QEMU" signature and DMA-capable FW_CFG_ID
    backend.set_selector_payload(FW_CFG_SIGNATURE, {'Q', 'E', 'M', 'U'});
    backend.set_selector_u32_le(FW_CFG_ID, FW_CFG_VERSION_BASE | FW_CFG_VERSION_DMA);
    REQUIRE(dev.init(backend.mmio_paddr()));
    REQUIRE(dev.is_initialized());
    CHECK(dev.has_dma());

    // Build directory with `etc/ramfb` (28-byte config blob)
    constexpr uint16_t RAMFB_SEL = 0x0024U;
    std::vector<uint8_t> ramfb_cfg(28U, 0xABU);
    backend.add_directory_file(RAMFB_SEL, "etc/ramfb", ramfb_cfg);

    FwCfgFileEntry found{};
    REQUIRE(dev.find_file("etc/ramfb", found) == FwCfgError::Ok);
    CHECK(found.select == RAMFB_SEL);
    CHECK(found.size == 28U);
    CHECK(std::string_view(found.name) == "etc/ramfb");
    CHECK(dev.find_file("etc/missing", found) == FwCfgError::NotFound);

    const uintptr_t dma_buf_paddr = Kernel::MM::alloc_frame();
    REQUIRE(dma_buf_paddr != 0U);

    // Unaligned physical destination address must be rejected with BoundsError
    CHECK(dev.dma_read_phys(RAMFB_SEL, dma_buf_paddr + 3U, 28U) == FwCfgError::BoundsError);

    // Physical address outside discovered RAM span must be rejected with BoundsError
    CHECK(dev.dma_read_phys(RAMFB_SEL, 0x01000000ULL, 28U) == FwCfgError::BoundsError);

    // Valid 8-byte aligned DMA read & read_file() round-trip
    REQUIRE(dev.dma_read_phys(RAMFB_SEL, dma_buf_paddr, 28U) == FwCfgError::Ok);
    const auto* const dst_kva =
        reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(dma_buf_paddr));
    CHECK(std::memcmp(dst_kva, ramfb_cfg.data(), 28U) == 0);

    // Write back modified payload via DMA write
    auto* const mutable_kva = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(dma_buf_paddr));
    std::memset(mutable_kva, 0x55U, 28U);
    REQUIRE(dev.dma_write_phys(RAMFB_SEL, dma_buf_paddr, 28U) == FwCfgError::Ok);
    CHECK(backend.channel_data(RAMFB_SEL)[0] == 0x55U);
    CHECK(backend.channel_data(RAMFB_SEL)[27] == 0x55U);

    // read_file() reads updated payload via DMA into higher-half kernel buffer
    std::memset(mutable_kva, 0U, 28U);
    size_t bytes_read = 0U;
    REQUIRE(dev.read_file("etc/ramfb", mutable_kva, 28U, &bytes_read) == FwCfgError::Ok);
    CHECK(bytes_read == 28U);
    CHECK(mutable_kva[0] == 0x55U);

    // Device-reported FW_CFG_DMA_CTL_ERROR translates to FwCfgError::DmaError
    backend.set_force_dma_error(true);
    CHECK(dev.dma_read_phys(RAMFB_SEL, dma_buf_paddr, 28U) == FwCfgError::DmaError);

    // MMIO PIO read_mmio(), select(), zero-length & invalid-arg guards
    uint8_t mmio_buf[13]{};
    CHECK(dev.read_mmio(RAMFB_SEL, mmio_buf, 0U) == FwCfgError::Ok);
    CHECK(dev.read_mmio(RAMFB_SEL, nullptr, 4U) == FwCfgError::InvalidArg);
    REQUIRE(dev.read_mmio(RAMFB_SEL, mmio_buf, sizeof(mmio_buf)) == FwCfgError::Ok);
    CHECK(mmio_buf[0] == 0x55U);
    CHECK(mmio_buf[12] == 0x55U);
    dev.select(FW_CFG_SIGNATURE);

    // Zero-length DMA & read_file error paths
    CHECK(dev.dma_read_phys(RAMFB_SEL, dma_buf_paddr, 0U) == FwCfgError::Ok);
    CHECK(dev.read_file(nullptr, mutable_kva, 28U, &bytes_read) == FwCfgError::InvalidArg);
    CHECK(dev.read_file("etc/ramfb", nullptr, 28U, &bytes_read) == FwCfgError::InvalidArg);
    CHECK(dev.read_file("etc/ramfb", mutable_kva, 4U, &bytes_read) == FwCfgError::BoundsError);

    Kernel::MM::free_frame(dma_buf_paddr);
    dev.shutdown();

    // Uninitialized guards
    CHECK(dev.read_mmio(RAMFB_SEL, mmio_buf, 4U) == FwCfgError::NotInitialized);
    CHECK(dev.dma_read_phys(RAMFB_SEL, 0U, 4U) == FwCfgError::NotInitialized);
    CHECK(dev.read_file("etc/ramfb", mmio_buf, 4U, &bytes_read) == FwCfgError::NotInitialized);
    dev.select(FW_CFG_SIGNATURE);

    // MMIO-only device (no DMA): DmaUnsupported + PIO read_file fallback
    backend.set_selector_u32_le(FW_CFG_ID, FW_CFG_VERSION_BASE);
    REQUIRE(dev.init(backend.mmio_paddr()));
    CHECK_FALSE(dev.has_dma());
    CHECK(dev.dma_read_phys(RAMFB_SEL, 0x40000000ULL, 4U) == FwCfgError::DmaUnsupported);
    uint8_t pio_buf[28]{};
    REQUIRE(dev.read_file("etc/ramfb", pio_buf, sizeof(pio_buf), &bytes_read) == FwCfgError::Ok);
    CHECK(bytes_read == 28U);
    CHECK(pio_buf[0] == 0x55U);
    dev.shutdown();

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}