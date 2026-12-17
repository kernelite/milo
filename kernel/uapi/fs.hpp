// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef AT_FDCWD
#undef AT_SYMLINK_NOFOLLOW
#undef AT_SYMLINK_FOLLOW
#undef AT_EACCESS
#undef AT_REMOVEDIR
#undef AT_EMPTY_PATH
#undef O_ACCMODE
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR
#undef O_CREAT
#undef O_EXCL
#undef O_TRUNC
#undef O_APPEND
#undef O_DIRECTORY
#undef O_NONBLOCK
#undef O_CLOEXEC
#undef RENAME_NOREPLACE
#undef UTIME_NOW
#undef UTIME_OMIT
#undef F_DUPFD
#undef F_GETFD
#undef F_SETFD
#undef F_GETFL
#undef F_SETFL
#undef F_GETLK
#undef F_SETLK
#undef F_SETLKW
#undef F_OFD_GETLK
#undef F_OFD_SETLK
#undef F_OFD_SETLKW
#undef F_UNLCK
#undef F_DUPFD_CLOEXEC
#undef F_ADD_SEALS
#undef F_GET_SEALS
#undef F_SEAL_SEAL
#undef F_SEAL_SHRINK
#undef F_SEAL_GROW
#undef F_SEAL_WRITE
#undef F_SEAL_FUTURE_WRITE
#undef F_SEAL_EXEC
#undef SEEK_SET
#undef SEEK_CUR
#undef SEEK_END
#undef DT_FIFO
#undef DT_CHR
#undef DT_DIR
#undef DT_BLK
#undef DT_REG
#undef DT_REG
#undef DT_LNK
#undef DT_SOCK
#undef UIO_MAXIOV
#undef MFD_CLOEXEC
#undef MFD_ALLOW_SEALING
#undef MFD_NOEXEC_SEAL
#undef MFD_EXEC
#undef RWF_HIPRI
#undef RWF_DSYNC
#undef RWF_SYNC
#undef RWF_NOWAIT
#undef RWF_APPEND
#undef STATX_TYPE
#undef STATX_MODE
#undef STATX_NLINK
#undef STATX_UID
#undef STATX_GID
#undef STATX_ATIME
#undef STATX_MTIME
#undef STATX_CTIME
#undef STATX_INO
#undef STATX_SIZE
#undef STATX_BLOCKS
#undef STATX_BASIC_STATS
#undef STATX_BTIME
#undef STATX_ALL
#undef LOCK_SH
#undef LOCK_EX
#undef LOCK_NB
#undef LOCK_UN
#undef FALLOC_FL_KEEP_SIZE
#undef FALLOC_FL_PUNCH_HOLE
#undef FALLOC_FL_COLLAPSE_RANGE
#undef FALLOC_FL_ZERO_RANGE
#undef FALLOC_FL_INSERT_RANGE
#undef SPLICE_F_MOVE
#undef SPLICE_F_NONBLOCK
#undef SPLICE_F_MORE
#undef SPLICE_F_GIFT
#undef MS_RDONLY
#undef MS_NOSUID
#undef MS_NODEV
#undef MS_NOEXEC
#undef MS_REMOUNT
#undef MS_BIND
#undef MNT_FORCE
#undef MNT_DETACH
#endif

