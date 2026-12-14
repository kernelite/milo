// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/block_device.hpp"
#include "fs/Vfs.hpp"
#include "fs/ext2/ext2.hpp"
#include "fs/rootfs/rootfs.hpp"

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

// Programmatically formats a 1 MiB (1024 x 1 KiB blocks) single-group ext2 image
void format_ext2_1k(RamBlockDevice& dev) {
    constexpr uint32_t kBlockSize = 1024U;
    constexpr size_t kBlockSizeSz = kBlockSize;
    constexpr uint32_t kTotalBlocks = 1024U;
    constexpr uint32_t kTotalInodes = 128U;
    constexpr uint32_t kBlockBitmapBlk = 3U;
    constexpr uint32_t kInodeBitmapBlk = 4U;
    constexpr uint32_t kInodeTableBlk = 5U;
    constexpr uint32_t kInodeTableBlocks = (kTotalInodes * 128U) / kBlockSize; // 16 blocks (5..20)
    constexpr uint32_t kRootDirBlk = kInodeTableBlk + kInodeTableBlocks;       // block 21
    constexpr uint32_t kUsedBlocks = kRootDirBlk; // blocks 1..21 used (first_data_block = 1)

    uint8_t* const img = dev.raw_data();
    std::memset(img, 0, static_cast<size_t>(kTotalBlocks) * kBlockSizeSz);

    // 1. Superblock at byte offset 1024 (block 1)
    Kernel::FS::Ext2Superblock ext2_sb{};
    ext2_sb.s_inodes_count = kTotalInodes;
    ext2_sb.s_blocks_count = kTotalBlocks;
    ext2_sb.s_free_blocks_count = kTotalBlocks - 1U - kUsedBlocks;
    ext2_sb.s_free_inodes_count = kTotalInodes - 10U; // inodes 1..10 reserved
    ext2_sb.s_first_data_block = 1U;
    ext2_sb.s_log_block_size = 0U; // 1024 bytes
    ext2_sb.s_log_frag_size = 0U;
    ext2_sb.s_blocks_per_group = kTotalBlocks;
    ext2_sb.s_frags_per_group = kTotalBlocks;
    ext2_sb.s_inodes_per_group = kTotalInodes;
    ext2_sb.s_magic = Kernel::FS::kExt2SuperMagic;
    ext2_sb.s_state = 1U;
    ext2_sb.s_rev_level = 1U;
    ext2_sb.s_first_ino = 11U;
    ext2_sb.s_inode_size = 128U;
    std::memcpy(img + 1024U, &ext2_sb, sizeof(ext2_sb));

    // 2. BGDT at block 2 (offset 2048)
    Kernel::FS::Ext2BlockGroupDesc bgd{};
    bgd.bg_block_bitmap = kBlockBitmapBlk;
    bgd.bg_inode_bitmap = kInodeBitmapBlk;
    bgd.bg_inode_table = kInodeTableBlk;
    bgd.bg_free_blocks_count = static_cast<uint16_t>(ext2_sb.s_free_blocks_count);
    bgd.bg_free_inodes_count = static_cast<uint16_t>(ext2_sb.s_free_inodes_count);
    bgd.bg_used_dirs_count = 1U;
    std::memcpy(img + (size_t{2U} * kBlockSizeSz), &bgd, sizeof(bgd));

    // 3. Block bitmap at block 3: mark blocks 1..21 as allocated (bits 0..20)
    uint8_t* const bmap = img + (static_cast<size_t>(kBlockBitmapBlk) * kBlockSizeSz);
    for (uint32_t bit = 0U; bit < kUsedBlocks; ++bit) {
        bmap[bit / 8U] |= static_cast<uint8_t>(1U << (bit % 8U));
    }

    // 4. Inode bitmap at block 4: mark reserved inodes 1..10 as allocated (bits 0..9)
    uint8_t* const imap = img + (static_cast<size_t>(kInodeBitmapBlk) * kBlockSizeSz);
    for (uint32_t bit = 0U; bit < 10U; ++bit) {
        imap[bit / 8U] |= static_cast<uint8_t>(1U << (bit % 8U));
    }

    // 5. Root inode (#2 -> index 1 in inode table)
    Kernel::FS::Ext2DiskInode root_ino{};
    root_ino.i_mode = static_cast<uint16_t>(Kernel::FS::kModeDir | 0755U);
    root_ino.i_size = kBlockSize;
    root_ino.i_links_count = 2U;
    root_ino.i_blocks = kBlockSize / 512U;
    root_ino.i_block[0] = kRootDirBlk;
    std::memcpy(img + (static_cast<size_t>(kInodeTableBlk) * kBlockSizeSz) +
                    sizeof(Kernel::FS::Ext2DiskInode),
                &root_ino, sizeof(root_ino));

    // 6. Root directory block ('.' and '..')
    uint8_t* const rdir = img + (static_cast<size_t>(kRootDirBlk) * kBlockSizeSz);
    Kernel::FS::Ext2DirEntry2 dot{
        .inode = Kernel::FS::kExt2RootIno,
        .rec_len = 12U,
        .name_len = 1U,
        .file_type = Kernel::FS::kExt2FtDir,
    };
    std::memcpy(rdir, &dot, sizeof(dot));
    rdir[sizeof(dot)] = '.';

    Kernel::FS::Ext2DirEntry2 dotdot{
        .inode = Kernel::FS::kExt2RootIno,
        .rec_len = static_cast<uint16_t>(kBlockSize - 12U),
        .name_len = 2U,
        .file_type = Kernel::FS::kExt2FtDir,
    };
    std::memcpy(rdir + 12U, &dotdot, sizeof(dotdot));
    rdir[12U + sizeof(dotdot)] = '.';
    rdir[12U + sizeof(dotdot) + 1U] = '.';
}

