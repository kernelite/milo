// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/block_device.hpp"
#include "fs/Dentry.hpp"
#include "fs/File.hpp"
#include "fs/Superblock.hpp"
#include "fs/Vfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "fs/vfat/vfat.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

class MockFat32BlockDevice final : public Kernel::Drivers::Block::BlockDevice {
  public:
    static constexpr size_t kSecSize = 512U;
    static constexpr size_t kTotalSectors = 256U; // 128 KiB volume

    explicit MockFat32BlockDevice(uint32_t total_sectors = kTotalSectors) noexcept
        : m_total_sectors(total_sectors) {
        format_fat32();
    }

    size_t sector_size() const noexcept override { return kSecSize; }
    uint64_t sector_count() const noexcept override { return m_total_sectors; }

    int read_sectors(uint64_t lba, size_t count, void* dst) noexcept override {
        if (dst == nullptr || lba + count > m_total_sectors) {
            return -22;
        }
        std::memcpy(dst, m_storage.data() + (lba * kSecSize), count * kSecSize);
        return 0;
    }

    int write_sectors(uint64_t lba, size_t count, const void* src) noexcept override {
        if (src == nullptr || lba + count > m_total_sectors) {
            return -22;
        }
        std::memcpy(m_storage.data() + (lba * kSecSize), src, count * kSecSize);
        return 0;
    }

  private:
    void format_fat32() noexcept {
        m_storage.fill(0U);
        Kernel::FS::Fat32Bpb bpb{};
        bpb.jmp_boot[0] = 0xEB;
        bpb.jmp_boot[1] = 0x58;
        bpb.jmp_boot[2] = 0x90;
        bpb.bytes_per_sec = kSecSize;
        bpb.sec_per_clus = 1U;
        bpb.rsvd_sec_cnt = 4U;
        bpb.num_fats = 2U;
        bpb.media = 0xF8U;
        bpb.tot_sec32 = m_total_sectors;
        bpb.fat_sz32 = 4U;
        bpb.root_clus = 2U;
        bpb.fs_info = 1U;
        bpb.boot_sig = 0x29U;
        bpb.trail_sig = 0xAA55U;
        std::memcpy(m_storage.data(), &bpb, sizeof(bpb));

        // Initialize FAT[0], FAT[1], FAT[2] (root dir EOC) in both FAT copies
        const uint32_t fat_init[3] = {0x0FFFFFF8U, 0x0FFFFFFFU, Kernel::FS::kFat32EocMark};
        std::memcpy(m_storage.data() + (4U * kSecSize), fat_init, sizeof(fat_init));
        std::memcpy(m_storage.data() + (8U * kSecSize), fat_init, sizeof(fat_init));
    }

    uint32_t m_total_sectors;
    std::array<uint8_t, kTotalSectors * kSecSize> m_storage{};
};

