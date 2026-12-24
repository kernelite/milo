// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/sysfs/sysfs.hpp"

#include "drivers/block/block_device.hpp"
#include "fs/Dentry.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Superblock.hpp"
#include "hal/platform.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::FS {

namespace {

enum class SysNodeKind : uint8_t {
    Root = 1U,
    ClassDir = 2U,
    ClassDrmDir = 3U,
    ClassInputDir = 4U,
    ClassNetDir = 5U,
    ClassGraphicsDir = 6U,
    BlockDir = 7U,
    BlockVdaDir = 8U,
    BlockVdaSize = 9U,
    DevicesDir = 10U,
    DevicesPlatformDir = 11U,
    DevicesVirtualDir = 12U,
    FsDir = 13U,
    FsCgroupDir = 14U,
};

[[nodiscard]] Kernel::Drivers::Block::BlockDevice* sysfs_primary_blk() noexcept {
#if MILO_ENABLE_VIRTIO_BLK
    return HAL::Platform::primary_block_device();
#else
    return nullptr;
#endif
}

void copy_sys_name(DirEntryInfo& out, StringView name) noexcept {
    const size_t copy_len = (name.size() < kMaxNameLen) ? name.size() : kMaxNameLen;
    for (size_t i = 0U; i < copy_len; ++i) {
        out.name[i] = name[i];
    }
    out.name[copy_len] = '\0';
}

int32_t sysfs_statfs(Superblock* sb, VfsStatfs* out) noexcept {
    if (sb == nullptr || out == nullptr) {
        return kEinval;
    }
    out->f_type = kSysfsMagic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = 0U;
    out->f_bfree = 0U;
    out->f_bavail = 0U;
    out->f_files = 0U;
    out->f_ffree = 0U;
    out->f_namelen = static_cast<int64_t>(kMaxNameLen);
    out->f_flags = static_cast<int64_t>(sb->get_flags());
    return kOk;
}

const SuperblockOperations kSysSbOps{
    .sync_fs = nullptr,
    .alloc_inode = nullptr,
    .destroy_inode = nullptr,
    .statfs = sysfs_statfs,
};

extern const InodeOperations kSysDirInodeOps;
extern const InodeOperations kSysFileInodeOps;
extern const FileOperations kSysDirFileOps;
extern const FileOperations kSysRegFileOps;

[[nodiscard]] Inode* make_sys_inode(Superblock* sb, uint32_t mode, SysNodeKind kind,
                                    const InodeOperations* i_ops,
                                    const FileOperations* f_ops) noexcept {
    Inode* const inode = vfs_alloc_inode(sb);
    if (inode == nullptr) {
        return nullptr;
    }
    inode->set_mode(mode);
    inode->set_ino(static_cast<uint64_t>(kind));
    inode->set_i_ops(i_ops);
    inode->set_f_ops(f_ops);
    inode->set_nlink((mode & kModeTypeMask) == kModeDir ? 2U : 1U);
    return inode;
}

int32_t sysfs_lookup(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr || dir->get_sb() == nullptr) {
        return kEinval;
    }
    const auto kind = static_cast<SysNodeKind>(dir->get_ino());
    const StringView name = target->name_view();
    Superblock* const sb = dir->get_sb();

    SysNodeKind child = SysNodeKind::Root;
    bool found = false;
    bool is_file = false;

    if (kind == SysNodeKind::Root) {
        if (name == "class") {
            child = SysNodeKind::ClassDir;
            found = true;
        } else if (name == "block") {
            child = SysNodeKind::BlockDir;
            found = true;
        } else if (name == "devices") {
            child = SysNodeKind::DevicesDir;
            found = true;
        } else if (name == "fs") {
            child = SysNodeKind::FsDir;
            found = true;
        }
    } else if (kind == SysNodeKind::ClassDir) {
        if (name == "drm") {
            child = SysNodeKind::ClassDrmDir;
            found = true;
        } else if (name == "input") {
            child = SysNodeKind::ClassInputDir;
            found = true;
        } else if (name == "net") {
            child = SysNodeKind::ClassNetDir;
            found = true;
        } else if (name == "graphics") {
            child = SysNodeKind::ClassGraphicsDir;
            found = true;
        }
    } else if (kind == SysNodeKind::BlockDir) {
        if (name == "vda" && sysfs_primary_blk() != nullptr) {
            child = SysNodeKind::BlockVdaDir;
            found = true;
        }
    } else if (kind == SysNodeKind::BlockVdaDir) {
        if (name == "size") {
            child = SysNodeKind::BlockVdaSize;
            found = true;
            is_file = true;
        }
    } else if (kind == SysNodeKind::DevicesDir) {
        if (name == "platform") {
            child = SysNodeKind::DevicesPlatformDir;
            found = true;
        } else if (name == "virtual") {
            child = SysNodeKind::DevicesVirtualDir;
            found = true;
        }
    } else if (kind == SysNodeKind::FsDir) {
        if (name == "cgroup") {
            child = SysNodeKind::FsCgroupDir;
            found = true;
        }
    }