void setup_vfs_with_rootfs() {
    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::ext2_reset();
    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
}

constexpr size_t kTestDiskBytes = size_t{1024U} * size_t{1024U};

} // namespace

TEST_CASE("ext2 rejects invalid superblock magic", "[ext2]") {
    setup_vfs_with_rootfs();
    RamBlockDevice dev(kTestDiskBytes);

    Kernel::FS::Superblock* superblock = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &superblock) == Kernel::FS::kEinval);
    REQUIRE(superblock == nullptr);
}

TEST_CASE("ext2 multi-block write across direct-to-singly-indirect and remount persistence",
          "[ext2]") {
    setup_vfs_with_rootfs();
    RamBlockDevice dev(kTestDiskBytes);
    format_ext2_1k(dev);

    Kernel::FS::Superblock* superblock = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &superblock) == Kernel::FS::kOk);

    // Write 16 KiB (16 x 1 KiB blocks -> crosses 12-block direct boundary into singly indirect)
    constexpr size_t kPayloadSize = size_t{16U} * size_t{1024U};
    std::vector<uint8_t> tx_buf(kPayloadSize);
    for (size_t i = 0U; i < kPayloadSize; ++i) {
        tx_buf[i] = static_cast<uint8_t>((i * 13U) ^ 0x5AU);
    }

    Kernel::FS::File* file = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/big.bin",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenCreate, 0644U,
                                 &file) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_write(file, tx_buf.data(), tx_buf.size()) ==
            static_cast<int64_t>(tx_buf.size()));
    REQUIRE(Kernel::FS::vfs_close(file) == Kernel::FS::kOk);

    // Unmount and remount over the exact same RamBlockDevice buffer
    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", superblock) == Kernel::FS::kOk);
    superblock = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &superblock) == Kernel::FS::kOk);

    std::vector<uint8_t> rx_buf(kPayloadSize, 0U);
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/big.bin", Kernel::FS::kOpenReadOnly, 0U, &file) ==
            Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_read(file, rx_buf.data(), rx_buf.size()) ==
            static_cast<int64_t>(rx_buf.size()));
    REQUIRE(Kernel::FS::vfs_close(file) == Kernel::FS::kOk);
    REQUIRE(std::memcmp(tx_buf.data(), rx_buf.data(), kPayloadSize) == 0);

    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", superblock) == Kernel::FS::kOk);
}

