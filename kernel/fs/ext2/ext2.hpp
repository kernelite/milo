// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/block/block_device.hpp"
#include "fs/Vfs.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::FS {

inline constexpr uint16_t kExt2SuperMagic = 0xEF53U;
inline constexpr uint16_t kExt4ExtentMagic = 0xF30AU;
inline constexpr uint32_t kExt2RootIno = 2U;
inline constexpr size_t kExt2SuperblockOffset = 1024U;
inline constexpr size_t kExt2MaxBlockSize = 4096U;

// Superblock compat feature flags
inline constexpr uint32_t kExt2FeatCompatDirPrealloc = 0x0001U;
inline constexpr uint32_t kExt2FeatCompatImagicInodes = 0x0002U;
inline constexpr uint32_t kExt3FeatCompatHasJournal = 0x0004U;
inline constexpr uint32_t kExt2FeatCompatExtAttr = 0x0008U;
inline constexpr uint32_t kExt2FeatCompatResizeInode = 0x0010U;
inline constexpr uint32_t kExt2FeatCompatDirIndex = 0x0020U;
inline constexpr uint32_t kExt4FeatCompatSparseSuper2 = 0x0200U;

// Superblock incompat feature flags
inline constexpr uint32_t kExt2FeatIncompatCompression = 0x0001U;
inline constexpr uint32_t kExt2FeatIncompatFiletype = 0x0002U;
inline constexpr uint32_t kExt3FeatIncompatRecover = 0x0004U;
inline constexpr uint32_t kExt3FeatIncompatJournalDev = 0x0008U;
inline constexpr uint32_t kExt2FeatIncompatMetaBg = 0x0010U;
inline constexpr uint32_t kExt4FeatIncompatExtents = 0x0040U;
inline constexpr uint32_t kExt4FeatIncompat64Bit = 0x0080U;
inline constexpr uint32_t kExt4FeatIncompatMmp = 0x0100U;
inline constexpr uint32_t kExt4FeatIncompatFlexBg = 0x0200U;
inline constexpr uint32_t kExt4FeatIncompatEaInode = 0x0400U;
inline constexpr uint32_t kExt4FeatIncompatDirdata = 0x1000U;
inline constexpr uint32_t kExt4FeatIncompatCsumSeed = 0x2000U;
inline constexpr uint32_t kExt4FeatIncompatLargedir = 0x4000U;
inline constexpr uint32_t kExt4FeatIncompatInlineData = 0x8000U;
inline constexpr uint32_t kExt4FeatIncompatEncrypt = 0x10000U;

// Superblock ro_compat feature flags
inline constexpr uint32_t kExt2FeatRoCompatSparseSuper = 0x0001U;
inline constexpr uint32_t kExt2FeatRoCompatLargeFile = 0x0002U;
inline constexpr uint32_t kExt2FeatRoCompatBtreeDir = 0x0004U;
inline constexpr uint32_t kExt4FeatRoCompatHugeFile = 0x0008U;
inline constexpr uint32_t kExt4FeatRoCompatGdtCsum = 0x0010U;
inline constexpr uint32_t kExt4FeatRoCompatDirNlink = 0x0020U;
inline constexpr uint32_t kExt4FeatRoCompatExtraIsize = 0x0040U;
inline constexpr uint32_t kExt4FeatRoCompatMetadataCsum = 0x0400U;

// Inode flags (i_flags)
inline constexpr uint32_t kExt2IndexFl = 0x00001000U;
inline constexpr uint32_t kExt4HugeFileFl = 0x00040000U;
inline constexpr uint32_t kExt4ExtentsFl = 0x00080000U;

// File type constants stored in ext2_dir_entry_2::file_type
inline constexpr uint8_t kExt2FtUnknown = 0U;
inline constexpr uint8_t kExt2FtRegFile = 1U;
inline constexpr uint8_t kExt2FtDir = 2U;
inline constexpr uint8_t kExt2FtChrdev = 3U;
inline constexpr uint8_t kExt2FtBlkdev = 4U;
inline constexpr uint8_t kExt2FtFifo = 5U;
inline constexpr uint8_t kExt2FtSock = 6U;
inline constexpr uint8_t kExt2FtSymlink = 7U;

// On-disk ext2 Superblock (1024 bytes at byte offset 1024)
struct [[gnu::packed]] Ext2Superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    // Dynamic revision (rev >= 1) fields
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t s_uuid[16];
    char s_volume_name[16];
    char s_last_mounted[64];
    uint32_t s_algo_bitmap;
    uint8_t s_reserved_pre[50];
    uint16_t s_desc_size;
    uint32_t s_default_mount_opts;
    uint32_t s_first_meta_bg;
    uint32_t s_mkfs_time;
    uint32_t s_jnl_blocks[17];
    uint32_t s_blocks_count_hi;
    uint32_t s_r_blocks_count_hi;
    uint32_t s_free_blocks_count_hi;
    uint16_t s_min_extra_isize;
    uint16_t s_want_extra_isize;
    uint32_t s_flags;
    uint16_t s_raid_stride;
    uint16_t s_mmp_update_interval;
    uint64_t s_mmp_block;
    uint32_t s_raid_stripe_width;
    uint8_t s_log_groups_per_flex;
    uint8_t s_checksum_type;
    uint16_t s_reserved_pad;
    uint64_t s_kbytes_written;
    uint8_t s_reserved[636];
    uint32_t s_checksum;
};
static_assert(sizeof(Ext2Superblock) == 1024U, "Ext2Superblock must be 1024 bytes");

