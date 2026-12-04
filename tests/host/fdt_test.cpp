// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>

namespace {

constexpr uint32_t FDT_MAGIC = 0xD00DFEEDU;
constexpr uint32_t FDT_BEGIN_NODE = 0x00000001U;
constexpr uint32_t FDT_END_NODE = 0x00000002U;
constexpr uint32_t FDT_PROP = 0x00000003U;
constexpr uint32_t FDT_NOP = 0x00000004U;
constexpr uint32_t FDT_END = 0x00000009U;

class SyntheticDtbBuilder {
  public:
    void add_nop() noexcept { push_be32(FDT_NOP); }

    void add_memreserve(uint64_t addr, uint64_t size) noexcept {
        REQUIRE(m_rsv_count < m_rsv.size());
        m_rsv[m_rsv_count++] = RsvEntry{.addr = addr, .size = size};
    }

    void begin_node(std::string_view name) noexcept {
        push_be32(FDT_BEGIN_NODE);
        for (char chr : name) {
            push_byte(static_cast<uint8_t>(chr));
        }
        push_byte(0U);
        align4();
    }

    void end_node() noexcept { push_be32(FDT_END_NODE); }

    void prop_u32(std::string_view name, uint32_t value) noexcept {
        const uint32_t nameoff = add_string(name);
        push_be32(FDT_PROP);
        push_be32(4U);
        push_be32(nameoff);
        push_be32(value);
    }

    void prop_u32_array(std::string_view name, const uint32_t* values, size_t count) noexcept {
        const uint32_t nameoff = add_string(name);
        push_be32(FDT_PROP);
        push_be32(static_cast<uint32_t>(count * sizeof(uint32_t)));
        push_be32(nameoff);
        for (size_t idx = 0U; idx < count; ++idx) {
            push_be32(values[idx]);
        }
    }

    void prop_string(std::string_view name, std::string_view str) noexcept {
        const uint32_t nameoff = add_string(name);
        push_be32(FDT_PROP);
        push_be32(static_cast<uint32_t>(str.size() + 1U));
        push_be32(nameoff);
        for (char chr : str) {
            push_byte(static_cast<uint8_t>(chr));
        }
        push_byte(0U);
        align4();
    }

    void prop_raw(std::string_view name, const void* data, size_t len) noexcept {
        const uint32_t nameoff = add_string(name);
        push_be32(FDT_PROP);
        push_be32(static_cast<uint32_t>(len));
        push_be32(nameoff);
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t idx = 0U; idx < len; ++idx) {
            push_byte(bytes[idx]);
        }
        align4();
    }

    uintptr_t finalize() noexcept {
        push_be32(FDT_END);

        constexpr size_t HEADER_SIZE = 40U;
        const size_t rsvmap_size = (m_rsv_count + 1U) * 16U; // entries + (0, 0) terminator
        const size_t off_rsvmap = HEADER_SIZE;
        const size_t off_struct = off_rsvmap + rsvmap_size;
        const size_t off_strings = off_struct + m_struct_len;
        const size_t total_size = off_strings + m_strings_len;
        REQUIRE(total_size <= m_blob.size());

        std::memset(m_blob.data(), 0, total_size);
        write_be32(m_blob.data() + 0U, FDT_MAGIC);
        write_be32(m_blob.data() + 4U, static_cast<uint32_t>(total_size));
        write_be32(m_blob.data() + 8U, static_cast<uint32_t>(off_struct));
        write_be32(m_blob.data() + 12U, static_cast<uint32_t>(off_strings));
        write_be32(m_blob.data() + 16U, static_cast<uint32_t>(off_rsvmap));
        write_be32(m_blob.data() + 20U, 17U); // version
        write_be32(m_blob.data() + 24U, 16U); // last_comp_version
        write_be32(m_blob.data() + 28U, 0U);  // boot_cpuid_phys
        write_be32(m_blob.data() + 32U, static_cast<uint32_t>(m_strings_len));
        write_be32(m_blob.data() + 36U, static_cast<uint32_t>(m_struct_len));

        for (size_t i = 0U; i < m_rsv_count; ++i) {
            write_be64(m_blob.data() + off_rsvmap + (i * 16U), m_rsv[i].addr);
            write_be64(m_blob.data() + off_rsvmap + (i * 16U) + 8U, m_rsv[i].size);
        }

        std::memcpy(m_blob.data() + off_struct, m_struct.data(), m_struct_len);
        std::memcpy(m_blob.data() + off_strings, m_strings.data(), m_strings_len);
        return reinterpret_cast<uintptr_t>(m_blob.data());
    }

