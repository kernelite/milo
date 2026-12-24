// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/ext2/ext2.hpp"

#include "fs/ext2/ext4_csum.hpp"
#include "hal/platform.hpp"
#include "sync/Mutex.hpp"
#include "time/Duration.hpp"
#include "uapi/fs.hpp"

#include <cstring>

namespace Kernel::FS {

namespace {

constexpr size_t kMaxExt2Mounts = 4U;
constexpr size_t kMaxBlockGroups = 128U;
constexpr uint32_t kDirectBlocks = 12U;
constexpr uint32_t kSinglyIndirectIdx = 12U;
constexpr uint32_t kDoublyIndirectIdx = 13U;
constexpr uint16_t kMaxExtentDepth = 5U;
constexpr uint16_t kMaxInodeExtents = 4U;
constexpr uint16_t kUnwrittenExtentFlag = 32768U;

constexpr uint32_t kSupportedExt4Incompat = kExt2FeatIncompatFiletype | kExt4FeatIncompatExtents |
                                            kExt4FeatIncompat64Bit | kExt4FeatIncompatFlexBg |
                                            kExt4FeatIncompatCsumSeed;

constexpr uint32_t kSupportedExt4RoCompat =
    kExt2FeatRoCompatSparseSuper | kExt2FeatRoCompatLargeFile | kExt4FeatRoCompatHugeFile |
    kExt4FeatRoCompatGdtCsum | kExt4FeatRoCompatDirNlink | kExt4FeatRoCompatExtraIsize |
    kExt4FeatRoCompatMetadataCsum;

[[nodiscard]] constexpr uint32_t ext2_ft_to_vfs_type(uint8_t ft) noexcept {
    switch (ft) {
    case kExt2FtRegFile:
        return kModeReg;
    case kExt2FtDir:
        return kModeDir;
    case kExt2FtChrdev:
        return kModeChr;
    case kExt2FtBlkdev:
        return kModeBlk;
    case kExt2FtFifo:
        return kModeFifo;
    case kExt2FtSymlink:
        return kModeLnk;
    default:
        return 0U;
    }
}

[[nodiscard]] constexpr uint16_t align4_u16(size_t val) noexcept {
    return static_cast<uint16_t>((val + 3U) & ~size_t{3U});
}

[[nodiscard]] constexpr uint16_t dirent_min_len(size_t name_len) noexcept {
    return align4_u16(sizeof(Ext2DirEntry2) + name_len);
}

[[nodiscard]] constexpr uint8_t mode_to_ext2_ft(uint32_t mode) noexcept {
    switch (mode & kModeTypeMask) {
    case kModeReg:
        return kExt2FtRegFile;
    case kModeDir:
        return kExt2FtDir;
    case kModeChr:
        return kExt2FtChrdev;
    case kModeBlk:
        return kExt2FtBlkdev;
    case kModeFifo:
        return kExt2FtFifo;
    case kModeLnk:
        return kExt2FtSymlink;
    default:
        return kExt2FtUnknown;
    }
}

class Ext2Filesystem final {
  public:
    constexpr Ext2Filesystem() noexcept = default;
    ~Ext2Filesystem() noexcept = default;

    Ext2Filesystem(const Ext2Filesystem&) = delete;
    Ext2Filesystem& operator=(const Ext2Filesystem&) = delete;
    Ext2Filesystem(Ext2Filesystem&&) = delete;
    Ext2Filesystem& operator=(Ext2Filesystem&&) = delete;

    [[nodiscard]] bool is_active() const noexcept { return m_active; }
    [[nodiscard]] Kernel::Sync::Mutex& lock() noexcept { return m_fs_lock; }
    [[nodiscard]] bool is_ext4() const noexcept { return m_is_ext4; }
    [[nodiscard]] bool has_extents() const noexcept { return m_has_extents; }
    [[nodiscard]] bool is_64bit() const noexcept { return m_is_64bit; }
    [[nodiscard]] uint32_t block_size() const noexcept { return m_block_size; }

    [[nodiscard]] uint64_t total_blocks() const noexcept {
        const uint64_t hi =
            m_is_64bit ? (static_cast<uint64_t>(m_sb.s_blocks_count_hi) << 32U) : 0U;
        return hi | m_sb.s_blocks_count;
    }

    [[nodiscard]] uint64_t total_free_blocks() const noexcept {
        const uint64_t hi =
            m_is_64bit ? (static_cast<uint64_t>(m_sb.s_free_blocks_count_hi) << 32U) : 0U;
        return hi | m_sb.s_free_blocks_count;
    }

    [[nodiscard]] uint64_t total_r_blocks() const noexcept {
        const uint64_t hi =
            m_is_64bit ? (static_cast<uint64_t>(m_sb.s_r_blocks_count_hi) << 32U) : 0U;
        return hi | m_sb.s_r_blocks_count;
    }

    void add_free_blocks(int64_t delta) noexcept {
        const int64_t next = static_cast<int64_t>(total_free_blocks()) + delta;
        const uint64_t clamped = (next > 0) ? static_cast<uint64_t>(next) : 0U;
        m_sb.s_free_blocks_count = static_cast<uint32_t>(clamped);
        if (m_is_64bit) {
            m_sb.s_free_blocks_count_hi = static_cast<uint32_t>(clamped >> 32U);
        }
    }

    [[nodiscard]] uint64_t bg_block_bitmap(uint32_t grp) const noexcept {
        const uint64_t hi =
            m_is_64bit ? (static_cast<uint64_t>(m_bgdt[grp].bg_block_bitmap_hi) << 32U) : 0U;
        return hi | m_bgdt[grp].bg_block_bitmap_lo;
    }

    [[nodiscard]] uint64_t bg_inode_bitmap(uint32_t grp) const noexcept {
        const uint64_t hi =
            m_is_64bit ? (static_cast<uint64_t>(m_bgdt[grp].bg_inode_bitmap_hi) << 32U) : 0U;
        return hi | m_bgdt[grp].bg_inode_bitmap_lo;
    }

    [[nodiscard]] uint64_t bg_inode_table(uint32_t grp) const noexcept {
        const uint64_t hi =
            m_is_64bit ? (static_cast<uint64_t>(m_bgdt[grp].bg_inode_table_hi) << 32U) : 0U;
        return hi | m_bgdt[grp].bg_inode_table_lo;
    }

    [[nodiscard]] uint32_t bg_free_blocks(uint32_t grp) const noexcept {
        const uint32_t hi =
            m_is_64bit ? (static_cast<uint32_t>(m_bgdt[grp].bg_free_blocks_count_hi) << 16U) : 0U;
        return hi | m_bgdt[grp].bg_free_blocks_count_lo;
    }

    void bg_add_free_blocks(uint32_t grp, int32_t delta) noexcept {
        const int64_t next = static_cast<int64_t>(bg_free_blocks(grp)) + delta;
        const uint32_t clamped = (next > 0) ? static_cast<uint32_t>(next) : 0U;
        m_bgdt[grp].bg_free_blocks_count_lo = static_cast<uint16_t>(clamped);
        if (m_is_64bit) {
            m_bgdt[grp].bg_free_blocks_count_hi = static_cast<uint16_t>(clamped >> 16U);
        }
    }

    [[nodiscard]] uint32_t bg_free_inodes(uint32_t grp) const noexcept {
        const uint32_t hi =
            m_is_64bit ? (static_cast<uint32_t>(m_bgdt[grp].bg_free_inodes_count_hi) << 16U) : 0U;
        return hi | m_bgdt[grp].bg_free_inodes_count_lo;
    }

    void bg_add_free_inodes(uint32_t grp, int32_t delta) noexcept {
        const int64_t next = static_cast<int64_t>(bg_free_inodes(grp)) + delta;
        const uint32_t clamped = (next > 0) ? static_cast<uint32_t>(next) : 0U;
        m_bgdt[grp].bg_free_inodes_count_lo = static_cast<uint16_t>(clamped);
        if (m_is_64bit) {
            m_bgdt[grp].bg_free_inodes_count_hi = static_cast<uint16_t>(clamped >> 16U);
        }
    }

    void bg_add_used_dirs(uint32_t grp, int32_t delta) noexcept {
        const uint32_t hi =
            m_is_64bit ? (static_cast<uint32_t>(m_bgdt[grp].bg_used_dirs_count_hi) << 16U) : 0U;
        const int64_t next = static_cast<int64_t>(hi | m_bgdt[grp].bg_used_dirs_count_lo) + delta;
        const uint32_t clamped = (next > 0) ? static_cast<uint32_t>(next) : 0U;
        m_bgdt[grp].bg_used_dirs_count_lo = static_cast<uint16_t>(clamped);
        if (m_is_64bit) {
            m_bgdt[grp].bg_used_dirs_count_hi = static_cast<uint16_t>(clamped >> 16U);
        }
    }

    [[nodiscard]] uint32_t bg_itable_unused(uint32_t grp) const noexcept {
        const uint32_t hi =
            m_is_64bit ? (static_cast<uint32_t>(m_bgdt[grp].bg_itable_unused_hi) << 16U) : 0U;
        return hi | m_bgdt[grp].bg_itable_unused_lo;
    }

    void bg_set_itable_unused(uint32_t grp, uint32_t unused) noexcept {
        m_bgdt[grp].bg_itable_unused_lo = static_cast<uint16_t>(unused);
        if (m_is_64bit) {
            m_bgdt[grp].bg_itable_unused_hi = static_cast<uint16_t>(unused >> 16U);
        }
    }

    [[nodiscard]] static uint64_t inode_get_size(const Ext2DiskInode& disk) noexcept {
        if ((disk.i_mode & kModeTypeMask) == kModeReg) {
            return (static_cast<uint64_t>(disk.i_dir_acl) << 32U) | disk.i_size;
        }
        return disk.i_size;
    }

    static void inode_set_size(Ext2DiskInode& disk, uint64_t size) noexcept {
        disk.i_size = static_cast<uint32_t>(size);
        if ((disk.i_mode & kModeTypeMask) == kModeReg) {
            disk.i_dir_acl = static_cast<uint32_t>(size >> 32U);
        }
    }

    [[nodiscard]] uint64_t inode_get_512_sectors(const Ext2DiskInode& disk) const noexcept {
        uint16_t hi = 0U;
        std::memcpy(&hi, disk.i_osd2, sizeof(hi));
        const uint64_t raw = (static_cast<uint64_t>(hi) << 32U) | disk.i_blocks;
        if ((disk.i_flags & kExt4HugeFileFl) != 0U) {
            return raw * sectors_per_block();
        }
        return raw;
    }

    void inode_add_fs_blocks(Ext2DiskInode& disk, uint64_t fs_blocks) const noexcept {
        uint16_t hi = 0U;
        std::memcpy(&hi, disk.i_osd2, sizeof(hi));
        const uint64_t cur = (static_cast<uint64_t>(hi) << 32U) | disk.i_blocks;
        const uint64_t delta = ((disk.i_flags & kExt4HugeFileFl) != 0U)
                                   ? fs_blocks
                                   : (fs_blocks * sectors_per_block());
        const uint64_t next = cur + delta;
        disk.i_blocks = static_cast<uint32_t>(next);
        const auto next_hi = static_cast<uint16_t>(next >> 32U);
        std::memcpy(disk.i_osd2, &next_hi, sizeof(next_hi));
    }

    void inode_sub_fs_blocks(Ext2DiskInode& disk, uint64_t fs_blocks) const noexcept {
        uint16_t hi = 0U;
        std::memcpy(&hi, disk.i_osd2, sizeof(hi));
        const uint64_t cur = (static_cast<uint64_t>(hi) << 32U) | disk.i_blocks;
        const uint64_t delta = ((disk.i_flags & kExt4HugeFileFl) != 0U)
                                   ? fs_blocks
                                   : (fs_blocks * sectors_per_block());
        const uint64_t next = (cur > delta) ? (cur - delta) : 0U;
        disk.i_blocks = static_cast<uint32_t>(next);
        const auto next_hi = static_cast<uint16_t>(next >> 32U);
        std::memcpy(disk.i_osd2, &next_hi, sizeof(next_hi));
    }

    void init_inode_extents(Ext2DiskInode& disk) const noexcept {
        if (!m_has_extents) {
            return;
        }
        disk.i_flags |= kExt4ExtentsFl;
        std::memset(disk.i_block, 0, sizeof(disk.i_block));
        const Ext4ExtentHeader hdr{
            .eh_magic = kExt4ExtentMagic,
            .eh_entries = 0U,
            .eh_max = kMaxInodeExtents,
            .eh_depth = 0U,
            .eh_generation = 0U,
        };
        std::memcpy(disk.i_block, &hdr, sizeof(hdr));
    }

    void reset() noexcept {
        m_dev = nullptr;
        m_sb = Ext2Superblock{};
        for (auto& desc : m_bgdt) {
            desc = Ext4BlockGroupDesc{};
        }
        m_block_size = 1024U;
        m_inode_size = 128U;
        m_desc_size = 32U;
        m_group_count = 0U;
        m_ptrs_per_block = 256U;
        m_bgdt_start_block = 2U;
        m_is_ext4 = false;
        m_has_extents = false;
        m_is_64bit = false;
        m_sb_dirty = false;
        m_bgdt_dirty = false;
        m_active = false;
    }

    [[nodiscard]] int32_t mount_device(Kernel::Drivers::Block::BlockDevice* dev,
                                       uint32_t mount_flags = 0U) noexcept {
        if (dev == nullptr) {
            return kEinval;
        }
        const size_t sec_size = dev->sector_size();
        if (sec_size == 0U || (kExt2SuperblockOffset % sec_size) != 0U ||
            (sizeof(Ext2Superblock) % sec_size) != 0U) {
            return kEinval;
        }

        reset();
        m_dev = dev;
        m_active = true;

        const uint64_t sb_lba = kExt2SuperblockOffset / sec_size;
        const size_t sb_secs = sizeof(Ext2Superblock) / sec_size;
        if (m_dev->read_sectors(sb_lba, sb_secs, &m_sb) != 0) {
            reset();
            return kEio;
        }

        if (m_sb.s_magic != kExt2SuperMagic || m_sb.s_log_block_size > 2U ||
            m_sb.s_blocks_per_group == 0U || m_sb.s_inodes_per_group == 0U ||
            m_sb.s_inodes_count == 0U) {
            reset();
            return kEinval;
        }

        if (m_sb.s_rev_level >= 1U) {
            if ((m_sb.s_feature_incompat & ~kSupportedExt4Incompat) != 0U) {
                reset();
                return kEopnotsupp;
            }
            if ((m_sb.s_feature_ro_compat & ~kSupportedExt4RoCompat) != 0U &&
                (mount_flags & Kernel::UAPI::MS_RDONLY) == 0U) {
                reset();
                return kErofs;
            }
            m_is_64bit = (m_sb.s_feature_incompat & kExt4FeatIncompat64Bit) != 0U;
            m_has_extents = (m_sb.s_feature_incompat & kExt4FeatIncompatExtents) != 0U;
            m_is_ext4 = m_has_extents || m_is_64bit ||
                        ((m_sb.s_feature_incompat & kExt4FeatIncompatFlexBg) != 0U) ||
                        ((m_sb.s_feature_ro_compat & kExt4FeatRoCompatHugeFile) != 0U);
        }

        const uint64_t blocks_cnt = total_blocks();
        if (blocks_cnt == 0U) {
            reset();
            return kEinval;
        }

        m_block_size = 1024U << m_sb.s_log_block_size;
        m_ptrs_per_block = static_cast<uint32_t>(m_block_size / sizeof(uint32_t));
        m_inode_size =
            (m_sb.s_rev_level >= 1U && m_sb.s_inode_size >= 128U) ? m_sb.s_inode_size : 128U;
        if (m_inode_size > m_block_size || (m_block_size % m_inode_size) != 0U) {
            reset();
            return kEinval;
        }

        m_desc_size = (m_is_64bit && m_sb.s_desc_size >= 64U) ? m_sb.s_desc_size : 32U;
        if (m_desc_size < 32U || m_desc_size > 256U || (m_block_size % m_desc_size) != 0U) {
            reset();
            return kEinval;
        }

        const uint64_t groups_u64 =
            (blocks_cnt + m_sb.s_blocks_per_group - 1U) / m_sb.s_blocks_per_group;
        if (groups_u64 == 0U || groups_u64 > kMaxBlockGroups) {
            reset();
            return kEinval;
        }
        m_group_count = static_cast<uint32_t>(groups_u64);

        m_bgdt_start_block = (m_block_size == 1024U) ? 2U : 1U;

        const uint32_t descs_per_block = m_block_size / m_desc_size;
        const size_t copy_sz =
            (m_desc_size < sizeof(Ext4BlockGroupDesc)) ? m_desc_size : sizeof(Ext4BlockGroupDesc);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        uint32_t loaded_blk = UINT32_MAX;
        for (uint32_t grp = 0U; grp < m_group_count; ++grp) {
            const uint32_t blk_idx = grp / descs_per_block;
            const uint32_t slot = grp % descs_per_block;
            if (blk_idx != loaded_blk) {
                const int32_t rc = read_block(m_bgdt_start_block + blk_idx, block_buf);
                if (rc != kOk) {
                    reset();
                    return rc;
                }
                loaded_blk = blk_idx;
            }
            m_bgdt[grp] = Ext4BlockGroupDesc{};
            std::memcpy(&m_bgdt[grp], block_buf + (static_cast<size_t>(slot) * m_desc_size),
                        copy_sz);
        }

        return kOk;
    }

