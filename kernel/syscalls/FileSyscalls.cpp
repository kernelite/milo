// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/gpt.hpp"
#include "fs/devfs/devfs.hpp"
#if MILO_ENABLE_EXT2
#include "fs/ext2/ext2.hpp"
#endif
#include "fs/procfs/procfs.hpp"
#include "fs/sysfs/sysfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "fs/vfat/vfat.hpp"
#include "hal/platform.hpp"
#include "ipc/Pipe.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <new>

namespace Kernel::Syscalls {

namespace {
#if MILO_ENABLE_VIRTIO_BLK
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
Kernel::Drivers::Block::PartitionBlockDevice
    g_vfat_part_slices[Kernel::Drivers::Block::kMaxGptPartitions]{};
#endif
#if MILO_ENABLE_EXT2
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
Kernel::Drivers::Block::PartitionBlockDevice
    g_ext_part_slices[Kernel::Drivers::Block::kMaxGptPartitions]{};
#endif

void seed_cgroup2_root(Kernel::FS::Superblock* sb) noexcept {
    if (sb == nullptr) {
        return;
    }
    auto* const root = sb->get_root();
    if (root == nullptr) {
        return;
    }
    auto* const root_inode = root->get_inode();
    if (root_inode == nullptr) {
        return;
    }
    static constexpr const char* kControlFiles[] = {
        "cgroup.controllers",
        "cgroup.subtree_control",
        "cgroup.procs",
        "cgroup.threads",
    };
    for (const char* name : kControlFiles) {
        auto* const dentry =
            Kernel::FS::vfs_alloc_dentry(sb, root, Kernel::FS::StringView(name, cstr_len(name)));
        if (dentry == nullptr) {
            continue;
        }
        if (root_inode->create(dentry, Kernel::FS::kModeReg | 0644U) == Kernel::FS::kOk) {
            root->attach_child(dentry);
        } else {
            dentry->release();
        }
    }
}

} // namespace

// ==========================================================================
// VFS, Directory, Pipe & Descriptor Syscalls
// ==========================================================================

int64_t sys_getcwd(uintptr_t user_buf, uint64_t size) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (size == 0U) {
        return ERR_EINVAL;
    }
    const size_t len = cstr_len(proc->cwd()) + 1U;
    if (size < len) {
        return ERR_ERANGE;
    }
    const int64_t res = Kernel::MM::copy_to_user(proc->address_space(), user_buf, proc->cwd(), len);
    if (res < 0) {
        return ERR_EFAULT;
    }
    return static_cast<int64_t>(len);
}

int64_t sys_chdir(uintptr_t user_path) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_path,
                                               raw_path, sizeof(raw_path), len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* cwd_dentry = nullptr;
    if (raw_path[0] != '/') {
        (void)Kernel::FS::vfs_namei(Kernel::FS::StringView(proc->cwd()), nullptr, &cwd_dentry);
    }

    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res =
        Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, len), cwd_dentry, &target);
    if (cwd_dentry != nullptr) {
        cwd_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk) {
        return vfs_res;
    }
    if (target->get_inode() == nullptr || !target->get_inode()->is_dir()) {
        target->release();
        return ERR_ENOTDIR;
    }

    char normalized[Kernel::Process::MAX_PATH_LEN]{};
    if (normalize_vfs_path(proc->cwd(), raw_path, normalized, sizeof(normalized))) {
        cstr_copy(proc->mutable_cwd(), normalized, Kernel::Process::MAX_PATH_LEN);
    } else {
        build_dentry_path(target, proc->mutable_cwd(), Kernel::Process::MAX_PATH_LEN);
    }
    target->release();
    return 0;
}

int64_t sys_fchdir(int32_t fd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }

    Kernel::Core::KernelHandle* const handle = proc->fds().get_handle(static_cast<uint64_t>(fd));
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const file = Kernel::FS::File::from_handle(handle);
    if (file == nullptr || file->get_dentry() == nullptr ||
        file->get_dentry()->get_inode() == nullptr || !file->get_dentry()->get_inode()->is_dir()) {
        return ERR_ENOTDIR;
    }

    Kernel::FS::vfs_dentry_path(file->get_dentry(), proc->mutable_cwd(),
                                Kernel::Process::MAX_PATH_LEN);
    return 0;
}

int64_t sys_openat(int32_t dirfd, uintptr_t user_pathname, uint64_t flags, uint64_t mode) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const uint64_t accmode = flags & O_ACCMODE;
    uint32_t vfs_flags = 0U;
    if (accmode == O_RDONLY) {
        vfs_flags = Kernel::FS::kOpenReadOnly;
    } else if (accmode == O_WRONLY) {
        vfs_flags = Kernel::FS::kOpenWriteOnly;
    } else if (accmode == O_RDWR) {
        vfs_flags = Kernel::FS::kOpenReadWrite;
    } else {
        if (base_dentry != nullptr) {
            base_dentry->release();
        }
        return ERR_EINVAL;
    }

    if ((flags & O_CREAT) != 0ULL) {
        vfs_flags |= Kernel::FS::kOpenCreate;
    }
    if ((flags & O_EXCL) != 0ULL) {
        vfs_flags |= Kernel::FS::kOpenExcl;
    }
    if ((flags & O_TRUNC) != 0ULL) {
        vfs_flags |= Kernel::FS::kOpenTrunc;
    }
    if ((flags & O_APPEND) != 0ULL) {
        vfs_flags |= Kernel::FS::kOpenAppend;
    }
    if ((flags & O_DIRECTORY) != 0ULL) {
        vfs_flags |= Kernel::FS::kOpenDirectory;
    }
    if ((flags & O_NONBLOCK) != 0ULL) {
        vfs_flags |= Kernel::FS::kOpenNonBlock;
    }

    const uint32_t effective_mode = static_cast<uint32_t>(mode) & ~proc->umask();
    const uint32_t fd_flags = ((flags & O_CLOEXEC) != 0ULL) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    if (SyscallRouter::has_path_routes()) {
        char base_buf[Kernel::Process::MAX_PATH_LEN]{};
        const char* base_dir = proc->cwd();
        if (base_dentry != nullptr) {
            build_dentry_path(base_dentry, base_buf, sizeof(base_buf));
            base_dir = base_buf;
        }
        char norm_path[Kernel::Process::MAX_PATH_LEN]{};
        if (normalize_vfs_path(base_dir, raw_path, norm_path, sizeof(norm_path))) {
            int64_t routed_ret = 0;
            if (SyscallRouter::try_route_openat(*proc, norm_path, vfs_flags, effective_mode,
                                                fd_flags, routed_ret)) {
                if (base_dentry != nullptr) {
                    base_dentry->release();
                }
                return routed_ret;
            }
        }
    }

    Kernel::FS::File* file = nullptr;
    const int32_t open_rc = Kernel::FS::vfs_open_at(
        base_dentry, Kernel::FS::StringView(raw_path, path_len), vfs_flags, effective_mode, &file);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (open_rc != Kernel::FS::kOk) {
        return open_rc;
    }

    const int slot = proc->fds().allocate_and_install(proc->rlim_nofile().rlim_cur, file, fd_flags);
    if (slot < 0) {
        (void)Kernel::FS::vfs_close(file);
        return slot;
    }
    return slot;
}

int64_t sys_mkdirat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const uint32_t effective_mode = static_cast<uint32_t>(mode) & ~proc->umask();
    const int32_t vfs_res = Kernel::FS::vfs_mkdir_at(
        base_dentry, Kernel::FS::StringView(raw_path, path_len), effective_mode);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    return vfs_res;
}

