// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/block_device.hpp"
#include "fs/Vfs.hpp"
#include "fs/ext2/ext2.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "uapi/fs.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <vector>

namespace {

class RamBlockDevice final : public Kernel::Drivers::Block::BlockDevice {
  public:
    explicit RamBlockDevice(size_t total_bytes) : m_storage(total_bytes, 0U) {}

    [[nodiscard]] size_t sector_size() const noexcept override { return 512U; }
    [[nodiscard]] uint64_t sector_count() const noexcept override {
        return m_storage.size() / 512U;
    }

    [[nodiscard]] int read_sectors(uint64_t lba, size_t count, void* dst) noexcept override {
        const size_t off = static_cast<size_t>(lba) * 512U;
        const size_t len = count * 512U;
        if (dst == nullptr || off + len > m_storage.size()) {
            return -22;
        }
        std::memcpy(dst, m_storage.data() + off, len);
        return 0;
    }

    [[nodiscard]] int write_sectors(uint64_t lba, size_t count, const void* src) noexcept override {
        const size_t off = static_cast<size_t>(lba) * 512U;
        const size_t len = count * 512U;
        if (src == nullptr || off + len > m_storage.size()) {
            return -22;
        }
        std::memcpy(m_storage.data() + off, src, len);
        return 0;
    }

    [[nodiscard]] uint8_t* raw_data() noexcept { return m_storage.data(); }

  private:
    std::vector<uint8_t> m_storage;
};

// Formats a 4 MiB (1024 x 4 KiB blocks) single-group ext4 image with:
// extents, filetype, 64bit (64B BGD), flex_bg, huge_file, extra_isize (256B inodes).
void format_ext4_4k(RamBlockDevice& dev) {
    constexpr uint32_t kBlockSize = 4096U;
    constexpr uint32_t kTotalBlocks = 1024U;
    constexpr uint32_t kTotalInodes = 128U;
    constexpr uint16_t kInodeSize = 256U;
    constexpr uint16_t kDescSize = 64U;
    constexpr uint32_t kBlockBitmapBlk = 2U;
    constexpr uint32_t kInodeBitmapBlk = 3U;
    constexpr uint32_t kInodeTableBlk = 4U;
    constexpr uint32_t kRootDirBlk = 12U;
    constexpr uint32_t kUsedBlocks = 13U; // 0..12

    uint8_t* const img = dev.raw_data();
    std::memset(img, 0, static_cast<size_t>(kTotalBlocks) * kBlockSize);

    Kernel::FS::Ext2Superblock sb{};
    sb.s_inodes_count = kTotalInodes;
    sb.s_blocks_count = kTotalBlocks;
    sb.s_free_blocks_count = kTotalBlocks - kUsedBlocks;
    sb.s_free_inodes_count = kTotalInodes - 10U;
    sb.s_first_data_block = 0U;
    sb.s_log_block_size = 2U; // 4096 bytes
    sb.s_log_frag_size = 2U;
    sb.s_blocks_per_group = kTotalBlocks;
    sb.s_frags_per_group = kTotalBlocks;
    sb.s_inodes_per_group = kTotalInodes;
    sb.s_magic = Kernel::FS::kExt2SuperMagic;
    sb.s_state = 1U;
    sb.s_rev_level = 1U;
    sb.s_first_ino = 11U;
    sb.s_inode_size = kInodeSize;
    sb.s_desc_size = kDescSize;
    sb.s_want_extra_isize = 32U;
    sb.s_min_extra_isize = 32U;
    sb.s_feature_compat = Kernel::FS::kExt2FeatCompatExtAttr | Kernel::FS::kExt2FeatCompatDirIndex;
    sb.s_feature_incompat =
        Kernel::FS::kExt2FeatIncompatFiletype | Kernel::FS::kExt4FeatIncompatExtents |
        Kernel::FS::kExt4FeatIncompat64Bit | Kernel::FS::kExt4FeatIncompatFlexBg;
    sb.s_feature_ro_compat =
        Kernel::FS::kExt2FeatRoCompatSparseSuper | Kernel::FS::kExt2FeatRoCompatLargeFile |
        Kernel::FS::kExt4FeatRoCompatHugeFile | Kernel::FS::kExt4FeatRoCompatDirNlink |
        Kernel::FS::kExt4FeatRoCompatExtraIsize | Kernel::FS::kExt4FeatRoCompatMetadataCsum;
    std::memcpy(img + Kernel::FS::kExt2SuperblockOffset, &sb, sizeof(sb));

    Kernel::FS::Ext4BlockGroupDesc bgd{};
    bgd.bg_block_bitmap_lo = kBlockBitmapBlk;
    bgd.bg_inode_bitmap_lo = kInodeBitmapBlk;
    bgd.bg_inode_table_lo = kInodeTableBlk;
    bgd.bg_free_blocks_count_lo = static_cast<uint16_t>(sb.s_free_blocks_count);
    bgd.bg_free_inodes_count_lo = static_cast<uint16_t>(sb.s_free_inodes_count);
    bgd.bg_used_dirs_count_lo = 1U;
    std::memcpy(img + kBlockSize, &bgd, sizeof(bgd));

    // Mark blocks 0..12 used
    uint8_t* const blk_bm = img + (static_cast<size_t>(kBlockBitmapBlk) * kBlockSize);
    for (uint32_t b = 0U; b < kUsedBlocks; ++b) {
        blk_bm[b / 8U] |= static_cast<uint8_t>(1U << (b % 8U));
    }

    // Mark inodes 1..10 used
    uint8_t* const ino_bm = img + (static_cast<size_t>(kInodeBitmapBlk) * kBlockSize);
    for (uint32_t i = 0U; i < 10U; ++i) {
        ino_bm[i / 8U] |= static_cast<uint8_t>(1U << (i % 8U));
    }

    // Root inode (#2) using extents
    Kernel::FS::Ext2DiskInode root{};
    root.i_mode = static_cast<uint16_t>(Kernel::FS::kModeDir | 0755U);
    root.i_size = kBlockSize;
    root.i_links_count = 2U;
    root.i_blocks = kBlockSize / 512U;
    root.i_flags = Kernel::FS::kExt4ExtentsFl;
    const Kernel::FS::Ext4ExtentHeader eh{
        .eh_magic = Kernel::FS::kExt4ExtentMagic,
        .eh_entries = 1U,
        .eh_max = 4U,
        .eh_depth = 0U,
        .eh_generation = 0U,
    };
    const Kernel::FS::Ext4Extent ee{
        .ee_block = 0U,
        .ee_len = 1U,
        .ee_start_hi = 0U,
        .ee_start_lo = kRootDirBlk,
    };
    std::memcpy(root.i_block, &eh, sizeof(eh));
    std::memcpy(reinterpret_cast<uint8_t*>(root.i_block) + sizeof(eh), &ee, sizeof(ee));

    const size_t root_off =
        (static_cast<size_t>(kInodeTableBlk) * kBlockSize) + kInodeSize; // index 1 == ino 2
    std::memcpy(img + root_off, &root, sizeof(root));
    const uint16_t extra_sz = 32U;
    std::memcpy(img + root_off + 128U, &extra_sz, sizeof(extra_sz));

    // Root directory block "." and ".."
    uint8_t* const root_dir = img + (static_cast<size_t>(kRootDirBlk) * kBlockSize);
    const Kernel::FS::Ext2DirEntry2 dot{
        .inode = Kernel::FS::kExt2RootIno,
        .rec_len = 12U,
        .name_len = 1U,
        .file_type = Kernel::FS::kExt2FtDir,
    };
    std::memcpy(root_dir, &dot, sizeof(dot));
    root_dir[sizeof(dot)] = '.';

    const Kernel::FS::Ext2DirEntry2 dotdot{
        .inode = Kernel::FS::kExt2RootIno,
        .rec_len = static_cast<uint16_t>(kBlockSize - 12U),
        .name_len = 2U,
        .file_type = Kernel::FS::kExt2FtDir,
    };
    std::memcpy(root_dir + 12U, &dotdot, sizeof(dotdot));
    root_dir[12U + sizeof(dotdot)] = '.';
    root_dir[12U + sizeof(dotdot) + 1U] = '.';
}

void init_vfs_with_mnt() {
    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::ext2_reset();
    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
}

} // namespace

