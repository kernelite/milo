// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/Dentry.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Mount.hpp"
#include "fs/Superblock.hpp"

namespace Kernel::FS {

struct VfsStats {
    size_t active_superblocks{0U};
    size_t active_mounts{0U};
    size_t active_inodes{0U};
    size_t active_dentries{0U};
    size_t active_files{0U};
};

class VfsNamespace final {
  public:
    static void reset() noexcept;
    [[nodiscard]] static VfsStats stats() noexcept;

    [[nodiscard]] static Superblock* alloc_superblock() noexcept;
    static void free_superblock(Superblock* sb) noexcept;

    [[nodiscard]] static Inode* alloc_inode(Superblock* sb) noexcept;
    [[nodiscard]] static Dentry* alloc_dentry(Superblock* sb, Dentry* parent,
                                              StringView name) noexcept;
    [[nodiscard]] static File* alloc_file() noexcept;

    [[nodiscard]] static int32_t mount_root(Superblock* root_sb) noexcept;
    [[nodiscard]] static int32_t mount(StringView target_path, Superblock* sb) noexcept;
    [[nodiscard]] static int32_t umount(StringView target_path) noexcept;
    [[nodiscard]] static Dentry* root_dentry() noexcept;

    [[nodiscard]] static int32_t namei(StringView path, Dentry* cwd, Dentry** out_dentry,
                                       bool follow_symlinks = true) noexcept;
    [[nodiscard]] static int32_t namei_parent(StringView path, Dentry* cwd, Dentry** out_parent,
                                              StringView* out_leaf,
                                              bool* out_trailing_slash = nullptr) noexcept;
    [[nodiscard]] static int32_t readlink(StringView path, Dentry* cwd, char* buf, size_t buf_size,
                                          size_t* out_len) noexcept;