int64_t sys_unlinkat(int32_t dirfd, uintptr_t user_pathname, uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~AT_REMOVEDIR) != 0ULL) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const Kernel::FS::StringView path_view(raw_path, path_len);
    const int32_t vfs_res = ((flags & AT_REMOVEDIR) != 0ULL)
                                ? Kernel::FS::vfs_rmdir_at(base_dentry, path_view)
                                : Kernel::FS::vfs_unlink_at(base_dentry, path_view);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    return vfs_res;
}

int64_t sys_renameat2(int32_t olddirfd, uintptr_t user_oldpath, int32_t newdirfd,
                      uintptr_t user_newpath, uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~RENAME_NOREPLACE) != 0ULL) {
        return ERR_EINVAL;
    }

    char old_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t old_len = 0U;
    const int64_t old_copy = copy_user_cstring(proc->address_space().root_paddr(), user_oldpath,
                                               old_path, sizeof(old_path), old_len);
    if (old_copy < 0) {
        return old_copy;
    }

    char new_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t new_len = 0U;
    const int64_t new_copy = copy_user_cstring(proc->address_space().root_paddr(), user_newpath,
                                               new_path, sizeof(new_path), new_len);
    if (new_copy < 0) {
        return new_copy;
    }

    Kernel::FS::Dentry* old_base = nullptr;
    if (old_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, olddirfd, old_base);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* new_base = nullptr;
    if (new_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, newdirfd, new_base);
        if (dir_res < 0) {
            if (old_base != nullptr) {
                old_base->release();
            }
            return dir_res;
        }
    }

    if ((flags & RENAME_NOREPLACE) != 0ULL) {
        Kernel::FS::Dentry* existing = nullptr;
        if (Kernel::FS::vfs_namei(Kernel::FS::StringView(new_path, new_len), new_base, &existing,
                                  false) == Kernel::FS::kOk) {
            existing->release();
            if (new_base != nullptr) {
                new_base->release();
            }
            if (old_base != nullptr) {
                old_base->release();
            }
            return ERR_EEXIST;
        }
    }

    const int32_t vfs_res =
        Kernel::FS::vfs_rename_at(old_base, Kernel::FS::StringView(old_path, old_len), new_base,
                                  Kernel::FS::StringView(new_path, new_len));
    if (new_base != nullptr) {
        new_base->release();
    }
    if (old_base != nullptr) {
        old_base->release();
    }
    return vfs_res;
}

int64_t sys_renameat(int32_t olddirfd, uintptr_t user_oldpath, int32_t newdirfd,
                     uintptr_t user_newpath) noexcept {
    return sys_renameat2(olddirfd, user_oldpath, newdirfd, user_newpath, 0ULL);
}

int64_t sys_ftruncate(uint64_t raw_fd, int64_t length) noexcept {
    if (length < 0) {
        return ERR_EINVAL;
    }
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    const auto* const desc = proc->fds().at(static_cast<size_t>(raw_fd));
    Kernel::FS::File* const file = (desc != nullptr && desc->is_open())
                                       ? Kernel::FS::File::from_handle(desc->handle())
                                       : nullptr;
    if (file == nullptr || !desc->is_writable() || file->get_inode() == nullptr) {
        return ERR_EBADF;
    }
    Kernel::FS::Inode* const inode = file->get_inode();
    if (inode->get_sb() != nullptr && inode->get_sb()->is_read_only()) {
        return ERR_EROFS;
    }
    if (inode->get_i_ops() == nullptr || inode->get_i_ops()->truncate == nullptr) {
        return ERR_EINVAL;
    }
    return inode->get_i_ops()->truncate(inode, static_cast<uint64_t>(length));
}

int64_t sys_truncate(uintptr_t user_pathname, int64_t length) noexcept {
    if (length < 0) {
        return ERR_EINVAL;
    }
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, true);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    Kernel::FS::Inode* inode = target->get_inode();
    int64_t res = 0;
    if (inode->get_sb() != nullptr && inode->get_sb()->is_read_only()) {
        res = ERR_EROFS;
    } else if (inode->get_i_ops() == nullptr || inode->get_i_ops()->truncate == nullptr) {
        res = ERR_EINVAL;
    } else {
        res = inode->get_i_ops()->truncate(inode, static_cast<uint64_t>(length));
    }
    target->release();
    return res;
}

int64_t sys_utimensat(int32_t dirfd, uintptr_t user_pathname, uintptr_t user_times,
                      uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0ULL) {
        return ERR_EINVAL;
    }

    linux_timespec times[2]{
        {.tv_sec = 0, .tv_nsec = UTIME_NOW},
        {.tv_sec = 0, .tv_nsec = UTIME_NOW},
    };
    Kernel::Time::Duration parsed_times[2]{};
    if (user_times != 0U) {
        if (Kernel::MM::copy_from_user(proc->address_space(), times, user_times, sizeof(times)) <
            0) {
            return ERR_EFAULT;
        }
        for (size_t idx = 0U; idx < 2U; ++idx) {
            if (times[idx].tv_nsec != UTIME_NOW && times[idx].tv_nsec != UTIME_OMIT &&
                !Kernel::Time::Duration::from_linux_timespec(times[idx], parsed_times[idx])) {
                return ERR_EINVAL;
            }
        }
    }

    Kernel::FS::Inode* inode = nullptr;
    Kernel::FS::Dentry* target = nullptr;

    if (user_pathname == 0U) {
        Kernel::FS::File* file =
            Kernel::FS::File::from_handle(get_proc_handle(proc, static_cast<uint64_t>(dirfd)));
        if (file == nullptr || file->get_inode() == nullptr) {
            return ERR_EBADF;
        }
        inode = file->get_inode();
    } else {
        char raw_path[Kernel::Process::MAX_PATH_LEN]{};
        size_t path_len = 0U;
        const int64_t copy_res =
            copy_user_cstring(proc->address_space().root_paddr(), user_pathname, raw_path,
                              sizeof(raw_path), path_len);
        if (copy_res < 0) {
            return copy_res;
        }

        if (path_len == 0U && (flags & AT_EMPTY_PATH) != 0ULL) {
            Kernel::FS::File* file =
                Kernel::FS::File::from_handle(get_proc_handle(proc, static_cast<uint64_t>(dirfd)));
            if (file == nullptr || file->get_inode() == nullptr) {
                return ERR_EBADF;
            }
            inode = file->get_inode();
        } else {
            Kernel::FS::Dentry* base_dentry = nullptr;
            if (raw_path[0] != '/') {
                const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
                if (dir_res < 0) {
                    return dir_res;
                }
            }
            const bool follow = (flags & AT_SYMLINK_NOFOLLOW) == 0ULL;
            const int32_t vfs_res = Kernel::FS::vfs_namei(
                Kernel::FS::StringView(raw_path, path_len), base_dentry, &target, follow);
            if (base_dentry != nullptr) {
                base_dentry->release();
            }
            if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
                if (target != nullptr) {
                    target->release();
                }
                return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
            }
            inode = target->get_inode();
        }
    }

    int64_t res = 0;
    if (inode->get_sb() != nullptr && inode->get_sb()->is_read_only()) {
        res = ERR_EROFS;
    } else {
        const uint64_t now_ns = monotonic_now_ns();
        if (times[0].tv_nsec == UTIME_NOW) {
            inode->set_atime_ns(now_ns);
        } else if (times[0].tv_nsec != UTIME_OMIT) {
            inode->set_atime_ns(parsed_times[0].nanoseconds());
        }
        if (times[1].tv_nsec == UTIME_NOW) {
            inode->set_mtime_ns(now_ns);
        } else if (times[1].tv_nsec != UTIME_OMIT) {
            inode->set_mtime_ns(parsed_times[1].nanoseconds());
        }
        inode->set_ctime_ns(now_ns);
    }

    if (target != nullptr) {
        target->release();
    }
    return res;
}