    [[nodiscard]] int32_t sync_metadata() noexcept {
        if (!m_active) {
            return kEinval;
        }
        if (m_bgdt_dirty) {
            const int32_t rc = write_bgdt();
            if (rc != kOk) {
                return rc;
            }
        }
        if (m_sb_dirty) {
            const int32_t rc = write_superblock();
            if (rc != kOk) {
                return rc;
            }
        }
        return kOk;
    }

    [[nodiscard]] const Ext2Superblock& superblock() const noexcept { return m_sb; }

    [[nodiscard]] uint32_t preferred_group_for_ino(uint32_t ino) const noexcept {
        return (ino > 0U) ? ((ino - 1U) / m_sb.s_inodes_per_group) : 0U;
    }

    [[nodiscard]] int32_t read_block(uint64_t block_no, void* dst) const noexcept {
        return read_blocks(block_no, 1U, dst);
    }

    [[nodiscard]] int32_t read_blocks(uint64_t block_no, size_t block_count,
                                      void* dst) const noexcept {
        if (!m_active || m_dev == nullptr || dst == nullptr || block_count == 0U ||
            block_no >= total_blocks() || block_count > (total_blocks() - block_no)) {
            return kEio;
        }
        const size_t sec_size = m_dev->sector_size();
        if (sec_size == 0U || (m_block_size % sec_size) != 0U) {
            return kEio;
        }
        const size_t sectors_per_block = m_block_size / sec_size;
        const uint64_t start_lba = block_no * sectors_per_block;
        return (m_dev->read_sectors(start_lba, sectors_per_block * block_count, dst) == 0) ? kOk
                                                                                           : kEio;
    }

    [[nodiscard]] int32_t write_block(uint64_t block_no, const void* src) const noexcept {
        if (!m_active || m_dev == nullptr || src == nullptr || block_no >= total_blocks()) {
            return kEio;
        }
        const size_t sec_size = m_dev->sector_size();
        if (sec_size == 0U || (m_block_size % sec_size) != 0U) {
            return kEio;
        }
        const size_t sectors_per_block = m_block_size / sec_size;
        const uint64_t start_lba = block_no * sectors_per_block;
        return (m_dev->write_sectors(start_lba, sectors_per_block, src) == 0) ? kOk : kEio;
    }

    [[nodiscard]] int32_t alloc_inode(uint32_t preferred_group, bool is_dir,
                                      uint32_t& out_ino) noexcept {
        out_ino = 0U;
        if (!m_active || m_sb.s_free_inodes_count == 0U) {
            return kEnospc;
        }

        uint8_t bitmap[kExt2MaxBlockSize]{};
        const uint32_t start_group = (preferred_group < m_group_count) ? preferred_group : 0U;

        for (uint32_t offset = 0U; offset < m_group_count; ++offset) {
            const uint32_t grp = (start_group + offset) % m_group_count;
            if (bg_free_inodes(grp) == 0U) {
                continue;
            }

            const uint64_t ibitmap_blk = bg_inode_bitmap(grp);
            const int32_t rrc = read_block(ibitmap_blk, bitmap);
            if (rrc != kOk) {
                return rrc;
            }

            for (uint32_t bit = 0U; bit < m_sb.s_inodes_per_group; ++bit) {
                const uint32_t candidate_ino = (grp * m_sb.s_inodes_per_group) + bit + 1U;
                if (candidate_ino > m_sb.s_inodes_count) {
                    break;
                }
                const uint32_t first_ino =
                    (m_sb.s_rev_level >= 1U && m_sb.s_first_ino > 0U) ? m_sb.s_first_ino : 11U;
                if (candidate_ino < first_ino) {
                    continue;
                }

                const uint32_t byte_idx = bit / 8U;
                const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8U));
                if ((bitmap[byte_idx] & mask) == 0U) {
                    bitmap[byte_idx] |= mask;
                    const int32_t wrc = write_block(ibitmap_blk, bitmap);
                    if (wrc != kOk) {
                        return wrc;
                    }

                    bg_add_free_inodes(grp, -1);
                    if (is_dir) {
                        bg_add_used_dirs(grp, 1);
                    }
                    if (m_is_ext4) {
                        constexpr uint32_t kExt4BgInodeUninit = 0x0001U;
                        m_bgdt[grp].bg_flags = static_cast<uint16_t>(
                            static_cast<uint32_t>(m_bgdt[grp].bg_flags) & ~kExt4BgInodeUninit);
                        const uint32_t remaining_after = m_sb.s_inodes_per_group - (bit + 1U);
                        if (bg_itable_unused(grp) > remaining_after) {
                            bg_set_itable_unused(grp, remaining_after);
                        }
                        if (has_metadata_csum()) {
                            update_inode_bitmap_csum(grp, bitmap);
                        }
                    }
                    --m_sb.s_free_inodes_count;
                    m_bgdt_dirty = true;
                    m_sb_dirty = true;

                    out_ino = candidate_ino;
                    return kOk;
                }
            }
        }

        return kEnospc;
    }

