// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/KernelHandle.hpp"
#if defined(HOST_TEST) || MILO_ENABLE_VFS
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#endif
#include "hal/console.hpp"
#include "hal/platform.hpp"
#include "ipc/Pipe.hpp"
#include "process/Signal.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <new>

namespace Kernel::Syscalls {

namespace {

[[nodiscard]] int16_t poll_fd_revents(const Kernel::Process::Process& proc, int32_t raw_fd,
                                      int16_t events) noexcept {
    if (raw_fd < 0) {
        return 0;
    }
    const auto* const desc = proc.fds().at(static_cast<size_t>(raw_fd));
    if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
        return POLLNVAL;
    }
    return desc->handle()->poll(events);
}

} // namespace

int64_t sys_fsync(uint64_t raw_fd, int32_t datasync) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    Kernel::Core::KernelHandle* const handle = get_proc_handle(proc, raw_fd);
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    if (handle->handle_kind() == Kernel::Core::HandleKind::VfsFile) {
        return handle->fsync(datasync);
    }
    return 0;
}

int64_t sys_close(uint64_t raw_fd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    const auto fd_idx = static_cast<size_t>(raw_fd);
    const auto* const desc = proc->fds().at(fd_idx);
    if (desc == nullptr || !desc->is_open()) {
        return ERR_EBADF;
    }
    proc->fds().close(fd_idx);
    return 0;
}

int64_t sys_lseek(uint64_t raw_fd, int64_t offset, uint64_t whence) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    Kernel::Core::KernelHandle* const handle = get_proc_handle(proc, raw_fd);
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    if (whence > SEEK_END) {
        return ERR_EINVAL;
    }
    return handle->seek_raw(offset, static_cast<int32_t>(whence));
}

int64_t sys_dup(uint64_t raw_oldfd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    const auto old_idx = static_cast<size_t>(raw_oldfd);
    const auto* const old_desc = proc->fds().at(old_idx);
    if (old_desc == nullptr || !old_desc->is_open()) {
        return ERR_EBADF;
    }

    const int new_idx = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
    if (new_idx < 0) {
        return new_idx;
    }

    (void)proc->fds().dup_slot(static_cast<size_t>(new_idx), old_idx, true);
    return new_idx;
}

int64_t sys_dup3(uint64_t raw_oldfd, uint64_t raw_newfd, uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    if (raw_newfd >= proc->rlim_nofile().rlim_cur) {
        return ERR_EBADF;
    }
    if (raw_oldfd == raw_newfd) {
        return ERR_EINVAL;
    }
    if ((flags & ~O_CLOEXEC) != 0ULL) {
        return ERR_EINVAL;
    }

    const auto old_idx = static_cast<size_t>(raw_oldfd);
    const auto new_idx = static_cast<size_t>(raw_newfd);
    const auto* const old_desc = proc->fds().at(old_idx);
    if (old_desc == nullptr || !old_desc->is_open()) {
        return ERR_EBADF;
    }

    if (new_idx >= proc->fds().capacity()) {
        if (!proc->fds().ensure_capacity(new_idx + 1U, proc->rlim_nofile().rlim_cur)) {
            return ERR_ENOMEM;
        }
    }

    (void)proc->fds().dup_slot(new_idx, old_idx, true);
    if ((flags & O_CLOEXEC) != 0ULL) {
        if (auto* const dst_desc = proc->fds().at(new_idx); dst_desc != nullptr) {
            dst_desc->set_cloexec(true);
        }
    }
    return static_cast<int64_t>(new_idx);
}