int64_t sys_fchmod(uint64_t raw_fd, uint64_t mode) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr || file->get_inode() == nullptr) {
        return ERR_EBADF;
    }
    if (file->get_inode()->get_sb() != nullptr && file->get_inode()->get_sb()->is_read_only()) {
        return ERR_EROFS;
    }
    file->get_inode()->set_mode((file->get_inode()->get_mode() & Kernel::FS::kModeTypeMask) |
                                (static_cast<uint32_t>(mode) & 07777U));
    file->get_inode()->set_ctime_ns(monotonic_now_ns());
    return 0;
}

int64_t sys_fchmodat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                     uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~AT_SYMLINK_NOFOLLOW) != 0ULL) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const bool follow = (flags & AT_SYMLINK_NOFOLLOW) == 0ULL;
    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, follow);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    int64_t res = 0;
    if (target->get_inode()->get_sb() != nullptr && target->get_inode()->get_sb()->is_read_only()) {
        res = ERR_EROFS;
    } else {
        target->get_inode()->set_mode(
            (target->get_inode()->get_mode() & Kernel::FS::kModeTypeMask) |
            (static_cast<uint32_t>(mode) & 07777U));
        target->get_inode()->set_ctime_ns(monotonic_now_ns());
    }
    target->release();
    return res;
}

int64_t sys_fchown(uint64_t raw_fd, uint32_t owner, uint32_t group) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr || file->get_inode() == nullptr) {
        return ERR_EBADF;
    }
    if (file->get_inode()->get_sb() != nullptr && file->get_inode()->get_sb()->is_read_only()) {
        return ERR_EROFS;
    }
    if (owner != static_cast<uint32_t>(-1)) {
        file->get_inode()->set_uid(owner);
    }
    if (group != static_cast<uint32_t>(-1)) {
        file->get_inode()->set_gid(group);
    }
    file->get_inode()->set_ctime_ns(monotonic_now_ns());
    return 0;
}

int64_t sys_fchownat(int32_t dirfd, uintptr_t user_pathname, uint32_t owner, uint32_t group,
                     uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0ULL) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    if (path_len == 0U && (flags & AT_EMPTY_PATH) != 0ULL) {
        return sys_fchown(static_cast<uint64_t>(dirfd), owner, group);
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const bool follow = (flags & AT_SYMLINK_NOFOLLOW) == 0ULL;
    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, follow);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    int64_t res = 0;
    if (target->get_inode()->get_sb() != nullptr && target->get_inode()->get_sb()->is_read_only()) {
        res = ERR_EROFS;
    } else {
        if (owner != static_cast<uint32_t>(-1)) {
            target->get_inode()->set_uid(owner);
        }
        if (group != static_cast<uint32_t>(-1)) {
            target->get_inode()->set_gid(group);
        }
        target->get_inode()->set_ctime_ns(monotonic_now_ns());
    }
    target->release();
    return res;
}

namespace {

bool fill_stat_for_handle(Kernel::Core::KernelHandle* handle, linux_stat& out) noexcept {
    if (handle == nullptr) {
        return false;
    }
    Kernel::FS::File* file = Kernel::FS::File::from_handle(handle);
    if (file != nullptr && file->get_inode() != nullptr) {
        out = inode_to_linux_stat(*file->get_inode());
        return true;
    }
    out = linux_stat{};
    out.st_nlink = 1U;
    out.st_blksize = 4096;
    if (handle->handle_kind() == Kernel::Core::HandleKind::PipeEnd) {
        out.st_mode = 0010600U; // S_IFIFO | 0600
    } else {
        out.st_mode = 0020600U; // S_IFCHR | 0600
    }
    return true;
}

} // namespace

int64_t sys_fstat(uint64_t raw_fd, uintptr_t user_statbuf) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    linux_stat stat{};
    if (!fill_stat_for_handle(get_proc_handle(proc, raw_fd), stat)) {
        return ERR_EBADF;
    }
    return Kernel::MM::copy_to_user(proc->address_space(), user_statbuf, &stat, sizeof(stat));
}

int64_t sys_newfstatat(int32_t dirfd, uintptr_t user_pathname, uintptr_t user_statbuf,
                       uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    if (path_len == 0U && (flags & AT_EMPTY_PATH) != 0ULL) {
        linux_stat stat{};
        if (!fill_stat_for_handle(get_proc_handle(proc, static_cast<uint64_t>(dirfd)), stat)) {
            return ERR_EBADF;
        }
        return Kernel::MM::copy_to_user(proc->address_space(), user_statbuf, &stat, sizeof(stat));
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const bool follow = (flags & AT_SYMLINK_NOFOLLOW) == 0ULL;
    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, follow);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    const linux_stat stat = inode_to_linux_stat(*target->get_inode());
    target->release();
    return Kernel::MM::copy_to_user(proc->address_space(), user_statbuf, &stat, sizeof(stat));
}

int64_t sys_faccessat2(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                       uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EACCESS | AT_EMPTY_PATH)) != 0ULL ||
        (mode & ~7ULL) != 0ULL) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Inode* inode = nullptr;
    Kernel::FS::Dentry* target = nullptr;

    if (path_len == 0U && (flags & AT_EMPTY_PATH) != 0ULL) {
        Kernel::FS::File* file =
            Kernel::FS::File::from_handle(get_proc_handle(proc, static_cast<uint64_t>(dirfd)));
        if (file == nullptr || file->get_inode() == nullptr) {
            return ERR_EBADF;
        }
        inode = file->get_inode();
    } else {
        Kernel::FS::Dentry* base_dentry = nullptr;
        if (raw_path[0] != '/') {
            const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
            if (dir_res < 0) {
                return dir_res;
            }
        }
        const bool follow = (flags & AT_SYMLINK_NOFOLLOW) == 0ULL;
        const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                      base_dentry, &target, follow);
        if (base_dentry != nullptr) {
            base_dentry->release();
        }
        if (vfs_res != Kernel::FS::kOk || target->get_inode() == nullptr) {
            if (target != nullptr) {
                target->release();
            }
            return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
        }
        inode = target->get_inode();
    }

    int64_t res = 0;
    if ((mode & 2ULL) != 0ULL && inode->get_sb() != nullptr && inode->get_sb()->is_read_only()) {
        res = ERR_EROFS;
    } else if ((mode & 1ULL) != 0ULL && !inode->is_dir() && (inode->get_mode() & 0111U) == 0U) {
        res = ERR_EACCES;
    }

    if (target != nullptr) {
        target->release();
    }
    return res;
}

int64_t sys_faccessat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                      uint64_t flags) noexcept {
    return sys_faccessat2(dirfd, user_pathname, mode, flags);
}

int64_t sys_readlinkat(int32_t dirfd, uintptr_t user_pathname, uintptr_t user_buf,
                       uint64_t bufsiz) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || bufsiz == 0U) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    if (cstr_eq(raw_path, "/proc/self/exe")) {
        const char* exe_target = (proc->exe_path()[0] != '\0') ? proc->exe_path() : "/bin/bash";
        const size_t target_len = cstr_len(exe_target);
        const size_t copy_len = (bufsiz < target_len) ? static_cast<size_t>(bufsiz) : target_len;
        if (Kernel::MM::copy_to_user(proc->address_space(), user_buf, exe_target, copy_len) < 0) {
            return ERR_EFAULT;
        }
        return static_cast<int64_t>(copy_len);
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    char link_buf[Kernel::Process::MAX_PATH_LEN]{};
    size_t out_len = 0U;
    const int32_t vfs_res =
        Kernel::FS::vfs_readlink(Kernel::FS::StringView(raw_path, path_len), base_dentry, link_buf,
                                 sizeof(link_buf), &out_len);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk) {
        return vfs_res;
    }

    const size_t copy_len = (bufsiz < out_len) ? static_cast<size_t>(bufsiz) : out_len;
    if (copy_len > 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_buf, link_buf, copy_len) < 0) {
        return ERR_EFAULT;
    }
    return static_cast<int64_t>(copy_len);
}