    [[nodiscard]] int32_t free_inode(uint32_t ino, bool is_dir) noexcept {
        if (!m_active || ino == 0U || ino > m_sb.s_inodes_count) {
            return kEinval;
        }

        const uint32_t idx = ino - 1U;
        const uint32_t grp = idx / m_sb.s_inodes_per_group;
        const uint32_t bit = idx % m_sb.s_inodes_per_group;
        if (grp >= m_group_count) {
            return kEinval;
        }

        uint8_t bitmap[kExt2MaxBlockSize]{};
        const uint64_t ibitmap_blk = bg_inode_bitmap(grp);
        const int32_t rrc = read_block(ibitmap_blk, bitmap);
        if (rrc != kOk) {
            return rrc;
        }

        const uint32_t byte_idx = bit / 8U;
        const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8U));
        if ((bitmap[byte_idx] & mask) == 0U) {
            return kOk;
        }

        bitmap[byte_idx] = static_cast<uint8_t>(bitmap[byte_idx] & ~static_cast<uint32_t>(mask));
        const int32_t wrc = write_block(ibitmap_blk, bitmap);
        if (wrc != kOk) {
            return wrc;
        }

        if (has_metadata_csum()) {
            update_inode_bitmap_csum(grp, bitmap);
        }
        bg_add_free_inodes(grp, 1);
        if (is_dir) {
            bg_add_used_dirs(grp, -1);
        }
        ++m_sb.s_free_inodes_count;
        m_bgdt_dirty = true;
        m_sb_dirty = true;
        return kOk;
    }

    [[nodiscard]] int32_t read_disk_inode(uint32_t ino, Ext2DiskInode& out_inode) const noexcept {
        if (!m_active || ino == 0U || ino > m_sb.s_inodes_count) {
            return kEinval;
        }
        const uint32_t idx = ino - 1U;
        const uint32_t grp = idx / m_sb.s_inodes_per_group;
        const uint32_t local_idx = idx % m_sb.s_inodes_per_group;
        if (grp >= m_group_count) {
            return kEinval;
        }

        const uint64_t byte_offset = static_cast<uint64_t>(local_idx) * m_inode_size;
        const uint64_t block_no = bg_inode_table(grp) + (byte_offset / m_block_size);
        const size_t offset_in_block = static_cast<size_t>(byte_offset % m_block_size);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        const int32_t rc = read_block(block_no, block_buf);
        if (rc != kOk) {
            return rc;
        }

        std::memcpy(&out_inode, block_buf + offset_in_block, sizeof(Ext2DiskInode));
        return kOk;
    }

    [[nodiscard]] int32_t write_disk_inode(uint32_t ino, const Ext2DiskInode& disk_inode,
                                           bool is_new = false) const noexcept {
        if (!m_active || ino == 0U || ino > m_sb.s_inodes_count) {
            return kEinval;
        }
        const uint32_t idx = ino - 1U;
        const uint32_t grp = idx / m_sb.s_inodes_per_group;
        const uint32_t local_idx = idx % m_sb.s_inodes_per_group;
        if (grp >= m_group_count) {
            return kEinval;
        }

        const uint64_t byte_offset = static_cast<uint64_t>(local_idx) * m_inode_size;
        const uint64_t block_no = bg_inode_table(grp) + (byte_offset / m_block_size);
        const size_t offset_in_block = static_cast<size_t>(byte_offset % m_block_size);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        const int32_t rrc = read_block(block_no, block_buf);
        if (rrc != kOk) {
            return rrc;
        }

        if (is_new && m_inode_size > sizeof(Ext2DiskInode)) {
            std::memset(block_buf + offset_in_block, 0, m_inode_size);
            if ((m_sb.s_feature_ro_compat & kExt4FeatRoCompatExtraIsize) != 0U &&
                m_inode_size >= 160U) {
                const uint16_t want = m_sb.s_want_extra_isize;
                const uint16_t extra_sz =
                    (want >= 32U && (128U + want) <= m_inode_size) ? want : 32U;
                std::memcpy(block_buf + offset_in_block + 128U, &extra_sz, sizeof(extra_sz));
            }
        }
        std::memcpy(block_buf + offset_in_block, &disk_inode, sizeof(Ext2DiskInode));
        if (has_metadata_csum()) {
            Ext4Csum::apply_inode_csum(csum_seed(), ino, block_buf + offset_in_block, m_inode_size);
        }
        return write_block(block_no, block_buf);
    }

    [[nodiscard]] static uint64_t extent_pblk(const Ext4Extent& e) noexcept {
        return (static_cast<uint64_t>(e.ee_start_hi) << 32U) | e.ee_start_lo;
    }

    static void extent_set_pblk(Ext4Extent& e, uint64_t pblk) noexcept {
        e.ee_start_lo = static_cast<uint32_t>(pblk);
        e.ee_start_hi = static_cast<uint16_t>(pblk >> 32U);
    }

    [[nodiscard]] static uint16_t extent_len(const Ext4Extent& e) noexcept {
        return (e.ee_len > kUnwrittenExtentFlag)
                   ? static_cast<uint16_t>(e.ee_len - kUnwrittenExtentFlag)
                   : e.ee_len;
    }

    [[nodiscard]] static bool extent_is_unwritten(const Ext4Extent& e) noexcept {
        return e.ee_len > kUnwrittenExtentFlag;
    }

    [[nodiscard]] static uint64_t idx_leaf(const Ext4ExtentIdx& idx) noexcept {
        return (static_cast<uint64_t>(idx.ei_leaf_hi) << 32U) | idx.ei_leaf_lo;
    }

    static void idx_set_leaf(Ext4ExtentIdx& idx, uint64_t pblk) noexcept {
        idx.ei_leaf_lo = static_cast<uint32_t>(pblk);
        idx.ei_leaf_hi = static_cast<uint16_t>(pblk >> 32U);
    }

    [[nodiscard]] uint16_t max_extents_per_block() const noexcept {
        return static_cast<uint16_t>((m_block_size - sizeof(Ext4ExtentHeader)) /
                                     sizeof(Ext4Extent));
    }

    [[nodiscard]] int32_t extent_lookup(const Ext2DiskInode& disk_inode, uint32_t logical_blk,
                                        uint64_t& out_phys_blk, bool& out_unwritten,
                                        uint32_t* out_contig_blocks = nullptr) const noexcept {
        out_phys_blk = 0U;
        out_unwritten = false;
        if (out_contig_blocks != nullptr) {
            *out_contig_blocks = 0U;
        }

        Ext4ExtentHeader hdr{};
        std::memcpy(&hdr, disk_inode.i_block, sizeof(hdr));
        if (hdr.eh_magic != kExt4ExtentMagic || hdr.eh_entries > hdr.eh_max ||
            hdr.eh_max > kMaxInodeExtents || hdr.eh_depth > kMaxExtentDepth) {
            return kEio;
        }

        uint8_t node_buf[kExt2MaxBlockSize]{};
        const uint8_t* cur_node = reinterpret_cast<const uint8_t*>(disk_inode.i_block);
        uint16_t depth = hdr.eh_depth;

        while (depth > 0U) {
            const auto* const idxs =
                reinterpret_cast<const Ext4ExtentIdx*>(cur_node + sizeof(Ext4ExtentHeader));
            uint16_t chosen = 0U;
            bool found = false;
            for (uint16_t i = 0U; i < hdr.eh_entries; ++i) {
                Ext4ExtentIdx idx{};
                std::memcpy(&idx, &idxs[i], sizeof(idx));
                if (idx.ei_block <= logical_blk) {
                    chosen = i;
                    found = true;
                } else {
                    break;
                }
            }
            if (!found) {
                return kOk;
            }

            Ext4ExtentIdx chosen_idx{};
            std::memcpy(&chosen_idx, &idxs[chosen], sizeof(chosen_idx));
            const uint64_t child_blk = idx_leaf(chosen_idx);
            const int32_t rrc = read_block(child_blk, node_buf);
            if (rrc != kOk) {
                return rrc;
            }

            std::memcpy(&hdr, node_buf, sizeof(hdr));
            if (hdr.eh_magic != kExt4ExtentMagic || hdr.eh_entries > hdr.eh_max ||
                hdr.eh_max > max_extents_per_block() || hdr.eh_depth != depth - 1U) {
                return kEio;
            }
            cur_node = node_buf;
            depth = hdr.eh_depth;
        }

        const auto* const exts =
            reinterpret_cast<const Ext4Extent*>(cur_node + sizeof(Ext4ExtentHeader));
        for (uint16_t i = 0U; i < hdr.eh_entries; ++i) {
            Ext4Extent ext{};
            std::memcpy(&ext, &exts[i], sizeof(ext));
            const uint16_t len = extent_len(ext);
            if (len == 0U) {
                continue;
            }
            if (logical_blk >= ext.ee_block &&
                static_cast<uint64_t>(logical_blk) < static_cast<uint64_t>(ext.ee_block) + len) {
                out_phys_blk = extent_pblk(ext) + (logical_blk - ext.ee_block);
                out_unwritten = extent_is_unwritten(ext);
                if (out_contig_blocks != nullptr) {
                    *out_contig_blocks = static_cast<uint32_t>(
                        (static_cast<uint64_t>(ext.ee_block) + len) - logical_blk);
                }
                return kOk;
            }
        }
        return kOk;
    }

    [[nodiscard]] int32_t extent_insert(uint32_t pref_grp, Ext2DiskInode& disk_inode,
                                        uint32_t logical_blk, uint64_t phys_blk,
                                        uint64_t& meta_blocks_added) noexcept {
        struct PathEntry {
            uint64_t blk_no{0U}; // 0 == root inside disk_inode.i_block
            uint16_t chosen_idx{0U};
        };

        Ext4ExtentHeader root_hdr{};
        std::memcpy(&root_hdr, disk_inode.i_block, sizeof(root_hdr));
        if (root_hdr.eh_magic != kExt4ExtentMagic || root_hdr.eh_entries > root_hdr.eh_max ||
            root_hdr.eh_max > kMaxInodeExtents || root_hdr.eh_depth > kMaxExtentDepth) {
            return kEio;
        }

        // Handle empty root or root-at-depth-0 split if full
        if (root_hdr.eh_depth == 0U && root_hdr.eh_entries == root_hdr.eh_max) {
            // Check if we can coalesce before splitting
            auto* const root_exts = reinterpret_cast<Ext4Extent*>(
                reinterpret_cast<uint8_t*>(disk_inode.i_block) + sizeof(Ext4ExtentHeader));
            uint16_t pos = 0U;
            while (pos < root_hdr.eh_entries && root_exts[pos].ee_block < logical_blk) {
                ++pos;
            }
            if (pos > 0U) {
                Ext4Extent prev{};
                std::memcpy(&prev, &root_exts[pos - 1U], sizeof(prev));
                const uint16_t prev_len = extent_len(prev);
                if (!extent_is_unwritten(prev) && prev.ee_block + prev_len == logical_blk &&
                    extent_pblk(prev) + prev_len == phys_blk &&
                    prev_len + 1U < kUnwrittenExtentFlag) {
                    prev.ee_len = static_cast<uint16_t>(prev_len + 1U);
                    std::memcpy(&root_exts[pos - 1U], &prev, sizeof(prev));
                    return kOk;
                }
            }

            uint64_t child_blk = 0U;
            const int32_t arc = alloc_block(pref_grp, child_blk);
            if (arc != kOk) {
                return arc;
            }
            ++meta_blocks_added;

            uint8_t child_buf[kExt2MaxBlockSize]{};
            const Ext4ExtentHeader child_hdr{
                .eh_magic = kExt4ExtentMagic,
                .eh_entries = root_hdr.eh_entries,
                .eh_max = max_extents_per_block(),
                .eh_depth = 0U,
                .eh_generation = root_hdr.eh_generation,
            };
            std::memcpy(child_buf, &child_hdr, sizeof(child_hdr));
            std::memcpy(child_buf + sizeof(Ext4ExtentHeader), root_exts,
                        static_cast<size_t>(root_hdr.eh_entries) * sizeof(Ext4Extent));
            const int32_t wrc = write_block(child_blk, child_buf);
            if (wrc != kOk) {
                return wrc;
            }

            Ext4Extent first_ext{};
            std::memcpy(&first_ext, &root_exts[0], sizeof(first_ext));
            std::memset(disk_inode.i_block, 0, sizeof(disk_inode.i_block));
            const Ext4ExtentHeader new_root{
                .eh_magic = kExt4ExtentMagic,
                .eh_entries = 1U,
                .eh_max = kMaxInodeExtents,
                .eh_depth = 1U,
                .eh_generation = root_hdr.eh_generation,
            };
            std::memcpy(disk_inode.i_block, &new_root, sizeof(new_root));
            Ext4ExtentIdx root_idx{
                .ei_block = first_ext.ee_block,
                .ei_leaf_lo = 0U,
                .ei_leaf_hi = 0U,
                .ei_unused = 0U,
            };
            idx_set_leaf(root_idx, child_blk);
            std::memcpy(reinterpret_cast<uint8_t*>(disk_inode.i_block) + sizeof(Ext4ExtentHeader),
                        &root_idx, sizeof(root_idx));
            root_hdr = new_root;
        }

        // Descend to leaf
        PathEntry path[kMaxExtentDepth + 1U]{};
        uint8_t cur_buf[kExt2MaxBlockSize]{};
        uint64_t cur_blk = 0U;
        Ext4ExtentHeader cur_hdr = root_hdr;
        uint16_t level = 0U;

        while (cur_hdr.eh_depth > 0U) {
            uint8_t* const raw =
                (cur_blk == 0U) ? reinterpret_cast<uint8_t*>(disk_inode.i_block) : cur_buf;
            auto* const idxs = reinterpret_cast<Ext4ExtentIdx*>(raw + sizeof(Ext4ExtentHeader));
            if (cur_hdr.eh_entries == 0U) {
                return kEio;
            }
            uint16_t chosen = 0U;
            for (uint16_t i = 0U; i < cur_hdr.eh_entries; ++i) {
                Ext4ExtentIdx idx{};
                std::memcpy(&idx, &idxs[i], sizeof(idx));
                if (idx.ei_block <= logical_blk) {
                    chosen = i;
                } else {
                    break;
                }
            }
            Ext4ExtentIdx chosen_idx{};
            std::memcpy(&chosen_idx, &idxs[chosen], sizeof(chosen_idx));
            if (logical_blk < chosen_idx.ei_block) {
                chosen_idx.ei_block = logical_blk;
                std::memcpy(&idxs[chosen], &chosen_idx, sizeof(chosen_idx));
                if (cur_blk != 0U) {
                    const int32_t wrc = write_block(cur_blk, cur_buf);
                    if (wrc != kOk) {
                        return wrc;
                    }
                }
            }
            path[level++] = PathEntry{cur_blk, chosen};
            cur_blk = idx_leaf(chosen_idx);
            const int32_t rrc = read_block(cur_blk, cur_buf);
            if (rrc != kOk) {
                return rrc;
            }
            std::memcpy(&cur_hdr, cur_buf, sizeof(cur_hdr));
            if (cur_hdr.eh_magic != kExt4ExtentMagic || cur_hdr.eh_entries > cur_hdr.eh_max) {
                return kEio;
            }
        }

        uint8_t* const leaf_raw =
            (cur_blk == 0U) ? reinterpret_cast<uint8_t*>(disk_inode.i_block) : cur_buf;
        auto* const leaf_exts = reinterpret_cast<Ext4Extent*>(leaf_raw + sizeof(Ext4ExtentHeader));
        uint16_t pos = 0U;
        while (pos < cur_hdr.eh_entries && leaf_exts[pos].ee_block < logical_blk) {
            ++pos;
        }

        if (pos > 0U) {
            Ext4Extent prev{};
            std::memcpy(&prev, &leaf_exts[pos - 1U], sizeof(prev));
            const uint16_t prev_len = extent_len(prev);
            if (!extent_is_unwritten(prev) && prev.ee_block + prev_len == logical_blk &&
                extent_pblk(prev) + prev_len == phys_blk && prev_len + 1U < kUnwrittenExtentFlag) {
                prev.ee_len = static_cast<uint16_t>(prev_len + 1U);
                std::memcpy(&leaf_exts[pos - 1U], &prev, sizeof(prev));
                return (cur_blk == 0U) ? kOk : write_block(cur_blk, cur_buf);
            }
        }

        Ext4Extent new_ext{
            .ee_block = logical_blk,
            .ee_len = 1U,
            .ee_start_hi = 0U,
            .ee_start_lo = 0U,
        };
        extent_set_pblk(new_ext, phys_blk);

        if (cur_hdr.eh_entries < cur_hdr.eh_max) {
            for (uint16_t j = cur_hdr.eh_entries; j > pos; --j) {
                leaf_exts[j] = leaf_exts[j - 1U];
            }
            leaf_exts[pos] = new_ext;
            ++cur_hdr.eh_entries;
            std::memcpy(leaf_raw, &cur_hdr, sizeof(cur_hdr));
            return (cur_blk == 0U) ? kOk : write_block(cur_blk, cur_buf);
        }

        // External leaf block is full: split leaf and propagate up
        uint64_t right_blk = 0U;
        const int32_t arc = alloc_block(pref_grp, right_blk);
        if (arc != kOk) {
            return arc;
        }
        ++meta_blocks_added;

        uint8_t right_buf[kExt2MaxBlockSize]{};
        const uint16_t total = cur_hdr.eh_entries;
        const uint16_t mid = total / 2U;
        const uint16_t left_cnt = mid;
        const uint16_t right_cnt = static_cast<uint16_t>(total - left_cnt);

        auto* const right_exts =
            reinterpret_cast<Ext4Extent*>(right_buf + sizeof(Ext4ExtentHeader));
        std::memcpy(right_exts, &leaf_exts[left_cnt],
                    static_cast<size_t>(right_cnt) * sizeof(Ext4Extent));

        Ext4ExtentHeader right_hdr{
            .eh_magic = kExt4ExtentMagic,
            .eh_entries = right_cnt,
            .eh_max = max_extents_per_block(),
            .eh_depth = 0U,
            .eh_generation = cur_hdr.eh_generation,
        };
        cur_hdr.eh_entries = left_cnt;

        if (pos <= left_cnt) {
            for (uint16_t j = cur_hdr.eh_entries; j > pos; --j) {
                leaf_exts[j] = leaf_exts[j - 1U];
            }
            leaf_exts[pos] = new_ext;
            ++cur_hdr.eh_entries;
        } else {
            const auto rpos = static_cast<uint16_t>(pos - left_cnt);
            for (uint16_t j = right_hdr.eh_entries; j > rpos; --j) {
                right_exts[j] = right_exts[j - 1U];
            }
            right_exts[rpos] = new_ext;
            ++right_hdr.eh_entries;
        }

        std::memcpy(cur_buf, &cur_hdr, sizeof(cur_hdr));
        std::memcpy(right_buf, &right_hdr, sizeof(right_hdr));
        int32_t wrc = write_block(cur_blk, cur_buf);
        if (wrc != kOk) {
            return wrc;
        }
        wrc = write_block(right_blk, right_buf);
        if (wrc != kOk) {
            return wrc;
        }

        Ext4ExtentIdx carry_idx{
            .ei_block = right_exts[0].ee_block,
            .ei_leaf_lo = 0U,
            .ei_leaf_hi = 0U,
            .ei_unused = 0U,
        };
        idx_set_leaf(carry_idx, right_blk);

        // Propagate carry_idx up internal levels
        for (int32_t lvl = static_cast<int32_t>(level) - 1; lvl >= 0; --lvl) {
            const uint64_t pblk = path[lvl].blk_no;
            uint8_t pbuf[kExt2MaxBlockSize]{};
            uint8_t* praw = nullptr;
            if (pblk == 0U) {
                praw = reinterpret_cast<uint8_t*>(disk_inode.i_block);
            } else {
                const int32_t prc = read_block(pblk, pbuf);
                if (prc != kOk) {
                    return prc;
                }
                praw = pbuf;
            }
            Ext4ExtentHeader phdr{};
            std::memcpy(&phdr, praw, sizeof(phdr));
            auto* const pidxs = reinterpret_cast<Ext4ExtentIdx*>(praw + sizeof(Ext4ExtentHeader));
            uint16_t ipos = 0U;
            while (ipos < phdr.eh_entries && pidxs[ipos].ei_block < carry_idx.ei_block) {
                ++ipos;
            }

            if (phdr.eh_entries < phdr.eh_max) {
                for (uint16_t j = phdr.eh_entries; j > ipos; --j) {
                    pidxs[j] = pidxs[j - 1U];
                }
                pidxs[ipos] = carry_idx;
                ++phdr.eh_entries;
                std::memcpy(praw, &phdr, sizeof(phdr));
                return (pblk == 0U) ? kOk : write_block(pblk, pbuf);
            }

            if (pblk == 0U) {
                // Grow root depth by 1
                if (phdr.eh_depth >= kMaxExtentDepth) {
                    return kEnospc;
                }
                uint64_t new_child = 0U;
                const int32_t carc = alloc_block(pref_grp, new_child);
                if (carc != kOk) {
                    return carc;
                }
                ++meta_blocks_added;

                uint8_t cbuf[kExt2MaxBlockSize]{};
                Ext4ExtentHeader chdr{
                    .eh_magic = kExt4ExtentMagic,
                    .eh_entries = phdr.eh_entries,
                    .eh_max = max_extents_per_block(),
                    .eh_depth = phdr.eh_depth,
                    .eh_generation = phdr.eh_generation,
                };
                auto* const cidxs =
                    reinterpret_cast<Ext4ExtentIdx*>(cbuf + sizeof(Ext4ExtentHeader));
                std::memcpy(cidxs, pidxs,
                            static_cast<size_t>(phdr.eh_entries) * sizeof(Ext4ExtentIdx));
                for (uint16_t j = chdr.eh_entries; j > ipos; --j) {
                    cidxs[j] = cidxs[j - 1U];
                }
                cidxs[ipos] = carry_idx;
                ++chdr.eh_entries;
                std::memcpy(cbuf, &chdr, sizeof(chdr));
                const int32_t cwrc = write_block(new_child, cbuf);
                if (cwrc != kOk) {
                    return cwrc;
                }

                const uint32_t first_b = cidxs[0].ei_block;
                std::memset(disk_inode.i_block, 0, sizeof(disk_inode.i_block));
                const Ext4ExtentHeader next_root{
                    .eh_magic = kExt4ExtentMagic,
                    .eh_entries = 1U,
                    .eh_max = kMaxInodeExtents,
                    .eh_depth = static_cast<uint16_t>(phdr.eh_depth + 1U),
                    .eh_generation = phdr.eh_generation,
                };
                std::memcpy(disk_inode.i_block, &next_root, sizeof(next_root));
                Ext4ExtentIdx ridx{
                    .ei_block = first_b,
                    .ei_leaf_lo = 0U,
                    .ei_leaf_hi = 0U,
                    .ei_unused = 0U,
                };
                idx_set_leaf(ridx, new_child);
                std::memcpy(reinterpret_cast<uint8_t*>(disk_inode.i_block) +
                                sizeof(Ext4ExtentHeader),
                            &ridx, sizeof(ridx));
                return kOk;
            }

            // Split external internal node
            uint64_t pright_blk = 0U;
            const int32_t parc = alloc_block(pref_grp, pright_blk);
            if (parc != kOk) {
                return parc;
            }
            ++meta_blocks_added;

            uint8_t pright_buf[kExt2MaxBlockSize]{};
            const uint16_t ptotal = phdr.eh_entries;
            const uint16_t pmid = ptotal / 2U;
            const uint16_t pright_cnt = static_cast<uint16_t>(ptotal - pmid);
            auto* const pright_idxs =
                reinterpret_cast<Ext4ExtentIdx*>(pright_buf + sizeof(Ext4ExtentHeader));
            std::memcpy(pright_idxs, &pidxs[pmid],
                        static_cast<size_t>(pright_cnt) * sizeof(Ext4ExtentIdx));

            Ext4ExtentHeader pright_hdr{
                .eh_magic = kExt4ExtentMagic,
                .eh_entries = pright_cnt,
                .eh_max = max_extents_per_block(),
                .eh_depth = phdr.eh_depth,
                .eh_generation = phdr.eh_generation,
            };
            phdr.eh_entries = pmid;

            if (ipos <= pmid) {
                for (uint16_t j = phdr.eh_entries; j > ipos; --j) {
                    pidxs[j] = pidxs[j - 1U];
                }
                pidxs[ipos] = carry_idx;
                ++phdr.eh_entries;
            } else {
                const auto rpos = static_cast<uint16_t>(ipos - pmid);
                for (uint16_t j = pright_hdr.eh_entries; j > rpos; --j) {
                    pright_idxs[j] = pright_idxs[j - 1U];
                }
                pright_idxs[rpos] = carry_idx;
                ++pright_hdr.eh_entries;
            }

            std::memcpy(pbuf, &phdr, sizeof(phdr));
            std::memcpy(pright_buf, &pright_hdr, sizeof(pright_hdr));
            wrc = write_block(pblk, pbuf);
            if (wrc != kOk) {
                return wrc;
            }
            wrc = write_block(pright_blk, pright_buf);
            if (wrc != kOk) {
                return wrc;
            }

            carry_idx.ei_block = pright_idxs[0].ei_block;
            idx_set_leaf(carry_idx, pright_blk);
        }

        return kOk;
    }

    void extent_free_node(const uint8_t* node_raw, uint16_t expected_depth) noexcept {
        Ext4ExtentHeader hdr{};
        std::memcpy(&hdr, node_raw, sizeof(hdr));
        if (hdr.eh_magic != kExt4ExtentMagic || hdr.eh_depth != expected_depth ||
            hdr.eh_entries > hdr.eh_max) {
            return;
        }
        if (hdr.eh_depth == 0U) {
            const auto* const exts =
                reinterpret_cast<const Ext4Extent*>(node_raw + sizeof(Ext4ExtentHeader));
            for (uint16_t i = 0U; i < hdr.eh_entries; ++i) {
                Ext4Extent ext{};
                std::memcpy(&ext, &exts[i], sizeof(ext));
                const uint16_t len = extent_len(ext);
                const uint64_t start = extent_pblk(ext);
                for (uint16_t b = 0U; b < len; ++b) {
                    (void)free_block(start + b);
                }
            }
            return;
        }

        const auto* const idxs =
            reinterpret_cast<const Ext4ExtentIdx*>(node_raw + sizeof(Ext4ExtentHeader));
        uint8_t child_buf[kExt2MaxBlockSize]{};
        for (uint16_t i = 0U; i < hdr.eh_entries; ++i) {
            Ext4ExtentIdx idx{};
            std::memcpy(&idx, &idxs[i], sizeof(idx));
            const uint64_t child_blk = idx_leaf(idx);
            if (read_block(child_blk, child_buf) == kOk) {
                extent_free_node(child_buf, static_cast<uint16_t>(hdr.eh_depth - 1U));
            }
            (void)free_block(child_blk);
        }
    }

    void extent_free_all(Ext2DiskInode& disk_inode) noexcept {
        Ext4ExtentHeader hdr{};
        std::memcpy(&hdr, disk_inode.i_block, sizeof(hdr));
        if (hdr.eh_magic == kExt4ExtentMagic && hdr.eh_depth <= kMaxExtentDepth &&
            hdr.eh_entries <= hdr.eh_max) {
            extent_free_node(reinterpret_cast<const uint8_t*>(disk_inode.i_block), hdr.eh_depth);
        }
        init_inode_extents(disk_inode);
        disk_inode.i_blocks = 0U;
        uint16_t zero_hi = 0U;
        std::memcpy(disk_inode.i_osd2, &zero_hi, sizeof(zero_hi));
    }

    void extent_truncate_node(uint8_t* node_raw, uint16_t expected_depth, uint32_t keep_blocks,
                              uint64_t& freed_fs_blocks, bool& modified) noexcept {
        Ext4ExtentHeader hdr{};
        std::memcpy(&hdr, node_raw, sizeof(hdr));
        if (hdr.eh_magic != kExt4ExtentMagic || hdr.eh_depth != expected_depth ||
            hdr.eh_entries > hdr.eh_max) {
            return;
        }
        if (hdr.eh_depth == 0U) {
            auto* const exts = reinterpret_cast<Ext4Extent*>(node_raw + sizeof(Ext4ExtentHeader));
            uint16_t write_idx = 0U;
            for (uint16_t i = 0U; i < hdr.eh_entries; ++i) {
                Ext4Extent ext{};
                std::memcpy(&ext, &exts[i], sizeof(ext));
                const uint16_t len = extent_len(ext);
                const uint64_t start = extent_pblk(ext);
                if (ext.ee_block >= keep_blocks) {
                    for (uint16_t b = 0U; b < len; ++b) {
                        (void)free_block(start + b);
                    }
                    freed_fs_blocks += len;
                    modified = true;
                    continue;
                }
                if (static_cast<uint64_t>(ext.ee_block) + len > keep_blocks) {
                    const auto new_len = static_cast<uint16_t>(keep_blocks - ext.ee_block);
                    for (uint16_t b = new_len; b < len; ++b) {
                        (void)free_block(start + b);
                    }
                    freed_fs_blocks += static_cast<uint64_t>(len - new_len);
                    ext.ee_len = extent_is_unwritten(ext)
                                     ? static_cast<uint16_t>(new_len + kUnwrittenExtentFlag)
                                     : new_len;
                    modified = true;
                }
                exts[write_idx++] = ext;
            }
            if (write_idx != hdr.eh_entries) {
                hdr.eh_entries = write_idx;
                std::memcpy(node_raw, &hdr, sizeof(hdr));
            }
            return;
        }

        auto* const idxs = reinterpret_cast<Ext4ExtentIdx*>(node_raw + sizeof(Ext4ExtentHeader));
        uint16_t write_idx = 0U;
        uint8_t child_buf[kExt2MaxBlockSize]{};
        for (uint16_t i = 0U; i < hdr.eh_entries; ++i) {
            Ext4ExtentIdx idx{};
            std::memcpy(&idx, &idxs[i], sizeof(idx));
            const uint64_t child_blk = idx_leaf(idx);
            bool child_mod = false;
            if (read_block(child_blk, child_buf) == kOk) {
                extent_truncate_node(child_buf, static_cast<uint16_t>(hdr.eh_depth - 1U),
                                     keep_blocks, freed_fs_blocks, child_mod);
                Ext4ExtentHeader chdr{};
                std::memcpy(&chdr, child_buf, sizeof(chdr));
                if (chdr.eh_entries == 0U && idx.ei_block >= keep_blocks) {
                    (void)free_block(child_blk);
                    ++freed_fs_blocks;
                    modified = true;
                    continue;
                }
                if (child_mod) {
                    (void)write_block(child_blk, child_buf);
                }
            }
            idxs[write_idx++] = idx;
        }
        if (write_idx != hdr.eh_entries) {
            hdr.eh_entries = write_idx;
            std::memcpy(node_raw, &hdr, sizeof(hdr));
        }
    }

    [[nodiscard]] int32_t get_or_alloc_block(uint32_t ino, Ext2DiskInode& disk_inode,
                                             uint32_t logical_blk, bool allocate,
                                             uint64_t& out_phys_blk,
                                             bool& inode_modified) noexcept {
        out_phys_blk = 0U;
        const uint32_t pref_grp = preferred_group_for_ino(ino);

        if ((disk_inode.i_flags & kExt4ExtentsFl) != 0U) {
            bool unwritten = false;
            const int32_t lrc = extent_lookup(disk_inode, logical_blk, out_phys_blk, unwritten);
            if (lrc != kOk) {
                return lrc;
            }
            if (out_phys_blk != 0U) {
                if (unwritten && allocate) {
                    // Unwritten extent: zero block is already on disk or treated as zero;
                    // for read-only/hole reads unwritten is handled by caller if needed.
                    return kOk;
                }
                if (unwritten && !allocate) {
                    out_phys_blk = 0U;
                }
                return kOk;
            }
            if (!allocate) {
                return kOk;
            }

            uint64_t new_blk = 0U;
            const int32_t arc = alloc_block(pref_grp, new_blk);
            if (arc != kOk) {
                return arc;
            }
            uint64_t meta_added = 0U;
            const int32_t irc =
                extent_insert(pref_grp, disk_inode, logical_blk, new_blk, meta_added);
            if (irc != kOk) {
                (void)free_block(new_blk);
                return irc;
            }
            inode_add_fs_blocks(disk_inode, 1U + meta_added);
            inode_modified = true;
            out_phys_blk = new_blk;
            return kOk;
        }

        const uint32_t ppb = m_ptrs_per_block;

        if (logical_blk < kDirectBlocks) {
            if (disk_inode.i_block[logical_blk] == 0U) {
                if (!allocate) {
                    return kOk;
                }
                uint64_t new_blk = 0U;
                const int32_t rc = alloc_block(pref_grp, new_blk);
                if (rc != kOk) {
                    return rc;
                }
                disk_inode.i_block[logical_blk] = static_cast<uint32_t>(new_blk);
                inode_add_fs_blocks(disk_inode, 1U);
                inode_modified = true;
            }
            out_phys_blk = disk_inode.i_block[logical_blk];
            return kOk;
        }

        uint32_t rel = logical_blk - kDirectBlocks;
        if (rel < ppb) {
            if (disk_inode.i_block[kSinglyIndirectIdx] == 0U) {
                if (!allocate) {
                    return kOk;
                }
                uint64_t ind_blk = 0U;
                const int32_t rc = alloc_block(pref_grp, ind_blk);
                if (rc != kOk) {
                    return rc;
                }
                disk_inode.i_block[kSinglyIndirectIdx] = static_cast<uint32_t>(ind_blk);
                inode_add_fs_blocks(disk_inode, 1U);
                inode_modified = true;
            }

            uint32_t ind_table[kExt2MaxBlockSize / sizeof(uint32_t)]{};
            const int32_t rrc = read_block(disk_inode.i_block[kSinglyIndirectIdx], ind_table);
            if (rrc != kOk) {
                return rrc;
            }

            if (ind_table[rel] == 0U) {
                if (!allocate) {
                    return kOk;
                }
                uint64_t new_blk = 0U;
                const int32_t rc = alloc_block(pref_grp, new_blk);
                if (rc != kOk) {
                    return rc;
                }
                ind_table[rel] = static_cast<uint32_t>(new_blk);
                const int32_t wrc = write_block(disk_inode.i_block[kSinglyIndirectIdx], ind_table);
                if (wrc != kOk) {
                    return wrc;
                }
                inode_add_fs_blocks(disk_inode, 1U);
                inode_modified = true;
            }

            out_phys_blk = ind_table[rel];
            return kOk;
        }

        rel -= ppb;
        const uint64_t dbl_cap = static_cast<uint64_t>(ppb) * ppb;
        if (static_cast<uint64_t>(rel) < dbl_cap) {
            const uint32_t l1_idx = rel / ppb;
            const uint32_t l2_idx = rel % ppb;

            if (disk_inode.i_block[kDoublyIndirectIdx] == 0U) {
                if (!allocate) {
                    return kOk;
                }
                uint64_t dbl_blk = 0U;
                const int32_t rc = alloc_block(pref_grp, dbl_blk);
                if (rc != kOk) {
                    return rc;
                }
                disk_inode.i_block[kDoublyIndirectIdx] = static_cast<uint32_t>(dbl_blk);
                inode_add_fs_blocks(disk_inode, 1U);
                inode_modified = true;
            }

            uint32_t l1_table[kExt2MaxBlockSize / sizeof(uint32_t)]{};
            int32_t rc = read_block(disk_inode.i_block[kDoublyIndirectIdx], l1_table);
            if (rc != kOk) {
                return rc;
            }

            if (l1_table[l1_idx] == 0U) {
                if (!allocate) {
                    return kOk;
                }
                uint64_t l2_blk = 0U;
                rc = alloc_block(pref_grp, l2_blk);
                if (rc != kOk) {
                    return rc;
                }
                l1_table[l1_idx] = static_cast<uint32_t>(l2_blk);
                rc = write_block(disk_inode.i_block[kDoublyIndirectIdx], l1_table);
                if (rc != kOk) {
                    return rc;
                }
                inode_add_fs_blocks(disk_inode, 1U);
                inode_modified = true;
            }

            uint32_t l2_table[kExt2MaxBlockSize / sizeof(uint32_t)]{};
            rc = read_block(l1_table[l1_idx], l2_table);
            if (rc != kOk) {
                return rc;
            }

            if (l2_table[l2_idx] == 0U) {
                if (!allocate) {
                    return kOk;
                }
                uint64_t new_blk = 0U;
                rc = alloc_block(pref_grp, new_blk);
                if (rc != kOk) {
                    return rc;
                }
                l2_table[l2_idx] = static_cast<uint32_t>(new_blk);
                rc = write_block(l1_table[l1_idx], l2_table);
                if (rc != kOk) {
                    return rc;
                }
                inode_add_fs_blocks(disk_inode, 1U);
                inode_modified = true;
            }

            out_phys_blk = l2_table[l2_idx];
            return kOk;
        }

        return kEnospc;
    }

    void free_all_inode_blocks(Ext2DiskInode& disk_inode) noexcept {
        if ((disk_inode.i_mode & kModeTypeMask) == kModeLnk && disk_inode.i_blocks == 0U) {
            std::memset(disk_inode.i_block, 0, sizeof(disk_inode.i_block));
            return;
        }
        if ((disk_inode.i_flags & kExt4ExtentsFl) != 0U) {
            extent_free_all(disk_inode);
            return;
        }
        for (uint32_t i = 0U; i < kDirectBlocks; ++i) {
            if (disk_inode.i_block[i] != 0U) {
                (void)free_block(disk_inode.i_block[i]);
                disk_inode.i_block[i] = 0U;
            }
        }

        if (disk_inode.i_block[kSinglyIndirectIdx] != 0U) {
            uint32_t ind_table[kExt2MaxBlockSize / sizeof(uint32_t)]{};
            if (read_block(disk_inode.i_block[kSinglyIndirectIdx], ind_table) == kOk) {
                for (uint32_t i = 0U; i < m_ptrs_per_block; ++i) {
                    if (ind_table[i] != 0U) {
                        (void)free_block(ind_table[i]);
                    }
                }
            }
            (void)free_block(disk_inode.i_block[kSinglyIndirectIdx]);
            disk_inode.i_block[kSinglyIndirectIdx] = 0U;
        }

        if (disk_inode.i_block[kDoublyIndirectIdx] != 0U) {
            uint32_t l1_table[kExt2MaxBlockSize / sizeof(uint32_t)]{};
            if (read_block(disk_inode.i_block[kDoublyIndirectIdx], l1_table) == kOk) {
                uint32_t l2_table[kExt2MaxBlockSize / sizeof(uint32_t)]{};
                for (uint32_t i = 0U; i < m_ptrs_per_block; ++i) {
                    if (l1_table[i] != 0U) {
                        if (read_block(l1_table[i], l2_table) == kOk) {
                            for (uint32_t j = 0U; j < m_ptrs_per_block; ++j) {
                                if (l2_table[j] != 0U) {
                                    (void)free_block(l2_table[j]);
                                }
                            }
                        }
                        (void)free_block(l1_table[i]);
                    }
                }
            }
            (void)free_block(disk_inode.i_block[kDoublyIndirectIdx]);
            disk_inode.i_block[kDoublyIndirectIdx] = 0U;
        }

        disk_inode.i_blocks = 0U;
        uint16_t zero_hi = 0U;
        std::memcpy(disk_inode.i_osd2, &zero_hi, sizeof(zero_hi));
    }

    void truncate_inode_blocks(Ext2DiskInode& disk_inode, uint32_t keep_blocks,
                               uint32_t old_blocks) noexcept {
        if ((disk_inode.i_flags & kExt4ExtentsFl) != 0U) {
            Ext4ExtentHeader hdr{};
            std::memcpy(&hdr, disk_inode.i_block, sizeof(hdr));
            if (hdr.eh_magic == kExt4ExtentMagic && hdr.eh_depth <= kMaxExtentDepth &&
                hdr.eh_entries <= hdr.eh_max) {
                uint64_t freed = 0U;
                bool mod = false;
                extent_truncate_node(reinterpret_cast<uint8_t*>(disk_inode.i_block), hdr.eh_depth,
                                     keep_blocks, freed, mod);
                if (freed > 0U) {
                    inode_sub_fs_blocks(disk_inode, freed);
                }
            }
            return;
        }

        for (uint32_t blk = keep_blocks; blk < old_blocks && blk < kDirectBlocks; ++blk) {
            if (disk_inode.i_block[blk] != 0U) {
                (void)free_block(disk_inode.i_block[blk]);
                disk_inode.i_block[blk] = 0U;
                inode_sub_fs_blocks(disk_inode, 1U);
            }
        }
    }

    [[nodiscard]] int32_t dir_find_entry(uint32_t dir_ino, const Ext2DiskInode& dir_disk,
                                         StringView name, uint32_t& out_child_ino) noexcept {
        out_child_ino = 0U;
        const uint32_t total_blocks =
            static_cast<uint32_t>((dir_disk.i_size + m_block_size - 1U) / m_block_size);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        Ext2DiskInode mutable_copy = dir_disk;
        bool unused_mod = false;

        for (uint32_t lblk = 0U; lblk < total_blocks; ++lblk) {
            uint64_t pblk = 0U;
            const int32_t brc =
                get_or_alloc_block(dir_ino, mutable_copy, lblk, false, pblk, unused_mod);
            if (brc != kOk) {
                return brc;
            }
            if (pblk == 0U) {
                continue;
            }
            const int32_t rrc = read_block(pblk, block_buf);
            if (rrc != kOk) {
                return rrc;
            }

            size_t off = 0U;
            while (off + sizeof(Ext2DirEntry2) <= m_block_size) {
                Ext2DirEntry2 ent{};
                std::memcpy(&ent, block_buf + off, sizeof(ent));
                if (ent.rec_len < sizeof(Ext2DirEntry2) || off + ent.rec_len > m_block_size) {
                    break;
                }
                if (ent.inode != 0U && ent.name_len == name.size() &&
                    off + sizeof(Ext2DirEntry2) + ent.name_len <= m_block_size) {
                    const auto* const ename =
                        reinterpret_cast<const char*>(block_buf + off + sizeof(ent));
                    if (StringView(ename, ent.name_len) == name) {
                        out_child_ino = ent.inode;
                        return kOk;
                    }
                }
                off += ent.rec_len;
            }
        }

        return kEnoent;
    }

    [[nodiscard]] int32_t dir_is_empty(uint32_t dir_ino, const Ext2DiskInode& dir_disk,
                                       bool& out_empty) noexcept {
        out_empty = true;
        const uint32_t total_blocks =
            static_cast<uint32_t>((dir_disk.i_size + m_block_size - 1U) / m_block_size);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        Ext2DiskInode mutable_copy = dir_disk;
        bool unused_mod = false;

        for (uint32_t lblk = 0U; lblk < total_blocks; ++lblk) {
            uint64_t pblk = 0U;
            const int32_t brc =
                get_or_alloc_block(dir_ino, mutable_copy, lblk, false, pblk, unused_mod);
            if (brc != kOk) {
                return brc;
            }
            if (pblk == 0U) {
                continue;
            }
            const int32_t rrc = read_block(pblk, block_buf);
            if (rrc != kOk) {
                return rrc;
            }

            size_t off = 0U;
            while (off + sizeof(Ext2DirEntry2) <= m_block_size) {
                Ext2DirEntry2 ent{};
                std::memcpy(&ent, block_buf + off, sizeof(ent));
                if (ent.rec_len < sizeof(Ext2DirEntry2) || off + ent.rec_len > m_block_size) {
                    break;
                }
                if (ent.inode != 0U && off + sizeof(Ext2DirEntry2) + ent.name_len <= m_block_size) {
                    const auto* const ename =
                        reinterpret_cast<const char*>(block_buf + off + sizeof(ent));
                    const StringView sv(ename, ent.name_len);
                    if (sv != "." && sv != "..") {
                        out_empty = false;
                        return kOk;
                    }
                }
                off += ent.rec_len;
            }
        }

        return kOk;
    }

    [[nodiscard]] int32_t dir_add_entry(uint32_t dir_ino, Ext2DiskInode& dir_disk, StringView name,
                                        uint32_t child_ino, uint8_t file_type) noexcept {
        if (name.empty() || name.size() > 255U) {
            return kEnametoolong;
        }

        const uint16_t needed = dirent_min_len(name.size());
        const uint32_t total_blocks =
            static_cast<uint32_t>((dir_disk.i_size + m_block_size - 1U) / m_block_size);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        bool inode_mod = false;
        if ((dir_disk.i_flags & kExt2IndexFl) != 0U) {
            dir_disk.i_flags &= ~kExt2IndexFl;
            inode_mod = true;
        }

        for (uint32_t lblk = 0U; lblk < total_blocks; ++lblk) {
            uint64_t pblk = 0U;
            const int32_t brc = get_or_alloc_block(dir_ino, dir_disk, lblk, false, pblk, inode_mod);
            if (brc != kOk) {
                return brc;
            }
            if (pblk == 0U) {
                continue;
            }
            const int32_t rrc = read_block(pblk, block_buf);
            if (rrc != kOk) {
                return rrc;
            }

            size_t off = 0U;
            const bool has_tail =
                has_metadata_csum() && Ext4Csum::is_dir_tail(block_buf, m_block_size);
            const size_t usable_len =
                has_tail ? (m_block_size - Ext4Csum::kExt4DirTailSize) : m_block_size;
            while (off + sizeof(Ext2DirEntry2) <= usable_len) {
                Ext2DirEntry2 ent{};
                std::memcpy(&ent, block_buf + off, sizeof(ent));
                if (ent.rec_len < sizeof(Ext2DirEntry2) || off + ent.rec_len > usable_len) {
                    break;
                }

                if (ent.inode == 0U && ent.rec_len >= needed) {
                    ent.inode = child_ino;
                    ent.name_len = static_cast<uint8_t>(name.size());
                    ent.file_type = file_type;
                    std::memcpy(block_buf + off, &ent, sizeof(ent));
                    std::memcpy(block_buf + off + sizeof(ent), name.data(), name.size());
                    if (has_tail) {
                        Ext4Csum::write_dir_tail_csum(csum_seed(), dir_ino, dir_disk.i_generation,
                                                      block_buf, m_block_size);
                    }
                    const int32_t wrc = write_block(pblk, block_buf);
                    if (wrc != kOk) {
                        return wrc;
                    }
                    return inode_mod ? write_disk_inode(dir_ino, dir_disk) : kOk;
                }

                const uint16_t actual_len = dirent_min_len(ent.name_len);
                if (ent.inode != 0U && ent.rec_len >= actual_len + needed) {
                    const uint16_t new_rec_len = static_cast<uint16_t>(ent.rec_len - actual_len);
                    ent.rec_len = actual_len;
                    std::memcpy(block_buf + off, &ent, sizeof(ent));

                    const size_t new_off = off + actual_len;
                    Ext2DirEntry2 new_ent{
                        .inode = child_ino,
                        .rec_len = new_rec_len,
                        .name_len = static_cast<uint8_t>(name.size()),
                        .file_type = file_type,
                    };
                    std::memcpy(block_buf + new_off, &new_ent, sizeof(new_ent));
                    std::memcpy(block_buf + new_off + sizeof(new_ent), name.data(), name.size());
                    if (has_tail) {
                        Ext4Csum::write_dir_tail_csum(csum_seed(), dir_ino, dir_disk.i_generation,
                                                      block_buf, m_block_size);
                    }
                    const int32_t wrc = write_block(pblk, block_buf);
                    if (wrc != kOk) {
                        return wrc;
                    }
                    return inode_mod ? write_disk_inode(dir_ino, dir_disk) : kOk;
                }

                off += ent.rec_len;
            }
        }

        uint64_t new_pblk = 0U;
        const int32_t brc =
            get_or_alloc_block(dir_ino, dir_disk, total_blocks, true, new_pblk, inode_mod);
        if (brc != kOk) {
            return brc;
        }

        std::memset(block_buf, 0, m_block_size);
        const size_t new_usable =
            has_metadata_csum() ? (m_block_size - Ext4Csum::kExt4DirTailSize) : m_block_size;
        Ext2DirEntry2 new_ent{
            .inode = child_ino,
            .rec_len = static_cast<uint16_t>(new_usable),
            .name_len = static_cast<uint8_t>(name.size()),
            .file_type = file_type,
        };
        std::memcpy(block_buf, &new_ent, sizeof(new_ent));
        std::memcpy(block_buf + sizeof(new_ent), name.data(), name.size());
        if (has_metadata_csum()) {
            Ext4Csum::write_dir_tail_csum(csum_seed(), dir_ino, dir_disk.i_generation, block_buf,
                                          m_block_size);
        }

        const int32_t wrc = write_block(new_pblk, block_buf);
        if (wrc != kOk) {
            return wrc;
        }

        dir_disk.i_size += m_block_size;
        return write_disk_inode(dir_ino, dir_disk);
    }

    [[nodiscard]] int32_t dir_remove_entry(uint32_t dir_ino, const Ext2DiskInode& dir_disk,
                                           StringView name) noexcept {
        const uint32_t total_blocks =
            static_cast<uint32_t>((dir_disk.i_size + m_block_size - 1U) / m_block_size);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        Ext2DiskInode mutable_copy = dir_disk;
        bool unused_mod = false;

        for (uint32_t lblk = 0U; lblk < total_blocks; ++lblk) {
            uint64_t pblk = 0U;
            const int32_t brc =
                get_or_alloc_block(dir_ino, mutable_copy, lblk, false, pblk, unused_mod);
            if (brc != kOk) {
                return brc;
            }
            if (pblk == 0U) {
                continue;
            }
            const int32_t rrc = read_block(pblk, block_buf);
            if (rrc != kOk) {
                return rrc;
            }

            size_t off = 0U;
            size_t prev_off = kExt2MaxBlockSize;
            const bool has_tail =
                has_metadata_csum() && Ext4Csum::is_dir_tail(block_buf, m_block_size);
            const size_t usable_len =
                has_tail ? (m_block_size - Ext4Csum::kExt4DirTailSize) : m_block_size;
            while (off + sizeof(Ext2DirEntry2) <= usable_len) {
                Ext2DirEntry2 ent{};
                std::memcpy(&ent, block_buf + off, sizeof(ent));
                if (ent.rec_len < sizeof(Ext2DirEntry2) || off + ent.rec_len > usable_len) {
                    break;
                }
                if (ent.inode != 0U && ent.name_len == name.size() &&
                    off + sizeof(Ext2DirEntry2) + ent.name_len <= usable_len) {
                    const auto* const ename =
                        reinterpret_cast<const char*>(block_buf + off + sizeof(ent));
                    if (StringView(ename, ent.name_len) == name) {
                        if (prev_off != kExt2MaxBlockSize) {
                            Ext2DirEntry2 prev_ent{};
                            std::memcpy(&prev_ent, block_buf + prev_off, sizeof(prev_ent));
                            prev_ent.rec_len =
                                static_cast<uint16_t>(prev_ent.rec_len + ent.rec_len);
                            std::memcpy(block_buf + prev_off, &prev_ent, sizeof(prev_ent));
                        } else {
                            ent.inode = 0U;
                            std::memcpy(block_buf + off, &ent, sizeof(ent));
                        }
                        if (has_tail) {
                            Ext4Csum::write_dir_tail_csum(csum_seed(), dir_ino,
                                                          dir_disk.i_generation, block_buf,
                                                          m_block_size);
                        }
                        return write_block(pblk, block_buf);
                    }
                }
                prev_off = off;
                off += ent.rec_len;
            }
        }

        return kEnoent;
    }

    [[nodiscard]] int32_t dir_update_dotdot(const Ext2DiskInode& dir_disk, uint32_t new_parent_ino,
                                            uint32_t owner_ino) const noexcept {
        if (dir_disk.i_block[0] == 0U) {
            return kEio;
        }
        uint8_t block_buf[kExt2MaxBlockSize]{};
        const int32_t rrc = read_block(dir_disk.i_block[0], block_buf);
        if (rrc != kOk) {
            return rrc;
        }

        const bool has_tail = has_metadata_csum() && Ext4Csum::is_dir_tail(block_buf, m_block_size);
        const size_t usable_len =
            has_tail ? (m_block_size - Ext4Csum::kExt4DirTailSize) : m_block_size;
        size_t off = 0U;
        while (off + sizeof(Ext2DirEntry2) <= usable_len) {
            Ext2DirEntry2 ent{};
            std::memcpy(&ent, block_buf + off, sizeof(ent));
            if (ent.rec_len < sizeof(Ext2DirEntry2) || off + ent.rec_len > usable_len) {
                break;
            }
            if (ent.inode != 0U && ent.name_len == 2U &&
                off + sizeof(Ext2DirEntry2) + 2U <= usable_len) {
                const auto* const ename =
                    reinterpret_cast<const char*>(block_buf + off + sizeof(ent));
                if (ename[0] == '.' && ename[1] == '.') {
                    ent.inode = new_parent_ino;
                    std::memcpy(block_buf + off, &ent, sizeof(ent));
                    if (has_tail) {
                        Ext4Csum::write_dir_tail_csum(csum_seed(), owner_ino, dir_disk.i_generation,
                                                      block_buf, m_block_size);
                    }
                    return write_block(dir_disk.i_block[0], block_buf);
                }
            }
            off += ent.rec_len;
        }
        return kEnoent;
    }

    [[nodiscard]] bool has_metadata_csum() const noexcept {
        return m_is_ext4 &&
               (m_sb.s_feature_ro_compat & Ext4Csum::kExt4FeatRoCompatMetadataCsum) != 0U;
    }

    [[nodiscard]] uint32_t csum_seed() const noexcept { return Ext4Csum::csum_seed(m_sb.s_uuid); }

  private:
    void update_block_bitmap_csum(uint32_t grp, const uint8_t* bitmap) noexcept {
        const size_t bm_bytes = static_cast<size_t>(m_sb.s_blocks_per_group / 8U);
        const uint32_t crc = Ext4Csum::bitmap_csum(csum_seed(), bitmap, bm_bytes);
        m_bgdt[grp].bg_block_bitmap_csum_lo = static_cast<uint16_t>(crc & 0xFFFFU);
        if (m_desc_size >= 64U) {
            m_bgdt[grp].bg_block_bitmap_csum_hi = static_cast<uint16_t>((crc >> 16U) & 0xFFFFU);
        }
    }

    void update_inode_bitmap_csum(uint32_t grp, const uint8_t* bitmap) noexcept {
        const size_t bm_bytes = static_cast<size_t>(m_sb.s_inodes_per_group / 8U);
        const uint32_t crc = Ext4Csum::bitmap_csum(csum_seed(), bitmap, bm_bytes);
        m_bgdt[grp].bg_inode_bitmap_csum_lo = static_cast<uint16_t>(crc & 0xFFFFU);
        if (m_desc_size >= 64U) {
            m_bgdt[grp].bg_inode_bitmap_csum_hi = static_cast<uint16_t>((crc >> 16U) & 0xFFFFU);
        }
    }

    [[nodiscard]] uint32_t sectors_per_block() const noexcept { return m_block_size / 512U; }

    [[nodiscard]] int32_t write_superblock() noexcept {
        if (!m_active || m_dev == nullptr) {
            return kEio;
        }
        const size_t sec_size = m_dev->sector_size();
        if (sec_size == 0U || (sizeof(Ext2Superblock) % sec_size) != 0U ||
            (kExt2SuperblockOffset % sec_size) != 0U) {
            return kEio;
        }
        if (has_metadata_csum()) {
            m_sb.s_checksum = Ext4Csum::superblock_csum(reinterpret_cast<const uint8_t*>(&m_sb));
        }
        const uint64_t lba = kExt2SuperblockOffset / sec_size;
        const size_t count = sizeof(Ext2Superblock) / sec_size;
        if (m_dev->write_sectors(lba, count, &m_sb) != 0) {
            return kEio;
        }
        m_sb_dirty = false;
        return kOk;
    }

    [[nodiscard]] int32_t write_bgdt() noexcept {
        if (!m_active || m_dev == nullptr) {
            return kEio;
        }
        const uint32_t descs_per_block = m_block_size / m_desc_size;
        const size_t copy_sz =
            (m_desc_size < sizeof(Ext4BlockGroupDesc)) ? m_desc_size : sizeof(Ext4BlockGroupDesc);

        uint8_t block_buf[kExt2MaxBlockSize]{};
        const uint32_t bgdt_blocks = (m_group_count + descs_per_block - 1U) / descs_per_block;

        for (uint32_t blk_idx = 0U; blk_idx < bgdt_blocks; ++blk_idx) {
            const int32_t rrc = read_block(m_bgdt_start_block + blk_idx, block_buf);
            if (rrc != kOk) {
                return rrc;
            }
            const uint32_t first_grp = blk_idx * descs_per_block;
            for (uint32_t slot = 0U; slot < descs_per_block && (first_grp + slot) < m_group_count;
                 ++slot) {
                const uint32_t grp = first_grp + slot;
                // Recompute CRC-16 GDT checksum for ext4 uninit_bg (GDT_CSUM without
                // METADATA_CSUM).
                constexpr uint32_t kGdtCsumFlag = 0x0010U;
                constexpr uint32_t kMetadataCsumFlag = Ext4Csum::kExt4FeatRoCompatMetadataCsum;
                if (m_is_ext4 && (m_sb.s_feature_ro_compat & kMetadataCsumFlag) != 0U) {
                    const auto* const desc_bytes = reinterpret_cast<const uint8_t*>(&m_bgdt[grp]);
                    m_bgdt[grp].bg_checksum =
                        Ext4Csum::group_desc_csum(csum_seed(), grp, desc_bytes, copy_sz);
                } else if (m_is_ext4 && (m_sb.s_feature_ro_compat & kGdtCsumFlag) != 0U) {
                    auto crc16_update = [](uint16_t crc, const uint8_t* data,
                                           size_t len) noexcept -> uint16_t {
                        for (size_t i = 0U; i < len; ++i) {
                            crc = static_cast<uint16_t>(crc ^ data[i]);
                            for (uint32_t b = 0U; b < 8U; ++b) {
                                if ((crc & 1U) != 0U) {
                                    crc = static_cast<uint16_t>((static_cast<uint32_t>(crc) >> 1U) ^
                                                                0xA001U);
                                } else {
                                    crc = static_cast<uint16_t>(static_cast<uint32_t>(crc) >> 1U);
                                }
                            }
                        }
                        return crc;
                    };
                    uint16_t crc = crc16_update(0xFFFFU, m_sb.s_uuid, sizeof(m_sb.s_uuid));
                    const uint8_t grp_le[4] = {
                        static_cast<uint8_t>(grp & 0xFFU),
                        static_cast<uint8_t>((grp >> 8U) & 0xFFU),
                        static_cast<uint8_t>((grp >> 16U) & 0xFFU),
                        static_cast<uint8_t>((grp >> 24U) & 0xFFU),
                    };
                    crc = crc16_update(crc, grp_le, sizeof(grp_le));
                    const auto* const desc_bytes = reinterpret_cast<const uint8_t*>(&m_bgdt[grp]);
                    constexpr size_t kCsumOff = offsetof(Ext4BlockGroupDesc, bg_checksum);
                    crc = crc16_update(crc, desc_bytes, kCsumOff);
                    if (m_is_64bit && copy_sz > kCsumOff + sizeof(uint16_t)) {
                        crc = crc16_update(crc, desc_bytes + kCsumOff + sizeof(uint16_t),
                                           copy_sz - (kCsumOff + sizeof(uint16_t)));
                    }
                    m_bgdt[grp].bg_checksum = crc;
                }
                std::memcpy(block_buf + (static_cast<size_t>(slot) * m_desc_size), &m_bgdt[grp],
                            copy_sz);
            }
            const int32_t wrc = write_block(m_bgdt_start_block + blk_idx, block_buf);
            if (wrc != kOk) {
                return wrc;
            }
        }

        m_bgdt_dirty = false;
        return kOk;
    }

    [[nodiscard]] int32_t alloc_block(uint32_t preferred_group, uint64_t& out_block) noexcept {
        out_block = 0U;
        if (!m_active || total_free_blocks() == 0U) {
            return kEnospc;
        }

        uint8_t bitmap[kExt2MaxBlockSize]{};
        const uint32_t start_group = (preferred_group < m_group_count) ? preferred_group : 0U;
        const uint64_t blocks_cnt = total_blocks();

        for (uint32_t offset = 0U; offset < m_group_count; ++offset) {
            const uint32_t grp = (start_group + offset) % m_group_count;
            if (bg_free_blocks(grp) == 0U) {
                continue;
            }

            const uint64_t bbitmap_blk = bg_block_bitmap(grp);
            const int32_t rrc = read_block(bbitmap_blk, bitmap);
            if (rrc != kOk) {
                return rrc;
            }

            const uint64_t group_first_block =
                static_cast<uint64_t>(m_sb.s_first_data_block) +
                (static_cast<uint64_t>(grp) * m_sb.s_blocks_per_group);
            uint64_t blocks_in_group = m_sb.s_blocks_per_group;
            if (group_first_block + blocks_in_group > blocks_cnt) {
                blocks_in_group = blocks_cnt - group_first_block;
            }

            for (uint32_t bit = 0U; bit < blocks_in_group; ++bit) {
                const uint32_t byte_idx = bit / 8U;
                const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8U));
                if ((bitmap[byte_idx] & mask) == 0U) {
                    bitmap[byte_idx] |= mask;
                    const int32_t wrc = write_block(bbitmap_blk, bitmap);
                    if (wrc != kOk) {
                        return wrc;
                    }

                    if (m_is_ext4) {
                        constexpr uint32_t kExt4BgBlockUninit = 0x0002U;
                        m_bgdt[grp].bg_flags = static_cast<uint16_t>(
                            static_cast<uint32_t>(m_bgdt[grp].bg_flags) & ~kExt4BgBlockUninit);
                        if (has_metadata_csum()) {
                            update_block_bitmap_csum(grp, bitmap);
                        }
                    }
                    bg_add_free_blocks(grp, -1);
                    add_free_blocks(-1);
                    m_bgdt_dirty = true;
                    m_sb_dirty = true;

                    const uint64_t allocated = group_first_block + bit;

                    uint8_t zero_buf[kExt2MaxBlockSize]{};
                    const int32_t zrc = write_block(allocated, zero_buf);
                    if (zrc != kOk) {
                        return zrc;
                    }

                    out_block = allocated;
                    return kOk;
                }
            }
        }

        return kEnospc;
    }

    [[nodiscard]] int32_t free_block(uint64_t block_no) noexcept {
        const uint64_t blocks_cnt = total_blocks();
        if (!m_active || block_no < m_sb.s_first_data_block || block_no >= blocks_cnt) {
            return kEinval;
        }

        const uint64_t rel = block_no - m_sb.s_first_data_block;
        const uint32_t grp = static_cast<uint32_t>(rel / m_sb.s_blocks_per_group);
        const uint32_t bit = static_cast<uint32_t>(rel % m_sb.s_blocks_per_group);
        if (grp >= m_group_count) {
            return kEinval;
        }

        uint8_t bitmap[kExt2MaxBlockSize]{};
        const uint64_t bbitmap_blk = bg_block_bitmap(grp);
        const int32_t rrc = read_block(bbitmap_blk, bitmap);
        if (rrc != kOk) {
            return rrc;
        }

        const uint32_t byte_idx = bit / 8U;
        const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8U));
        if ((bitmap[byte_idx] & mask) == 0U) {
            return kOk;
        }

        bitmap[byte_idx] = static_cast<uint8_t>(bitmap[byte_idx] & ~static_cast<uint32_t>(mask));
        const int32_t wrc = write_block(bbitmap_blk, bitmap);
        if (wrc != kOk) {
            return wrc;
        }

        if (has_metadata_csum()) {
            update_block_bitmap_csum(grp, bitmap);
        }
        bg_add_free_blocks(grp, 1);
        add_free_blocks(1);
        m_bgdt_dirty = true;
        m_sb_dirty = true;
        return kOk;
    }

    Kernel::Drivers::Block::BlockDevice* m_dev{nullptr};
    Ext2Superblock m_sb{};
    Ext4BlockGroupDesc m_bgdt[kMaxBlockGroups]{};
    uint32_t m_block_size{1024U};
    uint32_t m_inode_size{128U};
    uint32_t m_desc_size{32U};
    uint32_t m_group_count{0U};
    uint32_t m_ptrs_per_block{256U};
    uint32_t m_bgdt_start_block{2U};
    bool m_is_ext4{false};
    bool m_has_extents{false};
    bool m_is_64bit{false};
    bool m_sb_dirty{false};
    bool m_bgdt_dirty{false};
    bool m_active{false};
    Kernel::Sync::Mutex m_fs_lock;
};