TEST_CASE("ext2 mkdir, dirent insertion, rec_len coalescing on unlink, rename, and rmdir",
          "[ext2]") {
    setup_vfs_with_rootfs();
    RamBlockDevice dev(kTestDiskBytes);
    format_ext2_1k(dev);

    Kernel::FS::Superblock* superblock = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &superblock) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/disk/sub", 0755U) == Kernel::FS::kOk);

    Kernel::FS::File* file_a = nullptr;
    Kernel::FS::File* file_b = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/sub/a.txt",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenCreate, 0644U,
                                 &file_a) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_write(file_a, "hello", 5U) == 5);
    REQUIRE(Kernel::FS::vfs_close(file_a) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/sub/b.txt",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenCreate, 0644U,
                                 &file_b) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_write(file_b, "world", 5U) == 5);
    REQUIRE(Kernel::FS::vfs_close(file_b) == Kernel::FS::kOk);

    // Rename b.txt -> c.txt and unlink a.txt (coalesces rec_len with "..")
    REQUIRE(Kernel::FS::vfs_rename("/mnt/disk/sub/b.txt", "/mnt/disk/sub/c.txt") ==
            Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_unlink("/mnt/disk/sub/a.txt") == Kernel::FS::kOk);

    // Non-empty rmdir must fail with -ENOTEMPTY
    REQUIRE(Kernel::FS::vfs_rmdir("/mnt/disk/sub") == Kernel::FS::kEnotempty);

    // Remove remaining file and rmdir
    REQUIRE(Kernel::FS::vfs_unlink("/mnt/disk/sub/c.txt") == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_rmdir("/mnt/disk/sub") == Kernel::FS::kOk);

    // Unmount and remount to verify directory removal persisted on disk
    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", superblock) == Kernel::FS::kOk);
    superblock = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &superblock) == Kernel::FS::kOk);

    Kernel::FS::Dentry* dentry = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/mnt/disk/sub", nullptr, &dentry) == Kernel::FS::kEnoent);

    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", superblock) == Kernel::FS::kOk);
}