int64_t sys_getdents64(uint64_t raw_fd, uintptr_t user_dirp, uint64_t count) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr || file->get_inode() == nullptr) {
        return ERR_EBADF;
    }
    if (!file->get_inode()->is_dir()) {
        return ERR_ENOTDIR;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    if (!validate_user_write_range(root_paddr, user_dirp, static_cast<size_t>(count))) {
        return ERR_EFAULT;
    }

    size_t bytes_written = 0U;
    auto push_dirent = [&](uint64_t ino, uint8_t d_type, const char* name, size_t name_len,
                           uint64_t next_off) -> bool {
        const size_t raw_reclen = sizeof(linux_dirent64_hdr) + name_len + 1U;
        const size_t aligned_reclen = (raw_reclen + 7U) & ~7U;
        if (bytes_written + aligned_reclen > count || aligned_reclen > 128U) {
            return false;
        }
        uint8_t record[128]{};
        auto* const hdr = reinterpret_cast<linux_dirent64_hdr*>(record);
        hdr->d_ino = ino;
        hdr->d_off = static_cast<int64_t>(next_off);
        hdr->d_reclen = static_cast<uint16_t>(aligned_reclen);
        hdr->d_type = d_type;
        for (size_t idx = 0U; idx < name_len; ++idx) {
            record[sizeof(linux_dirent64_hdr) + idx] = static_cast<uint8_t>(name[idx]);
        }
        if (Kernel::MM::copy_to_user(root_paddr, user_dirp + bytes_written, record,
                                     aligned_reclen) < 0) {
            return false;
        }
        bytes_written += aligned_reclen;
        return true;
    };

    if (file->get_offset() == 0U) {
        if (!push_dirent(file->get_inode()->get_ino(), DT_DIR, ".", 1U, 1U)) {
            return static_cast<int64_t>(bytes_written);
        }
        file->set_offset(1U);
    }

    if (file->get_offset() == 1U) {
        const uint64_t parent_ino =
            (file->get_dentry() != nullptr && file->get_dentry()->get_parent() != nullptr &&
             file->get_dentry()->get_parent()->get_inode() != nullptr)
                ? file->get_dentry()->get_parent()->get_inode()->get_ino()
                : file->get_inode()->get_ino();
        if (!push_dirent(parent_ino, DT_DIR, "..", 2U, 2U)) {
            return static_cast<int64_t>(bytes_written);
        }
        file->set_offset(2U);
    }

    while (bytes_written < count) {
        const uint64_t child_idx = file->get_offset() - 2U;
        file->set_offset(child_idx);
        Kernel::FS::DirEntryInfo info{};
        const int32_t vfs_res = Kernel::FS::vfs_readdir(file, &info);
        file->set_offset(child_idx + 2U);
        if (vfs_res != Kernel::FS::kOk) {
            break;
        }

        uint8_t dtype = DT_REG;
        if (info.type == Kernel::FS::kModeDir) {
            dtype = DT_DIR;
        } else if (info.type == Kernel::FS::kModeLnk) {
            dtype = DT_LNK;
        } else if (info.type == Kernel::FS::kModeSock) {
            dtype = DT_SOCK;
        }

        const size_t name_len = cstr_len(info.name);
        if (!push_dirent(info.ino, dtype, info.name, name_len, child_idx + 3U)) {
            break;
        }
        file->set_offset(child_idx + 3U);
    }

    return static_cast<int64_t>(bytes_written);
}

int64_t sys_memfd_create(uintptr_t user_name, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedMfdFlags = Kernel::UAPI::MFD_CLOEXEC |
                                          Kernel::UAPI::MFD_ALLOW_SEALING |
                                          Kernel::UAPI::MFD_NOEXEC_SEAL | Kernel::UAPI::MFD_EXEC;
    if ((flags & ~kAllowedMfdFlags) != 0U) {
        return ERR_EINVAL;
    }
    if ((flags & Kernel::UAPI::MFD_NOEXEC_SEAL) != 0U && (flags & Kernel::UAPI::MFD_EXEC) != 0U) {
        return ERR_EINVAL;
    }

    char name_buf[250]{};
    size_t name_len = 0U;
    const int64_t copy_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name,
                                              name_buf, sizeof(name_buf), name_len);
    if (copy_rc < 0) {
        return copy_rc;
    }
    (void)name_len;

    Kernel::FS::File* memfd_file = nullptr;
    const int32_t rc = Kernel::FS::tmpfs_create_anon_file(Kernel::FS::kOpenReadWrite, &memfd_file);
    if (rc != Kernel::FS::kOk || memfd_file == nullptr) {
        return (rc != Kernel::FS::kOk) ? rc : ERR_ENOMEM;
    }
    if (auto* const inode = memfd_file->get_inode(); inode != nullptr) {
        const bool allow_seal = ((flags & Kernel::UAPI::MFD_ALLOW_SEALING) != 0U) ||
                                ((flags & Kernel::UAPI::MFD_NOEXEC_SEAL) != 0U);
        inode->set_allow_sealing(allow_seal);
        uint32_t init_seals = allow_seal ? 0U : Kernel::UAPI::F_SEAL_SEAL;
        if ((flags & Kernel::UAPI::MFD_NOEXEC_SEAL) != 0U) {
            init_seals |= Kernel::UAPI::F_SEAL_EXEC;
        }
        inode->set_memfd_seals(init_seals);
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::MFD_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    const int fd =
        proc->fds().allocate_and_install(proc->rlim_nofile().rlim_cur, memfd_file, fd_flags);
    if (fd < 0) {
        (void)Kernel::FS::vfs_close(memfd_file);
        return fd;
    }
    return fd;
}

namespace {

[[nodiscard]] linux_statfs vfs_statfs_to_linux(const Kernel::FS::VfsStatfs& vfs_sb) noexcept {
    linux_statfs out{};
    out.f_type = vfs_sb.f_type;
    out.f_bsize = vfs_sb.f_bsize;
    out.f_blocks = vfs_sb.f_blocks;
    out.f_bfree = vfs_sb.f_bfree;
    out.f_bavail = vfs_sb.f_bavail;
    out.f_files = vfs_sb.f_files;
    out.f_ffree = vfs_sb.f_ffree;
    out.f_fsid[0] = static_cast<int32_t>(static_cast<uint64_t>(vfs_sb.f_type) & 0xFFFFFFFFULL);
    out.f_fsid[1] = 0;
    out.f_namelen = vfs_sb.f_namelen;
    out.f_frsize = vfs_sb.f_frsize;
    out.f_flags = vfs_sb.f_flags;
    return out;
}

[[nodiscard]] linux_statx inode_to_linux_statx(const Kernel::FS::Inode& inode,
                                               uint32_t /*mask*/) noexcept {
    const linux_timespec atime =
        Kernel::Time::Duration::from_nanoseconds(inode.get_atime_ns()).to_linux_timespec();
    const linux_timespec mtime =
        Kernel::Time::Duration::from_nanoseconds(inode.get_mtime_ns()).to_linux_timespec();
    const linux_timespec ctime =
        Kernel::Time::Duration::from_nanoseconds(inode.get_ctime_ns()).to_linux_timespec();

    linux_statx stx{};
    stx.stx_mask = Kernel::UAPI::STATX_BASIC_STATS;
    stx.stx_blksize = 4096U;
    stx.stx_nlink = (inode.get_nlink() != 0U) ? inode.get_nlink() : 1U;
    stx.stx_uid = inode.get_uid();
    stx.stx_gid = inode.get_gid();
    stx.stx_mode = static_cast<uint16_t>(inode.get_mode() & 0xFFFFU);
    stx.stx_ino = (inode.get_ino() != 0U) ? inode.get_ino() : 1ULL;
    stx.stx_size = inode.get_size();
    stx.stx_blocks = (inode.get_size() + 511U) / 512U;
    stx.stx_atime = {
        .tv_sec = atime.tv_sec, .tv_nsec = static_cast<uint32_t>(atime.tv_nsec), .reserved = 0};
    stx.stx_ctime = {
        .tv_sec = ctime.tv_sec, .tv_nsec = static_cast<uint32_t>(ctime.tv_nsec), .reserved = 0};
    stx.stx_mtime = {
        .tv_sec = mtime.tv_sec, .tv_nsec = static_cast<uint32_t>(mtime.tv_nsec), .reserved = 0};
    stx.stx_rdev_major = static_cast<uint32_t>((inode.get_rdev() >> 8U) & 0xFFFU);
    stx.stx_rdev_minor = static_cast<uint32_t>(inode.get_rdev() & 0xFFU);
    stx.stx_dev_major = 0U;
    stx.stx_dev_minor = 1U;
    return stx;
}

} // namespace