    uint8_t* blob_data() noexcept { return m_blob.data(); }
    static void patch_be32(uint8_t* dst, uint32_t val) noexcept { write_be32(dst, val); }

  private:
    static void write_be32(uint8_t* dst, uint32_t val) noexcept {
        dst[0] = static_cast<uint8_t>((val >> 24U) & 0xFFU);
        dst[1] = static_cast<uint8_t>((val >> 16U) & 0xFFU);
        dst[2] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
        dst[3] = static_cast<uint8_t>(val & 0xFFU);
    }

    static void write_be64(uint8_t* dst, uint64_t val) noexcept {
        write_be32(dst, static_cast<uint32_t>(val >> 32U));
        write_be32(dst + 4U, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    }

    void push_byte(uint8_t byte_val) noexcept {
        REQUIRE(m_struct_len < m_struct.size());
        m_struct[m_struct_len++] = byte_val;
    }

    void push_be32(uint32_t val) noexcept {
        push_byte(static_cast<uint8_t>((val >> 24U) & 0xFFU));
        push_byte(static_cast<uint8_t>((val >> 16U) & 0xFFU));
        push_byte(static_cast<uint8_t>((val >> 8U) & 0xFFU));
        push_byte(static_cast<uint8_t>(val & 0xFFU));
    }

    void align4() noexcept {
        while ((m_struct_len & 3U) != 0U) {
            push_byte(0U);
        }
    }

    uint32_t add_string(std::string_view str) noexcept {
        const auto offset = static_cast<uint32_t>(m_strings_len);
        REQUIRE(m_strings_len + str.size() + 1U <= m_strings.size());
        for (char chr : str) {
            m_strings[m_strings_len++] = static_cast<uint8_t>(chr);
        }
        m_strings[m_strings_len++] = 0U;
        return offset;
    }

    struct RsvEntry {
        uint64_t addr{0ULL};
        uint64_t size{0ULL};
    };

    std::array<RsvEntry, 8> m_rsv{};
    size_t m_rsv_count{0U};
    std::array<uint8_t, 2048> m_struct{};
    size_t m_struct_len{0U};
    std::array<uint8_t, 512> m_strings{};
    size_t m_strings_len{0U};
    alignas(8) std::array<uint8_t, 4096> m_blob{};
};

} // namespace