// On-disk Block Group Descriptor (32 bytes)
struct [[gnu::packed]] Ext2BlockGroupDesc {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint8_t bg_reserved[12];
};
static_assert(sizeof(Ext2BlockGroupDesc) == 32U, "Ext2BlockGroupDesc must be 32 bytes");

// On-disk 64-bit ext4 Block Group Descriptor (64 bytes when s_desc_size >= 64)
struct [[gnu::packed]] Ext4BlockGroupDesc {
    uint32_t bg_block_bitmap_lo;
    uint32_t bg_inode_bitmap_lo;
    uint32_t bg_inode_table_lo;
    uint16_t bg_free_blocks_count_lo;
    uint16_t bg_free_inodes_count_lo;
    uint16_t bg_used_dirs_count_lo;
    uint16_t bg_flags;
    uint32_t bg_exclude_bitmap_lo;
    uint16_t bg_block_bitmap_csum_lo;
    uint16_t bg_inode_bitmap_csum_lo;
    uint16_t bg_itable_unused_lo;
    uint16_t bg_checksum;
    uint32_t bg_block_bitmap_hi;
    uint32_t bg_inode_bitmap_hi;
    uint32_t bg_inode_table_hi;
    uint16_t bg_free_blocks_count_hi;
    uint16_t bg_free_inodes_count_hi;
    uint16_t bg_used_dirs_count_hi;
    uint16_t bg_itable_unused_hi;
    uint32_t bg_exclude_bitmap_hi;
    uint16_t bg_block_bitmap_csum_hi;
    uint16_t bg_inode_bitmap_csum_hi;
    uint32_t bg_reserved;
};
static_assert(sizeof(Ext4BlockGroupDesc) == 64U, "Ext4BlockGroupDesc must be 64 bytes");

// On-disk ext4 extent tree header (12 bytes)
struct [[gnu::packed]] Ext4ExtentHeader {
    uint16_t eh_magic;
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
};
static_assert(sizeof(Ext4ExtentHeader) == 12U, "Ext4ExtentHeader must be 12 bytes");

// On-disk ext4 leaf extent (12 bytes)
struct [[gnu::packed]] Ext4Extent {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
};
static_assert(sizeof(Ext4Extent) == 12U, "Ext4Extent must be 12 bytes");

// On-disk ext4 internal index node (12 bytes)
struct [[gnu::packed]] Ext4ExtentIdx {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
};
static_assert(sizeof(Ext4ExtentIdx) == 12U, "Ext4ExtentIdx must be 12 bytes");

// On-disk ext2 Inode (128 bytes base)
struct [[gnu::packed]] Ext2DiskInode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks; // Count of 512-byte sectors
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15]; // 0..11 direct, 12 singly indirect, 13 doubly indirect, 14 triply
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t i_osd2[12];
};
static_assert(sizeof(Ext2DiskInode) == 128U, "Ext2DiskInode must be 128 bytes");

// On-disk variable-length directory entry header (8 bytes + name)
struct [[gnu::packed]] Ext2DirEntry2 {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t name_len;
    uint8_t file_type;
};
static_assert(sizeof(Ext2DirEntry2) == 8U, "Ext2DirEntry2 header must be 8 bytes");

// Resets internal ext2 driver state (for host unit tests).
void ext2_reset() noexcept;

// Creates a VFS Superblock backed by an ext2/ext4 filesystem on `dev`.
[[nodiscard]] int32_t ext2_create_sb(Kernel::Drivers::Block::BlockDevice* dev, Superblock** out_sb,
                                     uint32_t mount_flags = 0U) noexcept;

// Creates a VFS Superblock backed by an ext4 filesystem on `dev`.
[[nodiscard]] int32_t ext4_create_sb(Kernel::Drivers::Block::BlockDevice* dev, Superblock** out_sb,
                                     uint32_t mount_flags = 0U) noexcept;

// Mounts an ext2/ext4 filesystem from `dev` at `mount_path` (e.g., "/mnt/disk").
[[nodiscard]] int32_t ext2_mount(Kernel::Drivers::Block::BlockDevice* dev, StringView mount_path,
                                 Superblock** out_sb = nullptr, uint32_t mount_flags = 0U) noexcept;

// Mounts an ext4 filesystem from `dev` at `mount_path`.
[[nodiscard]] int32_t ext4_mount(Kernel::Drivers::Block::BlockDevice* dev, StringView mount_path,
                                 Superblock** out_sb = nullptr, uint32_t mount_flags = 0U) noexcept;

// Flushes, unmounts `mount_path`, and releases ext2/ext4 superblock resources.
[[nodiscard]] int32_t ext2_umount(StringView mount_path, Superblock* sb) noexcept;

} // namespace Kernel::FS