int64_t sys_mknodat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode, uint64_t dev) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    uint32_t node_type = static_cast<uint32_t>(mode) & Kernel::FS::kModeTypeMask;
    if (node_type == 0U) {
        node_type = Kernel::FS::kModeReg;
    }
    if (node_type != Kernel::FS::kModeReg && node_type != Kernel::FS::kModeFifo &&
        node_type != Kernel::FS::kModeSock) {
        return ERR_EPERM;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const uint32_t perm_bits = static_cast<uint32_t>(mode & 07777ULL) & ~proc->umask();
    const int32_t rc = Kernel::FS::vfs_mknod_at(
        base_dentry, Kernel::FS::StringView(raw_path, path_len), node_type | perm_bits, dev);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    return rc;
}

int64_t sys_symlinkat(uintptr_t user_target, int32_t newdirfd, uintptr_t user_linkpath) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char target_buf[Kernel::Process::MAX_PATH_LEN]{};
    size_t target_len = 0U;
    const int64_t target_rc = copy_user_cstring(proc->address_space().root_paddr(), user_target,
                                                target_buf, sizeof(target_buf), target_len);
    if (target_rc < 0) {
        return target_rc;
    }

    char link_buf[Kernel::Process::MAX_PATH_LEN]{};
    size_t link_len = 0U;
    const int64_t link_rc = copy_user_cstring(proc->address_space().root_paddr(), user_linkpath,
                                              link_buf, sizeof(link_buf), link_len);
    if (link_rc < 0) {
        return link_rc;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (link_buf[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, newdirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const int32_t rc =
        Kernel::FS::vfs_symlink_at(base_dentry, Kernel::FS::StringView(target_buf, target_len),
                                   Kernel::FS::StringView(link_buf, link_len));
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    return rc;
}

int64_t sys_linkat(int32_t olddirfd, uintptr_t user_oldpath, int32_t newdirfd,
                   uintptr_t user_newpath, uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) != 0ULL) {
        return ERR_EINVAL;
    }

    char old_buf[Kernel::Process::MAX_PATH_LEN]{};
    size_t old_len = 0U;
    const int64_t old_rc = copy_user_cstring(proc->address_space().root_paddr(), user_oldpath,
                                             old_buf, sizeof(old_buf), old_len);
    if (old_rc < 0) {
        return old_rc;
    }

    char new_buf[Kernel::Process::MAX_PATH_LEN]{};
    size_t new_len = 0U;
    const int64_t new_rc = copy_user_cstring(proc->address_space().root_paddr(), user_newpath,
                                             new_buf, sizeof(new_buf), new_len);
    if (new_rc < 0) {
        return new_rc;
    }

    Kernel::FS::Dentry* old_base = nullptr;
    if (old_buf[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, olddirfd, old_base);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* new_base = nullptr;
    if (new_buf[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, newdirfd, new_base);
        if (dir_res < 0) {
            if (old_base != nullptr) {
                old_base->release();
            }
            return dir_res;
        }
    }

    const bool follow = (flags & AT_SYMLINK_FOLLOW) != 0ULL;
    const int32_t rc =
        Kernel::FS::vfs_link_at(old_base, Kernel::FS::StringView(old_buf, old_len), new_base,
                                Kernel::FS::StringView(new_buf, new_len), follow);
    if (old_base != nullptr) {
        old_base->release();
    }
    if (new_base != nullptr) {
        new_base->release();
    }
    return rc;
}

int64_t sys_statfs(uintptr_t user_pathname, uintptr_t user_buf) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_buf == 0U) {
        return ERR_EFAULT;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, true);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    Kernel::FS::VfsStatfs vfs_sb{};
    const int32_t sfs_rc = Kernel::FS::vfs_statfs(target->get_inode()->get_sb(), &vfs_sb);
    target->release();
    if (sfs_rc != Kernel::FS::kOk) {
        return sfs_rc;
    }

    const linux_statfs stfs = vfs_statfs_to_linux(vfs_sb);
    return Kernel::MM::copy_to_user(proc->address_space(), user_buf, &stfs, sizeof(stfs));
}

int64_t sys_fstatfs(uint64_t raw_fd, uintptr_t user_buf) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_buf == 0U) {
        return ERR_EFAULT;
    }

    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr || file->get_inode() == nullptr || file->get_inode()->get_sb() == nullptr) {
        return ERR_EBADF;
    }

    Kernel::FS::VfsStatfs vfs_sb{};
    const int32_t sfs_rc = Kernel::FS::vfs_statfs(file->get_inode()->get_sb(), &vfs_sb);
    if (sfs_rc != Kernel::FS::kOk) {
        return sfs_rc;
    }

    const linux_statfs stfs = vfs_statfs_to_linux(vfs_sb);
    return Kernel::MM::copy_to_user(proc->address_space(), user_buf, &stfs, sizeof(stfs));
}

int64_t sys_statx(int32_t dirfd, uintptr_t user_pathname, uint64_t flags, uint32_t mask,
                  uintptr_t user_statxbuf) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_statxbuf == 0U) {
        return ERR_EFAULT;
    }
    constexpr uint64_t kAtNoAutomount = 0x0800ULL;
    constexpr uint64_t kAtStatxSyncMask = 0x6000ULL;
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | kAtNoAutomount | kAtStatxSyncMask)) !=
        0ULL) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }

    if (path_len == 0U && (flags & AT_EMPTY_PATH) != 0ULL) {
        Kernel::FS::File* file =
            Kernel::FS::File::from_handle(get_proc_handle(proc, static_cast<uint64_t>(dirfd)));
        if (file == nullptr || file->get_inode() == nullptr) {
            return ERR_EBADF;
        }
        const linux_statx stx = inode_to_linux_statx(*file->get_inode(), mask);
        return Kernel::MM::copy_to_user(proc->address_space(), user_statxbuf, &stx, sizeof(stx));
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, dirfd, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const bool follow = (flags & AT_SYMLINK_NOFOLLOW) == 0ULL;
    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, follow);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    const linux_statx stx = inode_to_linux_statx(*target->get_inode(), mask);
    target->release();
    return Kernel::MM::copy_to_user(proc->address_space(), user_statxbuf, &stx, sizeof(stx));
}