TEST_CASE("ext2 truncate, readdir, lseek, cross-dir rename, symlinks, and mount errors",
          "[ext2][vfs]") {
    setup_vfs_with_rootfs();

    // Null / invalid mount parameters
    Kernel::FS::Superblock* bad_sb = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(nullptr, "/mnt/disk", &bad_sb) != Kernel::FS::kOk);

    RamBlockDevice bad_dev(kTestDiskBytes);
    REQUIRE(Kernel::FS::ext2_mount(&bad_dev, "/mnt/disk", &bad_sb) != Kernel::FS::kOk); // bad magic

    RamBlockDevice dev(kTestDiskBytes);
    format_ext2_1k(dev);
    Kernel::FS::Superblock* sb = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &sb) == Kernel::FS::kOk);

    // O_CREAT | O_EXCL, O_APPEND, lseek, truncate, readdir
    Kernel::FS::File* f = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/data.bin",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenCreate |
                                     Kernel::FS::kOpenExcl,
                                 0644U, &f) == Kernel::FS::kOk);
    // Write 16 KiB (spans direct + singly-indirect blocks)
    std::vector<uint8_t> big(16384U, 0xABU);
    REQUIRE(Kernel::FS::vfs_write(f, big.data(), big.size()) == 16384);
    REQUIRE(Kernel::FS::vfs_lseek(f, 0, Kernel::FS::SeekWhence::kSet) == 0);
    REQUIRE(Kernel::FS::vfs_lseek(f, 100, Kernel::FS::SeekWhence::kCur) == 100);
    REQUIRE(Kernel::FS::vfs_lseek(f, 0, Kernel::FS::SeekWhence::kEnd) == 16384);
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    // O_EXCL fails when file exists
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/data.bin",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenCreate |
                                     Kernel::FS::kOpenExcl,
                                 0644U, &f) == Kernel::FS::kEexist);

    // O_TRUNC frees indirect + data blocks
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/data.bin",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenTrunc, 0644U,
                                 &f) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_write(f, "xy", 2U) == 2);
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    // O_APPEND
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/data.bin",
                                 Kernel::FS::kOpenReadWrite | Kernel::FS::kOpenAppend, 0644U,
                                 &f) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_write(f, "z", 1U) == 1);
    REQUIRE(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);
    Kernel::FS::Dentry* d_data = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/mnt/disk/data.bin", nullptr, &d_data) == Kernel::FS::kOk);
    CHECK(d_data->get_inode()->get_size() == 3U);
    d_data->release();

    // Cross-directory rename
    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/disk/d1", 0755U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/disk/d2", 0755U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_rename("/mnt/disk/data.bin", "/mnt/disk/d1/moved.bin") ==
            Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_rename("/mnt/disk/d1/moved.bin", "/mnt/disk/d2/moved2.bin") ==
            Kernel::FS::kOk);

    // readdir on /mnt/disk/d2
    Kernel::FS::File* dir = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/d2",
                                 Kernel::FS::kOpenReadOnly | Kernel::FS::kOpenDirectory, 0U,
                                 &dir) == Kernel::FS::kOk);
    Kernel::FS::DirEntryInfo entry{};
    size_t dirent_count = 0U;
    while (Kernel::FS::vfs_readdir(dir, &entry) == Kernel::FS::kOk) {
        ++dirent_count;
    }
    CHECK(dirent_count == 1U); // "moved2.bin" ("." and ".." skipped by ext2 readdir)
    REQUIRE(Kernel::FS::vfs_close(dir) == Kernel::FS::kOk);

    // Error paths: open dir for write -> EISDIR, mkdir existing -> EEXIST, unlink dir -> EISDIR
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/d2", Kernel::FS::kOpenWriteOnly, 0U, &f) ==
            Kernel::FS::kEisdir);
    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/disk/d2", 0755U) == Kernel::FS::kEexist);
    REQUIRE(Kernel::FS::vfs_unlink("/mnt/disk/d2") == Kernel::FS::kEisdir);
    REQUIRE(Kernel::FS::vfs_rmdir("/mnt/disk/d2/moved2.bin") == Kernel::FS::kEnotdir);

    REQUIRE(Kernel::FS::vfs_unlink("/mnt/disk/d2/moved2.bin") == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_rmdir("/mnt/disk/d2") == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_rmdir("/mnt/disk/d1") == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", sb) == Kernel::FS::kOk);
}