TEST_CASE("FDT enumerates virtio,mmio nodes and converts SPIs to GIC INTIDs", "[fdt][virtio]") {
    SyntheticDtbBuilder builder{};
    builder.begin_node("");
    builder.prop_u32("#address-cells", 2U);
    builder.prop_u32("#size-cells", 2U);

    // Slot 0: 0x0a000000, size 0x200, SPI 16 (INTID 48), edge-rising (1)
    builder.begin_node("virtio_mmio@a000000");
    builder.prop_string("compatible", "virtio,mmio");
    const uint32_t reg0[4] = {0x0U, 0x0A000000U, 0x0U, 0x00000200U};
    builder.prop_u32_array("reg", reg0, 4U);
    const uint32_t irq0[3] = {0U, 16U, 1U};
    builder.prop_u32_array("interrupts", irq0, 3U);
    builder.end_node();

    // Slot 31 (emitted out of order): 0x0a003e00, size 0x200, SPI 47 (INTID 79), level-high (4)
    builder.begin_node("virtio_mmio@a003e00");
    builder.prop_string("compatible", "virtio,mmio");
    const uint32_t reg31[4] = {0x0U, 0x0A003E00U, 0x0U, 0x00000200U};
    builder.prop_u32_array("reg", reg31, 4U);
    const uint32_t irq31[3] = {0U, 47U, 4U};
    builder.prop_u32_array("interrupts", irq31, 3U);
    builder.end_node();

    // Disabled virtio,mmio node (must be ignored)
    builder.begin_node("virtio_mmio@a000400");
    builder.prop_string("compatible", "virtio,mmio");
    builder.prop_string("status", "disabled");
    const uint32_t reg_dis[4] = {0x0U, 0x0A000400U, 0x0U, 0x00000200U};
    builder.prop_u32_array("reg", reg_dis, 4U);
    const uint32_t irq_dis[3] = {0U, 18U, 1U};
    builder.prop_u32_array("interrupts", irq_dis, 3U);
    builder.end_node();

    // Non-virtio node (must be ignored)
    builder.begin_node("pl011@9000000");
    builder.prop_string("compatible", "arm,pl011");
    const uint32_t reg_uart[4] = {0x0U, 0x09000000U, 0x0U, 0x00001000U};
    builder.prop_u32_array("reg", reg_uart, 4U);
    builder.end_node();

    builder.end_node();
    const uintptr_t dtb_paddr = builder.finalize();

    Kernel::Boot::VirtioMmioList devices{};
    REQUIRE(Kernel::Boot::find_virtio_mmio_devices(dtb_paddr, devices));
    REQUIRE(devices.count == 2U);

    CHECK(devices.devices[0].base_paddr == 0x0A000000ULL);
    CHECK(devices.devices[0].size == 0x200U);
    CHECK(devices.devices[0].has_irq);
    CHECK(devices.devices[0].irq_intid == 48U); // SPI 16 + 32
    CHECK(devices.devices[0].irq_trigger == 1U);

    CHECK(devices.devices[1].base_paddr == 0x0A003E00ULL);
    CHECK(devices.devices[1].size == 0x200U);
    CHECK(devices.devices[1].has_irq);
    CHECK(devices.devices[1].irq_intid == 79U); // SPI 47 + 32
    CHECK(devices.devices[1].irq_trigger == 4U);
}

TEST_CASE("FDT virtio enumeration handles null or corrupt DTB safely", "[fdt][virtio]") {
    Kernel::Boot::VirtioMmioList devices{};
    CHECK_FALSE(Kernel::Boot::find_virtio_mmio_devices(0U, devices));
    CHECK(devices.count == 0U);
    CHECK(Kernel::Boot::find_virtio_mmio_devices(0U).count == 0U);
}

TEST_CASE("FDT validates headers and rejects malformed offsets", "[fdt][header]") {
    CHECK_FALSE(Kernel::Boot::validate_header(0U));

    SyntheticDtbBuilder builder{};
    builder.begin_node("");
    builder.end_node();
    const uintptr_t dtb_paddr = builder.finalize();

    size_t totalsize = 0U;
    REQUIRE(Kernel::Boot::validate_header(dtb_paddr, &totalsize));
    CHECK(totalsize >= 40U);
    REQUIRE(Kernel::Boot::validate_header(dtb_paddr, nullptr));

    // Bad magic
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 0U, 0xDEADBEEFU);
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 0U, FDT_MAGIC);

    // totalsize too small
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 4U, 16U);
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 4U, static_cast<uint32_t>(totalsize));

    // off_dt_struct out of bounds
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 8U,
                                    static_cast<uint32_t>(totalsize + 4U));
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 8U, 56U);

    // off_dt_strings out of bounds
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 12U,
                                    static_cast<uint32_t>(totalsize + 4U));
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 12U, static_cast<uint32_t>(totalsize));

    // off_mem_rsvmap out of bounds and < FDT_HEADER_SIZE
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 16U,
                                    static_cast<uint32_t>(totalsize + 4U));
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 16U, 8U);
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 8U, 8U);
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
    SyntheticDtbBuilder::patch_be32(builder.blob_data() + 12U, 8U);
    CHECK_FALSE(Kernel::Boot::validate_header(dtb_paddr));
}