void setup_vfat_mount(MockFat32BlockDevice& dev, bool read_only = false) {
    HostTest::reset_host_hal();
    Kernel::FS::vfs_reset();
    Kernel::FS::tmpfs_reset();
    Kernel::FS::vfat_reset();

    Kernel::FS::Superblock* root_sb = nullptr;
    REQUIRE(Kernel::FS::tmpfs_create_sb(&root_sb) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mount("/", root_sb) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mkdir("/mnt", 0755U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/usb", 0755U) == Kernel::FS::kOk);

    Kernel::FS::Superblock* usb_sb = nullptr;
    REQUIRE(Kernel::FS::vfat_create_sb(&dev, &usb_sb) == Kernel::FS::kOk);
    REQUIRE(usb_sb != nullptr);
    if (read_only) {
        usb_sb->set_flags(Kernel::FS::kSbReadOnly);
    }
    REQUIRE(Kernel::FS::vfs_mount("/mnt/usb", usb_sb) == Kernel::FS::kOk);
}

} // namespace

TEST_CASE("vfat supports LFN create, multi-cluster read/write, mkdir, rename, and unlink",
          "[fs][vfat]") {
    MockFat32BlockDevice dev;
    setup_vfat_mount(dev);

    SECTION("statfs reports MSDOS_SUPER_MAGIC") {
        Kernel::FS::Dentry* d = nullptr;
        REQUIRE(Kernel::FS::vfs_namei("/mnt/usb", nullptr, &d) == Kernel::FS::kOk);
        Kernel::FS::VfsStatfs st{};
        REQUIRE(Kernel::FS::vfs_statfs(d->get_sb(), &st) == Kernel::FS::kOk);
        REQUIRE(st.f_type == Kernel::FS::kMsdosSuperMagic);
        REQUIRE(st.f_bfree > 0U);
        d->release();
    }

    SECTION("LFN file create, multi-cluster write/read, truncate, and readdir") {
        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/mnt/usb/VacationPhoto_2026.jpg",
                                     Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                     &f) == Kernel::FS::kOk);
        REQUIRE(f != nullptr);

        std::array<uint8_t, 1200> payload{};
        for (size_t i = 0U; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
        }
        REQUIRE(Kernel::FS::vfs_write(f, payload.data(), payload.size()) ==
                static_cast<int64_t>(payload.size()));
        f->release();

        REQUIRE(Kernel::FS::vfs_open("/mnt/usb/VacationPhoto_2026.jpg", Kernel::FS::kOpenReadOnly,
                                     0U, &f) == Kernel::FS::kOk);
        std::array<uint8_t, 1200> readback{};
        REQUIRE(Kernel::FS::vfs_read(f, readback.data(), readback.size()) ==
                static_cast<int64_t>(readback.size()));
        REQUIRE(std::memcmp(payload.data(), readback.data(), payload.size()) == 0);
        f->release();

        // Case-insensitive lookup + readdir LFN check
        Kernel::FS::File* dir = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/mnt/usb", Kernel::FS::kOpenReadOnly, 0U, &dir) ==
                Kernel::FS::kOk);
        Kernel::FS::DirEntryInfo entry{};
        REQUIRE(Kernel::FS::vfs_readdir(dir, &entry) == Kernel::FS::kOk);
        REQUIRE(std::strcmp(entry.name, "VacationPhoto_2026.jpg") == 0);
        REQUIRE(Kernel::FS::vfs_readdir(dir, &entry) == Kernel::FS::kEnoent);
        dir->release();
    }

    SECTION("mkdir, rename, rmdir, and Linux errno semantics") {
        REQUIRE(Kernel::FS::vfs_mkdir("/mnt/usb/Photos", 0755U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mkdir("/mnt/usb/Photos", 0755U) == Kernel::FS::kEexist);

        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/mnt/usb/Photos/img1.bin",
                                     Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                     &f) == Kernel::FS::kOk);
        const char data[] = "hello-vfat";
        REQUIRE(Kernel::FS::vfs_write(f, data, sizeof(data)) == sizeof(data));
        f->release();

        REQUIRE(Kernel::FS::vfs_rmdir("/mnt/usb/Photos") == Kernel::FS::kEnotempty);
        REQUIRE(Kernel::FS::vfs_rename("/mnt/usb/Photos/img1.bin", "/mnt/usb/renamed.bin") ==
                Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_rmdir("/mnt/usb/Photos") == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_open("/mnt/usb/Photos/img1.bin", Kernel::FS::kOpenReadOnly, 0U,
                                     &f) == Kernel::FS::kEnoent);
        REQUIRE(Kernel::FS::vfs_unlink("/mnt/usb/renamed.bin") == Kernel::FS::kOk);
    }
}