namespace {

constexpr size_t kTransferChunkSize = 4096U;
constexpr int16_t kTransferPollIn = 0x0041;
constexpr int16_t kTransferPollOut = 0x0104;

[[nodiscard]] int64_t transfer_handle_range(Kernel::Core::KernelHandle* in_h,
                                            Kernel::Core::KernelHandle* out_h, int64_t* opt_off_in,
                                            int64_t* opt_off_out, size_t count,
                                            bool nonblock) noexcept {
    if (in_h == nullptr || out_h == nullptr) {
        return ERR_EBADF;
    }
    if ((opt_off_in != nullptr && *opt_off_in < 0) ||
        (opt_off_out != nullptr && *opt_off_out < 0)) {
        return ERR_EINVAL;
    }
    if (count == 0U) {
        return 0;
    }

    char kbuf[kTransferChunkSize]{};
    size_t total = 0U;

    while (total < count) {
        if (nonblock && in_h->handle_kind() == Kernel::Core::HandleKind::PipeEnd &&
            (static_cast<uint16_t>(in_h->poll(kTransferPollIn)) &
             static_cast<uint16_t>(kTransferPollIn)) == 0U) {
            return (total > 0U) ? static_cast<int64_t>(total) : ERR_EAGAIN;
        }
        if (nonblock && out_h->handle_kind() == Kernel::Core::HandleKind::PipeEnd &&
            (static_cast<uint16_t>(out_h->poll(kTransferPollOut)) &
             static_cast<uint16_t>(kTransferPollOut)) == 0U) {
            return (total > 0U) ? static_cast<int64_t>(total) : ERR_EAGAIN;
        }

        const size_t remaining = count - total;
        const size_t chunk = (remaining < kTransferChunkSize) ? remaining : kTransferChunkSize;

        const int64_t nread = (opt_off_in != nullptr)
                                  ? in_h->pread(kbuf, chunk, static_cast<uint64_t>(*opt_off_in))
                                  : in_h->read(kbuf, chunk);
        if (nread < 0) {
            return (total > 0U) ? static_cast<int64_t>(total) : nread;
        }
        if (nread == 0) {
            break;
        }

        size_t written_chunk = 0U;
        const auto to_write = static_cast<size_t>(nread);
        while (written_chunk < to_write) {
            const int64_t nwritten =
                (opt_off_out != nullptr)
                    ? out_h->pwrite(kbuf + written_chunk, to_write - written_chunk,
                                    static_cast<uint64_t>(*opt_off_out))
                    : out_h->write(kbuf + written_chunk, to_write - written_chunk);
            if (nwritten < 0) {
                return (total > 0U) ? static_cast<int64_t>(total) : nwritten;
            }
            if (nwritten == 0) {
                break;
            }
            const auto nw = static_cast<size_t>(nwritten);
            written_chunk += nw;
            if (opt_off_out != nullptr) {
                *opt_off_out += static_cast<int64_t>(nw);
            }
        }
        if (opt_off_in != nullptr) {
            *opt_off_in += static_cast<int64_t>(written_chunk);
        }
        total += written_chunk;
        if (written_chunk < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(total);
}

[[nodiscard]] int64_t xattr_path_boundary(uintptr_t user_path, uintptr_t user_name,
                                          bool follow_symlinks) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t path_rc = copy_user_cstring(proc->address_space().root_paddr(), user_path,
                                              raw_path, sizeof(raw_path), path_len);
    if (path_rc < 0) {
        return path_rc;
    }

    if (user_name != 0U) {
        char name_buf[256]{};
        size_t name_len = 0U;
        const int64_t name_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name,
                                                  name_buf, sizeof(name_buf), name_len);
        if (name_rc < 0) {
            return name_rc;
        }
    } else if (user_name == 0U && follow_symlinks) {
        // Explicit nullptr name on set/get/remove is invalid only when name is required.
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, follow_symlinks);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }
    target->release();
    return ERR_EOPNOTSUPP;
}

[[nodiscard]] int64_t xattr_fd_boundary(uint64_t raw_fd, uintptr_t user_name,
                                        bool require_name) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (get_proc_handle(proc, raw_fd) == nullptr) {
        return ERR_EBADF;
    }
    if (require_name) {
        char name_buf[256]{};
        size_t name_len = 0U;
        const int64_t name_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name,
                                                  name_buf, sizeof(name_buf), name_len);
        if (name_rc < 0) {
            return name_rc;
        }
    }
    return ERR_EOPNOTSUPP;
}

} // namespace

int64_t sys_flock(uint64_t raw_fd, uint32_t operation) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllFlockMask = Kernel::UAPI::LOCK_SH | Kernel::UAPI::LOCK_EX |
                                       Kernel::UAPI::LOCK_NB | Kernel::UAPI::LOCK_UN;
    if ((operation & ~kAllFlockMask) != 0U) {
        return ERR_EINVAL;
    }
    const uint32_t base_op = operation & ~Kernel::UAPI::LOCK_NB;
    if (base_op != Kernel::UAPI::LOCK_SH && base_op != Kernel::UAPI::LOCK_EX &&
        base_op != Kernel::UAPI::LOCK_UN) {
        return ERR_EINVAL;
    }

    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr) {
        return ERR_EBADF;
    }
    return Kernel::FS::vfs_flock(file, operation);
}

int64_t sys_fallocate(uint64_t raw_fd, uint32_t mode, int64_t offset, int64_t len) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (offset < 0 || len <= 0) {
        return ERR_EINVAL;
    }
    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr) {
        return ERR_EBADF;
    }
    return Kernel::FS::vfs_fallocate(file, mode, static_cast<uint64_t>(offset),
                                     static_cast<uint64_t>(len));
}

int64_t sys_sendfile(uint64_t out_fd, uint64_t in_fd, uintptr_t user_offset,
                     uint64_t count) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    const auto* const desc_out = proc->fds().at(static_cast<size_t>(out_fd));
    const auto* const desc_in = proc->fds().at(static_cast<size_t>(in_fd));
    if (desc_out == nullptr || !desc_out->is_open() || !desc_out->is_writable() ||
        desc_out->handle() == nullptr || desc_in == nullptr || !desc_in->is_open() ||
        !desc_in->is_readable() || desc_in->handle() == nullptr) {
        return ERR_EBADF;
    }

    if (desc_in->handle()->handle_kind() != Kernel::Core::HandleKind::VfsFile) {
        return ERR_EINVAL;
    }

    int64_t off_in = 0;
    if (user_offset != 0U) {
        if (Kernel::MM::copy_from_user(proc->address_space(), &off_in, user_offset,
                                       sizeof(off_in)) < 0) {
            return ERR_EFAULT;
        }
        if (off_in < 0) {
            return ERR_EINVAL;
        }
    }

    const int64_t transferred =
        transfer_handle_range(desc_in->handle(), desc_out->handle(),
                              (user_offset != 0U) ? &off_in : nullptr, nullptr, count, false);
    if (transferred >= 0 && user_offset != 0U) {
        if (Kernel::MM::copy_to_user(proc->address_space(), user_offset, &off_in, sizeof(off_in)) <
            0) {
            return ERR_EFAULT;
        }
    }
    return transferred;
}