    [[nodiscard]] static int32_t open_at(Dentry* cwd, StringView path, uint32_t flags,
                                         uint32_t mode, File** out_file) noexcept;
    [[nodiscard]] static int32_t open(StringView path, uint32_t flags, uint32_t mode,
                                      File** out_file) noexcept;
    [[nodiscard]] static int32_t close(File* file) noexcept;
    [[nodiscard]] static int64_t read(File* file, void* buf, size_t count) noexcept;
    [[nodiscard]] static int64_t write(File* file, const void* buf, size_t count) noexcept;
    [[nodiscard]] static int64_t lseek(File* file, int64_t offset, SeekWhence whence) noexcept;
    [[nodiscard]] static int32_t ioctl(File* file, uint64_t request, uint64_t arg) noexcept;
    [[nodiscard]] static int16_t poll(File* file, int16_t events) noexcept;
    [[nodiscard]] static int32_t readdir(File* file, DirEntryInfo* out_entry) noexcept;
    [[nodiscard]] static int32_t mkdir_at(Dentry* cwd, StringView path, uint32_t mode) noexcept;
    [[nodiscard]] static int32_t mkdir(StringView path, uint32_t mode) noexcept;
    [[nodiscard]] static int32_t unlink_at(Dentry* cwd, StringView path) noexcept;
    [[nodiscard]] static int32_t unlink(StringView path) noexcept;
    [[nodiscard]] static int32_t rmdir_at(Dentry* cwd, StringView path) noexcept;
    [[nodiscard]] static int32_t rmdir(StringView path) noexcept;
    [[nodiscard]] static int32_t rename_at(Dentry* old_cwd, StringView old_path, Dentry* new_cwd,
                                           StringView new_path) noexcept;
    [[nodiscard]] static int32_t rename(StringView old_path, StringView new_path) noexcept;
};

// Lifecycle & pool management.
void vfs_reset() noexcept;
[[nodiscard]] VfsStats vfs_stats() noexcept;

[[nodiscard]] Superblock* vfs_alloc_superblock() noexcept;
void vfs_free_superblock(Superblock* sb) noexcept;

[[nodiscard]] Inode* vfs_alloc_inode(Superblock* sb) noexcept;
[[nodiscard]] Dentry* vfs_alloc_dentry(Superblock* sb, Dentry* parent, StringView name) noexcept;
[[nodiscard]] File* vfs_alloc_file() noexcept;

// Mount table management.
[[nodiscard]] int32_t vfs_mount_root(Superblock* root_sb) noexcept;
[[nodiscard]] int32_t vfs_mount(StringView target_path, Superblock* sb) noexcept;
[[nodiscard]] int32_t vfs_umount(StringView target_path, uint32_t flags = 0U, Dentry* cwd = nullptr,
                                 Superblock** out_unmounted_sb = nullptr) noexcept;
[[nodiscard]] int32_t vfs_remount(StringView target_path, uint32_t mount_flags,
                                  Dentry* cwd = nullptr) noexcept;
[[nodiscard]] int32_t vfs_pivot_root(StringView new_root_path, StringView put_old_path,
                                     Dentry* cwd = nullptr,
                                     Dentry** out_new_root = nullptr) noexcept;
[[nodiscard]] Dentry* vfs_root_dentry() noexcept;
[[nodiscard]] Dentry* vfs_effective_root_dentry() noexcept;
void vfs_dentry_path(const Dentry* target, char* out, size_t cap) noexcept;

// Path resolution (namei).
[[nodiscard]] int32_t vfs_namei(StringView path, Dentry* cwd, Dentry** out_dentry,
                                bool follow_symlinks = true) noexcept;
[[nodiscard]] int32_t vfs_namei_parent(StringView path, Dentry* cwd, Dentry** out_parent,
                                       StringView* out_leaf,
                                       bool* out_trailing_slash = nullptr) noexcept;
[[nodiscard]] int32_t vfs_readlink(StringView path, Dentry* cwd, char* buf, size_t buf_size,
                                   size_t* out_len) noexcept;

// High-level VFS file & namespace operations.
[[nodiscard]] int32_t vfs_open_at(Dentry* cwd, StringView path, uint32_t flags, uint32_t mode,
                                  File** out_file) noexcept;
[[nodiscard]] int32_t vfs_open(StringView path, uint32_t flags, uint32_t mode,
                               File** out_file) noexcept;
[[nodiscard]] int32_t vfs_close(File* file) noexcept;
[[nodiscard]] int64_t vfs_read(File* file, void* buf, size_t count) noexcept;
[[nodiscard]] int64_t vfs_write(File* file, const void* buf, size_t count) noexcept;
[[nodiscard]] int64_t vfs_pread(File* file, void* buf, size_t count, uint64_t offset) noexcept;
[[nodiscard]] int64_t vfs_pwrite(File* file, const void* buf, size_t count,
                                 uint64_t offset) noexcept;
[[nodiscard]] int64_t vfs_lseek(File* file, int64_t offset, SeekWhence whence) noexcept;
[[nodiscard]] int32_t vfs_ioctl(File* file, uint64_t request, uint64_t arg) noexcept;
[[nodiscard]] int16_t vfs_poll(File* file, int16_t events) noexcept;
[[nodiscard]] int32_t vfs_readdir(File* file, DirEntryInfo* out_entry) noexcept;
[[nodiscard]] int32_t vfs_mkdir_at(Dentry* cwd, StringView path, uint32_t mode) noexcept;
[[nodiscard]] int32_t vfs_mkdir(StringView path, uint32_t mode) noexcept;
[[nodiscard]] int32_t vfs_unlink_at(Dentry* cwd, StringView path) noexcept;
[[nodiscard]] int32_t vfs_unlink(StringView path) noexcept;
[[nodiscard]] int32_t vfs_rmdir_at(Dentry* cwd, StringView path) noexcept;
[[nodiscard]] int32_t vfs_rmdir(StringView path) noexcept;
[[nodiscard]] int32_t vfs_rename_at(Dentry* old_cwd, StringView old_path, Dentry* new_cwd,
                                    StringView new_path) noexcept;
[[nodiscard]] int32_t vfs_rename(StringView old_path, StringView new_path) noexcept;

int32_t vfs_mknod_at(Dentry* cwd, StringView path, uint32_t mode, uint64_t rdev) noexcept;
int32_t vfs_mknod(StringView path, uint32_t mode, uint64_t rdev) noexcept;
[[nodiscard]] int32_t vfs_symlink_at(Dentry* cwd, StringView target, StringView linkpath) noexcept;
[[nodiscard]] int32_t vfs_symlink(StringView target, StringView linkpath) noexcept;
[[nodiscard]] int32_t vfs_link_at(Dentry* old_cwd, StringView old_path, Dentry* new_cwd,
                                  StringView new_path, bool follow_symlinks = false) noexcept;
[[nodiscard]] int32_t vfs_link(StringView old_path, StringView new_path) noexcept;
[[nodiscard]] int32_t vfs_statfs(Superblock* sb, VfsStatfs* out) noexcept;
[[nodiscard]] int32_t vfs_flock(File* file, uint32_t op) noexcept;
[[nodiscard]] int32_t vfs_fallocate(File* file, uint32_t mode, uint64_t offset,
                                    uint64_t len) noexcept;
[[nodiscard]] int32_t vfs_sync_sb(Superblock* sb) noexcept;
void vfs_sync_all() noexcept;
[[nodiscard]] size_t vfs_format_mounts(char* buf, size_t cap) noexcept;

} // namespace Kernel::FS