    if (!found) {
        return kEnoent;
    }
    Inode* const ino = make_sys_inode(sb, is_file ? (kModeReg | 0444U) : (kModeDir | 0555U), child,
                                      is_file ? &kSysFileInodeOps : &kSysDirInodeOps,
                                      is_file ? &kSysRegFileOps : &kSysDirFileOps);
    if (ino == nullptr) {
        return kEnomem;
    }
    target->bind_inode(ino);
    return kOk;
}

int32_t sysfs_ro_create(Inode* /*dir*/, Dentry* /*target*/, uint32_t /*mode*/) noexcept {
    return kErofs;
}

int32_t sysfs_ro_unlink(Inode* /*dir*/, Dentry* /*target*/) noexcept {
    return kErofs;
}

int32_t sysfs_ro_rename(Inode* /*od*/, Dentry* /*oe*/, Inode* /*nd*/, Dentry* /*ne*/) noexcept {
    return kErofs;
}

int32_t sysfs_ro_truncate(Inode* /*inode*/, uint64_t /*new_size*/) noexcept {
    return kErofs;
}

int32_t sysfs_ro_mknod(Inode* /*dir*/, Dentry* /*target*/, uint32_t /*mode*/,
                       uint64_t /*rdev*/) noexcept {
    return kErofs;
}

int32_t sysfs_ro_symlink(Inode* /*dir*/, Dentry* /*target*/, StringView /*sym*/) noexcept {
    return kErofs;
}

int32_t sysfs_ro_link(Dentry* /*old_e*/, Inode* /*dir*/, Dentry* /*new_e*/) noexcept {
    return kErofs;
}

int64_t sysfs_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || buf == nullptr || offset == nullptr) {
        return kEinval;
    }
    const auto kind = static_cast<SysNodeKind>(file->get_inode()->get_ino());
    if (kind != SysNodeKind::BlockVdaSize) {
        return 0;
    }
    const auto* const blk = sysfs_primary_blk();
    uint64_t sectors = (blk != nullptr) ? blk->sector_count() : 0ULL;
    char digits[32]{};
    size_t n = 0U;
    if (sectors == 0ULL) {
        digits[n++] = '0';
    } else {
        char rev[24]{};
        size_t r = 0U;
        while (sectors > 0ULL && r < sizeof(rev)) {
            rev[r++] = static_cast<char>('0' + (sectors % 10ULL));
            sectors /= 10ULL;
        }
        while (r > 0U) {
            digits[n++] = rev[--r];
        }
    }
    digits[n++] = '\n';

    if (*offset >= n) {
        return 0;
    }
    const size_t avail = n - static_cast<size_t>(*offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, digits + *offset, to_copy);
    *offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

int64_t sysfs_ro_write(File* /*file*/, const void* /*buf*/, size_t /*count*/,
                       uint64_t* /*offset*/) noexcept {
    return kErofs;
}