int64_t sys_splice(uint64_t fd_in, uintptr_t user_off_in, uint64_t fd_out, uintptr_t user_off_out,
                   uint64_t len, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kSpliceMask = Kernel::UAPI::SPLICE_F_MOVE | Kernel::UAPI::SPLICE_F_NONBLOCK |
                                     Kernel::UAPI::SPLICE_F_MORE | Kernel::UAPI::SPLICE_F_GIFT;
    if ((flags & ~kSpliceMask) != 0U) {
        return ERR_EINVAL;
    }

    const auto* const desc_in = proc->fds().at(static_cast<size_t>(fd_in));
    const auto* const desc_out = proc->fds().at(static_cast<size_t>(fd_out));
    if (desc_in == nullptr || !desc_in->is_open() || !desc_in->is_readable() ||
        desc_in->handle() == nullptr || desc_out == nullptr || !desc_out->is_open() ||
        !desc_out->is_writable() || desc_out->handle() == nullptr) {
        return ERR_EBADF;
    }

    const bool in_is_pipe = desc_in->handle()->handle_kind() == Kernel::Core::HandleKind::PipeEnd;
    const bool out_is_pipe = desc_out->handle()->handle_kind() == Kernel::Core::HandleKind::PipeEnd;
    if (!in_is_pipe && !out_is_pipe) {
        return ERR_EINVAL;
    }
    if ((in_is_pipe && user_off_in != 0U) || (out_is_pipe && user_off_out != 0U)) {
        return ERR_ESPIPE;
    }

    int64_t off_in = 0;
    int64_t off_out = 0;
    if (user_off_in != 0U && Kernel::MM::copy_from_user(proc->address_space(), &off_in, user_off_in,
                                                        sizeof(off_in)) < 0) {
        return ERR_EFAULT;
    }
    if (user_off_out != 0U && Kernel::MM::copy_from_user(proc->address_space(), &off_out,
                                                         user_off_out, sizeof(off_out)) < 0) {
        return ERR_EFAULT;
    }

    const bool nonblock = (flags & Kernel::UAPI::SPLICE_F_NONBLOCK) != 0U;
    const int64_t transferred = transfer_handle_range(
        desc_in->handle(), desc_out->handle(), (user_off_in != 0U) ? &off_in : nullptr,
        (user_off_out != 0U) ? &off_out : nullptr, len, nonblock);
    if (transferred >= 0) {
        if (user_off_in != 0U && Kernel::MM::copy_to_user(proc->address_space(), user_off_in,
                                                          &off_in, sizeof(off_in)) < 0) {
            return ERR_EFAULT;
        }
        if (user_off_out != 0U && Kernel::MM::copy_to_user(proc->address_space(), user_off_out,
                                                           &off_out, sizeof(off_out)) < 0) {
            return ERR_EFAULT;
        }
    }
    return transferred;
}

int64_t sys_sync() noexcept {
    Kernel::FS::vfs_sync_all();
    return 0;
}

int64_t sys_syncfs(uint64_t raw_fd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    Kernel::FS::File* file = Kernel::FS::File::from_handle(get_proc_handle(proc, raw_fd));
    if (file == nullptr || file->get_inode() == nullptr || file->get_inode()->get_sb() == nullptr) {
        return ERR_EBADF;
    }
    return Kernel::FS::vfs_sync_sb(file->get_inode()->get_sb());
}

int64_t sys_copy_file_range(uint64_t fd_in, uintptr_t user_off_in, uint64_t fd_out,
                            uintptr_t user_off_out, uint64_t len, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (flags != 0U) {
        return ERR_EINVAL;
    }

    const auto* const desc_in = proc->fds().at(static_cast<size_t>(fd_in));
    const auto* const desc_out = proc->fds().at(static_cast<size_t>(fd_out));
    if (desc_in == nullptr || !desc_in->is_open() || !desc_in->is_readable() ||
        desc_in->handle() == nullptr || desc_out == nullptr || !desc_out->is_open() ||
        !desc_out->is_writable() || desc_out->handle() == nullptr) {
        return ERR_EBADF;
    }

    Kernel::FS::File* const in_file = Kernel::FS::File::from_handle(desc_in->handle());
    Kernel::FS::File* const out_file = Kernel::FS::File::from_handle(desc_out->handle());
    if (in_file == nullptr || out_file == nullptr || in_file->get_inode() == nullptr ||
        out_file->get_inode() == nullptr) {
        return ERR_EINVAL;
    }
    if (in_file->get_inode()->is_dir() || out_file->get_inode()->is_dir()) {
        return ERR_EISDIR;
    }

    int64_t off_in = 0;
    int64_t off_out = 0;
    if (user_off_in != 0U && Kernel::MM::copy_from_user(proc->address_space(), &off_in, user_off_in,
                                                        sizeof(off_in)) < 0) {
        return ERR_EFAULT;
    }
    if (user_off_out != 0U && Kernel::MM::copy_from_user(proc->address_space(), &off_out,
                                                         user_off_out, sizeof(off_out)) < 0) {
        return ERR_EFAULT;
    }

    const int64_t transferred = transfer_handle_range(
        desc_in->handle(), desc_out->handle(), (user_off_in != 0U) ? &off_in : nullptr,
        (user_off_out != 0U) ? &off_out : nullptr, len, false);
    if (transferred >= 0) {
        if (user_off_in != 0U && Kernel::MM::copy_to_user(proc->address_space(), user_off_in,
                                                          &off_in, sizeof(off_in)) < 0) {
            return ERR_EFAULT;
        }
        if (user_off_out != 0U && Kernel::MM::copy_to_user(proc->address_space(), user_off_out,
                                                           &off_out, sizeof(off_out)) < 0) {
            return ERR_EFAULT;
        }
    }
    return transferred;
}

int64_t sys_setxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t /*user_value*/,
                     uint64_t /*size*/, int32_t /*flags*/) noexcept {
    if (user_name == 0U) {
        return ERR_EFAULT;
    }
    return xattr_path_boundary(user_path, user_name, true);
}

int64_t sys_lsetxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t /*user_value*/,
                      uint64_t /*size*/, int32_t /*flags*/) noexcept {
    if (user_name == 0U) {
        return ERR_EFAULT;
    }
    return xattr_path_boundary(user_path, user_name, false);
}

int64_t sys_fsetxattr(uint64_t raw_fd, uintptr_t user_name, uintptr_t /*user_value*/,
                      uint64_t /*size*/, int32_t /*flags*/) noexcept {
    return xattr_fd_boundary(raw_fd, user_name, true);
}

int64_t sys_getxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t /*user_value*/,
                     uint64_t /*size*/) noexcept {
    if (user_name == 0U) {
        return ERR_EFAULT;
    }
    return xattr_path_boundary(user_path, user_name, true);
}

int64_t sys_lgetxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t /*user_value*/,
                      uint64_t /*size*/) noexcept {
    if (user_name == 0U) {
        return ERR_EFAULT;
    }
    return xattr_path_boundary(user_path, user_name, false);
}

int64_t sys_fgetxattr(uint64_t raw_fd, uintptr_t user_name, uintptr_t /*user_value*/,
                      uint64_t /*size*/) noexcept {
    return xattr_fd_boundary(raw_fd, user_name, true);
}

int64_t sys_listxattr(uintptr_t user_path, uintptr_t /*user_list*/, uint64_t /*size*/) noexcept {
    return xattr_path_boundary(user_path, 0U, true);
}

int64_t sys_llistxattr(uintptr_t user_path, uintptr_t /*user_list*/, uint64_t /*size*/) noexcept {
    return xattr_path_boundary(user_path, 0U, false);
}

int64_t sys_flistxattr(uint64_t raw_fd, uintptr_t /*user_list*/, uint64_t /*size*/) noexcept {
    return xattr_fd_boundary(raw_fd, 0U, false);
}

int64_t sys_removexattr(uintptr_t user_path, uintptr_t user_name) noexcept {
    if (user_name == 0U) {
        return ERR_EFAULT;
    }
    return xattr_path_boundary(user_path, user_name, true);
}

int64_t sys_lremovexattr(uintptr_t user_path, uintptr_t user_name) noexcept {
    if (user_name == 0U) {
        return ERR_EFAULT;
    }
    return xattr_path_boundary(user_path, user_name, false);
}

int64_t sys_fremovexattr(uint64_t raw_fd, uintptr_t user_name) noexcept {
    return xattr_fd_boundary(raw_fd, user_name, true);
}