Ext2Filesystem g_ext2_fs[kMaxExt2Mounts]{};

[[nodiscard]] Ext2Filesystem* alloc_ext2_fs() noexcept {
    for (auto& slot : g_ext2_fs) {
        if (!slot.is_active()) {
            slot.reset();
            return &slot;
        }
    }
    return nullptr;
}

void free_ext2_fs(Ext2Filesystem* fs) noexcept {
    if (fs != nullptr) {
        fs->reset();
    }
}

[[nodiscard]] Ext2Filesystem* get_ext2_fs(const Superblock* sb) noexcept {
    if (sb == nullptr || sb->get_fs_private() == nullptr) {
        return nullptr;
    }
    return static_cast<Ext2Filesystem*>(sb->get_fs_private());
}

int32_t ext2_sync_fs(Superblock* sb) noexcept;
int32_t ext2_statfs(Superblock* sb, VfsStatfs* out) noexcept;
void ext2_destroy_inode(Inode* inode) noexcept;
int32_t ext2_lookup(Inode* dir, Dentry* target) noexcept;
int32_t ext2_create(Inode* dir, Dentry* target, uint32_t mode) noexcept;
int32_t ext2_mkdir(Inode* dir, Dentry* target, uint32_t mode) noexcept;
int32_t ext2_unlink(Inode* dir, Dentry* target) noexcept;
int32_t ext2_rmdir(Inode* dir, Dentry* target) noexcept;
int32_t ext2_rename(Inode* old_dir, Dentry* old_dentry, Inode* new_dir,
                    Dentry* new_dentry) noexcept;