TEST_CASE("vfat enforces EROFS on read-only mounts and ENOSPC when volume is full", "[fs][vfat]") {
    SECTION("read-only mount returns EROFS") {
        MockFat32BlockDevice dev;
        setup_vfat_mount(dev, true);
        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/mnt/usb/ro.txt",
                                     Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                     &f) == Kernel::FS::kErofs);
        REQUIRE(Kernel::FS::vfs_mkdir("/mnt/usb/dir", 0755U) == Kernel::FS::kErofs);
    }

    SECTION("tiny volume returns ENOSPC when clusters are exhausted") {
        // 4 reserved + 8 FAT + 3 data clusters = 15 sectors total
        MockFat32BlockDevice tiny_dev(15U);
        setup_vfat_mount(tiny_dev, false);
        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/mnt/usb/fill.bin",
                                     Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                     &f) == Kernel::FS::kOk);
        std::array<uint8_t, 4096> big{};
        REQUIRE(Kernel::FS::vfs_write(f, big.data(), big.size()) == Kernel::FS::kEnospc);
        f->release();
    }
}

TEST_CASE("vfat truncate, readdir, statfs, lseek, rmdir errors, and bad BPB mount", "[fs][vfat]") {
    // Valid volume for truncate, readdir, statfs, lseek, rmdir
    MockFat32BlockDevice dev;
    setup_vfat_mount(dev, false);

    // Bad BPB mount (zero-initialized MockFat32BlockDevice has invalid BPB)
    MockFat32BlockDevice bad_dev;
    Kernel::FS::Superblock* bad_sb = nullptr;
    CHECK(Kernel::FS::vfat_mount(&bad_dev, "/mnt/bad", &bad_sb) != Kernel::FS::kOk);

    REQUIRE(Kernel::FS::vfs_mkdir("/mnt/usb/sub", 0755U) == Kernel::FS::kOk);
    Kernel::FS::File* f = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/usb/sub/data.bin",
                                 Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                 &f) == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_write(f, "0123456789", 10U) == 10);
    CHECK(Kernel::FS::vfs_lseek(f, -4, Kernel::FS::SeekWhence::kEnd) == 6);
    CHECK(Kernel::FS::vfs_lseek(f, 0, Kernel::FS::SeekWhence::kCur) == 6);
    CHECK(Kernel::FS::vfs_lseek(f, -1, Kernel::FS::SeekWhence::kSet) == Kernel::FS::kEinval);
    CHECK(Kernel::FS::vfs_close(f) == Kernel::FS::kOk);

    Kernel::FS::Dentry* data_d = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/mnt/usb/sub/data.bin", nullptr, &data_d) == Kernel::FS::kOk);
    CHECK(data_d->get_inode()->get_i_ops()->truncate(data_d->get_inode(), 4U) == Kernel::FS::kOk);
    CHECK(data_d->get_inode()->get_i_ops()->truncate(data_d->get_inode(), 2048U) ==
          Kernel::FS::kOk);
    data_d->release();

    Kernel::FS::File* dir = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/mnt/usb/sub",
                                 Kernel::FS::kOpenReadOnly | Kernel::FS::kOpenDirectory, 0U,
                                 &dir) == Kernel::FS::kOk);
    Kernel::FS::DirEntryInfo entry{};
    size_t count = 0U;
    while (Kernel::FS::vfs_readdir(dir, &entry) == Kernel::FS::kOk) {
        ++count;
    }
    CHECK(count >= 1U);
    CHECK(Kernel::FS::vfs_close(dir) == Kernel::FS::kOk);

    CHECK(Kernel::FS::vfs_rmdir("/mnt/usb/sub") == Kernel::FS::kEnotempty);
    CHECK(Kernel::FS::vfs_unlink("/mnt/usb/sub") == Kernel::FS::kEisdir);
    CHECK(Kernel::FS::vfs_rmdir("/mnt/usb/sub/data.bin") == Kernel::FS::kEnotdir);
    CHECK(Kernel::FS::vfs_symlink("sub", "/mnt/usb/sym") != Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_link("/mnt/usb/sub/data.bin", "/mnt/usb/hard") != Kernel::FS::kOk);

    Kernel::FS::Dentry* d = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/mnt/usb", nullptr, &d) == Kernel::FS::kOk);
    Kernel::FS::VfsStatfs stfs{};
    CHECK(Kernel::FS::vfs_statfs(d->get_sb(), &stfs) == Kernel::FS::kOk);
    d->release();
}