TEST_CASE("ext2 symlinks, hard links, indirect blocks, truncate, metadata, and RO mount",
          "[fs][ext2][edge]") {
    setup_vfs_with_rootfs();

    RamBlockDevice dev(kTestDiskBytes);
    format_ext2_1k(dev);
    Kernel::FS::Superblock* sb = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &sb) == Kernel::FS::kOk);

    // Create base file
    Kernel::FS::File* base_f = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/hello.txt",
                                 Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                 &base_f) == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_write(base_f, "hi", 2U) == 2);
    CHECK(Kernel::FS::vfs_close(base_f) == Kernel::FS::kOk);

    // Fast symlink (<=60 bytes) and slow symlink (>60 bytes)
    CHECK(Kernel::FS::vfs_symlink("hello.txt", "/mnt/disk/fast_sym") == Kernel::FS::kOk);
    char lbuf[128]{};
    size_t llen = 0U;
    CHECK(Kernel::FS::vfs_readlink("/mnt/disk/fast_sym", nullptr, lbuf, sizeof(lbuf), &llen) ==
          Kernel::FS::kOk);
    CHECK(std::string_view(lbuf, llen) == "hello.txt");

    const char* long_target =
        "/some/very/long/symlink/target/path/that/exceeds/sixty/bytes/for/slow/ext2/link";
    CHECK(Kernel::FS::vfs_symlink(long_target, "/mnt/disk/slow_sym") == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_readlink("/mnt/disk/slow_sym", nullptr, lbuf, sizeof(lbuf), &llen) ==
          Kernel::FS::kOk);
    CHECK(std::string_view(lbuf, llen) == long_target);

    // Hard link & unlink
    CHECK(Kernel::FS::vfs_link("/mnt/disk/hello.txt", "/mnt/disk/hello_hard.txt") ==
          Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_unlink("/mnt/disk/hello_hard.txt") == Kernel::FS::kOk);

    // Indirect block file (> 12 KiB = 12 * 1024) + pread/lseek/truncate
    Kernel::FS::File* big = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/disk/big.bin",
                                 Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                 &big) == Kernel::FS::kOk);
    std::array<uint8_t, 16384> wbuf{};
    wbuf.fill(0xABU);
    CHECK(Kernel::FS::vfs_write(big, wbuf.data(), wbuf.size()) ==
          static_cast<int64_t>(wbuf.size()));
    std::array<uint8_t, 4096> rbuf{};
    CHECK(Kernel::FS::vfs_pread(big, rbuf.data(), rbuf.size(), 12288U) ==
          static_cast<int64_t>(rbuf.size()));
    CHECK(rbuf[0] == 0xABU);
    CHECK(Kernel::FS::vfs_lseek(big, -100, Kernel::FS::SeekWhence::kEnd) == 16284);
    CHECK(Kernel::FS::vfs_lseek(big, -1, Kernel::FS::SeekWhence::kSet) == Kernel::FS::kEinval);
    CHECK(Kernel::FS::vfs_close(big) == Kernel::FS::kOk);

    Kernel::FS::Dentry* big_d = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/mnt/disk/big.bin", nullptr, &big_d) == Kernel::FS::kOk);
    CHECK(big_d->get_inode()->get_i_ops()->truncate(big_d->get_inode(), 2048U) == Kernel::FS::kOk);
    CHECK(big_d->get_inode()->get_i_ops()->truncate(big_d->get_inode(), 0U) == Kernel::FS::kOk);
    big_d->release();

    Kernel::FS::VfsStatfs stfs{};
    CHECK(Kernel::FS::vfs_statfs(sb, &stfs) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/disk/nonempty", 0755U) == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_rename("/mnt/disk/big.bin", "/mnt/disk/nonempty/big.bin") ==
          Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_rmdir("/mnt/disk/nonempty") == Kernel::FS::kEnotempty);

    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", sb) == Kernel::FS::kOk);

    // Read-only mount enforces EROFS
    Kernel::FS::Superblock* ro_sb = nullptr;
    REQUIRE(Kernel::FS::ext2_mount(&dev, "/mnt/disk", &ro_sb, true) == Kernel::FS::kOk);
    Kernel::FS::File* ro_f = nullptr;
    CHECK(Kernel::FS::vfs_open("/mnt/disk/ro_new.txt",
                               Kernel::FS::kOpenCreate | Kernel::FS::kOpenWriteOnly, 0644U,
                               &ro_f) == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_mkdir("/mnt/disk/ro_dir", 0755U) == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_unlink("/mnt/disk/hello.txt") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_rmdir("/mnt/disk/nonempty") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_rename("/mnt/disk/hello.txt", "/mnt/disk/h2.txt") == Kernel::FS::kErofs);
    REQUIRE(Kernel::FS::ext2_umount("/mnt/disk", ro_sb) == Kernel::FS::kOk);
}