int32_t ext2_truncate(Inode* inode, uint64_t new_size) noexcept;
int32_t ext2_fallocate(Inode* inode, uint32_t mode, uint64_t offset, uint64_t len) noexcept;
int32_t ext2_readlink(Inode* inode, char* buf, size_t buf_size, size_t* out_len) noexcept;
int32_t ext2_mknod(Inode* dir, Dentry* target, uint32_t mode, uint64_t rdev) noexcept;
int32_t ext2_symlink(Inode* dir, Dentry* target, StringView symname) noexcept;
int32_t ext2_link(Dentry* old_dentry, Inode* dir, Dentry* new_dentry) noexcept;
int64_t ext2_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept;
int64_t ext2_write(File* file, const void* buf, size_t count, uint64_t* offset) noexcept;
int32_t ext2_fsync(File* file, int32_t datasync) noexcept;
int32_t ext2_readdir(File* file, DirEntryInfo* out_entry) noexcept;

const SuperblockOperations kExt2SbOps{
    .sync_fs = ext2_sync_fs,
    .alloc_inode = nullptr,
    .destroy_inode = ext2_destroy_inode,
    .statfs = ext2_statfs,
};

const InodeOperations kExt2InodeOps{
    .lookup = ext2_lookup,
    .create = ext2_create,
    .mkdir = ext2_mkdir,
    .unlink = ext2_unlink,
    .rmdir = ext2_rmdir,
    .rename = ext2_rename,
    .truncate = ext2_truncate,
    .readlink = ext2_readlink,
    .mknod = ext2_mknod,
    .symlink = ext2_symlink,
    .link = ext2_link,
    .fallocate = ext2_fallocate,
};