int64_t sys_umount2(uintptr_t user_target, int32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char target_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t target_len = 0U;
    const int64_t path_rc = copy_user_cstring(proc->address_space().root_paddr(), user_target,
                                              target_path, sizeof(target_path), target_len);
    if (path_rc < 0) {
        return path_rc;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (target_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Superblock* unmounted_sb = nullptr;
    const int32_t rc =
        Kernel::FS::vfs_umount(Kernel::FS::StringView(target_path, target_len),
                               static_cast<uint32_t>(flags), base_dentry, &unmounted_sb);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (rc != Kernel::FS::kOk) {
        return rc;
    }

    if (unmounted_sb != nullptr) {
        if (auto* const root = unmounted_sb->get_root(); root != nullptr) {
            root->release();
        }
        Kernel::FS::vfs_free_superblock(unmounted_sb);
    }
    return 0;
}

int64_t sys_mount(uintptr_t user_source, uintptr_t user_target, uintptr_t user_fstype,
                  uint64_t mount_flags, uintptr_t /*user_data*/) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char source_path[Kernel::Process::MAX_PATH_LEN]{};
    if (user_source != 0U) {
        size_t source_len = 0U;
        const int64_t source_rc = copy_user_cstring(proc->address_space().root_paddr(), user_source,
                                                    source_path, sizeof(source_path), source_len);
        if (source_rc < 0) {
            source_path[0] = '\0';
        }
    }

    char target_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t target_len = 0U;
    const int64_t target_rc = copy_user_cstring(proc->address_space().root_paddr(), user_target,
                                                target_path, sizeof(target_path), target_len);
    if (target_rc < 0) {
        return target_rc;
    }

    const uint32_t flags_u32 = static_cast<uint32_t>(mount_flags);
    if ((flags_u32 & Kernel::UAPI::MS_REMOUNT) != 0U) {
        Kernel::FS::Dentry* base_dentry = nullptr;
        if (target_path[0] != '/') {
            const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
            if (dir_res < 0) {
                return dir_res;
            }
        }
        const int32_t remount_rc = Kernel::FS::vfs_remount(
            Kernel::FS::StringView(target_path, target_len), flags_u32, base_dentry);
        if (base_dentry != nullptr) {
            base_dentry->release();
        }
        return remount_rc;
    }

    char fstype[64]{};
    size_t fstype_len = 0U;
    const int64_t fs_rc = copy_user_cstring(proc->address_space().root_paddr(), user_fstype, fstype,
                                            sizeof(fstype), fstype_len);
    if (fs_rc < 0) {
        return fs_rc;
    }

    const Kernel::FS::StringView fs_sv(fstype, fstype_len);
    const Kernel::FS::StringView target_sv(target_path, target_len);

    if (fs_sv == "devfs") {
        if (target_sv == "/dev") {
            return Kernel::FS::devfs_init_and_mount();
        }
        return Kernel::FS::devfs_mount_at(target_sv);
    }

    Kernel::FS::Superblock* sb = nullptr;
    int32_t create_rc = ERR_ENODEV;
    if (fs_sv == "tmpfs") {
        create_rc = Kernel::FS::tmpfs_create_sb(&sb);
    } else if (fs_sv == "cgroup2") {
        create_rc = Kernel::FS::tmpfs_create_sb(&sb);
        if (create_rc == Kernel::FS::kOk && sb != nullptr) {
            seed_cgroup2_root(sb);
        }
    } else if (fs_sv == "proc" || fs_sv == "procfs") {
        create_rc = Kernel::FS::procfs_create_sb(&sb);
    } else if (fs_sv == "sysfs") {
        create_rc = Kernel::FS::sysfs_create_sb(&sb);
    } else if (fs_sv == "vfat" || fs_sv == "msdos") {
#if MILO_ENABLE_VIRTIO_BLK
        auto* const raw_blk = HAL::Platform::primary_block_device();
        if (raw_blk == nullptr) {
            return ERR_ENODEV;
        }
        uint32_t part_num = 0U;
        const bool is_part =
            Kernel::Drivers::Block::parse_vda_partition_number(source_path, part_num);
        const size_t slot = (is_part && part_num <= Kernel::Drivers::Block::kMaxGptPartitions)
                                ? (part_num - 1U)
                                : 0U;
        auto* const blk = Kernel::Drivers::Block::resolve_block_device_for_source(
            raw_blk, source_path, g_vfat_part_slices[slot]);
        if (blk == nullptr) {
            return ERR_ENODEV;
        }
        create_rc = Kernel::FS::vfat_create_sb(blk, &sb);
#else
        return ERR_ENODEV;
#endif
    } else if (fs_sv == "ext2" || fs_sv == "ext4") {
#if MILO_ENABLE_EXT2
        auto* const raw_blk = HAL::Platform::primary_block_device();
        if (raw_blk == nullptr) {
            return ERR_ENODEV;
        }
        uint32_t part_num = 0U;
        const bool is_part =
            Kernel::Drivers::Block::parse_vda_partition_number(source_path, part_num);
        const size_t slot = (is_part && part_num <= Kernel::Drivers::Block::kMaxGptPartitions)
                                ? (part_num - 1U)
                                : 0U;
        auto* const blk = Kernel::Drivers::Block::resolve_block_device_for_source(
            raw_blk, source_path, g_ext_part_slices[slot]);
        if (blk == nullptr) {
            return ERR_ENODEV;
        }
        create_rc = (fs_sv == "ext4") ? Kernel::FS::ext4_create_sb(blk, &sb, flags_u32)
                                      : Kernel::FS::ext2_create_sb(blk, &sb, flags_u32);
#else
        return ERR_ENODEV;
#endif
    } else {
        return ERR_ENODEV;
    }

    if (create_rc != Kernel::FS::kOk || sb == nullptr) {
        return (create_rc != Kernel::FS::kOk) ? create_rc : ERR_ENOMEM;
    }

    sb->set_flags(flags_u32);
    const int32_t mount_rc = Kernel::FS::vfs_mount(target_sv, sb);
    if (mount_rc != Kernel::FS::kOk) {
        if (auto* const root = sb->get_root(); root != nullptr) {
            root->release();
        }
        Kernel::FS::vfs_free_superblock(sb);
        return mount_rc;
    }
    return 0;
}

int64_t sys_pivot_root(uintptr_t user_new_root, uintptr_t user_put_old) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char new_root_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t new_len = 0U;
    const int64_t n_rc = copy_user_cstring(proc->address_space().root_paddr(), user_new_root,
                                           new_root_path, sizeof(new_root_path), new_len);
    if (n_rc < 0) {
        return n_rc;
    }

    char put_old_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t old_len = 0U;
    const int64_t o_rc = copy_user_cstring(proc->address_space().root_paddr(), user_put_old,
                                           put_old_path, sizeof(put_old_path), old_len);
    if (o_rc < 0) {
        return o_rc;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (new_root_path[0] != '/' || put_old_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* new_root_dentry = nullptr;
    const int32_t rc = Kernel::FS::vfs_pivot_root(Kernel::FS::StringView(new_root_path, new_len),
                                                  Kernel::FS::StringView(put_old_path, old_len),
                                                  base_dentry, &new_root_dentry);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (rc != Kernel::FS::kOk) {
        return rc;
    }

    if (new_root_dentry != nullptr) {
        proc->set_root_dentry(new_root_dentry);
        proc->set_cwd("/");
        new_root_dentry->release();
    }
    return 0;
}

int64_t sys_chroot(uintptr_t user_path) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t path_rc = copy_user_cstring(proc->address_space().root_paddr(), user_path,
                                              raw_path, sizeof(raw_path), path_len);
    if (path_rc < 0) {
        return path_rc;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_res = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                  base_dentry, &target, true);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_res != Kernel::FS::kOk || target == nullptr) {
        return (vfs_res != Kernel::FS::kOk) ? vfs_res : ERR_ENOENT;
    }

    if (target->get_inode() == nullptr || !target->get_inode()->is_dir()) {
        target->release();
        return ERR_ENOTDIR;
    }

    proc->set_root_dentry(target);
    target->release();
    return 0;
}

} // namespace Kernel::Syscalls