int32_t sysfs_readdir(File* file, DirEntryInfo* out_entry) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || out_entry == nullptr) {
        return kEinval;
    }
    const auto kind = static_cast<SysNodeKind>(file->get_inode()->get_ino());
    const uint64_t idx = file->get_offset();

    struct Entry {
        const char* name;
        SysNodeKind kind;
        uint32_t type;
    };

    if (kind == SysNodeKind::Root) {
        constexpr Entry kRoot[] = {
            {"class", SysNodeKind::ClassDir, kModeDir},
            {"block", SysNodeKind::BlockDir, kModeDir},
            {"devices", SysNodeKind::DevicesDir, kModeDir},
            {"fs", SysNodeKind::FsDir, kModeDir},
        };
        if (idx >= 4U) {
            return 0;
        }
        out_entry->ino = static_cast<uint64_t>(kRoot[idx].kind);
        out_entry->type = kRoot[idx].type;
        copy_sys_name(*out_entry, StringView(kRoot[idx].name));
        file->set_offset(idx + 1U);
        return 1;
    }

    if (kind == SysNodeKind::ClassDir) {
        constexpr Entry kClass[] = {
            {"drm", SysNodeKind::ClassDrmDir, kModeDir},
            {"input", SysNodeKind::ClassInputDir, kModeDir},
            {"net", SysNodeKind::ClassNetDir, kModeDir},
            {"graphics", SysNodeKind::ClassGraphicsDir, kModeDir},
        };
        if (idx >= 4U) {
            return 0;
        }
        out_entry->ino = static_cast<uint64_t>(kClass[idx].kind);
        out_entry->type = kClass[idx].type;
        copy_sys_name(*out_entry, StringView(kClass[idx].name));
        file->set_offset(idx + 1U);
        return 1;
    }

    if (kind == SysNodeKind::BlockDir) {
        if (idx == 0U && sysfs_primary_blk() != nullptr) {
            out_entry->ino = static_cast<uint64_t>(SysNodeKind::BlockVdaDir);
            out_entry->type = kModeDir;
            copy_sys_name(*out_entry, StringView("vda"));
            file->set_offset(1U);
            return 1;
        }
        return 0;
    }

    if (kind == SysNodeKind::BlockVdaDir) {
        if (idx == 0U) {
            out_entry->ino = static_cast<uint64_t>(SysNodeKind::BlockVdaSize);
            out_entry->type = kModeReg;
            copy_sys_name(*out_entry, StringView("size"));
            file->set_offset(1U);
            return 1;
        }
        return 0;
    }

    if (kind == SysNodeKind::DevicesDir) {
        constexpr Entry kDev[] = {
            {"platform", SysNodeKind::DevicesPlatformDir, kModeDir},
            {"virtual", SysNodeKind::DevicesVirtualDir, kModeDir},
        };
        if (idx >= 2U) {
            return 0;
        }
        out_entry->ino = static_cast<uint64_t>(kDev[idx].kind);
        out_entry->type = kDev[idx].type;
        copy_sys_name(*out_entry, StringView(kDev[idx].name));
        file->set_offset(idx + 1U);
        return 1;
    }

    if (kind == SysNodeKind::FsDir) {
        if (idx == 0U) {
            out_entry->ino = static_cast<uint64_t>(SysNodeKind::FsCgroupDir);
            out_entry->type = kModeDir;
            copy_sys_name(*out_entry, StringView("cgroup"));
            file->set_offset(1U);
            return 1;
        }
        return 0;
    }

    return 0;
}

const InodeOperations kSysDirInodeOps{
    .lookup = sysfs_lookup,
    .create = sysfs_ro_create,
    .mkdir = sysfs_ro_create,
    .unlink = sysfs_ro_unlink,
    .rmdir = sysfs_ro_unlink,
    .rename = sysfs_ro_rename,
    .truncate = sysfs_ro_truncate,
    .readlink = nullptr,
    .mknod = sysfs_ro_mknod,
    .symlink = sysfs_ro_symlink,
    .link = sysfs_ro_link,
    .fallocate = nullptr,
};

const InodeOperations kSysFileInodeOps{
    .lookup = nullptr,
    .create = nullptr,
    .mkdir = nullptr,
    .unlink = nullptr,
    .rmdir = nullptr,
    .rename = nullptr,
    .truncate = sysfs_ro_truncate,
    .readlink = nullptr,
    .mknod = nullptr,
    .symlink = nullptr,
    .link = nullptr,
    .fallocate = nullptr,
};

const FileOperations kSysDirFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = sysfs_readdir,
    .poll = nullptr,
    .mmap = nullptr,
};

const FileOperations kSysRegFileOps{
    .read = sysfs_read,
    .write = sysfs_ro_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

} // namespace

int32_t sysfs_create_sb(Superblock** out_sb) noexcept {
    if (out_sb == nullptr) {
        return kEinval;
    }
    Superblock* const sb = vfs_alloc_superblock();
    if (sb == nullptr) {
        return kEnomem;
    }
    sb->set_fs_type("sysfs");
    sb->set_block_size(4096U);
    sb->set_flags(kSbReadOnly);
    sb->set_ops(&kSysSbOps);

    Inode* const root_inode =
        make_sys_inode(sb, kModeDir | 0555U, SysNodeKind::Root, &kSysDirInodeOps, &kSysDirFileOps);
    if (root_inode == nullptr) {
        vfs_free_superblock(sb);
        return kEnomem;
    }

    Dentry* const root_dentry = vfs_alloc_dentry(sb, nullptr, StringView("sys"));
    if (root_dentry == nullptr) {
        root_inode->release();
        vfs_free_superblock(sb);
        return kEnomem;
    }
    root_dentry->bind_inode(root_inode);
    sb->set_root(root_dentry);
    *out_sb = sb;
    return kOk;
}

int32_t sysfs_init_and_mount() noexcept {
    Superblock* sb = nullptr;
    const int32_t crc = sysfs_create_sb(&sb);
    if (crc != kOk || sb == nullptr) {
        return crc;
    }
    const int32_t mrc = vfs_mount("/sys", sb);
    if (mrc != kOk) {
        if (Dentry* const root = sb->get_root(); root != nullptr) {
            root->release();
        }
        vfs_free_superblock(sb);
        return mrc;
    }
    return kOk;
}

} // namespace Kernel::FS