const FileOperations kExt2FileOps{
    .read = ext2_read,
    .write = ext2_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = ext2_fsync,
    .readdir = ext2_readdir,
    .poll = nullptr,
};

[[nodiscard]] uint32_t ext2_now_secs() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    const uint64_t mono_ns = (freq > 0ULL) ? ((ticks / freq) * 1000000000ULL) : 0ULL;
    return Kernel::Time::wall_time_secs(mono_ns);
}

[[nodiscard]] RefPtr<Inode> load_vfs_inode(Superblock* sb, uint32_t ino) noexcept {
    auto* const fs = get_ext2_fs(sb);
    if (fs == nullptr) {
        return nullptr;
    }
    Ext2DiskInode disk{};
    if (fs->read_disk_inode(ino, disk) != kOk) {
        return nullptr;
    }

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(sb));
    if (!inode) {
        return nullptr;
    }
    inode->set_ino(ino);
    inode->set_mode(disk.i_mode);
    inode->set_uid(disk.i_uid);
    inode->set_gid(disk.i_gid);
    inode->set_size(Ext2Filesystem::inode_get_size(disk));
    inode->set_nlink(disk.i_links_count);
    inode->set_atime_ns(static_cast<uint64_t>(disk.i_atime) * 1000000000ULL);
    inode->set_mtime_ns(static_cast<uint64_t>(disk.i_mtime) * 1000000000ULL);
    inode->set_ctime_ns(static_cast<uint64_t>(disk.i_ctime) * 1000000000ULL);
    inode->set_i_ops(&kExt2InodeOps);
    inode->set_f_ops(&kExt2FileOps);
    return inode;
}

int32_t ext2_sync_fs(Superblock* sb) noexcept {
    auto* const fs = get_ext2_fs(sb);
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    return fs->sync_metadata();
}

int32_t ext2_statfs(Superblock* sb, VfsStatfs* out) noexcept {
    auto* const fs = get_ext2_fs(sb);
    if (fs == nullptr || out == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const Ext2Superblock& esb = fs->superblock();
    const uint64_t bfree = fs->total_free_blocks();
    const uint64_t rblocks = fs->total_r_blocks();
    const uint64_t bavail = (bfree > rblocks) ? (bfree - rblocks) : 0U;

    *out = VfsStatfs{};
    out->f_type = Kernel::UAPI::EXT2_SUPER_MAGIC;
    out->f_bsize = static_cast<int64_t>(fs->block_size());
    out->f_blocks = fs->total_blocks();
    out->f_bfree = bfree;
    out->f_bavail = bavail;
    out->f_files = esb.s_inodes_count;
    out->f_ffree = esb.s_free_inodes_count;
    out->f_namelen = static_cast<int64_t>(kMaxNameLen);
    out->f_frsize = static_cast<int64_t>(fs->block_size());
    out->f_flags = static_cast<int64_t>(sb->get_flags());
    return kOk;
}

void ext2_destroy_inode(Inode* inode) noexcept {
    if (inode == nullptr) {
        return;
    }
    auto* const fs = get_ext2_fs(inode->get_sb());
    if (fs != nullptr && inode->get_nlink() == 0U && inode->get_ino() != 0U) {
        const auto ino = static_cast<uint32_t>(inode->get_ino());
        Ext2DiskInode disk{};
        if (fs->read_disk_inode(ino, disk) == kOk) {
            fs->free_all_inode_blocks(disk);
            disk.i_size = 0U;
            disk.i_links_count = 0U;
            const uint32_t dtime = ext2_now_secs();
            disk.i_dtime = (dtime != 0U) ? dtime : 1U;
            (void)fs->write_disk_inode(ino, disk);
        }
        (void)fs->free_inode(ino, inode->is_dir());
    }
    inode->reset();
}

int32_t ext2_lookup(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());

    const auto dir_ino = static_cast<uint32_t>(dir->get_ino());
    Ext2DiskInode dir_disk{};
    const int32_t rrc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rrc != kOk) {
        return rrc;
    }

    uint32_t child_ino = 0U;
    const int32_t frc = fs->dir_find_entry(dir_ino, dir_disk, target->name_view(), child_ino);
    if (frc != kOk) {
        return frc;
    }

    auto child_vfs = load_vfs_inode(dir->get_sb(), child_ino);
    if (!child_vfs) {
        return kEnomem;
    }
    target->bind_inode(child_vfs.detach());
    return kOk;
}

