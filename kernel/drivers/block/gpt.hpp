// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/block/block_device.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Drivers::Block {

constexpr size_t kMaxGptPartitions = 16U;
constexpr size_t kGptHeaderMinSize = 92U;
constexpr size_t kGptEntryMinSize = 128U;
constexpr size_t kMbrSize = 512U;
constexpr uint8_t kMbrProtectiveType = 0xEEU;

struct GptPartitionEntry {
    uint32_t partition_number{0U}; // 1-based partition number (/dev/vda1 = 1)
    uint64_t first_lba{0ULL};
    uint64_t last_lba{0ULL};
    uint64_t sector_count{0ULL};
    uint8_t type_guid[16]{};
};

struct GptTable {
    GptPartitionEntry entries[kMaxGptPartitions]{};
    size_t count{0U};
    bool used_backup_header{false};

    [[nodiscard]] const GptPartitionEntry* find(uint32_t part_num) const noexcept {
        for (size_t i = 0U; i < count; ++i) {
            if (entries[i].partition_number == part_num) {
                return &entries[i];
            }
        }
        return nullptr;
    }
};

// Bounds-checked read/write view over a contiguous LBA slice of a parent BlockDevice.
class PartitionBlockDevice final : public BlockDevice {
  public:
    constexpr PartitionBlockDevice() noexcept = default;

    void configure(BlockDevice* parent, uint64_t start_lba, uint64_t sector_count) noexcept {
        m_parent = parent;
        m_start_lba = start_lba;
        m_sector_count = sector_count;
    }

    void reset() noexcept {
        m_parent = nullptr;
        m_start_lba = 0ULL;
        m_sector_count = 0ULL;
    }

    [[nodiscard]] bool is_configured() const noexcept { return m_parent != nullptr; }

    [[nodiscard]] size_t sector_size() const noexcept override {
        return (m_parent != nullptr) ? m_parent->sector_size() : DEFAULT_SECTOR_SIZE;
    }

    [[nodiscard]] uint64_t sector_count() const noexcept override { return m_sector_count; }

    [[nodiscard]] int read_sectors(uint64_t lba, size_t count, void* dst) noexcept override {
        if (m_parent == nullptr || dst == nullptr) {
            return -22; // -EINVAL
        }
        if (count == 0U) {
            return 0;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > (m_sector_count - lba)) {
            return -22; // -EINVAL
        }
        if (m_start_lba > (UINT64_MAX - lba)) {
            return -22; // -EINVAL
        }
        return m_parent->read_sectors(m_start_lba + lba, count, dst);
    }

    [[nodiscard]] int write_sectors(uint64_t lba, size_t count, const void* src) noexcept override {
        if (m_parent == nullptr || src == nullptr) {
            return -22; // -EINVAL
        }
        if (count == 0U) {
            return 0;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > (m_sector_count - lba)) {
            return -22; // -EINVAL
        }
        if (m_start_lba > (UINT64_MAX - lba)) {
            return -22; // -EINVAL
        }
        return m_parent->write_sectors(m_start_lba + lba, count, src);
    }

  private:
    BlockDevice* m_parent{nullptr};
    uint64_t m_start_lba{0ULL};
    uint64_t m_sector_count{0ULL};
};