namespace Kernel::UAPI {

inline constexpr size_t UIO_MAXIOV = 1024U;

// preadv2() / pwritev2() flags
inline constexpr uint32_t RWF_HIPRI = 0x00000001U;
inline constexpr uint32_t RWF_DSYNC = 0x00000002U;
inline constexpr uint32_t RWF_SYNC = 0x00000004U;
inline constexpr uint32_t RWF_NOWAIT = 0x00000008U;
inline constexpr uint32_t RWF_APPEND = 0x00000010U;
inline constexpr uint32_t RWF_SUPPORTED_MASK = RWF_DSYNC | RWF_SYNC | RWF_NOWAIT | RWF_APPEND;

// flock() operations
inline constexpr uint32_t LOCK_SH = 1U;
inline constexpr uint32_t LOCK_EX = 2U;
inline constexpr uint32_t LOCK_NB = 4U;
inline constexpr uint32_t LOCK_UN = 8U;

// fallocate() mode flags
inline constexpr uint32_t FALLOC_FL_KEEP_SIZE = 0x01U;
inline constexpr uint32_t FALLOC_FL_PUNCH_HOLE = 0x02U;
inline constexpr uint32_t FALLOC_FL_COLLAPSE_RANGE = 0x08U;
inline constexpr uint32_t FALLOC_FL_ZERO_RANGE = 0x10U;
inline constexpr uint32_t FALLOC_FL_INSERT_RANGE = 0x20U;

// splice() flags
inline constexpr uint32_t SPLICE_F_MOVE = 0x01U;
inline constexpr uint32_t SPLICE_F_NONBLOCK = 0x02U;
inline constexpr uint32_t SPLICE_F_MORE = 0x04U;
inline constexpr uint32_t SPLICE_F_GIFT = 0x08U;

// mount() / umount2() flags
inline constexpr uint32_t MS_RDONLY = 1U;
inline constexpr uint32_t MS_NOSUID = 2U;
inline constexpr uint32_t MS_NODEV = 4U;
inline constexpr uint32_t MS_NOEXEC = 8U;
inline constexpr uint32_t MS_REMOUNT = 32U;
inline constexpr uint32_t MS_BIND = 4096U;

inline constexpr uint32_t MNT_FORCE = 1U;
inline constexpr uint32_t MNT_DETACH = 2U;

// memfd_create() flags
inline constexpr uint32_t MFD_CLOEXEC = 0x0001U;
inline constexpr uint32_t MFD_ALLOW_SEALING = 0x0002U;
inline constexpr uint32_t MFD_NOEXEC_SEAL = 0x0008U;
inline constexpr uint32_t MFD_EXEC = 0x0010U;

// *at() directory descriptor & lookup flags
inline constexpr int32_t AT_FDCWD = -100;
inline constexpr uint64_t AT_SYMLINK_NOFOLLOW = 0x100ULL;
inline constexpr uint64_t AT_EACCESS = 0x200ULL;
inline constexpr uint64_t AT_REMOVEDIR = 0x200ULL;
inline constexpr uint64_t AT_SYMLINK_FOLLOW = 0x400ULL;
inline constexpr uint64_t AT_EMPTY_PATH = 0x1000ULL;

// statx() mask flags
inline constexpr uint32_t STATX_TYPE = 0x00000001U;
inline constexpr uint32_t STATX_MODE = 0x00000002U;
inline constexpr uint32_t STATX_NLINK = 0x00000004U;
inline constexpr uint32_t STATX_UID = 0x00000008U;
inline constexpr uint32_t STATX_GID = 0x00000010U;
inline constexpr uint32_t STATX_ATIME = 0x00000020U;
inline constexpr uint32_t STATX_MTIME = 0x00000040U;
inline constexpr uint32_t STATX_CTIME = 0x00000080U;
inline constexpr uint32_t STATX_INO = 0x00000100U;
inline constexpr uint32_t STATX_SIZE = 0x00000200U;
inline constexpr uint32_t STATX_BLOCKS = 0x00000400U;
inline constexpr uint32_t STATX_BASIC_STATS = 0x000007FFU;
inline constexpr uint32_t STATX_BTIME = 0x00000800U;
inline constexpr uint32_t STATX_ALL = 0x00000FFFU;

// statfs() filesystem magic numbers
inline constexpr int64_t TMPFS_MAGIC = 0x01021994LL;
inline constexpr int64_t RAMFS_MAGIC = 0x858458F6LL;
inline constexpr int64_t EXT2_SUPER_MAGIC = 0xEF53LL;

// Linux AArch64 openat() flags (O_DIRECTORY is 040000 on AArch64)
inline constexpr uint64_t O_ACCMODE = 0x3ULL;
inline constexpr uint64_t O_RDONLY = 0x0ULL;
inline constexpr uint64_t O_WRONLY = 0x1ULL;
inline constexpr uint64_t O_RDWR = 0x2ULL;
inline constexpr uint64_t O_CREAT = 0x40ULL;
inline constexpr uint64_t O_EXCL = 0x80ULL;
inline constexpr uint64_t O_TRUNC = 0x200ULL;
inline constexpr uint64_t O_APPEND = 0x400ULL;
inline constexpr uint64_t O_NONBLOCK = 0x800ULL;
inline constexpr uint64_t O_DIRECTORY = 0x4000ULL;
inline constexpr uint64_t O_CLOEXEC = 0x80000ULL;

// renameat2() & utimensat() constants
inline constexpr uint64_t RENAME_NOREPLACE = 1ULL;
inline constexpr int64_t UTIME_NOW = 0x3FFFFFFFLL;
inline constexpr int64_t UTIME_OMIT = 0x3FFFFFFELL;

// fcntl() commands & descriptor flags
inline constexpr uint64_t F_DUPFD = 0ULL;
inline constexpr uint64_t F_GETFD = 1ULL;
inline constexpr uint64_t F_SETFD = 2ULL;
inline constexpr uint64_t F_GETFL = 3ULL;
inline constexpr uint64_t F_SETFL = 4ULL;
inline constexpr uint64_t F_GETLK = 5ULL;
inline constexpr uint64_t F_SETLK = 6ULL;
inline constexpr uint64_t F_SETLKW = 7ULL;
inline constexpr uint64_t F_OFD_GETLK = 36ULL;
inline constexpr uint64_t F_OFD_SETLK = 37ULL;
inline constexpr uint64_t F_OFD_SETLKW = 38ULL;
inline constexpr int16_t F_UNLCK = 2;
inline constexpr uint64_t F_DUPFD_CLOEXEC = 1030ULL;
inline constexpr uint64_t F_ADD_SEALS = 1033ULL;
inline constexpr uint64_t F_GET_SEALS = 1034ULL;
inline constexpr uint32_t F_SEAL_SEAL = 0x0001U;
inline constexpr uint32_t F_SEAL_SHRINK = 0x0002U;
inline constexpr uint32_t F_SEAL_GROW = 0x0004U;
inline constexpr uint32_t F_SEAL_WRITE = 0x0008U;
inline constexpr uint32_t F_SEAL_FUTURE_WRITE = 0x0010U;
inline constexpr uint32_t F_SEAL_EXEC = 0x0020U;
inline constexpr uint64_t FD_CLOEXEC_BIT = 1ULL;

// lseek() whence values
inline constexpr uint64_t SEEK_SET = 0ULL;
inline constexpr uint64_t SEEK_CUR = 1ULL;
inline constexpr uint64_t SEEK_END = 2ULL;

// getdents64() d_type values
inline constexpr uint8_t DT_FIFO = 1U;
inline constexpr uint8_t DT_CHR = 2U;
inline constexpr uint8_t DT_DIR = 4U;
inline constexpr uint8_t DT_BLK = 6U;
inline constexpr uint8_t DT_REG = 8U;
inline constexpr uint8_t DT_LNK = 10U;
inline constexpr uint8_t DT_SOCK = 12U;

} // namespace Kernel::UAPI