TEST_CASE("ext4 mounts 4KiB 64bit extent image, splits extent tree, and persists across remount",
          "[ext4]") {
    init_vfs_with_mnt();
    RamBlockDevice dev(size_t{4U} * 1024U * 1024U);
    format_ext4_4k(dev);

    Kernel::FS::Superblock* sb = nullptr;
    REQUIRE(Kernel::FS::ext4_mount(&dev, "/mnt/disk", &sb) == Kernel::FS::kOk);
    REQUIRE(sb != nullptr);
    CHECK(Kernel::FS::StringView(sb->get_fs_type()) == "ext4");

    Kernel::FS::VfsStatfs sfs{};
    REQUIRE(sb->get_ops()->statfs(sb, &sfs) == Kernel::FS::kOk);
    CHECK(sfs.f_bsize == 4096);
    CHECK(sfs.f_blocks == 1024U);

    // Create a sparse/fragmented file with 6 non-contiguous logical blocks so the inline
    // 4-extent root overflows and splits into an external leaf block (depth 1).
    Kernel::FS::File* f = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/sparse.bin",
                                 Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                 &f) == Kernel::FS::kOk);
    const uint32_t offsets[6] = {0U, 2U * 4096U, 4U * 4096U, 6U * 4096U, 8U * 4096U, 10U * 4096U};
    for (uint32_t i = 0U; i < 6U; ++i) {
        uint8_t pattern[16]{};
        std::memset(pattern, static_cast<int>('A' + i), sizeof(pattern));
        REQUIRE(Kernel::FS::vfs_lseek(f, offsets[i], Kernel::FS::SeekWhence::kSet) ==
                static_cast<int64_t>(offsets[i]));
        REQUIRE(Kernel::FS::vfs_write(f, pattern, sizeof(pattern)) == sizeof(pattern));
    }
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    // Also test mkdir + file + readdir + truncate
    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/disk/sub", 0755U) == Kernel::FS::kOk);
    Kernel::FS::File* f2 = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/sub/hello.txt",
                                 Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                 &f2) == Kernel::FS::kOk);
    const char msg[] = "ext4-extent-ok";
    REQUIRE(Kernel::FS::vfs_write(f2, msg, sizeof(msg) - 1U) == sizeof(msg) - 1U);
    REQUIRE(Kernel::FS::vfs_close(f2) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", sb) == Kernel::FS::kOk);
    sb = nullptr;

    // Remount and verify persistence
    REQUIRE(Kernel::FS::ext4_mount(&dev, "/mnt/disk", &sb) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/sparse.bin", Kernel::FS::kOpenReadOnly, 0U, &f) ==
            Kernel::FS::kOk);
    for (uint32_t i = 0U; i < 6U; ++i) {
        uint8_t got[16]{};
        REQUIRE(Kernel::FS::vfs_lseek(f, offsets[i], Kernel::FS::SeekWhence::kSet) ==
                static_cast<int64_t>(offsets[i]));
        REQUIRE(Kernel::FS::vfs_read(f, got, sizeof(got)) == sizeof(got));
        for (uint8_t b : got) {
            CHECK(b == static_cast<uint8_t>('A' + i));
        }
    }
    // Check hole returns zeroes
    uint8_t hole[16]{};
    std::memset(hole, 0xFF, sizeof(hole));
    REQUIRE(Kernel::FS::vfs_lseek(f, 4096U, Kernel::FS::SeekWhence::kSet) == 4096);
    REQUIRE(Kernel::FS::vfs_read(f, hole, sizeof(hole)) == sizeof(hole));
    for (uint8_t b : hole) {
        CHECK(b == 0U);
    }
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    // Truncate sparse.bin down to 1 block and verify
    Kernel::FS::Dentry* d_sparse = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/mnt/disk/sparse.bin", nullptr, &d_sparse) == Kernel::FS::kOk);
    REQUIRE(d_sparse != nullptr);
    REQUIRE(d_sparse->get_inode()->get_i_ops()->truncate(d_sparse->get_inode(), 4096U) ==
            Kernel::FS::kOk);
    CHECK(d_sparse->get_inode()->get_size() == 4096U);
    d_sparse->release();

    // Verify subdirectory and readdir
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/sub/hello.txt", Kernel::FS::kOpenReadOnly, 0U, &f2) ==
            Kernel::FS::kOk);
    char rbuf[32]{};
    REQUIRE(Kernel::FS::vfs_read(f2, rbuf, sizeof(rbuf)) == sizeof(msg) - 1U);
    CHECK(Kernel::FS::StringView(rbuf, sizeof(msg) - 1U) == "ext4-extent-ok");
    REQUIRE(Kernel::FS::vfs_close(f2) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", sb) == Kernel::FS::kOk);
}