int64_t sys_fcntl(uint64_t raw_fd, uint64_t cmd, uint64_t arg) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    const auto fd_idx = static_cast<size_t>(raw_fd);
    auto* const desc = proc->fds().at(fd_idx);
    if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
        return ERR_EBADF;
    }

    switch (cmd) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        if (arg >= proc->rlim_nofile().rlim_cur) {
            return ERR_EINVAL;
        }
        const int new_idx =
            proc->fds().allocate(proc->rlim_nofile().rlim_cur, static_cast<size_t>(arg));
        if (new_idx < 0) {
            return new_idx;
        }
        (void)proc->fds().dup_slot(static_cast<size_t>(new_idx), fd_idx, true);
        if (cmd == F_DUPFD_CLOEXEC) {
            if (auto* const dst_desc = proc->fds().at(static_cast<size_t>(new_idx));
                dst_desc != nullptr) {
                dst_desc->set_cloexec(true);
            }
        }
        return new_idx;
    }

    case F_GETFD:
        return desc->has_cloexec() ? static_cast<int64_t>(FD_CLOEXEC_BIT) : 0;

    case F_SETFD:
        desc->set_cloexec((arg & FD_CLOEXEC_BIT) != 0ULL);
        return 0;

    case F_GETFL: {
        uint64_t flags = O_RDONLY;
        if (desc->is_readable() && desc->is_writable()) {
            flags = O_RDWR;
        } else if (desc->is_writable()) {
            flags = O_WRONLY;
        }
        const uint32_t hflags = desc->handle()->open_flags();
        if ((hflags & Kernel::Core::kHandleNonBlock) != 0U) {
            flags |= O_NONBLOCK;
        }
        if ((hflags & Kernel::Core::kHandleAppend) != 0U) {
            flags |= O_APPEND;
        }
        return static_cast<int64_t>(flags);
    }

    case F_SETFL: {
        uint32_t new_status = 0U;
        if ((arg & O_NONBLOCK) != 0ULL) {
            new_status |= Kernel::Core::kHandleNonBlock;
        }
        if ((arg & O_APPEND) != 0ULL) {
            new_status |= Kernel::Core::kHandleAppend;
        }
        desc->handle()->set_status_flags(new_status);
        return 0;
    }

    case F_GETLK:
    case F_OFD_GETLK: {
        if (arg == 0ULL) {
            return ERR_EFAULT;
        }
        const int16_t unlck = F_UNLCK;
        return Kernel::MM::copy_to_user(proc->address_space(), static_cast<uintptr_t>(arg), &unlck,
                                        sizeof(unlck));
    }

    case F_SETLK:
    case F_SETLKW:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
        if (arg == 0ULL) {
            return ERR_EFAULT;
        }
        return 0;

#if defined(HOST_TEST) || MILO_ENABLE_VFS
    case F_GET_SEALS: {
        auto* const file = Kernel::FS::File::from_handle(desc->handle());
        if (file == nullptr || file->get_inode() == nullptr) {
            return ERR_EINVAL;
        }
        return static_cast<int64_t>(file->get_inode()->memfd_seals());
    }

    case F_ADD_SEALS: {
        auto* const file = Kernel::FS::File::from_handle(desc->handle());
        if (file == nullptr || file->get_inode() == nullptr) {
            return ERR_EINVAL;
        }
        constexpr uint64_t kValidSeals = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE |
                                         F_SEAL_FUTURE_WRITE | F_SEAL_EXEC;
        if ((arg & ~kValidSeals) != 0ULL) {
            return ERR_EINVAL;
        }
        auto* const inode = file->get_inode();
        if (!inode->allow_sealing() || (inode->memfd_seals() & F_SEAL_SEAL) != 0U) {
            return ERR_EPERM;
        }
        inode->set_memfd_seals(inode->memfd_seals() | static_cast<uint32_t>(arg));
        return 0;
    }
#endif

    default:
        return ERR_EINVAL;
    }
}

int64_t sys_pipe2(uintptr_t user_pipefd, uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~(O_CLOEXEC | O_NONBLOCK)) != 0ULL) {
        return ERR_EINVAL;
    }

    const int read_fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
    if (read_fd < 0) {
        return read_fd;
    }

    const uint32_t open_extra = ((flags & O_NONBLOCK) != 0ULL) ? Kernel::Core::kHandleNonBlock : 0U;
    const uint32_t fd_extra = ((flags & O_CLOEXEC) != 0ULL) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    Kernel::Core::KernelHandle* read_handle = nullptr;
    Kernel::Core::KernelHandle* write_handle = nullptr;
    const int32_t prc = Kernel::IPC::create_pipe_handles(&read_handle, &write_handle, open_extra);
    if (prc != 0) {
        return prc;
    }

    (void)proc->fds().install(static_cast<size_t>(read_fd), read_handle, fd_extra);

    const int write_fd =
        proc->fds().allocate(proc->rlim_nofile().rlim_cur, static_cast<size_t>(read_fd) + 1U);
    if (write_fd < 0) {
        proc->fds().close(static_cast<size_t>(read_fd));
        write_handle->release();
        return write_fd;
    }

    (void)proc->fds().install(static_cast<size_t>(write_fd), write_handle, fd_extra);

    const int32_t pair[2] = {read_fd, write_fd};
    if (Kernel::MM::copy_to_user(proc->address_space(), user_pipefd, pair, sizeof(pair)) < 0) {
        proc->fds().close(static_cast<size_t>(read_fd));
        proc->fds().close(static_cast<size_t>(write_fd));
        return ERR_EFAULT;
    }

    return 0;
}