namespace Detail {

[[nodiscard]] inline uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

[[nodiscard]] inline uint64_t read_le64(const uint8_t* p) noexcept {
    return static_cast<uint64_t>(read_le32(p)) | (static_cast<uint64_t>(read_le32(p + 4U)) << 32U);
}

[[nodiscard]] inline uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) noexcept {
    for (size_t i = 0U; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (uint32_t b = 0U; b < 8U; ++b) {
            const uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

[[nodiscard]] inline uint32_t crc32_calc(const uint8_t* data, size_t len) noexcept {
    return crc32_update(0xFFFFFFFFU, data, len) ^ 0xFFFFFFFFU;
}

[[nodiscard]] inline bool has_protective_mbr(const uint8_t* mbr) noexcept {
    if (mbr[510] != 0x55U || mbr[511] != 0xAAU) {
        return false;
    }
    for (size_t i = 0U; i < 4U; ++i) {
        const uint8_t* ent = mbr + 446U + (i * 16U);
        if (ent[4] == kMbrProtectiveType) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool is_zero_guid(const uint8_t* guid) noexcept {
    uint8_t acc = 0U;
    for (size_t i = 0U; i < 16U; ++i) {
        acc |= guid[i];
    }
    return acc == 0U;
}

[[nodiscard]] inline bool try_parse_gpt_header_at(BlockDevice& dev, uint64_t header_lba,
                                                  size_t sector_sz, uint64_t total_sectors,
                                                  GptTable& out) noexcept {
    if (header_lba >= total_sectors) {
        return false;
    }

    uint8_t hdr[4096]{};
    if (sector_sz > sizeof(hdr)) {
        return false;
    }
    if (dev.read_sectors(header_lba, 1U, hdr) != 0) {
        return false;
    }

    static constexpr uint8_t kGptSig[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    if (std::memcmp(hdr, kGptSig, sizeof(kGptSig)) != 0) {
        return false;
    }

    const uint32_t hdr_size = read_le32(hdr + 12U);
    if (hdr_size < kGptHeaderMinSize || hdr_size > sector_sz) {
        return false;
    }

    const uint32_t expected_hdr_crc = read_le32(hdr + 16U);
    uint8_t hdr_copy[4096]{};
    std::memcpy(hdr_copy, hdr, hdr_size);
    hdr_copy[16U] = 0U;
    hdr_copy[17U] = 0U;
    hdr_copy[18U] = 0U;
    hdr_copy[19U] = 0U;
    if (crc32_calc(hdr_copy, hdr_size) != expected_hdr_crc) {
        return false;
    }

    const uint64_t my_lba = read_le64(hdr + 24U);
    if (my_lba != header_lba) {
        return false;
    }

    const uint64_t entries_lba = read_le64(hdr + 72U);
    const uint32_t num_entries = read_le32(hdr + 80U);
    const uint32_t entry_size = read_le32(hdr + 84U);
    const uint32_t expected_entries_crc = read_le32(hdr + 88U);

    if (num_entries == 0U || entry_size < kGptEntryMinSize || entry_size > 1024U) {
        return false;
    }
    if (num_entries > 4096U) {
        return false;
    }

    const uint64_t total_entry_bytes =
        static_cast<uint64_t>(num_entries) * static_cast<uint64_t>(entry_size);
    const uint64_t entry_sectors = (total_entry_bytes + sector_sz - 1U) / sector_sz;
    if (entries_lba >= total_sectors || entry_sectors > (total_sectors - entries_lba)) {
        return false;
    }

    uint32_t crc = 0xFFFFFFFFU;
    uint64_t bytes_remaining = total_entry_bytes;
    uint8_t sec_buf[4096]{};
    uint8_t entry_buf[1024]{};
    size_t entry_pos = 0U;
    uint32_t entry_index = 0U;
    GptTable parsed{};

    for (uint64_t s = 0U; s < entry_sectors; ++s) {
        if (dev.read_sectors(entries_lba + s, 1U, sec_buf) != 0) {
            return false;
        }
        const size_t chunk =
            (bytes_remaining < sector_sz) ? static_cast<size_t>(bytes_remaining) : sector_sz;
        crc = crc32_update(crc, sec_buf, chunk);
        bytes_remaining -= chunk;

        size_t off = 0U;
        while (off < chunk && entry_index < num_entries) {
            const size_t take = ((entry_size - entry_pos) < (chunk - off))
                                    ? (entry_size - entry_pos)
                                    : (chunk - off);
            std::memcpy(entry_buf + entry_pos, sec_buf + off, take);
            entry_pos += take;
            off += take;

            if (entry_pos == entry_size) {
                entry_pos = 0U;
                const uint32_t part_num = entry_index + 1U;
                ++entry_index;

                if (!is_zero_guid(entry_buf)) {
                    const uint64_t first_lba = read_le64(entry_buf + 32U);
                    const uint64_t last_lba = read_le64(entry_buf + 40U);
                    if (first_lba <= last_lba && last_lba < total_sectors &&
                        parsed.count < kMaxGptPartitions) {
                        GptPartitionEntry& dst = parsed.entries[parsed.count++];
                        dst.partition_number = part_num;
                        dst.first_lba = first_lba;
                        dst.last_lba = last_lba;
                        dst.sector_count = (last_lba - first_lba) + 1ULL;
                        std::memcpy(dst.type_guid, entry_buf, 16U);
                    }
                }
            }
        }
    }

    if ((crc ^ 0xFFFFFFFFU) != expected_entries_crc) {
        return false;
    }

    out = parsed;
    return true;
}

} // namespace Detail

[[nodiscard]] inline bool parse_gpt(BlockDevice& dev, GptTable& out) noexcept {
    out = GptTable{};
    const size_t sector_sz = dev.sector_size();
    const uint64_t total_sectors = dev.sector_count();
    if (sector_sz < kMbrSize || sector_sz > 4096U || total_sectors < 3ULL) {
        return false;
    }

    uint8_t mbr[4096]{};
    if (dev.read_sectors(0ULL, 1U, mbr) != 0) {
        return false;
    }
    if (!Detail::has_protective_mbr(mbr)) {
        return false;
    }

    if (Detail::try_parse_gpt_header_at(dev, 1ULL, sector_sz, total_sectors, out)) {
        out.used_backup_header = false;
        return true;
    }
    if (Detail::try_parse_gpt_header_at(dev, total_sectors - 1ULL, sector_sz, total_sectors, out)) {
        out.used_backup_header = true;
        return true;
    }
    return false;
}

// Parses `/dev/vda<N>` (1-based decimal partition number) -> true and sets `out_part`.
// Returns false for `/dev/vda`, empty strings, or non-partition paths.
[[nodiscard]] inline bool parse_vda_partition_number(const char* source,
                                                     uint32_t& out_part) noexcept {
    out_part = 0U;
    if (source == nullptr) {
        return false;
    }
    static constexpr char kPrefix[] = "/dev/vda";
    static constexpr size_t kPrefixLen = sizeof(kPrefix) - 1U;
    for (size_t i = 0U; i < kPrefixLen; ++i) {
        if (source[i] != kPrefix[i]) {
            return false;
        }
    }
    const char* p = source + kPrefixLen;
    if (*p == '\0') {
        return false;
    }
    uint32_t val = 0U;
    while (*p != '\0') {
        if (*p < '0' || *p > '9') {
            return false;
        }
        const uint32_t digit = static_cast<uint32_t>(*p - '0');
        if (val > 12U || (val == 12U && digit > 8U)) {
            return false;
        }
        val = (val * 10U) + digit;
        ++p;
    }
    if (val == 0U) {
        return false;
    }
    out_part = val;
    return true;
}

// Resolves `source` against `raw`. For `/dev/vdaN`, parses GPT and configures `out_slice`.
// Returns `raw` for unpartitioned `/dev/vda` or other paths; returns nullptr if `/dev/vdaN`
// does not exist on a valid GPT disk.
[[nodiscard]] inline BlockDevice*
resolve_block_device_for_source(BlockDevice* raw, const char* source,
                                PartitionBlockDevice& out_slice) noexcept {
    if (raw == nullptr) {
        return nullptr;
    }
    uint32_t part_num = 0U;
    if (!parse_vda_partition_number(source, part_num)) {
        return raw;
    }
    GptTable table{};
    if (!parse_gpt(*raw, table)) {
        return nullptr;
    }
    const GptPartitionEntry* entry = table.find(part_num);
    if (entry == nullptr) {
        return nullptr;
    }
    out_slice.configure(raw, entry->first_lba, entry->sector_count);
    return &out_slice;
}

} // namespace Kernel::Drivers::Block
