// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::FS::Ext4Csum {

constexpr uint32_t kExt4FeatRoCompatMetadataCsum = 0x0400U;
constexpr size_t kExt4SuperblockCsumOff = 0x3FCU; // offsetof(ext4_super_block, s_checksum)
constexpr size_t kExt4GroupDescCsumOff = 0x1EU;   // offsetof(ext4_group_desc, bg_checksum)
constexpr size_t kExt4InodeGenOff = 100U;         // offsetof(ext4_inode, i_generation)
constexpr size_t kExt4InodeCsumLoOff = 124U; // offsetof(ext4_inode, i_osd2.linux2.l_i_checksum_lo)
constexpr size_t kExt4InodeCsumHiOff = 130U; // offsetof(ext4_inode, i_checksum_hi)
constexpr size_t kExt4InodeCsumHiEnd = 132U;
constexpr size_t kExt4DirTailSize = 12U;
constexpr uint8_t kExt4DirTailFt = 0xDEU;

// Reflected CRC32C (Castagnoli polynomial 0x82F63B78), raw accumulator without final XOR.
// Linux ext4 seeds metadata checksums with crc32c_raw(~0U, s_uuid, 16) and stores the raw
// accumulator (no final bitwise inversion).
[[nodiscard]] inline uint32_t crc32c_raw(uint32_t crc, const uint8_t* data, size_t len) noexcept {
    for (size_t i = 0U; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (uint32_t b = 0U; b < 8U; ++b) {
            const uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0x82F63B78U & mask);
        }
    }
    return crc;
}

[[nodiscard]] inline uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

inline void write_le16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((static_cast<uint32_t>(v) >> 8U) & 0xFFU);
}

inline void write_le32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

[[nodiscard]] inline uint32_t csum_seed(const uint8_t uuid[16]) noexcept {
    return crc32c_raw(0xFFFFFFFFU, uuid, 16U);
}

[[nodiscard]] inline uint32_t superblock_csum(const uint8_t* sb_bytes) noexcept {
    return crc32c_raw(0xFFFFFFFFU, sb_bytes, kExt4SuperblockCsumOff);
}

[[nodiscard]] inline uint16_t group_desc_csum(uint32_t seed, uint32_t group_idx,
                                              const uint8_t* desc, size_t desc_size) noexcept {
    uint8_t grp_le[4]{};
    write_le32(grp_le, group_idx);
    uint32_t crc = crc32c_raw(seed, grp_le, sizeof(grp_le));
    crc = crc32c_raw(crc, desc, kExt4GroupDescCsumOff);
    static constexpr uint8_t kZero2[2]{0U, 0U};
    crc = crc32c_raw(crc, kZero2, sizeof(kZero2));
    if (desc_size > (kExt4GroupDescCsumOff + 2U)) {
        crc = crc32c_raw(crc, desc + kExt4GroupDescCsumOff + 2U,
                         desc_size - (kExt4GroupDescCsumOff + 2U));
    }
    return static_cast<uint16_t>(crc & 0xFFFFU);
}

[[nodiscard]] inline uint32_t bitmap_csum(uint32_t seed, const uint8_t* bitmap,
                                          size_t bitmap_bytes) noexcept {
    return crc32c_raw(seed, bitmap, bitmap_bytes);
}