int64_t sys_ioctl(uint64_t raw_fd, uint64_t request, uintptr_t arg) noexcept {
    // Linux AArch64 ioctl(2) takes a 32-bit cmd; musl passes `int req`, which sign-extends
    // into x1 when bit 31 (_IOC_READ) is set.
    const uint64_t cmd = static_cast<uint64_t>(static_cast<uint32_t>(request));
    auto* const proc = Kernel::Process::Process::current();
    if (proc != nullptr) {
        Kernel::Core::KernelHandle* const handle = get_proc_handle(proc, raw_fd);
        if (handle == nullptr) {
            return ERR_EBADF;
        }
        return handle->ioctl(cmd, static_cast<uint64_t>(arg));
    }
    return (raw_fd <= 2U) ? ERR_ENOTTY : ERR_EBADF;
}

namespace {

[[nodiscard]] int64_t read_handle_common(Kernel::Core::KernelHandle* handle, uintptr_t root_paddr,
                                         uintptr_t user_buf, size_t count, bool positional,
                                         uint64_t offset) noexcept {
    if (!validate_user_write_range(root_paddr, user_buf, count)) {
        return ERR_EFAULT;
    }
    if (count == 0U) {
        const int64_t zero_res =
            positional ? handle->pread(nullptr, 0U, offset) : handle->read(nullptr, 0U);
        return (zero_res < 0) ? zero_res : 0;
    }

    char kbuf[READ_CHUNK_SIZE]{};
    size_t total_read = 0U;

    while (total_read < count) {
        const size_t remaining = count - total_read;
        const size_t chunk = (remaining < READ_CHUNK_SIZE) ? remaining : READ_CHUNK_SIZE;
        const int64_t nread = positional ? handle->pread(kbuf, chunk, offset + total_read)
                                         : handle->read(kbuf, chunk);
        if (nread < 0) {
            return (total_read > 0U) ? static_cast<int64_t>(total_read) : nread;
        }
        if (nread == 0) {
            break;
        }
        if (Kernel::MM::copy_to_user(root_paddr, user_buf + total_read, kbuf,
                                     static_cast<size_t>(nread)) < 0) {
            return (total_read > 0U) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
        }
        total_read += static_cast<size_t>(nread);
        if (static_cast<size_t>(nread) < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(total_read);
}

[[nodiscard]] int64_t write_handle_common(Kernel::Core::KernelHandle* handle, uintptr_t root_paddr,
                                          uintptr_t user_buf, size_t count, bool positional,
                                          uint64_t offset) noexcept {
    if (!validate_user_read_range(root_paddr, user_buf, count)) {
        return ERR_EFAULT;
    }
    if (count == 0U) {
        if (handle != nullptr) {
            const int64_t zero_res =
                positional ? handle->pwrite(nullptr, 0U, offset) : handle->write(nullptr, 0U);
            return (zero_res < 0) ? zero_res : 0;
        }
        return 0;
    }

    char kbuf[WRITE_CHUNK_SIZE]{};
    size_t total_written = 0U;

    while (total_written < count) {
        const size_t remaining = count - total_written;
        const size_t chunk = (remaining < WRITE_CHUNK_SIZE) ? remaining : WRITE_CHUNK_SIZE;
        if (Kernel::MM::copy_from_user(root_paddr, kbuf, user_buf + total_written, chunk) < 0) {
            return (total_written > 0U) ? static_cast<int64_t>(total_written) : ERR_EFAULT;
        }
        if (handle != nullptr) {
            const int64_t nwritten = positional
                                         ? handle->pwrite(kbuf, chunk, offset + total_written)
                                         : handle->write(kbuf, chunk);
            if (nwritten < 0) {
                return (total_written > 0U) ? static_cast<int64_t>(total_written) : nwritten;
            }
            total_written += static_cast<size_t>(nwritten);
            if (static_cast<size_t>(nwritten) < chunk) {
                break;
            }
        } else {
            HAL::get_console().write(kbuf, chunk);
            total_written += chunk;
        }
    }

    return static_cast<int64_t>(total_written);
}

[[nodiscard]] int64_t vectored_read_common(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                                           bool positional, int64_t offset, uint32_t flags,
                                           bool allow_neg_one_offset) noexcept {
    if ((flags & ~Kernel::UAPI::RWF_SUPPORTED_MASK) != 0U) {
        return ERR_EOPNOTSUPP;
    }
    if (positional) {
        if (allow_neg_one_offset && offset == -1) {
            positional = false;
        } else if (offset < 0) {
            return ERR_EINVAL;
        }
    }

    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    const auto fd_idx = static_cast<size_t>(raw_fd);
    const auto* const desc = proc->fds().at(fd_idx);
    if (desc == nullptr || !desc->is_open() || !desc->is_readable() || desc->handle() == nullptr) {
        return ERR_EBADF;
    }
    const uintptr_t root_paddr = proc->address_space().root_paddr();

    if (raw_iovcnt == 0U) {
        return 0;
    }
    if (raw_iovcnt > UIO_MAXIOV) {
        return ERR_EINVAL;
    }
    const auto iovcnt = static_cast<size_t>(raw_iovcnt);
    if (!validate_user_read_range(root_paddr, user_iov, iovcnt * sizeof(linux_iovec))) {
        return ERR_EFAULT;
    }

    uint64_t total_read = 0ULL;
    const uint64_t base_offset = positional ? static_cast<uint64_t>(offset) : 0ULL;
    for (size_t idx = 0U; idx < iovcnt; ++idx) {
        linux_iovec iov{};
        const uintptr_t entry_vaddr = user_iov + (idx * sizeof(linux_iovec));
        if (Kernel::MM::copy_from_user(root_paddr, &iov, entry_vaddr, sizeof(linux_iovec)) < 0) {
            return (total_read > 0ULL) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
        }
        if (iov.iov_len == 0ULL) {
            continue;
        }
        if (iov.iov_len > Kernel::MM::user_addr_space_limit()) {
            return (total_read > 0ULL) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
        }
        const int64_t rres = read_handle_common(
            desc->handle(), root_paddr, static_cast<uintptr_t>(iov.iov_base),
            static_cast<size_t>(iov.iov_len), positional, base_offset + total_read);
        if (rres < 0) {
            return (total_read > 0ULL) ? static_cast<int64_t>(total_read) : rres;
        }
        total_read += static_cast<uint64_t>(rres);
        if (static_cast<uint64_t>(rres) < iov.iov_len) {
            break;
        }
    }

    return static_cast<int64_t>(total_read);
}

[[nodiscard]] int64_t vectored_write_common(uint64_t raw_fd, uintptr_t user_iov,
                                            uint64_t raw_iovcnt, bool positional, int64_t offset,
                                            uint32_t flags, bool allow_neg_one_offset) noexcept {
    if ((flags & ~Kernel::UAPI::RWF_SUPPORTED_MASK) != 0U) {
        return ERR_EOPNOTSUPP;
    }
    if (positional) {
        if (allow_neg_one_offset && offset == -1) {
            positional = false;
        } else if (offset < 0) {
            return ERR_EINVAL;
        }
    }

    const auto fd_idx = static_cast<size_t>(raw_fd);
    auto* const proc = Kernel::Process::Process::current();
    Kernel::Core::KernelHandle* handle = nullptr;
    uintptr_t root_paddr = 0U;

    if (proc != nullptr) {
        const auto* const desc = proc->fds().at(fd_idx);
        if (desc == nullptr || !desc->is_open() || !desc->is_writable()) {
            return ERR_EBADF;
        }
        handle = desc->handle();
        root_paddr = proc->address_space().root_paddr();
    } else {
        if (positional || (fd_idx != 1U && fd_idx != 2U)) {
            return ERR_EBADF;
        }
        root_paddr = Kernel::MM::AddressSpace::current_root_paddr();
    }

    if (raw_iovcnt == 0U) {
        return 0;
    }
    if (raw_iovcnt > UIO_MAXIOV) {
        return ERR_EINVAL;
    }
    const auto iovcnt = static_cast<size_t>(raw_iovcnt);
    if (!validate_user_read_range(root_paddr, user_iov, iovcnt * sizeof(linux_iovec))) {
        return ERR_EFAULT;
    }

    uint64_t total_written = 0ULL;
    const uint64_t base_offset = positional ? static_cast<uint64_t>(offset) : 0ULL;
    for (size_t idx = 0U; idx < iovcnt; ++idx) {
        linux_iovec iov{};
        const uintptr_t entry_vaddr = user_iov + (idx * sizeof(linux_iovec));
        if (Kernel::MM::copy_from_user(root_paddr, &iov, entry_vaddr, sizeof(linux_iovec)) < 0) {
            return (total_written > 0ULL) ? static_cast<int64_t>(total_written) : ERR_EFAULT;
        }
        if (iov.iov_len == 0ULL) {
            continue;
        }
        if (iov.iov_len > Kernel::MM::user_addr_space_limit()) {
            return (total_written > 0ULL) ? static_cast<int64_t>(total_written) : ERR_EFAULT;
        }
        const int64_t wres = write_handle_common(
            handle, root_paddr, static_cast<uintptr_t>(iov.iov_base),
            static_cast<size_t>(iov.iov_len), positional, base_offset + total_written);
        if (wres < 0) {
            return (total_written > 0ULL) ? static_cast<int64_t>(total_written) : wres;
        }
        total_written += static_cast<uint64_t>(wres);
        if (static_cast<uint64_t>(wres) < iov.iov_len) {
            break;
        }
    }

    if (total_written > 0ULL && handle != nullptr &&
        (flags & (Kernel::UAPI::RWF_DSYNC | Kernel::UAPI::RWF_SYNC)) != 0U) {
        (void)handle->fsync(((flags & Kernel::UAPI::RWF_SYNC) != 0U) ? 0 : 1);
    }

    return static_cast<int64_t>(total_written);
}

} // namespace

int64_t sys_read(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count) noexcept {
    if (raw_count > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }
    const auto count = static_cast<size_t>(raw_count);
    auto* const proc = Kernel::Process::Process::current();

    if (proc == nullptr) {
        if (raw_fd != 0U) {
            return ERR_EBADF;
        }
        const uintptr_t root_paddr = Kernel::MM::AddressSpace::current_root_paddr();
        if (!validate_user_write_range(root_paddr, user_buf, count)) {
            return ERR_EFAULT;
        }
        if (count == 0U) {
            return 0;
        }
        const uint8_t ch = HAL::get_console().getc();
        if (Kernel::MM::copy_to_user(root_paddr, user_buf, &ch, 1U) < 0) {
            return ERR_EFAULT;
        }
        return 1;
    }

    Kernel::Core::KernelHandle* const handle = get_proc_handle(proc, raw_fd);
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    return read_handle_common(handle, proc->address_space().root_paddr(), user_buf, count, false,
                              0ULL);
}

int64_t sys_write(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count) noexcept {
    if (raw_count > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }
    const auto count = static_cast<size_t>(raw_count);
    auto* const proc = Kernel::Process::Process::current();

    Kernel::Core::KernelHandle* handle = nullptr;
    uintptr_t root_paddr = 0U;

    if (proc != nullptr) {
        handle = get_proc_handle(proc, raw_fd);
        if (handle == nullptr) {
            return ERR_EBADF;
        }
        root_paddr = proc->address_space().root_paddr();
    } else {
        if (raw_fd != 1U && raw_fd != 2U) {
            return ERR_EBADF;
        }
        root_paddr = Kernel::MM::AddressSpace::current_root_paddr();
    }

    return write_handle_common(handle, root_paddr, user_buf, count, false, 0ULL);
}

int64_t sys_readv(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt) noexcept {
    return vectored_read_common(raw_fd, user_iov, raw_iovcnt, false, 0, 0U, false);
}

int64_t sys_writev(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt) noexcept {
    return vectored_write_common(raw_fd, user_iov, raw_iovcnt, false, 0, 0U, false);
}

int64_t sys_pread64(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count,
                    int64_t offset) noexcept {
    if (offset < 0) {
        return ERR_EINVAL;
    }
    if (raw_count > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    Kernel::Core::KernelHandle* const handle = get_proc_handle(proc, raw_fd);
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    return read_handle_common(handle, proc->address_space().root_paddr(), user_buf,
                              static_cast<size_t>(raw_count), true, static_cast<uint64_t>(offset));
}

int64_t sys_pwrite64(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count,
                     int64_t offset) noexcept {
    if (offset < 0) {
        return ERR_EINVAL;
    }
    if (raw_count > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    Kernel::Core::KernelHandle* const handle = get_proc_handle(proc, raw_fd);
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    return write_handle_common(handle, proc->address_space().root_paddr(), user_buf,
                               static_cast<size_t>(raw_count), true, static_cast<uint64_t>(offset));
}

int64_t sys_preadv(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                   int64_t offset) noexcept {
    return vectored_read_common(raw_fd, user_iov, raw_iovcnt, true, offset, 0U, false);
}

int64_t sys_pwritev(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                    int64_t offset) noexcept {
    return vectored_write_common(raw_fd, user_iov, raw_iovcnt, true, offset, 0U, false);
}

int64_t sys_preadv2(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt, int64_t offset,
                    uint32_t flags) noexcept {
    return vectored_read_common(raw_fd, user_iov, raw_iovcnt, true, offset, flags, true);
}

int64_t sys_pwritev2(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt, int64_t offset,
                     uint32_t flags) noexcept {
    return vectored_write_common(raw_fd, user_iov, raw_iovcnt, true, offset, flags, true);
}

int64_t sys_ppoll(uintptr_t user_fds, uint64_t nfds, uintptr_t user_tmo, uintptr_t user_sigmask,
                  uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (nfds > proc->rlim_nofile().rlim_cur) {
        return ERR_EINVAL;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    const auto count = static_cast<size_t>(nfds);

    linux_pollfd stack_fds[POLL_STACK_THRESHOLD]{};
    linux_pollfd* heap_fds = nullptr;
    linux_pollfd* kfdfs = stack_fds;

    struct PollHeapGuard {
        linux_pollfd* ptr{nullptr};
        explicit PollHeapGuard(linux_pollfd* heap_ptr) noexcept : ptr(heap_ptr) {}
        PollHeapGuard(const PollHeapGuard&) = delete;
        PollHeapGuard& operator=(const PollHeapGuard&) = delete;
        PollHeapGuard(PollHeapGuard&&) = delete;
        PollHeapGuard& operator=(PollHeapGuard&&) = delete;
        ~PollHeapGuard() noexcept { delete[] ptr; }
    };

    if (count > POLL_STACK_THRESHOLD) {
        heap_fds = new (std::nothrow) linux_pollfd[count]{};
        if (heap_fds == nullptr) {
            return ERR_ENOMEM;
        }
        kfdfs = heap_fds;
    }
    const PollHeapGuard heap_guard{heap_fds};

    if (count > 0U) {
        if (user_fds == 0U) {
            return ERR_EFAULT;
        }
        if (Kernel::MM::copy_from_user(root_paddr, kfdfs, user_fds, count * sizeof(linux_pollfd)) <
            0) {
            return ERR_EFAULT;
        }
    }

    bool has_timeout = false;
    bool zero_timeout = false;
    uint64_t deadline_ticks = 0ULL;
    if (user_tmo != 0U) {
        linux_timespec raw_tmo{};
        if (Kernel::MM::copy_from_user(root_paddr, &raw_tmo, user_tmo, sizeof(raw_tmo)) < 0) {
            return ERR_EFAULT;
        }
        Kernel::Time::Duration tmo_duration{};
        if (!Kernel::Time::Duration::from_linux_timespec(raw_tmo, tmo_duration)) {
            return ERR_EINVAL;
        }
        has_timeout = true;
        if (tmo_duration.is_zero()) {
            zero_timeout = true;
        } else {
            const uint64_t freq = HAL::Platform::timer_frequency_hz();
            deadline_ticks =
                HAL::Platform::timer_counter_ticks() + tmo_duration.to_timer_ticks(freq);
        }
    }

    bool swapped_mask = false;
    uint64_t saved_mask = 0ULL;
    if (user_sigmask != 0U) {
        if (sigsetsize != sizeof(uint64_t)) {
            return ERR_EINVAL;
        }
        uint64_t new_mask = 0ULL;
        if (Kernel::MM::copy_from_user(root_paddr, &new_mask, user_sigmask, sizeof(new_mask)) < 0) {
            return ERR_EFAULT;
        }
        saved_mask = proc->signals().swap_temp_mask(new_mask);
        swapped_mask = true;
    }

    auto restore_mask_normal = [&]() {
        if (swapped_mask) {
            proc->signals().set_blocked(saved_mask);
        }
    };

    auto restore_mask_eintr = [&]() {
        if (swapped_mask) {
            proc->signals().preserve_saved_mask_for_eintr(saved_mask);
        }
    };

    while (true) {
        int64_t ready_count = 0;
        for (size_t i = 0U; i < count; ++i) {
            kfdfs[i].revents = poll_fd_revents(*proc, kfdfs[i].fd, kfdfs[i].events);
            if (kfdfs[i].revents != 0) {
                ready_count++;
            }
        }

        if (ready_count > 0 || zero_timeout ||
            (has_timeout && HAL::Platform::timer_counter_ticks() >= deadline_ticks)) {
            if (count > 0U) {
                if (Kernel::MM::copy_to_user(root_paddr, user_fds, kfdfs,
                                             count * sizeof(linux_pollfd)) < 0) {
                    restore_mask_normal();
                    return ERR_EFAULT;
                }
            }
            restore_mask_normal();
            return ready_count;
        }

        if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
            restore_mask_eintr();
            return ERR_EINTR;
        }

        wait_for_event_or_tick();
    }
}

int64_t sys_pselect6(int32_t nfds, uintptr_t user_rfds, uintptr_t user_wfds, uintptr_t user_efds,
                     uintptr_t user_tmo, uintptr_t user_sigpack) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (nfds < 0 || static_cast<size_t>(nfds) > MAX_FDSET_FDS) {
        return ERR_EINVAL;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    const auto u_nfds = static_cast<size_t>(nfds);
    const size_t nwords = (u_nfds + 63U) / 64U;
    const size_t set_bytes = nwords * sizeof(uint64_t);

    uint64_t rfds[MAX_FDSET_WORDS]{};
    uint64_t wfds[MAX_FDSET_WORDS]{};
    uint64_t efds[MAX_FDSET_WORDS]{};

    if (set_bytes > 0U) {
        if (user_rfds != 0U &&
            Kernel::MM::copy_from_user(root_paddr, rfds, user_rfds, set_bytes) < 0) {
            return ERR_EFAULT;
        }
        if (user_wfds != 0U &&
            Kernel::MM::copy_from_user(root_paddr, wfds, user_wfds, set_bytes) < 0) {
            return ERR_EFAULT;
        }
        if (user_efds != 0U &&
            Kernel::MM::copy_from_user(root_paddr, efds, user_efds, set_bytes) < 0) {
            return ERR_EFAULT;
        }
    }

    for (size_t fd = 0U; fd < u_nfds; ++fd) {
        const size_t word = fd / 64U;
        const uint64_t bit = 1ULL << (fd % 64U);
        const bool want_any = ((rfds[word] & bit) != 0ULL) || ((wfds[word] & bit) != 0ULL) ||
                              ((efds[word] & bit) != 0ULL);
        if (want_any) {
            const auto* const desc = proc->fds().at(fd);
            if (desc == nullptr || !desc->is_open()) {
                return ERR_EBADF;
            }
        }
    }

    bool has_timeout = false;
    bool zero_timeout = false;
    uint64_t deadline_ticks = 0ULL;
    if (user_tmo != 0U) {
        linux_timespec raw_tmo{};
        if (Kernel::MM::copy_from_user(root_paddr, &raw_tmo, user_tmo, sizeof(raw_tmo)) < 0) {
            return ERR_EFAULT;
        }
        Kernel::Time::Duration tmo_duration{};
        if (!Kernel::Time::Duration::from_linux_timespec(raw_tmo, tmo_duration)) {
            return ERR_EINVAL;
        }
        has_timeout = true;
        if (tmo_duration.is_zero()) {
            zero_timeout = true;
        } else {
            const uint64_t freq = HAL::Platform::timer_frequency_hz();
            deadline_ticks =
                HAL::Platform::timer_counter_ticks() + tmo_duration.to_timer_ticks(freq);
        }
    }

    bool swapped_mask = false;
    uint64_t saved_mask = 0ULL;
    if (user_sigpack != 0U) {
        linux_sigset_argpack pack{};
        if (Kernel::MM::copy_from_user(root_paddr, &pack, user_sigpack, sizeof(pack)) < 0) {
            return ERR_EFAULT;
        }
        if (pack.ss != 0ULL) {
            if (pack.ss_len != sizeof(uint64_t)) {
                return ERR_EINVAL;
            }
            uint64_t new_mask = 0ULL;
            if (Kernel::MM::copy_from_user(root_paddr, &new_mask, static_cast<uintptr_t>(pack.ss),
                                           sizeof(new_mask)) < 0) {
                return ERR_EFAULT;
            }
            saved_mask = proc->signals().swap_temp_mask(new_mask);
            swapped_mask = true;
        }
    }

    auto restore_mask_normal = [&]() {
        if (swapped_mask) {
            proc->signals().set_blocked(saved_mask);
        }
    };

    auto restore_mask_eintr = [&]() {
        if (swapped_mask) {
            proc->signals().preserve_saved_mask_for_eintr(saved_mask);
        }
    };

    constexpr auto READ_REQ =
        static_cast<int16_t>(static_cast<uint32_t>(POLLIN) | static_cast<uint32_t>(POLLRDNORM));
    constexpr auto READ_READY =
        static_cast<uint16_t>(static_cast<uint32_t>(POLLIN) | static_cast<uint32_t>(POLLRDNORM) |
                              static_cast<uint32_t>(POLLHUP) | static_cast<uint32_t>(POLLERR));
    constexpr auto WRITE_REQ =
        static_cast<int16_t>(static_cast<uint32_t>(POLLOUT) | static_cast<uint32_t>(POLLWRNORM));
    constexpr auto WRITE_READY =
        static_cast<uint16_t>(static_cast<uint32_t>(POLLOUT) | static_cast<uint32_t>(POLLWRNORM) |
                              static_cast<uint32_t>(POLLERR));
    constexpr auto ERR_READY = static_cast<uint16_t>(POLLERR);

    while (true) {
        uint64_t out_rfds[MAX_FDSET_WORDS]{};
        uint64_t out_wfds[MAX_FDSET_WORDS]{};
        uint64_t out_efds[MAX_FDSET_WORDS]{};
        int64_t ready_bits = 0;

        for (size_t fd = 0U; fd < u_nfds; ++fd) {
            const size_t word = fd / 64U;
            const uint64_t bit = 1ULL << (fd % 64U);

            if ((rfds[word] & bit) != 0ULL) {
                const auto rev = static_cast<uint16_t>(
                    poll_fd_revents(*proc, static_cast<int32_t>(fd), READ_REQ));
                if ((rev & READ_READY) != 0U) {
                    out_rfds[word] |= bit;
                    ready_bits++;
                }
            }
            if ((wfds[word] & bit) != 0ULL) {
                const auto rev = static_cast<uint16_t>(
                    poll_fd_revents(*proc, static_cast<int32_t>(fd), WRITE_REQ));
                if ((rev & WRITE_READY) != 0U) {
                    out_wfds[word] |= bit;
                    ready_bits++;
                }
            }
            if ((efds[word] & bit) != 0ULL) {
                const auto rev =
                    static_cast<uint16_t>(poll_fd_revents(*proc, static_cast<int32_t>(fd), 0));
                if ((rev & ERR_READY) != 0U) {
                    out_efds[word] |= bit;
                    ready_bits++;
                }
            }
        }

        if (ready_bits > 0 || zero_timeout ||
            (has_timeout && HAL::Platform::timer_counter_ticks() >= deadline_ticks)) {
            if (set_bytes > 0U) {
                if (user_rfds != 0U &&
                    Kernel::MM::copy_to_user(root_paddr, user_rfds, out_rfds, set_bytes) < 0) {
                    restore_mask_normal();
                    return ERR_EFAULT;
                }
                if (user_wfds != 0U &&
                    Kernel::MM::copy_to_user(root_paddr, user_wfds, out_wfds, set_bytes) < 0) {
                    restore_mask_normal();
                    return ERR_EFAULT;
                }
                if (user_efds != 0U &&
                    Kernel::MM::copy_to_user(root_paddr, user_efds, out_efds, set_bytes) < 0) {
                    restore_mask_normal();
                    return ERR_EFAULT;
                }
            }
            restore_mask_normal();
            return ready_bits;
        }

        if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
            restore_mask_eintr();
            return ERR_EINTR;
        }

        wait_for_event_or_tick();
    }
}

} // namespace Kernel::Syscalls