extern "C" struct linux_iovec {
    uint64_t iov_base;
    uint64_t iov_len;
};
static_assert(std::is_standard_layout_v<linux_iovec>, "linux_iovec must be standard layout");
static_assert(std::is_trivial_v<linux_iovec>, "linux_iovec must be trivial");
static_assert(sizeof(linux_iovec) == 16U, "linux_iovec must match Linux struct iovec ABI");
static_assert(offsetof(linux_iovec, iov_base) == 0U);
static_assert(offsetof(linux_iovec, iov_len) == 8U);

// Linux AArch64 struct stat (128 bytes)
extern "C" struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t pad2;
    int64_t st_blocks;
    int64_t st_atime_sec;
    int64_t st_atime_nsec;
    int64_t st_mtime_sec;
    int64_t st_mtime_nsec;
    int64_t st_ctime_sec;
    int64_t st_ctime_nsec;
    uint32_t unused4;
    uint32_t unused5;
};
static_assert(std::is_standard_layout_v<linux_stat>, "linux_stat must be standard layout");
static_assert(std::is_trivial_v<linux_stat>, "linux_stat must be trivial");
static_assert(sizeof(linux_stat) == 128U, "linux_stat must match Linux AArch64 ABI (128 bytes)");
static_assert(offsetof(linux_stat, st_dev) == 0U);
static_assert(offsetof(linux_stat, st_ino) == 8U);
static_assert(offsetof(linux_stat, st_mode) == 16U);
static_assert(offsetof(linux_stat, st_nlink) == 20U);
static_assert(offsetof(linux_stat, st_uid) == 24U);
static_assert(offsetof(linux_stat, st_gid) == 28U);
static_assert(offsetof(linux_stat, st_rdev) == 32U);
static_assert(offsetof(linux_stat, st_size) == 48U);
static_assert(offsetof(linux_stat, st_blksize) == 56U);
static_assert(offsetof(linux_stat, st_blocks) == 64U);
static_assert(offsetof(linux_stat, st_atime_sec) == 72U);
static_assert(offsetof(linux_stat, st_mtime_sec) == 88U);
static_assert(offsetof(linux_stat, st_ctime_sec) == 104U);

