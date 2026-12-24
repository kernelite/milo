// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/gpt.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <vector>

namespace {

using namespace Kernel::Drivers::Block;

class MockBlockDevice final : public BlockDevice {
  public:
    explicit MockBlockDevice(uint64_t sectors, size_t sector_sz = 512U)
        : m_sector_sz(sector_sz), m_sectors(sectors), m_data(sectors * sector_sz, 0U) {}

    [[nodiscard]] size_t sector_size() const noexcept override { return m_sector_sz; }
    [[nodiscard]] uint64_t sector_count() const noexcept override { return m_sectors; }

    [[nodiscard]] int read_sectors(uint64_t lba, size_t count, void* dst) noexcept override {
        if (lba > m_sectors || count > (m_sectors - lba)) {
            return -22;
        }
        std::memcpy(dst, m_data.data() + (lba * m_sector_sz), count * m_sector_sz);
        return 0;
    }

    [[nodiscard]] int write_sectors(uint64_t lba, size_t count, const void* src) noexcept override {
        if (lba > m_sectors || count > (m_sectors - lba)) {
            return -22;
        }
        std::memcpy(m_data.data() + (lba * m_sector_sz), src, count * m_sector_sz);
        return 0;
    }

    [[nodiscard]] uint8_t* sector_ptr(uint64_t lba) noexcept {
        return m_data.data() + (lba * m_sector_sz);
    }

