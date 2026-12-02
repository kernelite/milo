// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "net/af_unix.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <cstring>
#include <new>

namespace Kernel::Syscalls {

namespace {

constexpr uint32_t kSockNonblock = 0x800U;
constexpr uint32_t kSockCloexec = 0x80000U;
constexpr uint32_t kAllowedSocketCreateFlags = kSockNonblock | kSockCloexec;

constexpr int32_t kSolSocket = 1;
constexpr int32_t kSoError = 4;
constexpr int32_t kSoType = 3;
constexpr int32_t kSoRcvBuf = 8;
constexpr int32_t kSoSndBuf = 7;

int64_t lookup_socket(Kernel::Process::Process& proc, uint64_t raw_fd,
                      Kernel::Net::UnixSocket*& out_sock, uint32_t* out_file_flags = nullptr,
                      uint32_t* out_fd_flags = nullptr) noexcept {
    out_sock = nullptr;
    const auto fd_idx = static_cast<size_t>(raw_fd);
    const auto* const desc = proc.fds().at(fd_idx);
    if (desc == nullptr || !desc->is_open() || desc->file() == nullptr) {
        return ERR_EBADF;
    }

    Kernel::FS::File* const file = desc->file();
    if (file->get_f_ops() != &Kernel::Net::unix_socket_file_ops() ||
        file->get_private_data() == nullptr) {
        return ERR_ENOTSOCK;
    }

    out_sock = static_cast<Kernel::Net::UnixSocket*>(file->get_private_data());
    if (out_file_flags != nullptr) {
        *out_file_flags = file->get_flags();
    }
    if (out_fd_flags != nullptr) {
        *out_fd_flags = desc->flags();
    }
    return 0;
}

int64_t resolve_caller_cwd_dentry(Kernel::Process::Process& proc,
                                  Kernel::FS::Dentry*& out_cwd) noexcept {
    out_cwd = nullptr;
    if (proc.cwd()[0] == '\0') {
        return 0;
    }
    const int32_t rc =
        Kernel::FS::vfs_namei(Kernel::FS::StringView(proc.cwd()), nullptr, &out_cwd, true);
    if (rc != Kernel::FS::kOk) {
        out_cwd = nullptr;
    }
    return 0;
}

int64_t marshal_sockaddr_un_from_user(uintptr_t root_paddr, uintptr_t user_addr,
                                      uint64_t raw_addrlen, linux_sockaddr_un& out_sun) noexcept {
    if (user_addr == 0U) {
        return ERR_EFAULT;
    }
    if (raw_addrlen < sizeof(linux_sa_family_t)) {
        return ERR_EINVAL;
    }

    const size_t copy_len = (raw_addrlen < sizeof(linux_sockaddr_un))
                                ? static_cast<size_t>(raw_addrlen)
                                : sizeof(linux_sockaddr_un);

    std::memset(&out_sun, 0, sizeof(out_sun));
    if (Kernel::MM::copy_from_user(root_paddr, &out_sun, user_addr, copy_len) < 0) {
        return ERR_EFAULT;
    }
    out_sun.sun_path[sizeof(out_sun.sun_path) - 1U] = '\0';
    return 0;
}

int64_t write_sockaddr_un_to_user(uintptr_t root_paddr, uintptr_t user_addr,
                                  uintptr_t user_addrlen_ptr,
                                  const linux_sockaddr_un& src_sun) noexcept {
    if (user_addrlen_ptr == 0U) {
        return ERR_EFAULT;
    }

    linux_socklen_t caller_len = 0U;
    if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_addrlen_ptr, sizeof(caller_len)) <
        0) {
        return ERR_EFAULT;
    }

    size_t path_len = 0U;
    while (path_len < sizeof(src_sun.sun_path) && src_sun.sun_path[path_len] != '\0') {
        ++path_len;
    }
    const linux_socklen_t full_len =
        static_cast<linux_socklen_t>(sizeof(linux_sa_family_t) + path_len + 1U);

    if (user_addr != 0U && caller_len > 0U) {
        const size_t copy_len = (static_cast<size_t>(caller_len) < sizeof(src_sun))
                                    ? static_cast<size_t>(caller_len)
                                    : sizeof(src_sun);
        if (Kernel::MM::copy_to_user(root_paddr, user_addr, &src_sun, copy_len) < 0) {
            return ERR_EFAULT;
        }
    }