TEST_CASE("FDT parses memory regions, reservations, initrd, and fw_cfg", "[fdt][memory]") {
    // Null DTB fallback behavior
    const Kernel::Boot::MemoryMap fallback = Kernel::Boot::find_memory_regions(0U);
    CHECK(fallback.count == 1U);
    CHECK(fallback.total_usable_bytes > 0U);
    CHECK(Kernel::Boot::find_memory_reservations(0U).count == 0U);
    CHECK_FALSE(Kernel::Boot::find_initrd(0U).valid);
    CHECK_FALSE(Kernel::Boot::find_fw_cfg_device(0U).valid);

    // 64-bit memory regions (overlapping + separate + disabled + device_type), reservations, 64-bit
    // initrd, fw_cfg
    SyntheticDtbBuilder builder{};
    builder.add_memreserve(0x40000000ULL, 0x10000ULL);
    builder.add_memreserve(0x41000000ULL, 0ULL); // zero-size ignored
    builder.add_memreserve(0x42000000ULL, 0x20000ULL);

    builder.begin_node("");
    builder.add_nop();
    builder.prop_u32("#address-cells", 2U);
    builder.prop_u32("#size-cells", 2U);

    // Memory node 1 (out of order, overlaps node 2)
    builder.begin_node("memory@41000000");
    const uint32_t mem1[4] = {0U, 0x41000000U, 0U, 0x01000000U};
    builder.prop_u32_array("reg", mem1, 4U);
    builder.end_node();

    // Memory node 2 (via device_type = "memory")
    builder.begin_node("ram-bank");
    builder.prop_string("device_type", "memory");
    const uint32_t mem2[4] = {0U, 0x40000000U, 0U, 0x01200000U};
    builder.prop_u32_array("reg", mem2, 4U);
    builder.end_node();

    // Separate memory node 3
    builder.begin_node("memory@50000000");
    const uint32_t mem3[4] = {0U, 0x50000000U, 0U, 0x00800000U};
    builder.prop_u32_array("reg", mem3, 4U);
    builder.end_node();

    // Disabled memory node (ignored)
    builder.begin_node("memory@60000000");
    builder.prop_string("status", "disabled");
    const uint32_t mem_dis[4] = {0U, 0x60000000U, 0U, 0x01000000U};
    builder.prop_u32_array("reg", mem_dis, 4U);
    builder.end_node();

    // chosen node with 64-bit initrd bounds
    builder.begin_node("chosen");
    builder.add_nop();
    const uint32_t initrd_start[2] = {0U, 0x44000000U};
    const uint32_t initrd_end[2] = {0U, 0x44100000U};
    builder.prop_u32_array("linux,initrd-start", initrd_start, 2U);
    builder.prop_u32_array("linux,initrd-end", initrd_end, 2U);
    builder.end_node();

    // Disabled fw_cfg then valid fw_cfg
    builder.begin_node("fw-cfg@9010000");
    builder.prop_string("compatible", "qemu,fw-cfg-mmio");
    builder.prop_string("status", "fail");
    const uint32_t fw_dis[4] = {0U, 0x09010000U, 0U, 0x18U};
    builder.prop_u32_array("reg", fw_dis, 4U);
    builder.end_node();

    builder.begin_node("fw-cfg@9020000");
    builder.prop_string("compatible", "qemu,fw-cfg-mmio");
    const uint32_t fw_reg[4] = {0U, 0x09020000U, 0U, 0x18U};
    builder.prop_u32_array("reg", fw_reg, 4U);
    builder.end_node();

    // Virtio with PPI + 1-cell IRQ + compatible list
    builder.begin_node("virtio_mmio@a000200");
    const char compat_list[] = "vendor,custom\0virtio,mmio";
    builder.prop_raw("compatible", compat_list, sizeof(compat_list));
    const uint32_t vreg[4] = {0U, 0x0A000200U, 0U, 0x200U};
    builder.prop_u32_array("reg", vreg, 4U);
    const uint32_t ppi_irq[3] = {1U, 11U, 4U}; // PPI 11 -> INTID 27
    builder.prop_u32_array("interrupts", ppi_irq, 3U);
    builder.end_node();

    builder.begin_node("virtio_mmio@a000600");
    builder.prop_string("compatible", "virtio,mmio");
    const uint32_t vreg2[4] = {0U, 0x0A000600U, 0U, 0x200U};
    builder.prop_u32_array("reg", vreg2, 4U);
    builder.prop_u32("interrupts", 20U); // 1-cell SPI 20 -> INTID 52
    builder.end_node();

    builder.end_node();
    const uintptr_t dtb_paddr = builder.finalize();

    Kernel::Boot::MemoryMap mmap{};
    REQUIRE(Kernel::Boot::find_memory_regions(dtb_paddr, mmap));
    REQUIRE(mmap.count == 2U);
    CHECK(mmap.regions[0].base_paddr == 0x40000000ULL);
    CHECK(mmap.regions[0].size == 0x02000000U); // 0x40000000..0x42000000 merged
    CHECK(mmap.regions[1].base_paddr == 0x50000000ULL);
    CHECK(mmap.min_paddr == 0x40000000ULL);
    CHECK(mmap.max_paddr == 0x50800000ULL);
    CHECK(mmap.total_usable_bytes == 0x02800000U);

    const Kernel::Boot::ReserveMap rsv = Kernel::Boot::find_memory_reservations(dtb_paddr);
    REQUIRE(rsv.count == 2U);
    CHECK(rsv.entries[0].base_paddr == 0x40000000ULL);
    CHECK(rsv.entries[0].size == 0x10000U);
    CHECK(rsv.entries[1].base_paddr == 0x42000000ULL);

    const Kernel::Boot::InitrdLocation initrd = Kernel::Boot::find_initrd(dtb_paddr);
    REQUIRE(initrd.valid);
    CHECK(initrd.start_paddr == 0x44000000ULL);
    CHECK(initrd.end_paddr == 0x44100000ULL);
    CHECK(initrd.size == 0x100000U);

    const Kernel::Boot::FwCfgDevice fw = Kernel::Boot::find_fw_cfg_device(dtb_paddr);
    REQUIRE(fw.valid);
    CHECK(fw.base_paddr == 0x09020000ULL);
    CHECK(fw.size == 0x18U);

    const Kernel::Boot::VirtioMmioList vlist = Kernel::Boot::find_virtio_mmio_devices(dtb_paddr);
    REQUIRE(vlist.count == 2U);
    CHECK(vlist.devices[0].irq_intid == 27U);
    CHECK(vlist.devices[1].irq_intid == 52U);
}