[[nodiscard]] inline uint32_t inode_csum(uint32_t seed, uint32_t ino, uint32_t generation,
                                         const uint8_t* inode_bytes, size_t inode_size) noexcept {
    uint8_t le_ino[4]{};
    uint8_t le_gen[4]{};
    write_le32(le_ino, ino);
    write_le32(le_gen, generation);

    uint32_t crc = crc32c_raw(seed, le_ino, sizeof(le_ino));
    crc = crc32c_raw(crc, le_gen, sizeof(le_gen));

    static constexpr uint8_t kZero2[2]{0U, 0U};
    const size_t csum_lo_end = kExt4InodeCsumLoOff + 2U;
    crc = crc32c_raw(crc, inode_bytes, kExt4InodeCsumLoOff);
    crc = crc32c_raw(crc, kZero2, sizeof(kZero2));

    if (inode_size >= kExt4InodeCsumHiEnd) {
        crc = crc32c_raw(crc, inode_bytes + csum_lo_end, kExt4InodeCsumHiOff - csum_lo_end);
        crc = crc32c_raw(crc, kZero2, sizeof(kZero2));
        crc = crc32c_raw(crc, inode_bytes + kExt4InodeCsumHiEnd, inode_size - kExt4InodeCsumHiEnd);
    } else if (inode_size > csum_lo_end) {
        crc = crc32c_raw(crc, inode_bytes + csum_lo_end, inode_size - csum_lo_end);
    }
    return crc;
}

inline void apply_inode_csum(uint32_t seed, uint32_t ino, uint8_t* inode_bytes,
                             size_t inode_size) noexcept {
    if (inode_size < 128U) {
        return;
    }
    const uint32_t gen = read_le32(inode_bytes + kExt4InodeGenOff);
    const uint32_t crc = inode_csum(seed, ino, gen, inode_bytes, inode_size);
    write_le16(inode_bytes + kExt4InodeCsumLoOff, static_cast<uint16_t>(crc & 0xFFFFU));
    if (inode_size >= kExt4InodeCsumHiEnd) {
        write_le16(inode_bytes + kExt4InodeCsumHiOff,
                   static_cast<uint16_t>((crc >> 16U) & 0xFFFFU));
    }
}

[[nodiscard]] inline uint32_t extent_block_csum(uint32_t seed, uint32_t ino, uint32_t generation,
                                                const uint8_t* block, uint16_t eh_max) noexcept {
    uint8_t le_ino[4]{};
    uint8_t le_gen[4]{};
    write_le32(le_ino, ino);
    write_le32(le_gen, generation);
    uint32_t crc = crc32c_raw(seed, le_ino, sizeof(le_ino));
    crc = crc32c_raw(crc, le_gen, sizeof(le_gen));
    const size_t covered = 12U + (static_cast<size_t>(eh_max) * 12U);
    return crc32c_raw(crc, block, covered);
}

[[nodiscard]] inline bool is_dir_tail(const uint8_t* block, size_t block_size) noexcept {
    if (block_size < kExt4DirTailSize) {
        return false;
    }
    const uint8_t* tail = block + (block_size - kExt4DirTailSize);
    const uint32_t zero_ino = read_le32(tail);
    const uint16_t rec_len = static_cast<uint16_t>(tail[4]) |
                             static_cast<uint16_t>(static_cast<uint16_t>(tail[5]) << 8U);
    return zero_ino == 0U && rec_len == kExt4DirTailSize && tail[6] == 0U &&
           tail[7] == kExt4DirTailFt;
}

inline void write_dir_tail_csum(uint32_t seed, uint32_t dir_ino, uint32_t dir_gen, uint8_t* block,
                                size_t block_size) noexcept {
    if (block_size < kExt4DirTailSize) {
        return;
    }
    uint8_t* tail = block + (block_size - kExt4DirTailSize);
    write_le32(tail, 0U);
    write_le16(tail + 4U, static_cast<uint16_t>(kExt4DirTailSize));
    tail[6] = 0U;
    tail[7] = kExt4DirTailFt;

    uint8_t le_ino[4]{};
    uint8_t le_gen[4]{};
    write_le32(le_ino, dir_ino);
    write_le32(le_gen, dir_gen);
    uint32_t crc = crc32c_raw(seed, le_ino, sizeof(le_ino));
    crc = crc32c_raw(crc, le_gen, sizeof(le_gen));
    crc = crc32c_raw(crc, block, block_size - kExt4DirTailSize);
    write_le32(tail + 8U, crc);
}

} // namespace Kernel::FS::Ext4Csum
