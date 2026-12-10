// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/block/block_device.hpp"
#include "fs/Vfs.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::FS {

inline constexpr int64_t kMsdosSuperMagic = 0x4D44; // MSDOS_SUPER_MAGIC
inline constexpr uint32_t kFat32Eoc = 0x0FFFFFF8U;
inline constexpr uint32_t kFat32EocMark = 0x0FFFFFFFU;
inline constexpr uint32_t kFat32Mask = 0x0FFFFFFFU;

inline constexpr uint8_t kFatAttrReadOnly = 0x01U;
inline constexpr uint8_t kFatAttrHidden = 0x02U;
inline constexpr uint8_t kFatAttrSystem = 0x04U;
inline constexpr uint8_t kFatAttrVolumeId = 0x08U;
inline constexpr uint8_t kFatAttrDirectory = 0x10U;
inline constexpr uint8_t kFatAttrArchive = 0x20U;
inline constexpr uint8_t kFatAttrLfn = 0x0FU;

// On-disk FAT32 BIOS Parameter Block (512 bytes at LBA 0)
struct [[gnu::packed]] Fat32Bpb {
    uint8_t jmp_boot[3];
    uint8_t oem_name[8];
    uint16_t bytes_per_sec;
    uint8_t sec_per_clus;
    uint16_t rsvd_sec_cnt;
    uint8_t num_fats;
    uint16_t root_ent_cnt;
    uint16_t tot_sec16;
    uint8_t media;
    uint16_t fat_sz16;
    uint16_t sec_per_trk;
    uint16_t num_heads;
    uint32_t hidd_sec;
    uint32_t tot_sec32;
    uint32_t fat_sz32;
    uint16_t ext_flags;
    uint16_t fs_ver;
    uint32_t root_clus;
    uint16_t fs_info;
    uint16_t bk_boot_sec;
    uint8_t reserved[12];
    uint8_t drv_num;
    uint8_t reserved1;
    uint8_t boot_sig;
    uint32_t vol_id;
    uint8_t vol_lab[11];
    uint8_t fil_sys_type[8];
    uint8_t boot_code[420];
    uint16_t trail_sig;
};
static_assert(sizeof(Fat32Bpb) == 512U, "Fat32Bpb must be 512 bytes");

// On-disk 8.3 directory entry (32 bytes)
struct [[gnu::packed]] FatDirEntry {
    uint8_t name[11];
    uint8_t attr;
    uint8_t nt_res;
    uint8_t crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t lst_acc_date;
    uint16_t fst_clus_hi;
    uint16_t wrt_time;
    uint16_t wrt_date;
    uint16_t fst_clus_lo;
    uint32_t file_size;
};
static_assert(sizeof(FatDirEntry) == 32U, "FatDirEntry must be 32 bytes");

// On-disk VFAT Long File Name entry (32 bytes)
struct [[gnu::packed]] FatLfnEntry {
    uint8_t ord;
    uint16_t name1[5];
    uint8_t attr;
    uint8_t type;
    uint8_t chksum;
    uint16_t name2[6];
    uint16_t fst_clus_lo;
    uint16_t name3[2];
};
static_assert(sizeof(FatLfnEntry) == 32U, "FatLfnEntry must be 32 bytes");

// Resets internal vfat driver state (for host unit tests).
void vfat_reset() noexcept;

// Creates a VFS Superblock backed by a FAT32/vfat filesystem on `dev`.
[[nodiscard]] int32_t vfat_create_sb(Kernel::Drivers::Block::BlockDevice* dev,
                                     Superblock** out_sb) noexcept;

// Mounts a vfat filesystem from `dev` at `mount_path`.
[[nodiscard]] int32_t vfat_mount(Kernel::Drivers::Block::BlockDevice* dev, StringView mount_path,
                                 Superblock** out_sb = nullptr) noexcept;

} // namespace Kernel::FS