TEST_CASE("FDT handles 32-bit cells, invalid initrd, and empty memory fallback", "[fdt][cells]") {
    SyntheticDtbBuilder builder{};
    builder.begin_node("");
    builder.prop_u32("#address-cells", 1U);
    builder.prop_u32("#size-cells", 1U);

    builder.begin_node("chosen@0");
    builder.prop_u32("linux,initrd-start", 0x45000000U);
    builder.prop_u32("linux,initrd-end", 0x45000000U); // end <= start -> invalid
    builder.end_node();

    builder.begin_node("virtio_mmio@a000000");
    builder.prop_string("compatible", "virtio,mmio");
    const uint32_t vreg[2] = {0x0A000000U, 0x200U};
    builder.prop_u32_array("reg", vreg, 2U);
    builder.end_node();

    builder.end_node();
    const uintptr_t dtb_paddr = builder.finalize();

    // No memory nodes -> falls back to platform RAM base + FALLBACK_RAM_SIZE
    const Kernel::Boot::MemoryMap mmap = Kernel::Boot::find_memory_regions(dtb_paddr);
    CHECK(mmap.count == 1U);
    CHECK_FALSE(Kernel::Boot::find_initrd(dtb_paddr).valid);

    const Kernel::Boot::VirtioMmioList vlist = Kernel::Boot::find_virtio_mmio_devices(dtb_paddr);
    REQUIRE(vlist.count == 1U);
    CHECK(vlist.devices[0].base_paddr == 0x0A000000ULL);
    CHECK(vlist.devices[0].size == 0x200U);
    CHECK_FALSE(vlist.devices[0].has_irq);
}