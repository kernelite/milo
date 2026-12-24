// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/ext2/ext4_csum.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS::Ext4Csum;

} // namespace

TEST_CASE("ext4_csum: CRC32C Castagnoli matches standard RFC 3720 check value", "[fs][ext4]") {
    const uint8_t msg[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    const uint32_t standard_crc32c = crc32c_raw(0xFFFFFFFFU, msg, sizeof(msg)) ^ 0xFFFFFFFFU;
    CHECK(standard_crc32c == 0xE3069283U);
}

TEST_CASE("ext4_csum: superblock, group descriptor, bitmap, inode, extent, and dir tail checksums",
          "[fs][ext4]") {
    const uint8_t uuid[16] = {0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U,
                              0x99U, 0xAAU, 0xBBU, 0xCCU, 0xDDU, 0xEEU, 0xFFU, 0x00U};
    const uint32_t seed = csum_seed(uuid);

    // Superblock checksum depends on bytes [0, 0x3FC) and ignores s_checksum field itself.
    std::array<uint8_t, 1024> sb{};
    sb[0x10] = 0x55U;
    const uint32_t c1 = superblock_csum(sb.data());
    write_le32(sb.data() + kExt4SuperblockCsumOff, 0xDEADBEEFU);
    CHECK(superblock_csum(sb.data()) == c1);
    sb[0x10] = 0x56U;
    CHECK(superblock_csum(sb.data()) != c1);

    // Group descriptor checksum ignores bg_checksum at offset 0x1E (2 bytes) for 32- and 64-byte
    // descriptors.
    std::array<uint8_t, 64> desc{};
    desc[0] = 0x12U;
    desc[40] = 0x34U;
    const uint16_t gd1 = group_desc_csum(seed, 0U, desc.data(), desc.size());
    write_le16(desc.data() + kExt4GroupDescCsumOff, 0xFFFFU);
    CHECK(group_desc_csum(seed, 0U, desc.data(), desc.size()) == gd1);
    CHECK(group_desc_csum(seed, 1U, desc.data(), desc.size()) != gd1);

    // Bitmap checksum sensitivity.
    std::array<uint8_t, 16> bm{};
    const uint32_t bm1 = bitmap_csum(seed, bm.data(), bm.size());
    bm[0] = 0x01U;
    CHECK(bitmap_csum(seed, bm.data(), bm.size()) != bm1);

    // Inode checksum is idempotent when re-applied and sensitive to i_generation.
    std::array<uint8_t, 256> ino{};
    write_le32(ino.data() + kExt4InodeGenOff, 7U);
    apply_inode_csum(seed, 12U, ino.data(), ino.size());
    const uint16_t lo1 =
        static_cast<uint16_t>(ino[kExt4InodeCsumLoOff] | (ino[kExt4InodeCsumLoOff + 1U] << 8U));
    const uint16_t hi1 =
        static_cast<uint16_t>(ino[kExt4InodeCsumHiOff] | (ino[kExt4InodeCsumHiOff + 1U] << 8U));
    apply_inode_csum(seed, 12U, ino.data(), ino.size());
    CHECK(static_cast<uint16_t>(ino[kExt4InodeCsumLoOff] | (ino[kExt4InodeCsumLoOff + 1U] << 8U)) ==
          lo1);
    CHECK(static_cast<uint16_t>(ino[kExt4InodeCsumHiOff] | (ino[kExt4InodeCsumHiOff + 1U] << 8U)) ==
          hi1);
    write_le32(ino.data() + kExt4InodeGenOff, 8U);
    apply_inode_csum(seed, 12U, ino.data(), ino.size());
    CHECK(static_cast<uint16_t>(ino[kExt4InodeCsumLoOff] | (ino[kExt4InodeCsumLoOff + 1U] << 8U)) !=
          lo1);

    // Extent block checksum sensitivity.
    std::array<uint8_t, 4096> ext_blk{};
    const uint32_t ex1 = extent_block_csum(seed, 12U, 7U, ext_blk.data(), 4U);
    ext_blk[12] = 0xAAU;
    CHECK(extent_block_csum(seed, 12U, 7U, ext_blk.data(), 4U) != ex1);

    // Directory block tail write & detection.
    std::array<uint8_t, 4096> dir_blk{};
    CHECK(!is_dir_tail(dir_blk.data(), dir_blk.size()));
    write_dir_tail_csum(seed, 2U, 0U, dir_blk.data(), dir_blk.size());
    CHECK(is_dir_tail(dir_blk.data(), dir_blk.size()));
}