    if (Kernel::MM::copy_to_user(root_paddr, user_addrlen_ptr, &full_len, sizeof(full_len)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sum_and_validate_iov(uintptr_t root_paddr, uintptr_t user_iov, size_t iovcnt,
                             bool write_perm, size_t& out_total_bytes) noexcept {
    out_total_bytes = 0U;
    if (iovcnt == 0U) {
        return 0;
    }
    if (iovcnt > UIO_MAXIOV) {
        return ERR_EINVAL;
    }
    if (user_iov == 0U) {
        return ERR_EFAULT;
    }
    if (!validate_user_read_range(root_paddr, user_iov, iovcnt * sizeof(linux_iovec))) {
        return ERR_EFAULT;
    }

    uint64_t total = 0ULL;
    for (size_t idx = 0U; idx < iovcnt; ++idx) {
        linux_iovec entry{};
        const uintptr_t elem_addr = user_iov + (idx * sizeof(linux_iovec));
        if (Kernel::MM::copy_from_user(root_paddr, &entry, elem_addr, sizeof(entry)) < 0) {
            return ERR_EFAULT;
        }
        if (entry.iov_len == 0ULL) {
            continue;
        }
        if (entry.iov_len > Kernel::MM::user_addr_space_limit() ||
            total > (static_cast<uint64_t>(SIZE_MAX) - entry.iov_len)) {
            return ERR_EINVAL;
        }
        const auto seg_len = static_cast<size_t>(entry.iov_len);
        const auto seg_base = static_cast<uintptr_t>(entry.iov_base);
        const bool ok = write_perm ? validate_user_write_range(root_paddr, seg_base, seg_len)
                                   : validate_user_read_range(root_paddr, seg_base, seg_len);
        if (!ok) {
            return ERR_EFAULT;
        }
        total += entry.iov_len;
    }

    out_total_bytes = static_cast<size_t>(total);
    return 0;
}

} // namespace

int64_t sys_socket(int32_t domain, int32_t raw_type, int32_t protocol) noexcept {
    (void)protocol;

    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    if (domain != Kernel::UAPI::AF_UNIX) {
        return ERR_EAFNOSUPPORT;
    }

    const uint32_t raw_u = static_cast<uint32_t>(raw_type);
    const uint32_t type_mask = static_cast<uint32_t>(Kernel::UAPI::SOCK_TYPE_MASK);
    const uint32_t extra_flags = raw_u & ~type_mask;
    if ((extra_flags & ~kAllowedSocketCreateFlags) != 0U) {
        return ERR_EINVAL;
    }

    const auto base_type = static_cast<int32_t>(raw_u & type_mask);
    if (base_type != Kernel::UAPI::SOCK_STREAM && base_type != Kernel::UAPI::SOCK_DGRAM) {
        return ERR_EPROTONOSUPPORT;
    }

    const int slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
    if (slot < 0) {
        return slot;
    }

    auto* const sock = new (std::nothrow) Kernel::Net::UnixSocket(domain, base_type);
    if (sock == nullptr) {
        return ERR_ENOMEM;
    }

    const uint32_t open_flags =
        Kernel::FS::kOpenReadWrite |
        (((extra_flags & kSockNonblock) != 0U) ? Kernel::FS::kOpenNonBlock : 0U);
    const uint32_t fd_flags =
        ((extra_flags & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    Kernel::FS::File* file = nullptr;
    const int32_t frc = Kernel::Net::UnixSocket::create_file(sock, open_flags, &file);
    sock->release();
    if (frc != Kernel::FS::kOk || file == nullptr) {
        return (frc != Kernel::FS::kOk) ? frc : ERR_ENOMEM;
    }

    if (!proc->fds().install(static_cast<size_t>(slot), file, fd_flags)) {
        (void)Kernel::FS::vfs_close(file);
        return ERR_ENOMEM;
    }

    return slot;
}

int64_t sys_socketpair(int32_t domain, int32_t raw_type, int32_t protocol,
                       uintptr_t user_sv) noexcept {
    (void)protocol;

    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_sv == 0U) {
        return ERR_EFAULT;
    }
    if (domain != Kernel::UAPI::AF_UNIX) {
        return ERR_EAFNOSUPPORT;
    }

    const uint32_t raw_u = static_cast<uint32_t>(raw_type);
    const uint32_t type_mask = static_cast<uint32_t>(Kernel::UAPI::SOCK_TYPE_MASK);
    const uint32_t extra_flags = raw_u & ~type_mask;
    if ((extra_flags & ~kAllowedSocketCreateFlags) != 0U) {
        return ERR_EINVAL;
    }

    const auto base_type = static_cast<int32_t>(raw_u & type_mask);
    if (base_type != Kernel::UAPI::SOCK_STREAM && base_type != Kernel::UAPI::SOCK_DGRAM) {
        return ERR_EPROTONOSUPPORT;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    if (!validate_user_write_range(root_paddr, user_sv, 2U * sizeof(int32_t))) {
        return ERR_EFAULT;
    }

    const int fd0 = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
    if (fd0 < 0) {
        return fd0;
    }
    const int fd1 =
        proc->fds().allocate(proc->rlim_nofile().rlim_cur, static_cast<size_t>(fd0) + 1U);
    if (fd1 < 0) {
        return fd1;
    }

    Kernel::Net::UnixSocket* sock_a = nullptr;
    Kernel::Net::UnixSocket* sock_b = nullptr;
    const int32_t sp_rc = Kernel::Net::UnixSocket::create_socketpair(base_type, sock_a, sock_b);
    if (sp_rc != Kernel::FS::kOk || sock_a == nullptr || sock_b == nullptr) {
        return (sp_rc != Kernel::FS::kOk) ? sp_rc : ERR_ENOMEM;
    }

    const uint32_t open_flags =
        Kernel::FS::kOpenReadWrite |
        (((extra_flags & kSockNonblock) != 0U) ? Kernel::FS::kOpenNonBlock : 0U);
    const uint32_t fd_flags =
        ((extra_flags & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    Kernel::FS::File* file_a = nullptr;
    Kernel::FS::File* file_b = nullptr;
    const int32_t fa_rc = Kernel::Net::UnixSocket::create_file(sock_a, open_flags, &file_a);
    const int32_t fb_rc = (fa_rc == Kernel::FS::kOk)
                              ? Kernel::Net::UnixSocket::create_file(sock_b, open_flags, &file_b)
                              : fa_rc;
    sock_a->release();
    sock_b->release();

    if (fa_rc != Kernel::FS::kOk || fb_rc != Kernel::FS::kOk || file_a == nullptr ||
        file_b == nullptr) {
        if (file_a != nullptr) {
            (void)Kernel::FS::vfs_close(file_a);
        }
        if (file_b != nullptr) {
            (void)Kernel::FS::vfs_close(file_b);
        }
        return ERR_ENOMEM;
    }

    (void)proc->fds().install(static_cast<size_t>(fd0), file_a, fd_flags);
    (void)proc->fds().install(static_cast<size_t>(fd1), file_b, fd_flags);

    const int32_t sv[2] = {fd0, fd1};
    if (Kernel::MM::copy_to_user(root_paddr, user_sv, sv, sizeof(sv)) < 0) {
        proc->fds().close(static_cast<size_t>(fd0));
        proc->fds().close(static_cast<size_t>(fd1));
        return ERR_EFAULT;
    }

    return 0;
}

int64_t sys_bind(uint64_t raw_fd, uintptr_t user_addr, uint64_t raw_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }

    linux_sockaddr_un sun{};
    const int64_t m_rc = marshal_sockaddr_un_from_user(proc->address_space().root_paddr(),
                                                       user_addr, raw_addrlen, sun);
    if (m_rc < 0) {
        return m_rc;
    }

    Kernel::FS::Dentry* cwd = nullptr;
    (void)resolve_caller_cwd_dentry(*proc, cwd);
    const int32_t b_rc = sock->bind(sun, cwd);
    if (cwd != nullptr) {
        cwd->release();
    }
    return b_rc;
}

int64_t sys_listen(uint64_t raw_fd, int32_t backlog) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }

    return sock->listen(backlog);
}

int64_t sys_accept4(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen,
                    int32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const uint32_t flags_u = static_cast<uint32_t>(flags);
    if ((flags_u & ~kAllowedSocketCreateFlags) != 0U) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* listener = nullptr;
    uint32_t listener_file_flags = 0U;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, listener, &listener_file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    if (user_addr != 0U) {
        if (user_addrlen == 0U) {
            return ERR_EFAULT;
        }
        linux_socklen_t addrlen = 0U;
        if (Kernel::MM::copy_from_user(root_paddr, &addrlen, user_addrlen, sizeof(addrlen)) < 0) {
            return ERR_EFAULT;
        }
        if (!validate_user_write_range(root_paddr, user_addr, static_cast<size_t>(addrlen))) {
            return ERR_EFAULT;
        }
    }

    const int new_slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
    if (new_slot < 0) {
        return new_slot;
    }

    const bool nonblock = ((flags_u & kSockNonblock) != 0U) ||
                          ((listener_file_flags & Kernel::FS::kOpenNonBlock) != 0U);

    Kernel::Net::UnixSocket* accepted_sock = nullptr;
    const int32_t acc_rc = listener->accept(accepted_sock, nonblock);
    if (acc_rc != Kernel::FS::kOk || accepted_sock == nullptr) {
        return (acc_rc != Kernel::FS::kOk) ? acc_rc : ERR_EAGAIN;
    }

    if (user_addr != 0U && user_addrlen != 0U) {
        const int64_t w_rc = write_sockaddr_un_to_user(root_paddr, user_addr, user_addrlen,
                                                       accepted_sock->peer_addr());
        if (w_rc < 0) {
            accepted_sock->close_endpoint();
            accepted_sock->release();
            return w_rc;
        }
    }

    const uint32_t open_flags =
        Kernel::FS::kOpenReadWrite |
        (((flags_u & kSockNonblock) != 0U) ? Kernel::FS::kOpenNonBlock : 0U);
    const uint32_t fd_flags =
        ((flags_u & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    Kernel::FS::File* new_file = nullptr;
    const int32_t f_rc = Kernel::Net::UnixSocket::create_file(accepted_sock, open_flags, &new_file);
    accepted_sock->release();
    if (f_rc != Kernel::FS::kOk || new_file == nullptr) {
        return (f_rc != Kernel::FS::kOk) ? f_rc : ERR_ENOMEM;
    }

    if (!proc->fds().install(static_cast<size_t>(new_slot), new_file, fd_flags)) {
        (void)Kernel::FS::vfs_close(new_file);
        return ERR_ENOMEM;
    }

    return new_slot;
}

int64_t sys_accept(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen) noexcept {
    return sys_accept4(raw_fd, user_addr, user_addrlen, 0);
}

int64_t sys_connect(uint64_t raw_fd, uintptr_t user_addr, uint64_t raw_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock, &file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    linux_sockaddr_un sun{};
    const int64_t m_rc = marshal_sockaddr_un_from_user(proc->address_space().root_paddr(),
                                                       user_addr, raw_addrlen, sun);
    if (m_rc < 0) {
        return m_rc;
    }

    Kernel::FS::Dentry* cwd = nullptr;
    (void)resolve_caller_cwd_dentry(*proc, cwd);
    const bool nonblock = (file_flags & Kernel::FS::kOpenNonBlock) != 0U;
    const int32_t c_rc = sock->connect(sun, nonblock, cwd);
    if (cwd != nullptr) {
        cwd->release();
    }
    return c_rc;
}

int64_t sys_getsockname(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }

    return write_sockaddr_un_to_user(proc->address_space().root_paddr(), user_addr, user_addrlen,
                                     sock->bound_addr());
}

int64_t sys_getpeername(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (sock->state() != Kernel::Net::UnixSocketState::Connected) {
        return ERR_ENOTCONN;
    }

    return write_sockaddr_un_to_user(proc->address_space().root_paddr(), user_addr, user_addrlen,
                                     sock->peer_addr());
}

int64_t sys_sendto(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_len, int32_t flags,
                   uintptr_t user_dest_addr, uint64_t raw_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (raw_len > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock, &file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    const auto len = static_cast<size_t>(raw_len);
    const uintptr_t root_paddr = proc->address_space().root_paddr();
    if (len > 0U && !validate_user_read_range(root_paddr, user_buf, len)) {
        return ERR_EFAULT;
    }

    linux_sockaddr_un dest_sun{};
    const bool has_dest = (user_dest_addr != 0U) || (raw_addrlen != 0ULL);
    if (has_dest) {
        const int64_t m_rc =
            marshal_sockaddr_un_from_user(root_paddr, user_dest_addr, raw_addrlen, dest_sun);
        if (m_rc < 0) {
            return m_rc;
        }
    }

    const uint32_t flags_u = static_cast<uint32_t>(flags);
    const bool nonblock = ((flags_u & static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT)) != 0U) ||
                          ((file_flags & Kernel::FS::kOpenNonBlock) != 0U);
    const bool nosignal = (flags_u & static_cast<uint32_t>(Kernel::UAPI::MSG_NOSIGNAL)) != 0U;

    uint8_t kbuf[Kernel::Net::kUnixMaxDgramPayload]{};
    size_t total_sent = 0U;
    Kernel::FS::Dentry* cwd = nullptr;
    (void)resolve_caller_cwd_dentry(*proc, cwd);

    while (total_sent < len) {
        const size_t rem = len - total_sent;
        const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
        if (Kernel::MM::copy_from_user(root_paddr, kbuf, user_buf + total_sent, chunk) < 0) {
            if (cwd != nullptr) {
                cwd->release();
            }
            return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
        }

        const int64_t sent = (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM)
                                 ? sock->dgram_sendto(kbuf, chunk, has_dest ? &dest_sun : nullptr,
                                                      has_dest, nonblock, nosignal, cwd)
                                 : sock->stream_write(kbuf, chunk, nonblock, nosignal);

        if (sent < 0) {
            if (cwd != nullptr) {
                cwd->release();
            }
            return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : sent;
        }

        total_sent += static_cast<size_t>(sent);
        if (static_cast<size_t>(sent) < chunk) {
            break;
        }
    }

    if (len == 0U) {
        const int64_t zero_rc =
            (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM)
                ? sock->dgram_sendto(nullptr, 0U, has_dest ? &dest_sun : nullptr, has_dest,
                                     nonblock, nosignal, cwd)
                : sock->stream_write(nullptr, 0U, nonblock, nosignal);
        if (cwd != nullptr) {
            cwd->release();
        }
        return zero_rc;
    }

    if (cwd != nullptr) {
        cwd->release();
    }
    return static_cast<int64_t>(total_sent);
}

int64_t sys_recvfrom(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_len, int32_t flags,
                     uintptr_t user_src_addr, uintptr_t user_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (raw_len > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock, &file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    const auto len = static_cast<size_t>(raw_len);
    const uintptr_t root_paddr = proc->address_space().root_paddr();
    if (len > 0U && !validate_user_write_range(root_paddr, user_buf, len)) {
        return ERR_EFAULT;
    }

    linux_socklen_t caller_addrlen = 0U;
    if (user_src_addr != 0U) {
        if (user_addrlen == 0U) {
            return ERR_EFAULT;
        }
        if (Kernel::MM::copy_from_user(root_paddr, &caller_addrlen, user_addrlen,
                                       sizeof(caller_addrlen)) < 0) {
            return ERR_EFAULT;
        }
    }

    const bool nonblock = ((static_cast<uint32_t>(flags) &
                            static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT)) != 0U) ||
                          ((file_flags & Kernel::FS::kOpenNonBlock) != 0U);

    if (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        uint8_t kbuf[Kernel::Net::kUnixMaxDgramPayload]{};
        linux_sockaddr_un src_sun{};
        const int64_t recvd = sock->dgram_recvfrom(kbuf, (len < sizeof(kbuf)) ? len : sizeof(kbuf),
                                                   &src_sun, nonblock);
        if (recvd < 0) {
            return recvd;
        }
        if (recvd > 0 &&
            Kernel::MM::copy_to_user(root_paddr, user_buf, kbuf, static_cast<size_t>(recvd)) < 0) {
            return ERR_EFAULT;
        }
        if (user_src_addr != 0U && user_addrlen != 0U) {
            const int64_t w_rc =
                write_sockaddr_un_to_user(root_paddr, user_src_addr, user_addrlen, src_sun);
            if (w_rc < 0) {
                return w_rc;
            }
        }
        return recvd;
    }

    uint8_t kbuf[Kernel::Net::kUnixMaxDgramPayload]{};
    size_t total_read = 0U;
    while (total_read < len) {
        const size_t rem = len - total_read;
        const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
        const int64_t nread = sock->stream_read(kbuf, chunk, nonblock);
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

    if (user_src_addr != 0U && user_addrlen != 0U) {
        const int64_t w_rc =
            write_sockaddr_un_to_user(root_paddr, user_src_addr, user_addrlen, sock->peer_addr());
        if (w_rc < 0) {
            return w_rc;
        }
    }

    return static_cast<int64_t>(total_read);
}

int64_t sys_setsockopt(uint64_t raw_fd, int32_t level, int32_t optname, uintptr_t user_optval,
                       uint64_t raw_optlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }
    (void)sock;

    if (level != kSolSocket) {
        return ERR_ENOPROTOOPT;
    }

    if (raw_optlen < sizeof(int32_t)) {
        return ERR_EINVAL;
    }
    if (user_optval == 0U) {
        return ERR_EFAULT;
    }

    int32_t val = 0;
    if (Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &val, user_optval,
                                   sizeof(val)) < 0) {
        return ERR_EFAULT;
    }

    switch (optname) {
    case kSoRcvBuf:
    case kSoSndBuf:
        if (val <= 0) {
            return ERR_EINVAL;
        }
        return 0;
    default:
        return ERR_ENOPROTOOPT;
    }
}

int64_t sys_getsockopt(uint64_t raw_fd, int32_t level, int32_t optname, uintptr_t user_optval,
                       uintptr_t user_optlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }

    if (level != kSolSocket) {
        return ERR_ENOPROTOOPT;
    }
    if (user_optval == 0U || user_optlen == 0U) {
        return ERR_EFAULT;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    linux_socklen_t optlen = 0U;
    if (Kernel::MM::copy_from_user(root_paddr, &optlen, user_optlen, sizeof(optlen)) < 0) {
        return ERR_EFAULT;
    }
    if (optlen < sizeof(int32_t)) {
        return ERR_EINVAL;
    }

    int32_t out_val = 0;
    switch (optname) {
    case kSoError:
        out_val = 0;
        break;
    case kSoType:
        out_val = sock->sock_type();
        break;
    case kSoRcvBuf:
    case kSoSndBuf:
        out_val = static_cast<int32_t>(Kernel::Net::kUnixStreamBufSize);
        break;
    default:
        return ERR_ENOPROTOOPT;
    }

    if (Kernel::MM::copy_to_user(root_paddr, user_optval, &out_val, sizeof(out_val)) < 0) {
        return ERR_EFAULT;
    }
    const linux_socklen_t out_len = sizeof(int32_t);
    if (Kernel::MM::copy_to_user(root_paddr, user_optlen, &out_len, sizeof(out_len)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_shutdown(uint64_t raw_fd, int32_t how) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock);
    if (s_rc < 0) {
        return s_rc;
    }

    return sock->shutdown_rw(how);
}

int64_t sys_sendmsg(uint64_t raw_fd, uintptr_t user_msg, int32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_msg == 0U) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock, &file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    linux_msghdr msg{};
    if (Kernel::MM::copy_from_user(root_paddr, &msg, user_msg, sizeof(msg)) < 0) {
        return ERR_EFAULT;
    }

    size_t total_iov_bytes = 0U;
    const auto iov_addr = reinterpret_cast<uintptr_t>(msg.msg_iov);
    const int64_t iov_rc =
        sum_and_validate_iov(root_paddr, iov_addr, msg.msg_iovlen, false, total_iov_bytes);
    if (iov_rc < 0) {
        return iov_rc;
    }

    linux_sockaddr_un dest_sun{};
    const auto name_addr = reinterpret_cast<uintptr_t>(msg.msg_name);
    const bool has_dest = (name_addr != 0U) || (msg.msg_namelen != 0U);
    if (has_dest) {
        const int64_t m_rc =
            marshal_sockaddr_un_from_user(root_paddr, name_addr, msg.msg_namelen, dest_sun);
        if (m_rc < 0) {
            return m_rc;
        }
    }

    const uint32_t combined_flags =
        static_cast<uint32_t>(flags) | static_cast<uint32_t>(msg.msg_flags);
    const bool nonblock =
        ((combined_flags & static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT)) != 0U) ||
        ((file_flags & Kernel::FS::kOpenNonBlock) != 0U);
    const bool nosignal =
        (combined_flags & static_cast<uint32_t>(Kernel::UAPI::MSG_NOSIGNAL)) != 0U;

    Kernel::FS::Dentry* cwd = nullptr;
    (void)resolve_caller_cwd_dentry(*proc, cwd);

    uint8_t kbuf[Kernel::Net::kUnixMaxDgramPayload]{};
    size_t total_sent = 0U;

    for (size_t idx = 0U; idx < msg.msg_iovlen; ++idx) {
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                       sizeof(iov)) < 0) {
            if (cwd != nullptr) {
                cwd->release();
            }
            return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
        }
        const auto seg_len = static_cast<size_t>(iov.iov_len);
        const auto seg_base = static_cast<uintptr_t>(iov.iov_base);
        size_t seg_off = 0U;

        while (seg_off < seg_len) {
            const size_t rem = seg_len - seg_off;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            if (Kernel::MM::copy_from_user(root_paddr, kbuf, seg_base + seg_off, chunk) < 0) {
                if (cwd != nullptr) {
                    cwd->release();
                }
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
            }

            const int64_t sent =
                (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM)
                    ? sock->dgram_sendto(kbuf, chunk, has_dest ? &dest_sun : nullptr, has_dest,
                                         nonblock, nosignal, cwd)
                    : sock->stream_write(kbuf, chunk, nonblock, nosignal);
            if (sent < 0) {
                if (cwd != nullptr) {
                    cwd->release();
                }
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : sent;
            }

            seg_off += static_cast<size_t>(sent);
            total_sent += static_cast<size_t>(sent);
            if (static_cast<size_t>(sent) < chunk) {
                if (cwd != nullptr) {
                    cwd->release();
                }
                return static_cast<int64_t>(total_sent);
            }
        }
    }