int32_t ext2_create(Inode* dir, Dentry* target, uint32_t mode) noexcept {
    if (dir == nullptr || target == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const auto dir_ino = static_cast<uint32_t>(dir->get_ino());
    const uint32_t pref_grp = fs->preferred_group_for_ino(dir_ino);

    uint32_t new_ino = 0U;
    int32_t rc = fs->alloc_inode(pref_grp, false, new_ino);
    if (rc != kOk) {
        return rc;
    }

    Ext2DiskInode new_disk{};
    const uint32_t now = ext2_now_secs();
    new_disk.i_mode = static_cast<uint16_t>(kModeReg | (mode & 07777U));
    new_disk.i_links_count = 1U;
    new_disk.i_atime = now;
    new_disk.i_ctime = now;
    new_disk.i_mtime = now;
    fs->init_inode_extents(new_disk);
    rc = fs->write_disk_inode(new_ino, new_disk, true);
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    Ext2DiskInode dir_disk{};
    rc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    rc = fs->dir_add_entry(dir_ino, dir_disk, target->name_view(), new_ino, kExt2FtRegFile);
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    dir->set_size(dir_disk.i_size);
    auto vfs_ino = load_vfs_inode(dir->get_sb(), new_ino);
    if (!vfs_ino) {
        return kEnomem;
    }
    target->bind_inode(vfs_ino.detach());
    return kOk;
}

int32_t ext2_mknod(Inode* dir, Dentry* target, uint32_t mode, uint64_t /*rdev*/) noexcept {
    if (dir == nullptr || target == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const auto dir_ino = static_cast<uint32_t>(dir->get_ino());
    const uint32_t pref_grp = fs->preferred_group_for_ino(dir_ino);

    uint32_t new_ino = 0U;
    int32_t rc = fs->alloc_inode(pref_grp, false, new_ino);
    if (rc != kOk) {
        return rc;
    }

    const uint32_t node_type = ((mode & kModeTypeMask) != 0U) ? (mode & kModeTypeMask) : kModeReg;
    const uint32_t full_mode = node_type | (mode & 07777U);

    Ext2DiskInode new_disk{};
    const uint32_t now = ext2_now_secs();
    new_disk.i_mode = static_cast<uint16_t>(full_mode);
    new_disk.i_links_count = 1U;
    new_disk.i_atime = now;
    new_disk.i_ctime = now;
    new_disk.i_mtime = now;
    rc = fs->write_disk_inode(new_ino, new_disk);
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    Ext2DiskInode dir_disk{};
    rc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    rc = fs->dir_add_entry(dir_ino, dir_disk, target->name_view(), new_ino,
                           mode_to_ext2_ft(full_mode));
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    dir->set_size(dir_disk.i_size);
    auto vfs_ino = load_vfs_inode(dir->get_sb(), new_ino);
    if (!vfs_ino) {
        return kEnomem;
    }
    target->bind_inode(vfs_ino.detach());
    return kOk;
}

int32_t ext2_symlink(Inode* dir, Dentry* target, StringView symname) noexcept {
    if (dir == nullptr || target == nullptr || symname.empty()) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    if (symname.size() > fs->block_size()) {
        return kEnametoolong;
    }

    const auto dir_ino = static_cast<uint32_t>(dir->get_ino());
    const uint32_t pref_grp = fs->preferred_group_for_ino(dir_ino);
    uint32_t new_ino = 0U;
    int32_t rc = fs->alloc_inode(pref_grp, false, new_ino);
    if (rc != kOk) {
        return rc;
    }

    Ext2DiskInode new_disk{};
    const uint32_t now = ext2_now_secs();
    new_disk.i_mode = static_cast<uint16_t>(kModeLnk | 0777U);
    new_disk.i_links_count = 1U;
    new_disk.i_size = static_cast<uint32_t>(symname.size());
    new_disk.i_atime = now;
    new_disk.i_ctime = now;
    new_disk.i_mtime = now;

    if (symname.size() <= sizeof(new_disk.i_block)) {
        std::memcpy(new_disk.i_block, symname.data(), symname.size());
    } else {
        fs->init_inode_extents(new_disk);
        uint64_t phys_blk = 0U;
        bool mod = false;
        rc = fs->get_or_alloc_block(new_ino, new_disk, 0U, true, phys_blk, mod);
        if (rc != kOk) {
            (void)fs->free_inode(new_ino, false);
            return rc;
        }
        uint8_t blk_buf[kExt2MaxBlockSize]{};
        std::memcpy(blk_buf, symname.data(), symname.size());
        rc = fs->write_block(phys_blk, blk_buf);
        if (rc != kOk) {
            fs->free_all_inode_blocks(new_disk);
            (void)fs->free_inode(new_ino, false);
            return rc;
        }
    }

    rc = fs->write_disk_inode(new_ino, new_disk, true);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    Ext2DiskInode dir_disk{};
    rc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    rc = fs->dir_add_entry(dir_ino, dir_disk, target->name_view(), new_ino, kExt2FtSymlink);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, false);
        return rc;
    }

    dir->set_size(dir_disk.i_size);
    auto vfs_ino = load_vfs_inode(dir->get_sb(), new_ino);
    if (!vfs_ino) {
        return kEnomem;
    }
    target->bind_inode(vfs_ino.detach());
    return kOk;
}

int32_t ext2_readlink(Inode* inode, char* buf, size_t buf_size, size_t* out_len) noexcept {
    if (inode == nullptr || !inode->is_symlink() || buf == nullptr || out_len == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(inode->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    Ext2DiskInode disk{};
    const int32_t rc = fs->read_disk_inode(static_cast<uint32_t>(inode->get_ino()), disk);
    if (rc != kOk) {
        return rc;
    }

    const size_t target_len = disk.i_size;
    const size_t copy_len = (target_len < buf_size) ? target_len : buf_size;
    if (disk.i_blocks == 0U && target_len <= sizeof(disk.i_block)) {
        std::memcpy(buf, disk.i_block, copy_len);
    } else {
        uint64_t pblk = 0U;
        bool unused_mod = false;
        const int32_t brc = fs->get_or_alloc_block(static_cast<uint32_t>(inode->get_ino()), disk,
                                                   0U, false, pblk, unused_mod);
        if (brc != kOk) {
            return brc;
        }
        if (pblk != 0U) {
            uint8_t blk_buf[kExt2MaxBlockSize]{};
            const int32_t rrc = fs->read_block(pblk, blk_buf);
            if (rrc != kOk) {
                return rrc;
            }
            std::memcpy(buf, blk_buf, copy_len);
        }
    }
    *out_len = copy_len;
    return kOk;
}

int32_t ext2_link(Dentry* old_dentry, Inode* dir, Dentry* new_dentry) noexcept {
    if (old_dentry == nullptr || dir == nullptr || new_dentry == nullptr ||
        old_dentry->get_inode() == nullptr) {
        return kEinval;
    }
    Inode* const old_inode = old_dentry->get_inode();
    if (old_inode->is_dir()) {
        return kEperm;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());

    const auto old_ino = static_cast<uint32_t>(old_inode->get_ino());
    Ext2DiskInode old_disk{};
    int32_t rc = fs->read_disk_inode(old_ino, old_disk);
    if (rc != kOk) {
        return rc;
    }
    ++old_disk.i_links_count;
    rc = fs->write_disk_inode(old_ino, old_disk);
    if (rc != kOk) {
        return rc;
    }

    const auto dir_ino = static_cast<uint32_t>(dir->get_ino());
    Ext2DiskInode dir_disk{};
    rc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rc != kOk) {
        --old_disk.i_links_count;
        (void)fs->write_disk_inode(old_ino, old_disk);
        return rc;
    }

    rc = fs->dir_add_entry(dir_ino, dir_disk, new_dentry->name_view(), old_ino,
                           mode_to_ext2_ft(old_inode->get_mode()));
    if (rc != kOk) {
        --old_disk.i_links_count;
        (void)fs->write_disk_inode(old_ino, old_disk);
        return rc;
    }

    old_inode->set_nlink(old_disk.i_links_count);
    old_inode->retain();
    new_dentry->bind_inode(old_inode);
    dir->set_size(dir_disk.i_size);
    return kOk;
}

int32_t ext2_mkdir(Inode* dir, Dentry* target, uint32_t mode) noexcept {
    if (dir == nullptr || target == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const auto parent_ino = static_cast<uint32_t>(dir->get_ino());
    const uint32_t pref_grp = fs->preferred_group_for_ino(parent_ino);

    uint32_t new_ino = 0U;
    int32_t rc = fs->alloc_inode(pref_grp, true, new_ino);
    if (rc != kOk) {
        return rc;
    }

    const uint32_t blk_sz = fs->block_size();
    Ext2DiskInode new_disk{};
    const uint32_t now = ext2_now_secs();
    new_disk.i_mode = static_cast<uint16_t>(kModeDir | (mode & 07777U));
    new_disk.i_size = blk_sz;
    new_disk.i_links_count = 2U;
    new_disk.i_atime = now;
    new_disk.i_ctime = now;
    new_disk.i_mtime = now;
    fs->init_inode_extents(new_disk);

    uint64_t dir_blk = 0U;
    bool unused_mod = false;
    rc = fs->get_or_alloc_block(new_ino, new_disk, 0U, true, dir_blk, unused_mod);
    if (rc != kOk) {
        (void)fs->free_inode(new_ino, true);
        return rc;
    }

    uint8_t block_buf[kExt2MaxBlockSize]{};
    const uint16_t dot_len = dirent_min_len(1U);
    Ext2DirEntry2 dot_ent{
        .inode = new_ino,
        .rec_len = dot_len,
        .name_len = 1U,
        .file_type = kExt2FtDir,
    };
    std::memcpy(block_buf, &dot_ent, sizeof(dot_ent));
    block_buf[sizeof(dot_ent)] = '.';

    const size_t dotdot_usable =
        fs->has_metadata_csum() ? (blk_sz - Ext4Csum::kExt4DirTailSize) : blk_sz;
    Ext2DirEntry2 dotdot_ent{
        .inode = parent_ino,
        .rec_len = static_cast<uint16_t>(dotdot_usable - dot_len),
        .name_len = 2U,
        .file_type = kExt2FtDir,
    };
    std::memcpy(block_buf + dot_len, &dotdot_ent, sizeof(dotdot_ent));
    block_buf[dot_len + sizeof(dotdot_ent)] = '.';
    block_buf[dot_len + sizeof(dotdot_ent) + 1U] = '.';
    if (fs->has_metadata_csum()) {
        Ext4Csum::write_dir_tail_csum(fs->csum_seed(), new_ino, new_disk.i_generation, block_buf,
                                      blk_sz);
    }

    rc = fs->write_block(dir_blk, block_buf);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, true);
        return rc;
    }

    rc = fs->write_disk_inode(new_ino, new_disk, true);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, true);
        return rc;
    }

    Ext2DiskInode parent_disk{};
    rc = fs->read_disk_inode(parent_ino, parent_disk);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, true);
        return rc;
    }

    rc = fs->dir_add_entry(parent_ino, parent_disk, target->name_view(), new_ino, kExt2FtDir);
    if (rc != kOk) {
        fs->free_all_inode_blocks(new_disk);
        (void)fs->free_inode(new_ino, true);
        return rc;
    }

    ++parent_disk.i_links_count;
    rc = fs->write_disk_inode(parent_ino, parent_disk);
    if (rc != kOk) {
        return rc;
    }

    dir->set_nlink(parent_disk.i_links_count);
    dir->set_size(parent_disk.i_size);

    auto vfs_ino = load_vfs_inode(dir->get_sb(), new_ino);
    if (!vfs_ino) {
        return kEnomem;
    }
    target->bind_inode(vfs_ino.detach());
    return kOk;
}

int32_t ext2_unlink(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr || target->get_inode() == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const auto dir_ino = static_cast<uint32_t>(dir->get_ino());

    Ext2DiskInode dir_disk{};
    int32_t rc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rc != kOk) {
        return rc;
    }

    rc = fs->dir_remove_entry(dir_ino, dir_disk, target->name_view());
    if (rc != kOk) {
        return rc;
    }

    Inode* const child_vfs = target->get_inode();
    const auto child_ino = static_cast<uint32_t>(child_vfs->get_ino());
    Ext2DiskInode child_disk{};
    rc = fs->read_disk_inode(child_ino, child_disk);
    if (rc != kOk) {
        return rc;
    }

    if (child_disk.i_links_count > 0U) {
        --child_disk.i_links_count;
    }
    child_vfs->set_nlink(child_disk.i_links_count);
    return fs->write_disk_inode(child_ino, child_disk);
}

int32_t ext2_rmdir(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr || target->get_inode() == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const auto parent_ino = static_cast<uint32_t>(dir->get_ino());
    Inode* const child_vfs = target->get_inode();
    const auto child_ino = static_cast<uint32_t>(child_vfs->get_ino());

    Ext2DiskInode child_disk{};
    int32_t rc = fs->read_disk_inode(child_ino, child_disk);
    if (rc != kOk) {
        return rc;
    }

    bool empty = false;
    rc = fs->dir_is_empty(child_ino, child_disk, empty);
    if (rc != kOk) {
        return rc;
    }
    if (!empty) {
        return kEnotempty;
    }

    Ext2DiskInode parent_disk{};
    rc = fs->read_disk_inode(parent_ino, parent_disk);
    if (rc != kOk) {
        return rc;
    }

    rc = fs->dir_remove_entry(parent_ino, parent_disk, target->name_view());
    if (rc != kOk) {
        return rc;
    }

    if (parent_disk.i_links_count > 0U) {
        --parent_disk.i_links_count;
    }
    rc = fs->write_disk_inode(parent_ino, parent_disk);
    if (rc != kOk) {
        return rc;
    }
    dir->set_nlink(parent_disk.i_links_count);

    child_disk.i_links_count = 0U;
    child_vfs->set_nlink(0U);
    return fs->write_disk_inode(child_ino, child_disk);
}