TEST_CASE("ext4 refuses unsupported incompat and ro_compat feature flags cleanly", "[ext4]") {
    init_vfs_with_mnt();
    RamBlockDevice dev(size_t{4U} * 1024U * 1024U);
    format_ext4_4k(dev);

    Kernel::FS::Ext2Superblock sb{};
    std::memcpy(&sb, dev.raw_data() + Kernel::FS::kExt2SuperblockOffset, sizeof(sb));

    // Unsupported incompat flag -> -EOPNOTSUPP
    sb.s_feature_incompat |= Kernel::FS::kExt4FeatIncompatEncrypt;
    std::memcpy(dev.raw_data() + Kernel::FS::kExt2SuperblockOffset, &sb, sizeof(sb));
    Kernel::FS::Superblock* mounted = nullptr;
    CHECK(Kernel::FS::ext4_mount(&dev, "/mnt/disk", &mounted) == Kernel::FS::kEopnotsupp);

    // Unsupported ro_compat flag (e.g., quota 0x0100): rw fails with -EROFS, ro succeeds
    format_ext4_4k(dev);
    std::memcpy(&sb, dev.raw_data() + Kernel::FS::kExt2SuperblockOffset, sizeof(sb));
    sb.s_feature_ro_compat |= 0x0100U;
    std::memcpy(dev.raw_data() + Kernel::FS::kExt2SuperblockOffset, &sb, sizeof(sb));
    CHECK(Kernel::FS::ext4_mount(&dev, "/mnt/disk", &mounted, 0U) == Kernel::FS::kErofs);
    REQUIRE(Kernel::FS::ext4_mount(&dev, "/mnt/disk", &mounted, Kernel::UAPI::MS_RDONLY) ==
            Kernel::FS::kOk);
    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", mounted) == Kernel::FS::kOk);
}