extern "C" struct [[gnu::packed]] linux_dirent64_hdr {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
};
static_assert(std::is_standard_layout_v<linux_dirent64_hdr>,
              "linux_dirent64_hdr must be standard layout");
static_assert(std::is_trivial_v<linux_dirent64_hdr>, "linux_dirent64_hdr must be trivial");
static_assert(sizeof(linux_dirent64_hdr) == 19U, "linux_dirent64_hdr must be 19 bytes");
static_assert(offsetof(linux_dirent64_hdr, d_ino) == 0U);
static_assert(offsetof(linux_dirent64_hdr, d_off) == 8U);
static_assert(offsetof(linux_dirent64_hdr, d_reclen) == 16U);
static_assert(offsetof(linux_dirent64_hdr, d_type) == 18U);

extern "C" struct linux_statx_timestamp {
    int64_t tv_sec;
    uint32_t tv_nsec;
    int32_t reserved;
};
static_assert(std::is_standard_layout_v<linux_statx_timestamp>,
              "linux_statx_timestamp must be standard layout");
static_assert(std::is_trivial_v<linux_statx_timestamp>, "linux_statx_timestamp must be trivial");
static_assert(sizeof(linux_statx_timestamp) == 16U, "linux_statx_timestamp must be 16 bytes");
static_assert(offsetof(linux_statx_timestamp, tv_sec) == 0U);
static_assert(offsetof(linux_statx_timestamp, tv_nsec) == 8U);

// Linux AArch64 struct statx (256 bytes)
extern "C" struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    linux_statx_timestamp stx_atime;
    linux_statx_timestamp stx_btime;
    linux_statx_timestamp stx_ctime;
    linux_statx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t spare3[12];
};
static_assert(std::is_standard_layout_v<linux_statx>, "linux_statx must be standard layout");
static_assert(std::is_trivial_v<linux_statx>, "linux_statx must be trivial");
static_assert(sizeof(linux_statx) == 256U, "linux_statx must match Linux AArch64 ABI (256 bytes)");
static_assert(offsetof(linux_statx, stx_mask) == 0U);
static_assert(offsetof(linux_statx, stx_mode) == 28U);
static_assert(offsetof(linux_statx, stx_ino) == 32U);
static_assert(offsetof(linux_statx, stx_atime) == 64U);
static_assert(offsetof(linux_statx, stx_mtime) == 112U);
static_assert(offsetof(linux_statx, stx_rdev_major) == 128U);
static_assert(offsetof(linux_statx, stx_dev_major) == 136U);
static_assert(offsetof(linux_statx, stx_mnt_id) == 144U);

// Linux AArch64 struct statfs (120 bytes)
extern "C" struct linux_statfs {
    int64_t f_type;
    int64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t f_fsid[2];
    int64_t f_namelen;
    int64_t f_frsize;
    int64_t f_flags;
    int64_t f_spare[4];
};
static_assert(std::is_standard_layout_v<linux_statfs>, "linux_statfs must be standard layout");
static_assert(std::is_trivial_v<linux_statfs>, "linux_statfs must be trivial");
static_assert(sizeof(linux_statfs) == 120U,
              "linux_statfs must match Linux AArch64 ABI (120 bytes)");
static_assert(offsetof(linux_statfs, f_type) == 0U);
static_assert(offsetof(linux_statfs, f_bsize) == 8U);
static_assert(offsetof(linux_statfs, f_blocks) == 16U);
static_assert(offsetof(linux_statfs, f_fsid) == 56U);
static_assert(offsetof(linux_statfs, f_namelen) == 64U);
static_assert(offsetof(linux_statfs, f_flags) == 80U);
