// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/block_device.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/ext2/ext2.hpp"
#include "fs/procfs/procfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/sysfs/sysfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "fs/vfat/vfat.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "uapi/fs.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <vector>

namespace {

class MemBlockDevice final : public Kernel::Drivers::Block::BlockDevice {
  public:
    explicit MemBlockDevice(size_t total_bytes) : m_storage(total_bytes, 0U) {}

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

void format_ext2_1k(MemBlockDevice& dev) {
    constexpr uint32_t kBlockSize = 1024U;
    constexpr uint32_t kTotalBlocks = 1024U;
    constexpr uint32_t kTotalInodes = 128U;
    uint8_t* const img = dev.raw_data();
    std::memset(img, 0, static_cast<size_t>(kTotalBlocks) * kBlockSize);

    Kernel::FS::Ext2Superblock sb{};
    sb.s_inodes_count = kTotalInodes;
    sb.s_blocks_count = kTotalBlocks;
    sb.s_free_blocks_count = kTotalBlocks - 22U;
    sb.s_free_inodes_count = kTotalInodes - 10U;
    sb.s_first_data_block = 1U;
    sb.s_log_block_size = 0U;
    sb.s_log_frag_size = 0U;
    sb.s_blocks_per_group = kTotalBlocks;
    sb.s_frags_per_group = kTotalBlocks;
    sb.s_inodes_per_group = kTotalInodes;
    sb.s_magic = Kernel::FS::kExt2SuperMagic;
    sb.s_state = 1U;
    sb.s_rev_level = 1U;
    sb.s_first_ino = 11U;
    sb.s_inode_size = 128U;
    sb.s_feature_incompat = Kernel::FS::kExt2FeatIncompatFiletype;
    std::memcpy(img + 1024U, &sb, sizeof(sb));

    Kernel::FS::Ext2BlockGroupDesc bgd{};
    bgd.bg_block_bitmap = 3U;
    bgd.bg_inode_bitmap = 4U;
    bgd.bg_inode_table = 5U;
    bgd.bg_free_blocks_count = static_cast<uint16_t>(sb.s_free_blocks_count);
    bgd.bg_free_inodes_count = static_cast<uint16_t>(sb.s_free_inodes_count);
    bgd.bg_used_dirs_count = 1U;
    std::memcpy(img + 2048U, &bgd, sizeof(bgd));

    uint8_t* const blk_bm = img + (size_t{3U} * kBlockSize);
    for (uint32_t b = 0U; b < 21U; ++b) {
        blk_bm[b / 8U] |= static_cast<uint8_t>(1U << (b % 8U));
    }
    uint8_t* const ino_bm = img + (size_t{4U} * kBlockSize);
    for (uint32_t i = 0U; i < 10U; ++i) {
        ino_bm[i / 8U] |= static_cast<uint8_t>(1U << (i % 8U));
    }

    Kernel::FS::Ext2DiskInode root{};
    root.i_mode = static_cast<uint16_t>(Kernel::FS::kModeDir | 0755U);
    root.i_size = kBlockSize;
    root.i_links_count = 2U;
    root.i_blocks = 2U;
    root.i_block[0] = 21U;
    std::memcpy(img + (size_t{5U} * kBlockSize) + 128U, &root, sizeof(root));

    uint8_t* const rdir = img + (size_t{21U} * kBlockSize);
    const Kernel::FS::Ext2DirEntry2 dot{2U, 12U, 1U, Kernel::FS::kExt2FtDir};
    std::memcpy(rdir, &dot, sizeof(dot));
    rdir[sizeof(dot)] = '.';
    const Kernel::FS::Ext2DirEntry2 dotdot{2U, static_cast<uint16_t>(kBlockSize - 12U), 2U,
                                           Kernel::FS::kExt2FtDir};
    std::memcpy(rdir + 12U, &dotdot, sizeof(dotdot));
    rdir[12U + sizeof(dotdot)] = '.';
    rdir[12U + sizeof(dotdot) + 1U] = '.';
}

void format_ext4_4k(MemBlockDevice& dev) {
    constexpr uint32_t kBlockSize = 4096U;
    constexpr uint32_t kTotalBlocks = 1024U;
    constexpr uint32_t kTotalInodes = 128U;
    constexpr uint16_t kInodeSize = 256U;
    uint8_t* const img = dev.raw_data();
    std::memset(img, 0, static_cast<size_t>(kTotalBlocks) * kBlockSize);

    Kernel::FS::Ext2Superblock sb{};
    sb.s_inodes_count = kTotalInodes;
    sb.s_blocks_count = kTotalBlocks;
    sb.s_free_blocks_count = kTotalBlocks - 13U;
    sb.s_free_inodes_count = kTotalInodes - 10U;
    sb.s_first_data_block = 0U;
    sb.s_log_block_size = 2U;
    sb.s_log_frag_size = 2U;
    sb.s_blocks_per_group = kTotalBlocks;
    sb.s_frags_per_group = kTotalBlocks;
    sb.s_inodes_per_group = kTotalInodes;
    sb.s_magic = Kernel::FS::kExt2SuperMagic;
    sb.s_state = 1U;
    sb.s_rev_level = 1U;
    sb.s_first_ino = 11U;
    sb.s_inode_size = kInodeSize;
    sb.s_desc_size = 64U;
    sb.s_want_extra_isize = 32U;
    sb.s_min_extra_isize = 32U;
    sb.s_feature_incompat =
        Kernel::FS::kExt2FeatIncompatFiletype | Kernel::FS::kExt4FeatIncompatExtents |
        Kernel::FS::kExt4FeatIncompat64Bit | Kernel::FS::kExt4FeatIncompatFlexBg;
    sb.s_feature_ro_compat =
        Kernel::FS::kExt2FeatRoCompatSparseSuper | Kernel::FS::kExt2FeatRoCompatLargeFile |
        Kernel::FS::kExt4FeatRoCompatHugeFile | Kernel::FS::kExt4FeatRoCompatExtraIsize;
    std::memcpy(img + Kernel::FS::kExt2SuperblockOffset, &sb, sizeof(sb));

    Kernel::FS::Ext4BlockGroupDesc bgd{};
    bgd.bg_block_bitmap_lo = 2U;
    bgd.bg_inode_bitmap_lo = 3U;
    bgd.bg_inode_table_lo = 4U;
    bgd.bg_free_blocks_count_lo = static_cast<uint16_t>(sb.s_free_blocks_count);
    bgd.bg_free_inodes_count_lo = static_cast<uint16_t>(sb.s_free_inodes_count);
    bgd.bg_used_dirs_count_lo = 1U;
    std::memcpy(img + kBlockSize, &bgd, sizeof(bgd));

    uint8_t* const blk_bm = img + (size_t{2U} * kBlockSize);
    for (uint32_t b = 0U; b < 13U; ++b) {
        blk_bm[b / 8U] |= static_cast<uint8_t>(1U << (b % 8U));
    }
    uint8_t* const ino_bm = img + (size_t{3U} * kBlockSize);
    for (uint32_t i = 0U; i < 10U; ++i) {
        ino_bm[i / 8U] |= static_cast<uint8_t>(1U << (i % 8U));
    }

    Kernel::FS::Ext2DiskInode root{};
    root.i_mode = static_cast<uint16_t>(Kernel::FS::kModeDir | 0755U);
    root.i_size = kBlockSize;
    root.i_links_count = 2U;
    root.i_blocks = kBlockSize / 512U;
    root.i_flags = Kernel::FS::kExt4ExtentsFl;
    const Kernel::FS::Ext4ExtentHeader eh{Kernel::FS::kExt4ExtentMagic, 1U, 4U, 0U, 0U};
    const Kernel::FS::Ext4Extent ee{0U, 1U, 0U, 12U};
    std::memcpy(root.i_block, &eh, sizeof(eh));
    std::memcpy(reinterpret_cast<uint8_t*>(root.i_block) + sizeof(eh), &ee, sizeof(ee));
    std::memcpy(img + (size_t{4U} * kBlockSize) + kInodeSize, &root, sizeof(root));

    uint8_t* const rdir = img + (size_t{12U} * kBlockSize);
    const Kernel::FS::Ext2DirEntry2 dot{2U, 12U, 1U, Kernel::FS::kExt2FtDir};
    std::memcpy(rdir, &dot, sizeof(dot));
    rdir[sizeof(dot)] = '.';
    const Kernel::FS::Ext2DirEntry2 dotdot{2U, static_cast<uint16_t>(kBlockSize - 12U), 2U,
                                           Kernel::FS::kExt2FtDir};
    std::memcpy(rdir + 12U, &dotdot, sizeof(dotdot));
    rdir[12U + sizeof(dotdot)] = '.';
    rdir[12U + sizeof(dotdot) + 1U] = '.';
}

void format_fat32(MemBlockDevice& dev, uint32_t total_sectors) {
    uint8_t* const img = dev.raw_data();
    std::memset(img, 0, static_cast<size_t>(total_sectors) * 512U);

    Kernel::FS::Fat32Bpb bpb{};
    bpb.jmp_boot[0] = 0xEBU;
    bpb.jmp_boot[1] = 0x58U;
    bpb.jmp_boot[2] = 0x90U;
    std::memcpy(bpb.oem_name, "MILO_FAT", 8U);
    bpb.bytes_per_sec = 512U;
    bpb.sec_per_clus = 1U;
    bpb.rsvd_sec_cnt = 32U;
    bpb.num_fats = 2U;
    bpb.media = 0xF8U;
    bpb.tot_sec32 = total_sectors;
    bpb.fat_sz32 = 16U;
    bpb.root_clus = 2U;
    bpb.fs_info = 1U;
    bpb.bk_boot_sec = 6U;
    bpb.boot_sig = 0x29U;
    bpb.vol_id = 0x12345678U;
    std::memcpy(bpb.vol_lab, "NO NAME    ", 11U);
    std::memcpy(bpb.fil_sys_type, "FAT32   ", 8U);
    bpb.trail_sig = 0xAA55U;
    std::memcpy(img, &bpb, sizeof(bpb));

    auto write_fat_entry = [&](uint32_t fat_sec, uint32_t clus, uint32_t val) {
        std::memcpy(img + (static_cast<size_t>(fat_sec) * 512U) + (static_cast<size_t>(clus) * 4U),
                    &val, sizeof(val));
    };
    write_fat_entry(32U, 0U, 0x0FFFFFF8U);
    write_fat_entry(32U, 1U, 0x0FFFFFFFU);
    write_fat_entry(32U, 2U, 0x0FFFFFFFU);
    write_fat_entry(32U + 16U, 0U, 0x0FFFFFF8U);
    write_fat_entry(32U + 16U, 1U, 0x0FFFFFFFU);
    write_fat_entry(32U + 16U, 2U, 0x0FFFFFFFU);
}

void verify_rw_fs_parity(Kernel::FS::StringView mount_dir, bool check_enospc_unlink_ro) {
    char work_dir[128]{};
    char file_path[128]{};
    char sub_path[128]{};
    char nested_path[128]{};
    auto make_path = [&](char* dst, size_t cap, const char* suffix) {
        std::memset(dst, 0, cap);
        const size_t mlen = mount_dir.size();
        std::memcpy(dst, mount_dir.data(), mlen);
        std::memcpy(dst + mlen, suffix, std::strlen(suffix) + 1U);
    };

    make_path(work_dir, sizeof(work_dir), "/work");
    make_path(file_path, sizeof(file_path), "/work/parity.txt");
    make_path(sub_path, sizeof(sub_path), "/work/subdir");
    make_path(nested_path, sizeof(nested_path), "/work/parity.txt/child");

    REQUIRE(Kernel::FS::vfs_mkdir(work_dir, 0755U) == Kernel::FS::kOk);

    Kernel::FS::File* f = nullptr;
    // ENOENT on missing file
    CHECK(Kernel::FS::vfs_open(file_path, Kernel::FS::kOpenReadOnly, 0U, &f) ==
          Kernel::FS::kEnoent);
    CHECK(Kernel::FS::vfs_unlink(file_path) == Kernel::FS::kEnoent);
    CHECK(Kernel::FS::vfs_rmdir(sub_path) == Kernel::FS::kEnoent);

    // Create + write + fsync + ftruncate
    REQUIRE(Kernel::FS::vfs_open(file_path,
                                 Kernel::FS::kOpenCreate | Kernel::FS::kOpenExcl |
                                     Kernel::FS::kOpenReadWrite,
                                 0644U, &f) == Kernel::FS::kOk);
    const char data[] = "hello-abi-parity";
    REQUIRE(Kernel::FS::vfs_write(f, data, sizeof(data) - 1U) == sizeof(data) - 1U);
    if (f->get_f_ops()->fsync != nullptr) {
        CHECK(f->get_f_ops()->fsync(f, 0) == Kernel::FS::kOk);
    }
    REQUIRE(f->get_inode()->get_i_ops()->truncate(f->get_inode(), 5U) == Kernel::FS::kOk);
    CHECK(f->get_inode()->get_size() == 5U);
    CHECK(Kernel::FS::vfs_readdir(f, nullptr) != Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    // EEXIST on O_CREAT | O_EXCL
    CHECK(Kernel::FS::vfs_open(file_path,
                               Kernel::FS::kOpenCreate | Kernel::FS::kOpenExcl |
                                   Kernel::FS::kOpenReadWrite,
                               0644U, &f) == Kernel::FS::kEexist);

    // ENOTDIR on traversing regular file
    CHECK(Kernel::FS::vfs_open(nested_path, Kernel::FS::kOpenReadOnly, 0U, &f) ==
          Kernel::FS::kEnotdir);

    // mkdir + EEXIST + EISDIR checks
    REQUIRE(Kernel::FS::vfs_mkdir(sub_path, 0755U) == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_mkdir(sub_path, 0755U) == Kernel::FS::kEexist);
    CHECK(Kernel::FS::vfs_open(sub_path, Kernel::FS::kOpenWriteOnly, 0U, &f) ==
          Kernel::FS::kEisdir);
    CHECK(Kernel::FS::vfs_unlink(sub_path) == Kernel::FS::kEisdir);

    // readdir on work_dir finds both entries
    REQUIRE(Kernel::FS::vfs_open(work_dir, Kernel::FS::kOpenReadOnly | Kernel::FS::kOpenDirectory,
                                 0U, &f) == Kernel::FS::kOk);
    size_t entries = 0U;
    Kernel::FS::DirEntryInfo dent{};
    while (Kernel::FS::vfs_readdir(f, &dent) == Kernel::FS::kOk) {
        ++entries;
    }
    CHECK(entries >= 2U);
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    if (check_enospc_unlink_ro) {
        REQUIRE(Kernel::FS::vfs_unlink(file_path) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_rmdir(sub_path) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_rmdir(work_dir) == Kernel::FS::kOk);
    }
}

void reset_all_fs() {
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

    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::tmpfs_reset();
    Kernel::FS::devfs_reset();
    Kernel::FS::ext2_reset();
    Kernel::FS::vfat_reset();
}

} // namespace

TEST_CASE("VFS errno parity across rootfs, tmpfs, devfs, procfs, sysfs, ext2, ext4, and vfat",
          "[fs][abi]") {
    SECTION("rootfs, procfs, and sysfs read-only and statfs parity") {
        reset_all_fs();
        REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
        Kernel::FS::File* f = nullptr;
        CHECK(Kernel::FS::vfs_open("/ro_test", Kernel::FS::kOpenCreate | Kernel::FS::kOpenWriteOnly,
                                   0644U, &f) == Kernel::FS::kErofs);

        reset_all_fs();
        Kernel::FS::Superblock* root_sb = nullptr;
        REQUIRE(Kernel::FS::tmpfs_create_sb(&root_sb) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mount("/", root_sb) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mkdir("/proc", 0755U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mkdir("/sys", 0755U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::procfs_init_and_mount() == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::sysfs_init_and_mount() == Kernel::FS::kOk);

        CHECK(Kernel::FS::vfs_open("/proc/uptime", Kernel::FS::kOpenWriteOnly, 0U, &f) ==
              Kernel::FS::kErofs);
        CHECK(Kernel::FS::vfs_mkdir("/sys/class/foo", 0755U) == Kernel::FS::kErofs);
        CHECK(Kernel::FS::vfs_open("/proc/nonexistent", Kernel::FS::kOpenReadOnly, 0U, &f) ==
              Kernel::FS::kEnoent);

        Kernel::FS::Dentry* d = nullptr;
        Kernel::FS::VfsStatfs sfs{};
        REQUIRE(Kernel::FS::vfs_namei("/proc", nullptr, &d) == Kernel::FS::kOk);
        REQUIRE(d->get_inode()->get_sb()->get_ops()->statfs(d->get_inode()->get_sb(), &sfs) ==
                Kernel::FS::kOk);
        CHECK(sfs.f_type == 0x9FA0);
        d->release();

        REQUIRE(Kernel::FS::vfs_namei("/sys", nullptr, &d) == Kernel::FS::kOk);
        REQUIRE(d->get_inode()->get_sb()->get_ops()->statfs(d->get_inode()->get_sb(), &sfs) ==
                Kernel::FS::kOk);
        CHECK(sfs.f_type == 0x62656572);
        d->release();
    }

    SECTION("tmpfs, devfs, ext2, ext4, and vfat read-write errno parity") {
        reset_all_fs();
        REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk);

        Kernel::FS::Dentry* d = nullptr;
        Kernel::FS::VfsStatfs sfs{};
        REQUIRE(Kernel::FS::vfs_namei("/tmp", nullptr, &d) == Kernel::FS::kOk);
        REQUIRE(d->get_inode()->get_sb()->get_ops()->statfs(d->get_inode()->get_sb(), &sfs) ==
                Kernel::FS::kOk);
        CHECK(sfs.f_type == Kernel::UAPI::TMPFS_MAGIC);
        d->release();

        // tmpfs RW parity
        verify_rw_fs_parity("/tmp", true);

        // ext2 RW parity
        MemBlockDevice ext2_dev(size_t{1024U} * 1024U);
        format_ext2_1k(ext2_dev);
        Kernel::FS::Superblock* ext2_sb = nullptr;
        REQUIRE(Kernel::FS::ext2_mount(&ext2_dev, "/mnt/disk", &ext2_sb) == Kernel::FS::kOk);
        verify_rw_fs_parity("/mnt/disk", true);
        REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", ext2_sb) == Kernel::FS::kOk);

        // ext4 RW parity + MS_RDONLY EROFS
        MemBlockDevice ext4_dev(size_t{4U} * 1024U * 1024U);
        format_ext4_4k(ext4_dev);
        Kernel::FS::Superblock* ext4_sb = nullptr;
        REQUIRE(Kernel::FS::ext4_mount(&ext4_dev, "/mnt/disk", &ext4_sb) == Kernel::FS::kOk);
        verify_rw_fs_parity("/mnt/disk", true);
        REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", ext4_sb) == Kernel::FS::kOk);

        // vfat RW parity
        MemBlockDevice vfat_dev(size_t{128U} * 512U);
        format_fat32(vfat_dev, 128U);
        Kernel::FS::Superblock* vfat_sb = nullptr;
        REQUIRE(Kernel::FS::vfat_mount(&vfat_dev, "/mnt/disk", &vfat_sb) == Kernel::FS::kOk);
        verify_rw_fs_parity("/mnt/disk", true);
        REQUIRE(Kernel::FS::vfs_umount("/mnt/disk") == Kernel::FS::kOk);
        Kernel::FS::vfs_free_superblock(vfat_sb);

        // Verify MS_RDONLY blocks writes with EROFS on ext4
        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::ext4_mount(&ext4_dev, "/mnt/disk", &ext4_sb, Kernel::UAPI::MS_RDONLY) ==
                Kernel::FS::kOk);
        CHECK(Kernel::FS::vfs_open("/mnt/disk/ro_fail.txt",
                                   Kernel::FS::kOpenCreate | Kernel::FS::kOpenWriteOnly, 0644U,
                                   &f) == Kernel::FS::kErofs);
        REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", ext4_sb) == Kernel::FS::kOk);
    }
}