    if (total_iov_bytes == 0U && sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        const int64_t z_rc = sock->dgram_sendto(nullptr, 0U, has_dest ? &dest_sun : nullptr,
                                                has_dest, nonblock, nosignal, cwd);
        if (cwd != nullptr) {
            cwd->release();
        }
        return z_rc;
    }

    if (cwd != nullptr) {
        cwd->release();
    }
    return static_cast<int64_t>(total_sent);
}

int64_t sys_recvmsg(uint64_t raw_fd, uintptr_t user_msg, int32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_msg == 0U) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc = lookup_socket(*proc, raw_fd, sock, &file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    linux_msghdr msg{};
    if (Kernel::MM::copy_from_user(root_paddr, &msg, user_msg, sizeof(msg)) < 0) {
        return ERR_EFAULT;
    }

    size_t total_iov_bytes = 0U;
    const auto iov_addr = reinterpret_cast<uintptr_t>(msg.msg_iov);
    const int64_t iov_rc =
        sum_and_validate_iov(root_paddr, iov_addr, msg.msg_iovlen, true, total_iov_bytes);
    if (iov_rc < 0) {
        return iov_rc;
    }

    const auto name_addr = reinterpret_cast<uintptr_t>(msg.msg_name);
    if (name_addr != 0U && msg.msg_namelen > 0U &&
        !validate_user_write_range(root_paddr, name_addr, static_cast<size_t>(msg.msg_namelen))) {
        return ERR_EFAULT;
    }

    const uint32_t combined_flags =
        static_cast<uint32_t>(flags) | static_cast<uint32_t>(msg.msg_flags);
    const bool nonblock =
        ((combined_flags & static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT)) != 0U) ||
        ((file_flags & Kernel::FS::kOpenNonBlock) != 0U);

    uint8_t kbuf[Kernel::Net::kUnixMaxDgramPayload]{};
    linux_sockaddr_un src_sun{};

    if (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        const size_t cap = (total_iov_bytes < sizeof(kbuf)) ? total_iov_bytes : sizeof(kbuf);
        const int64_t recvd = sock->dgram_recvfrom(kbuf, cap, &src_sun, nonblock);
        if (recvd < 0) {
            return recvd;
        }

        size_t copied_total = 0U;
        const auto u_recvd = static_cast<size_t>(recvd);
        for (size_t idx = 0U; idx < msg.msg_iovlen && copied_total < u_recvd; ++idx) {
            linux_iovec iov{};
            if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                           sizeof(iov)) < 0) {
                return ERR_EFAULT;
            }
            const auto seg_len = static_cast<size_t>(iov.iov_len);
            const size_t avail = u_recvd - copied_total;
            const size_t to_copy = (seg_len < avail) ? seg_len : avail;
            if (to_copy > 0U &&
                Kernel::MM::copy_to_user(root_paddr, static_cast<uintptr_t>(iov.iov_base),
                                         kbuf + copied_total, to_copy) < 0) {
                return ERR_EFAULT;
            }
            copied_total += to_copy;
        }

        if (name_addr != 0U && msg.msg_namelen > 0U) {
            const size_t copy_n = (static_cast<size_t>(msg.msg_namelen) < sizeof(src_sun))
                                      ? static_cast<size_t>(msg.msg_namelen)
                                      : sizeof(src_sun);
            if (Kernel::MM::copy_to_user(root_paddr, name_addr, &src_sun, copy_n) < 0) {
                return ERR_EFAULT;
            }
            size_t path_len = 0U;
            while (path_len < sizeof(src_sun.sun_path) && src_sun.sun_path[path_len] != '\0') {
                ++path_len;
            }
            msg.msg_namelen =
                static_cast<linux_socklen_t>(sizeof(linux_sa_family_t) + path_len + 1U);
            if (Kernel::MM::copy_to_user(root_paddr, user_msg, &msg, sizeof(msg)) < 0) {
                return ERR_EFAULT;
            }
        }

        return static_cast<int64_t>(copied_total);
    }

    size_t total_read = 0U;
    for (size_t idx = 0U; idx < msg.msg_iovlen; ++idx) {
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                       sizeof(iov)) < 0) {
            return (total_read > 0U) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
        }
        const auto seg_len = static_cast<size_t>(iov.iov_len);
        const auto seg_base = static_cast<uintptr_t>(iov.iov_base);
        size_t seg_off = 0U;
        bool hit_eof_or_short = false;

        while (seg_off < seg_len) {
            const size_t rem = seg_len - seg_off;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            const int64_t nread = sock->stream_read(kbuf, chunk, nonblock);
            if (nread < 0) {
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : nread;
            }
            if (nread == 0) {
                hit_eof_or_short = true;
                break;
            }
            if (Kernel::MM::copy_to_user(root_paddr, seg_base + seg_off, kbuf,
                                         static_cast<size_t>(nread)) < 0) {
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
            }
            seg_off += static_cast<size_t>(nread);
            total_read += static_cast<size_t>(nread);
            if (static_cast<size_t>(nread) < chunk) {
                hit_eof_or_short = true;
                break;
            }
        }

        if (hit_eof_or_short) {
            break;
        }
    }

    if (name_addr != 0U && msg.msg_namelen > 0U) {
        const linux_sockaddr_un& paddr = sock->peer_addr();
        const size_t copy_n = (static_cast<size_t>(msg.msg_namelen) < sizeof(paddr))
                                  ? static_cast<size_t>(msg.msg_namelen)
                                  : sizeof(paddr);
        if (Kernel::MM::copy_to_user(root_paddr, name_addr, &paddr, copy_n) < 0) {
            return ERR_EFAULT;
        }
        size_t path_len = 0U;
        while (path_len < sizeof(paddr.sun_path) && paddr.sun_path[path_len] != '\0') {
            ++path_len;
        }
        msg.msg_namelen = static_cast<linux_socklen_t>(sizeof(linux_sa_family_t) + path_len + 1U);
        if (Kernel::MM::copy_to_user(root_paddr, user_msg, &msg, sizeof(msg)) < 0) {
            return ERR_EFAULT;
        }
    }

    return static_cast<int64_t>(total_read);
}

} // namespace Kernel::Syscalls