  private:
    size_t m_sector_sz;
    uint64_t m_sectors;
    std::vector<uint8_t> m_data;
};

void write_le32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

void write_le64(uint8_t* p, uint64_t v) {
    write_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    write_le32(p + 4U, static_cast<uint32_t>((v >> 32U) & 0xFFFFFFFFULL));
}

void write_gpt_header(uint8_t* hdr, uint64_t my_lba, uint64_t backup_lba, uint64_t entries_lba,
                      uint32_t num_entries, uint32_t entry_size, uint32_t entries_crc) {
    std::memset(hdr, 0, 512U);
    static constexpr uint8_t kGptSig[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    std::memcpy(hdr, kGptSig, sizeof(kGptSig));
    write_le32(hdr + 8U, 0x00010000U); // Revision 1.0
    write_le32(hdr + 12U, 92U);        // Header size
    write_le32(hdr + 16U, 0U);         // CRC placeholder
    write_le64(hdr + 24U, my_lba);
    write_le64(hdr + 32U, backup_lba);
    write_le64(hdr + 40U, 34ULL);  // First usable LBA
    write_le64(hdr + 48U, 100ULL); // Last usable LBA
    write_le64(hdr + 72U, entries_lba);
    write_le32(hdr + 80U, num_entries);
    write_le32(hdr + 84U, entry_size);
    write_le32(hdr + 88U, entries_crc);
    const uint32_t hdr_crc = Detail::crc32_calc(hdr, 92U);
    write_le32(hdr + 16U, hdr_crc);
}

void populate_valid_gpt_disk(MockBlockDevice& dev) {
    // Protective MBR
    uint8_t* mbr = dev.sector_ptr(0ULL);
    mbr[446U + 4U] = kMbrProtectiveType;
    mbr[510U] = 0x55U;
    mbr[511U] = 0xAAU;

    // 4 partition entries (512 bytes total = 1 sector at LBA 2)
    constexpr uint32_t kNumEntries = 4U;
    constexpr uint32_t kEntrySize = 128U;
    uint8_t entries[kNumEntries * kEntrySize]{};

    // Partition 1: EFI System, LBAs 34..63 (30 sectors)
    entries[0] = 0x28U;
    write_le64(entries + 32U, 34ULL);
    write_le64(entries + 40U, 63ULL);

    // Partition 2: Linux root, LBAs 64..95 (32 sectors)
    entries[kEntrySize] = 0x0FU;
    write_le64(entries + kEntrySize + 32U, 64ULL);
    write_le64(entries + kEntrySize + 40U, 95ULL);

    std::memcpy(dev.sector_ptr(2ULL), entries, sizeof(entries));
    std::memcpy(dev.sector_ptr(126ULL), entries, sizeof(entries));

    const uint32_t entries_crc = Detail::crc32_calc(entries, sizeof(entries));
    write_gpt_header(dev.sector_ptr(1ULL), 1ULL, 127ULL, 2ULL, kNumEntries, kEntrySize,
                     entries_crc);
    write_gpt_header(dev.sector_ptr(127ULL), 127ULL, 1ULL, 126ULL, kNumEntries, kEntrySize,
                     entries_crc);
}

} // namespace

TEST_CASE("gpt: parses valid primary GPT and bounds-checks PartitionBlockDevice slices",
          "[drivers][gpt]") {
    MockBlockDevice dev(128ULL);
    populate_valid_gpt_disk(dev);
    GptTable table{};
    CHECK(parse_gpt(dev, table));
    CHECK(!table.used_backup_header);
    REQUIRE(table.count == 2U);

    CHECK(table.entries[0].partition_number == 1U);
    CHECK(table.entries[0].first_lba == 34ULL);
    CHECK(table.entries[0].sector_count == 30ULL);

    CHECK(table.entries[1].partition_number == 2U);
    CHECK(table.entries[1].first_lba == 64ULL);
    CHECK(table.entries[1].sector_count == 32ULL);

    PartitionBlockDevice slice{};
    BlockDevice* resolved = resolve_block_device_for_source(&dev, "/dev/vda2", slice);
    REQUIRE(resolved == &slice);

    uint8_t wr[512]{};
    wr[0] = 0x42U;
    wr[511] = 0x99U;
    CHECK(slice.write_sectors(0ULL, 1U, wr) == 0);

    uint8_t rd[512]{};
    CHECK(dev.read_sectors(64ULL, 1U, rd) == 0);
    CHECK(rd[0] == 0x42U);
    CHECK(rd[511] == 0x99U);

    // Out-of-bounds read/write rejected.
    CHECK(slice.read_sectors(32ULL, 1U, rd) < 0);
    CHECK(slice.write_sectors(31ULL, 2U, wr) < 0);
}

TEST_CASE("gpt: falls back to backup GPT header when primary header CRC is corrupted",
          "[drivers][gpt]") {
    MockBlockDevice dev(128ULL);
    populate_valid_gpt_disk(dev);
    dev.sector_ptr(1ULL)[16U] ^= 0xFFU; // Corrupt primary header CRC32

    GptTable table{};
    CHECK(parse_gpt(dev, table));
    CHECK(table.used_backup_header);
    CHECK(table.count == 2U);
}

TEST_CASE("gpt: rejects bad entries CRC32, missing protective MBR, and truncated disk",
          "[drivers][gpt]") {
    {
        MockBlockDevice dev(128ULL);
        populate_valid_gpt_disk(dev);
        dev.sector_ptr(2ULL)[0U] ^= 0x01U;
        dev.sector_ptr(126ULL)[0U] ^= 0x01U;
        GptTable table{};
        CHECK(!parse_gpt(dev, table));
    }
    {
        MockBlockDevice dev(128ULL);
        populate_valid_gpt_disk(dev);
        dev.sector_ptr(0ULL)[446U + 4U] = 0x83U; // Not protective MBR (0xEE)
        GptTable table{};
        CHECK(!parse_gpt(dev, table));
    }
    {
        MockBlockDevice tiny(2ULL);
        GptTable table{};
        CHECK(!parse_gpt(tiny, table));
    }
}

TEST_CASE("gpt: resolve_block_device_for_source handles /dev/vda fallback and missing /dev/vdaN",
          "[drivers][gpt]") {
    MockBlockDevice dev(128ULL);
    populate_valid_gpt_disk(dev);
    PartitionBlockDevice slice{};

    CHECK(resolve_block_device_for_source(&dev, "/dev/vda", slice) == &dev);
    CHECK(resolve_block_device_for_source(&dev, "", slice) == &dev);
    CHECK(resolve_block_device_for_source(&dev, "/dev/vda9", slice) == nullptr);
}