int32_t ext2_rename(Inode* old_dir, Dentry* old_dentry, Inode* new_dir,
                    Dentry* new_dentry) noexcept {
    if (old_dir == nullptr || old_dentry == nullptr || old_dentry->get_inode() == nullptr ||
        new_dir == nullptr || new_dentry == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(old_dir->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    const auto old_dir_ino = static_cast<uint32_t>(old_dir->get_ino());
    const auto new_dir_ino = static_cast<uint32_t>(new_dir->get_ino());
    Inode* const src_vfs = old_dentry->get_inode();
    const auto src_ino = static_cast<uint32_t>(src_vfs->get_ino());

    Ext2DiskInode new_dir_disk{};
    int32_t rc = fs->read_disk_inode(new_dir_ino, new_dir_disk);
    if (rc != kOk) {
        return rc;
    }

    if (Inode* const dst_vfs = new_dentry->get_inode(); dst_vfs != nullptr) {
        const auto dst_ino = static_cast<uint32_t>(dst_vfs->get_ino());
        Ext2DiskInode dst_disk{};
        rc = fs->read_disk_inode(dst_ino, dst_disk);
        if (rc != kOk) {
            return rc;
        }
        if (dst_vfs->is_dir()) {
            bool empty = false;
            rc = fs->dir_is_empty(dst_ino, dst_disk, empty);
            if (rc != kOk) {
                return rc;
            }
            if (!empty) {
                return kEnotempty;
            }
            if (new_dir_disk.i_links_count > 0U) {
                --new_dir_disk.i_links_count;
            }
            dst_disk.i_links_count = 0U;
        } else if (dst_disk.i_links_count > 0U) {
            --dst_disk.i_links_count;
        }

        rc = fs->dir_remove_entry(new_dir_ino, new_dir_disk, new_dentry->name_view());
        if (rc != kOk) {
            return rc;
        }
        dst_vfs->set_nlink(dst_disk.i_links_count);
        rc = fs->write_disk_inode(dst_ino, dst_disk);
        if (rc != kOk) {
            return rc;
        }
    }

    const uint8_t ft = mode_to_ext2_ft(src_vfs->get_mode());
    rc = fs->dir_add_entry(new_dir_ino, new_dir_disk, new_dentry->name_view(), src_ino, ft);
    if (rc != kOk) {
        return rc;
    }

    Ext2DiskInode old_dir_disk{};
    rc = fs->read_disk_inode(old_dir_ino, old_dir_disk);
    if (rc != kOk) {
        return rc;
    }

    rc = fs->dir_remove_entry(old_dir_ino, old_dir_disk, old_dentry->name_view());
    if (rc != kOk) {
        return rc;
    }

    if (src_vfs->is_dir() && old_dir_ino != new_dir_ino) {
        Ext2DiskInode src_disk{};
        rc = fs->read_disk_inode(src_ino, src_disk);
        if (rc != kOk) {
            return rc;
        }
        rc = fs->dir_update_dotdot(src_disk, new_dir_ino, src_ino);
        if (rc != kOk) {
            return rc;
        }
        if (old_dir_disk.i_links_count > 0U) {
            --old_dir_disk.i_links_count;
        }
        ++new_dir_disk.i_links_count;
        rc = fs->write_disk_inode(old_dir_ino, old_dir_disk);
        if (rc != kOk) {
            return rc;
        }
        old_dir->set_nlink(old_dir_disk.i_links_count);
    }

    rc = fs->write_disk_inode(new_dir_ino, new_dir_disk);
    if (rc != kOk) {
        return rc;
    }
    new_dir->set_nlink(new_dir_disk.i_links_count);
    new_dir->set_size(new_dir_disk.i_size);
    return kOk;
}

int32_t ext2_truncate(Inode* inode, uint64_t new_size) noexcept {
    if (inode == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(inode->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    if (inode->is_dir()) {
        return kEisdir;
    }
    if (new_size > UINT32_MAX) {
        return kEnospc;
    }

    const auto ino = static_cast<uint32_t>(inode->get_ino());
    Ext2DiskInode disk{};
    int32_t rc = fs->read_disk_inode(ino, disk);
    if (rc != kOk) {
        return rc;
    }

    const uint32_t blk_sz = fs->block_size();
    const uint64_t old_size = Ext2Filesystem::inode_get_size(disk);
    if (new_size == 0U) {
        fs->free_all_inode_blocks(disk);
    } else if (new_size < old_size) {
        const uint32_t keep_blocks = static_cast<uint32_t>((new_size + blk_sz - 1U) / blk_sz);
        const uint32_t old_blocks = static_cast<uint32_t>((old_size + blk_sz - 1U) / blk_sz);

        const size_t tail_off = static_cast<size_t>(new_size % blk_sz);
        if (tail_off != 0U && keep_blocks > 0U) {
            uint64_t last_pblk = 0U;
            bool unused_mod = false;
            if (fs->get_or_alloc_block(ino, disk, keep_blocks - 1U, false, last_pblk, unused_mod) ==
                    kOk &&
                last_pblk != 0U) {
                uint8_t block_buf[kExt2MaxBlockSize]{};
                if (fs->read_block(last_pblk, block_buf) == kOk) {
                    std::memset(block_buf + tail_off, 0, blk_sz - tail_off);
                    (void)fs->write_block(last_pblk, block_buf);
                }
            }
        }

        fs->truncate_inode_blocks(disk, keep_blocks, old_blocks);
    }

    Ext2Filesystem::inode_set_size(disk, new_size);
    rc = fs->write_disk_inode(ino, disk);
    if (rc != kOk) {
        return rc;
    }

    inode->set_size(new_size);
    return kOk;
}

int32_t ext2_fallocate(Inode* inode, uint32_t mode, uint64_t offset, uint64_t len) noexcept {
    if (inode == nullptr) {
        return kEinval;
    }
    if ((mode & ~Kernel::UAPI::FALLOC_FL_KEEP_SIZE) != 0U) {
        return kEopnotsupp;
    }
    auto* const fs = get_ext2_fs(inode->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    if (len == 0U || offset > UINT32_MAX || len > (UINT32_MAX - offset)) {
        return kEnospc;
    }

    const auto ino = static_cast<uint32_t>(inode->get_ino());
    Ext2DiskInode disk{};
    int32_t rc = fs->read_disk_inode(ino, disk);
    if (rc != kOk) {
        return rc;
    }

    const uint64_t end_size = offset + len;
    const uint32_t blk_sz = fs->block_size();
    const uint32_t first_blk = static_cast<uint32_t>(offset / blk_sz);
    const uint32_t last_blk = static_cast<uint32_t>((end_size - 1U) / blk_sz);
    bool disk_modified = false;
    uint8_t zero_blk[kExt2MaxBlockSize]{};

    for (uint32_t blk_idx = first_blk; blk_idx <= last_blk; ++blk_idx) {
        uint64_t pblk = 0U;
        bool unused_mod = false;
        rc = fs->get_or_alloc_block(ino, disk, blk_idx, false, pblk, unused_mod);
        if (rc != kOk) {
            return rc;
        }
        if (pblk == 0U) {
            rc = fs->get_or_alloc_block(ino, disk, blk_idx, true, pblk, disk_modified);
            if (rc != kOk) {
                return rc;
            }
            if (pblk != 0U) {
                (void)fs->write_block(pblk, zero_blk);
            }
        }
    }

    if ((mode & Kernel::UAPI::FALLOC_FL_KEEP_SIZE) == 0U &&
        end_size > Ext2Filesystem::inode_get_size(disk)) {
        Ext2Filesystem::inode_set_size(disk, end_size);
        inode->set_size(end_size);
        disk_modified = true;
    }
    if (disk_modified) {
        return fs->write_disk_inode(ino, disk);
    }
    return kOk;
}

int64_t ext2_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr) {
        return kEinval;
    }
    Inode* const inode = file->get_inode();
    auto* const fs = get_ext2_fs(inode->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    if (inode->is_dir()) {
        return kEisdir;
    }
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }

    const auto ino = static_cast<uint32_t>(inode->get_ino());
    Ext2DiskInode disk{};
    const int32_t rrc = fs->read_disk_inode(ino, disk);
    if (rrc != kOk) {
        return rrc;
    }

    const uint64_t file_size = Ext2Filesystem::inode_get_size(disk);
    if (*offset >= file_size) {
        return 0;
    }

    const uint32_t blk_sz = fs->block_size();
    const uint64_t avail = file_size - *offset;
    const size_t to_read =
        (static_cast<uint64_t>(count) < avail) ? count : static_cast<size_t>(avail);

    auto* const dst = static_cast<uint8_t*>(buf);
    uint8_t block_buf[kExt2MaxBlockSize]{};
    size_t total_read = 0U;
    bool unused_mod = false;

    while (total_read < to_read) {
        const uint32_t lblk = static_cast<uint32_t>(*offset / blk_sz);
        const size_t boff = static_cast<size_t>(*offset % blk_sz);
        const size_t brem = blk_sz - boff;
        const size_t rem = to_read - total_read;

        if ((disk.i_flags & kExt4ExtentsFl) != 0U && boff == 0U && rem >= blk_sz) {
            uint64_t pblk = 0U;
            bool unwritten = false;
            uint32_t contig = 0U;
            const int32_t lrc = fs->extent_lookup(disk, lblk, pblk, unwritten, &contig);
            if (lrc != kOk) {
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : lrc;
            }
            if (!unwritten && pblk != 0U && contig > 1U) {
                const size_t max_blocks = rem / blk_sz;
                const size_t run_blocks = (contig < max_blocks) ? contig : max_blocks;
                const int32_t run_rc = fs->read_blocks(pblk, run_blocks, dst + total_read);
                if (run_rc != kOk) {
                    return (total_read > 0U) ? static_cast<int64_t>(total_read) : run_rc;
                }
                const size_t run_bytes = run_blocks * blk_sz;
                *offset += run_bytes;
                total_read += run_bytes;
                continue;
            }
        }

        const size_t chunk = (rem < brem) ? rem : brem;

        uint64_t pblk = 0U;
        const int32_t brc = fs->get_or_alloc_block(ino, disk, lblk, false, pblk, unused_mod);
        if (brc != kOk) {
            return (total_read > 0U) ? static_cast<int64_t>(total_read) : brc;
        }

        if (pblk == 0U) {
            std::memset(dst + total_read, 0, chunk);
        } else {
            const int32_t rc = fs->read_block(pblk, block_buf);
            if (rc != kOk) {
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : rc;
            }
            std::memcpy(dst + total_read, block_buf + boff, chunk);
        }

        *offset += chunk;
        total_read += chunk;
    }

    return static_cast<int64_t>(total_read);
}

int64_t ext2_write(File* file, const void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr) {
        return kEinval;
    }
    Inode* const inode = file->get_inode();
    auto* const fs = get_ext2_fs(inode->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    if (inode->is_dir()) {
        return kEisdir;
    }
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }

    const auto ino = static_cast<uint32_t>(inode->get_ino());
    Ext2DiskInode disk{};
    const int32_t rrc = fs->read_disk_inode(ino, disk);
    if (rrc != kOk) {
        return rrc;
    }

    const uint32_t blk_sz = fs->block_size();
    const auto* const src = static_cast<const uint8_t*>(buf);
    uint8_t block_buf[kExt2MaxBlockSize]{};
    size_t total_written = 0U;
    bool inode_mod = false;

    while (total_written < count) {
        const uint32_t lblk = static_cast<uint32_t>(*offset / blk_sz);
        const size_t boff = static_cast<size_t>(*offset % blk_sz);
        const size_t brem = blk_sz - boff;
        const size_t rem = count - total_written;
        const size_t chunk = (rem < brem) ? rem : brem;

        uint64_t pblk = 0U;
        const int32_t brc = fs->get_or_alloc_block(ino, disk, lblk, true, pblk, inode_mod);
        if (brc != kOk) {
            if (inode_mod) {
                (void)fs->write_disk_inode(ino, disk);
            }
            return (total_written > 0U) ? static_cast<int64_t>(total_written) : brc;
        }

        if (chunk < blk_sz) {
            const int32_t rc = fs->read_block(pblk, block_buf);
            if (rc != kOk) {
                if (inode_mod) {
                    (void)fs->write_disk_inode(ino, disk);
                }
                return (total_written > 0U) ? static_cast<int64_t>(total_written) : rc;
            }
        }

        std::memcpy(block_buf + boff, src + total_written, chunk);
        const int32_t wrc = fs->write_block(pblk, block_buf);
        if (wrc != kOk) {
            if (inode_mod) {
                (void)fs->write_disk_inode(ino, disk);
            }
            return (total_written > 0U) ? static_cast<int64_t>(total_written) : wrc;
        }

        *offset += chunk;
        total_written += chunk;
    }

    if (*offset > Ext2Filesystem::inode_get_size(disk)) {
        Ext2Filesystem::inode_set_size(disk, *offset);
        inode->set_size(*offset);
        inode_mod = true;
    }

    if (inode_mod) {
        const int32_t irc = fs->write_disk_inode(ino, disk);
        if (irc != kOk) {
            return irc;
        }
    }

    return static_cast<int64_t>(total_written);
}

int32_t ext2_fsync(File* file, int32_t /*datasync*/) noexcept {
    if (file == nullptr || file->get_inode() == nullptr) {
        return kEbadf;
    }
    auto* const fs = get_ext2_fs(file->get_inode()->get_sb());
    if (fs == nullptr) {
        return kEbadf;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());
    return fs->sync_metadata();
}

int32_t ext2_readdir(File* file, DirEntryInfo* out_entry) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || out_entry == nullptr) {
        return kEinval;
    }
    auto* const fs = get_ext2_fs(file->get_inode()->get_sb());
    if (fs == nullptr) {
        return kEinval;
    }
    const Kernel::Sync::MutexGuard fs_guard(fs->lock());

    const auto dir_ino = static_cast<uint32_t>(file->get_inode()->get_ino());
    Ext2DiskInode dir_disk{};
    const int32_t rrc = fs->read_disk_inode(dir_ino, dir_disk);
    if (rrc != kOk) {
        return rrc;
    }

    const uint32_t blk_sz = fs->block_size();
    const uint32_t total_blocks = static_cast<uint32_t>((dir_disk.i_size + blk_sz - 1U) / blk_sz);

    uint8_t block_buf[kExt2MaxBlockSize]{};
    const uint64_t target_idx = file->get_offset();
    uint64_t logical_idx = 0U;
    bool unused_mod = false;

    for (uint32_t lblk = 0U; lblk < total_blocks; ++lblk) {
        uint64_t pblk = 0U;
        const int32_t brc =
            fs->get_or_alloc_block(dir_ino, dir_disk, lblk, false, pblk, unused_mod);
        if (brc != kOk) {
            return brc;
        }
        if (pblk == 0U) {
            continue;
        }
        const int32_t rc = fs->read_block(pblk, block_buf);
        if (rc != kOk) {
            return rc;
        }

        size_t off = 0U;
        while (off + sizeof(Ext2DirEntry2) <= blk_sz) {
            Ext2DirEntry2 ent{};
            std::memcpy(&ent, block_buf + off, sizeof(ent));
            if (ent.rec_len < sizeof(Ext2DirEntry2) || off + ent.rec_len > blk_sz) {
                break;
            }
            if (ent.inode != 0U && ent.name_len > 0U &&
                off + sizeof(Ext2DirEntry2) + ent.name_len <= blk_sz) {
                const auto* const ename =
                    reinterpret_cast<const char*>(block_buf + off + sizeof(ent));
                const StringView sv(ename, ent.name_len);
                if (sv != "." && sv != "..") {
                    if (logical_idx == target_idx) {
                        out_entry->ino = ent.inode;
                        out_entry->type = ext2_ft_to_vfs_type(ent.file_type);
                        const size_t copy_len =
                            (ent.name_len < kMaxNameLen) ? ent.name_len : kMaxNameLen;
                        for (size_t i = 0U; i < copy_len; ++i) {
                            out_entry->name[i] = ename[i];
                        }
                        out_entry->name[copy_len] = '\0';
                        file->set_offset(target_idx + 1U);
                        return kOk;
                    }
                    ++logical_idx;
                }
            }
            off += ent.rec_len;
        }
    }

    return kEnoent;
}

void release_dentry_subtree(Dentry* node) noexcept {
    if (node == nullptr) {
        return;
    }
    Dentry* child = node->get_first_child();
    while (child != nullptr) {
        Dentry* const next = child->get_next_sibling();
        child->detach();
        release_dentry_subtree(child);
        child = next;
    }
    node->release();
}

} // namespace

void ext2_reset() noexcept {
    for (auto& slot : g_ext2_fs) {
        slot.reset();
    }
}

int32_t ext2_create_sb(Kernel::Drivers::Block::BlockDevice* dev, Superblock** out_sb,
                       uint32_t mount_flags) noexcept {
    if (dev == nullptr || out_sb == nullptr) {
        return kEinval;
    }
    *out_sb = nullptr;

    Ext2Filesystem* const fs = alloc_ext2_fs();
    if (fs == nullptr) {
        return kEnomem;
    }

    const int32_t mrc = fs->mount_device(dev, mount_flags);
    if (mrc != kOk) {
        free_ext2_fs(fs);
        return mrc;
    }

    Superblock* const superblock = vfs_alloc_superblock();
    if (superblock == nullptr) {
        free_ext2_fs(fs);
        return kEnomem;
    }
    superblock->set_fs_type(fs->is_ext4() ? "ext4" : "ext2");
    superblock->set_block_size(fs->block_size());
    superblock->set_flags(mount_flags);
    superblock->set_ops(&kExt2SbOps);
    superblock->set_fs_private(fs);

    auto root_inode = load_vfs_inode(superblock, kExt2RootIno);
    if (!root_inode || !root_inode->is_dir()) {
        vfs_free_superblock(superblock);
        free_ext2_fs(fs);
        return kEinval;
    }

    auto root_dentry = RefPtr<Dentry>::adopt(
        vfs_alloc_dentry(superblock, nullptr, fs->is_ext4() ? "ext4" : "ext2"));
    if (!root_dentry) {
        vfs_free_superblock(superblock);
        free_ext2_fs(fs);
        return kEnomem;
    }
    root_dentry->bind_inode(root_inode.detach());
    superblock->set_root(root_dentry.detach());

    *out_sb = superblock;
    return kOk;
}

int32_t ext4_create_sb(Kernel::Drivers::Block::BlockDevice* dev, Superblock** out_sb,
                       uint32_t mount_flags) noexcept {
    return ext2_create_sb(dev, out_sb, mount_flags);
}

int32_t ext2_mount(Kernel::Drivers::Block::BlockDevice* dev, StringView mount_path,
                   Superblock** out_sb, uint32_t mount_flags) noexcept {
    Superblock* sb = nullptr;
    const int32_t crc = ext2_create_sb(dev, &sb, mount_flags);
    if (crc != kOk) {
        return crc;
    }

    const int32_t mrc = vfs_mount(mount_path, sb);
    if (mrc != kOk) {
        release_dentry_subtree(sb->get_root());
        free_ext2_fs(get_ext2_fs(sb));
        vfs_free_superblock(sb);
        return mrc;
    }

    if (out_sb != nullptr) {
        *out_sb = sb;
    }
    return kOk;
}

int32_t ext4_mount(Kernel::Drivers::Block::BlockDevice* dev, StringView mount_path,
                   Superblock** out_sb, uint32_t mount_flags) noexcept {
    return ext2_mount(dev, mount_path, out_sb, mount_flags);
}

int32_t ext2_umount(StringView mount_path, Superblock* sb) noexcept {
    const int32_t urc = vfs_umount(mount_path);
    if (urc != kOk) {
        return urc;
    }
    if (sb != nullptr) {
        release_dentry_subtree(sb->get_root());
        free_ext2_fs(get_ext2_fs(sb));
        vfs_free_superblock(sb);
    }
    return kOk;
}

} // namespace Kernel::FS