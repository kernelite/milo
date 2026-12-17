// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "net/InetSocket.hpp"
#include "net/NetlinkSocket.hpp"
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
constexpr int32_t kSoReuseAddr = 2;
constexpr int32_t kSoType = 3;
constexpr int32_t kSoError = 4;
constexpr int32_t kSoSndBuf = 7;
constexpr int32_t kSoRcvBuf = 8;
constexpr int32_t kSoKeepAlive = 9;
constexpr int32_t kSoPassCred = 16;

// Linux AArch64 socket syscall numbers
constexpr uint64_t kSysSocket = 198U;
constexpr uint64_t kSysSocketpair = 199U;
constexpr uint64_t kSysBind = 200U;
constexpr uint64_t kSysListen = 201U;
constexpr uint64_t kSysAccept = 202U;
constexpr uint64_t kSysConnect = 203U;
constexpr uint64_t kSysGetsockname = 204U;
constexpr uint64_t kSysGetpeername = 205U;
constexpr uint64_t kSysSendto = 206U;
constexpr uint64_t kSysRecvfrom = 207U;
constexpr uint64_t kSysSetsockopt = 208U;
constexpr uint64_t kSysGetsockopt = 209U;
constexpr uint64_t kSysShutdown = 210U;
constexpr uint64_t kSysSendmsg = 211U;
constexpr uint64_t kSysRecvmsg = 212U;
constexpr uint64_t kSysAccept4 = 242U;

[[nodiscard]] bool is_proc_proxy_socket(Kernel::Process::Process& proc, uint64_t raw_fd) noexcept {
    return SyscallRouter::is_proxy_socket(proc.fds().get_handle(raw_fd));
}

int64_t lookup_any_socket(Kernel::Process::Process& proc, uint64_t raw_fd,
                          Kernel::Net::UnixSocket*& out_unix, Kernel::Net::InetSocket*& out_inet,
                          uint32_t* out_file_flags = nullptr, uint32_t* out_fd_flags = nullptr,
                          Kernel::Net::NetlinkSocket** out_nl = nullptr) noexcept {
    out_unix = nullptr;
    out_inet = nullptr;
    if (out_nl != nullptr) {
        *out_nl = nullptr;
    }
    const auto fd_idx = static_cast<size_t>(raw_fd);
    const auto* const desc = proc.fds().at(fd_idx);
    Kernel::FS::File* const file = (desc != nullptr && desc->is_open())
                                       ? Kernel::FS::File::from_handle(desc->handle())
                                       : nullptr;
    if (file == nullptr) {
        return ERR_EBADF;
    }
    if (file->get_private_data() == nullptr) {
        return ERR_ENOTSOCK;
    }
    if (file->get_f_ops() == &Kernel::Net::unix_socket_file_ops()) {
        out_unix = static_cast<Kernel::Net::UnixSocket*>(file->get_private_data());
    } else if (file->get_f_ops() == &Kernel::Net::inet_socket_file_ops()) {
        out_inet = static_cast<Kernel::Net::InetSocket*>(file->get_private_data());
    } else if (file->get_f_ops() == &Kernel::Net::netlink_socket_file_ops()) {
        if (out_nl == nullptr) {
            return ERR_EOPNOTSUPP;
        }
        *out_nl = static_cast<Kernel::Net::NetlinkSocket*>(file->get_private_data());
    } else {
        return ERR_ENOTSOCK;
    }
    if (out_file_flags != nullptr) {
        *out_file_flags = file->get_flags();
    }
    if (out_fd_flags != nullptr) {
        *out_fd_flags = desc->flags();
    }
    return 0;
}

int64_t marshal_sockaddr_nl_from_user(uintptr_t root_paddr, uintptr_t user_addr,
                                      uint64_t raw_addrlen, linux_sockaddr_nl& out_nl) noexcept {
    if (user_addr == 0U) {
        return ERR_EFAULT;
    }
    if (raw_addrlen < sizeof(linux_sockaddr_nl)) {
        return ERR_EINVAL;
    }
    std::memset(&out_nl, 0, sizeof(out_nl));
    if (Kernel::MM::copy_from_user(root_paddr, &out_nl, user_addr, sizeof(out_nl)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t write_sockaddr_nl_to_user(uintptr_t root_paddr, uintptr_t user_addr,
                                  uintptr_t user_addrlen_ptr,
                                  const linux_sockaddr_nl& src_nl) noexcept {
    if (user_addrlen_ptr == 0U) {
        return ERR_EFAULT;
    }
    linux_socklen_t caller_len = 0U;
    if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_addrlen_ptr, sizeof(caller_len)) <
        0) {
        return ERR_EFAULT;
    }
    if (user_addr != 0U && caller_len > 0U) {
        const size_t copy_len = (static_cast<size_t>(caller_len) < sizeof(src_nl))
                                    ? static_cast<size_t>(caller_len)
                                    : sizeof(src_nl);
        if (Kernel::MM::copy_to_user(root_paddr, user_addr, &src_nl, copy_len) < 0) {
            return ERR_EFAULT;
        }
    }
    const linux_socklen_t full_len = sizeof(linux_sockaddr_nl);
    if (Kernel::MM::copy_to_user(root_paddr, user_addrlen_ptr, &full_len, sizeof(full_len)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t marshal_sockaddr_in_from_user(uintptr_t root_paddr, uintptr_t user_addr,
                                      uint64_t raw_addrlen, linux_sockaddr_in& out_sin) noexcept {
    if (user_addr == 0U) {
        return ERR_EFAULT;
    }
    if (raw_addrlen < sizeof(linux_sockaddr_in)) {
        return ERR_EINVAL;
    }
    std::memset(&out_sin, 0, sizeof(out_sin));
    if (Kernel::MM::copy_from_user(root_paddr, &out_sin, user_addr, sizeof(out_sin)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t marshal_sockaddr_in6_from_user(uintptr_t root_paddr, uintptr_t user_addr,
                                       uint64_t raw_addrlen,
                                       linux_sockaddr_in6& out_sin6) noexcept {
    if (user_addr == 0U) {
        return ERR_EFAULT;
    }
    if (raw_addrlen < sizeof(linux_sockaddr_in6)) {
        return ERR_EINVAL;
    }
    std::memset(&out_sin6, 0, sizeof(out_sin6));
    if (Kernel::MM::copy_from_user(root_paddr, &out_sin6, user_addr, sizeof(out_sin6)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t write_sockaddr_in6_to_user(uintptr_t root_paddr, uintptr_t user_addr,
                                   uintptr_t user_addrlen,
                                   const linux_sockaddr_in6& sin6) noexcept {
    if (user_addr == 0U || user_addrlen == 0U) {
        return ERR_EFAULT;
    }
    linux_socklen_t caller_len = 0U;
    if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_addrlen, sizeof(caller_len)) < 0) {
        return ERR_EFAULT;
    }
    const size_t copy_n = (static_cast<size_t>(caller_len) < sizeof(sin6))
                              ? static_cast<size_t>(caller_len)
                              : sizeof(sin6);
    if (copy_n > 0U && Kernel::MM::copy_to_user(root_paddr, user_addr, &sin6, copy_n) < 0) {
        return ERR_EFAULT;
    }
    const linux_socklen_t actual_len = sizeof(linux_sockaddr_in6);
    if (Kernel::MM::copy_to_user(root_paddr, user_addrlen, &actual_len, sizeof(actual_len)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t write_sockaddr_in_to_user(uintptr_t root_paddr, uintptr_t user_addr,
                                  uintptr_t user_addrlen_ptr,
                                  const linux_sockaddr_in& src_sin) noexcept {
    if (user_addrlen_ptr == 0U) {
        return ERR_EFAULT;
    }
    linux_socklen_t caller_len = 0U;
    if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_addrlen_ptr, sizeof(caller_len)) <
        0) {
        return ERR_EFAULT;
    }
    if (user_addr != 0U && caller_len > 0U) {
        const size_t copy_len = (static_cast<size_t>(caller_len) < sizeof(src_sin))
                                    ? static_cast<size_t>(caller_len)
                                    : sizeof(src_sin);
        if (Kernel::MM::copy_to_user(root_paddr, user_addr, &src_sin, copy_len) < 0) {
            return ERR_EFAULT;
        }
    }
    const linux_socklen_t full_len = sizeof(linux_sockaddr_in);
    if (Kernel::MM::copy_to_user(root_paddr, user_addrlen_ptr, &full_len, sizeof(full_len)) < 0) {
        return ERR_EFAULT;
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

    if (domain == Kernel::UAPI::AF_INET6 &&
        Kernel::IPC::ServiceRegistry::query_state(Kernel::UAPI::SVC_NAME_NET_TCPIP) !=
            Kernel::UAPI::ServiceState::Absent) {
        return SyscallRouter::route_socket_create(*proc, domain, raw_type, protocol);
    }

    if (domain == Kernel::UAPI::AF_INET &&
        Kernel::IPC::ServiceRegistry::query_state(Kernel::UAPI::SVC_NAME_NET_TCPIP) !=
            Kernel::UAPI::ServiceState::Absent) {
        return SyscallRouter::route_socket_create(*proc, domain, raw_type, protocol);
    }

    if (domain != Kernel::UAPI::AF_UNIX && domain != Kernel::UAPI::AF_INET &&
        domain != Kernel::UAPI::AF_INET6 && domain != Kernel::UAPI::AF_NETLINK) {
        return ERR_EAFNOSUPPORT;
    }

    const uint32_t raw_u = static_cast<uint32_t>(raw_type);
    const uint32_t type_mask = static_cast<uint32_t>(Kernel::UAPI::SOCK_TYPE_MASK);
    const uint32_t extra_flags = raw_u & ~type_mask;
    if ((extra_flags & ~kAllowedSocketCreateFlags) != 0U) {
        return ERR_EINVAL;
    }

    const auto base_type = static_cast<int32_t>(raw_u & type_mask);
    if (domain == Kernel::UAPI::AF_NETLINK) {
        if (base_type != Kernel::UAPI::SOCK_RAW && base_type != Kernel::UAPI::SOCK_DGRAM) {
            return ERR_EPROTONOSUPPORT;
        }
        if (protocol != Kernel::UAPI::NETLINK_ROUTE &&
            protocol != Kernel::UAPI::NETLINK_KOBJECT_UEVENT) {
            return ERR_EPROTONOSUPPORT;
        }
        const int slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
        if (slot < 0) {
            return slot;
        }
        auto* const nl_sock = new (std::nothrow) Kernel::Net::NetlinkSocket(base_type, protocol);
        if (nl_sock == nullptr) {
            return ERR_ENOMEM;
        }
        const uint32_t open_flags =
            Kernel::FS::kOpenReadWrite |
            (((extra_flags & kSockNonblock) != 0U) ? Kernel::FS::kOpenNonBlock : 0U);
        const uint32_t fd_flags =
            ((extra_flags & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

        Kernel::FS::File* file = nullptr;
        const int32_t frc = Kernel::Net::NetlinkSocket::create_file(nl_sock, open_flags, &file);
        nl_sock->release();
        if (frc != Kernel::FS::kOk || file == nullptr) {
            return (frc != Kernel::FS::kOk) ? frc : ERR_ENOMEM;
        }
        if (!proc->fds().install(static_cast<size_t>(slot), file, fd_flags)) {
            (void)Kernel::FS::vfs_close(file);
            return ERR_ENOMEM;
        }
        return slot;
    }

    if (base_type != Kernel::UAPI::SOCK_STREAM && !Kernel::UAPI::is_unix_dgram_like(base_type)) {
        return ERR_EPROTONOSUPPORT;
    }

    if (domain == Kernel::UAPI::AF_INET || domain == Kernel::UAPI::AF_INET6) {
        int32_t eff_proto = protocol;
        if (eff_proto == 0) {
            eff_proto = (base_type == Kernel::UAPI::SOCK_STREAM) ? Kernel::UAPI::IPPROTO_TCP
                                                                 : Kernel::UAPI::IPPROTO_UDP;
        }
        if ((base_type == Kernel::UAPI::SOCK_STREAM && eff_proto != Kernel::UAPI::IPPROTO_TCP) ||
            (base_type == Kernel::UAPI::SOCK_DGRAM && eff_proto != Kernel::UAPI::IPPROTO_UDP)) {
            return ERR_EPROTONOSUPPORT;
        }

        const int slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
        if (slot < 0) {
            return slot;
        }

        auto* const inet_sock =
            new (std::nothrow) Kernel::Net::InetSocket(base_type, eff_proto, domain);
        if (inet_sock == nullptr) {
            return ERR_ENOMEM;
        }

        const uint32_t open_flags =
            Kernel::FS::kOpenReadWrite |
            (((extra_flags & kSockNonblock) != 0U) ? Kernel::FS::kOpenNonBlock : 0U);
        const uint32_t fd_flags =
            ((extra_flags & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

        Kernel::FS::File* file = nullptr;
        const int32_t frc = Kernel::Net::InetSocket::create_file(inet_sock, open_flags, &file);
        inet_sock->release();
        if (frc != Kernel::FS::kOk || file == nullptr) {
            return (frc != Kernel::FS::kOk) ? frc : ERR_ENOMEM;
        }
        if (!proc->fds().install(static_cast<size_t>(slot), file, fd_flags)) {
            (void)Kernel::FS::vfs_close(file);
            return ERR_ENOMEM;
        }
        return slot;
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
    if (domain == Kernel::UAPI::AF_INET || domain == Kernel::UAPI::AF_INET6) {
        return ERR_EAFNOSUPPORT;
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
    if (base_type != Kernel::UAPI::SOCK_STREAM && !Kernel::UAPI::is_unix_dgram_like(base_type)) {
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd, user_addr, raw_addrlen, 0ULL, 0ULL, 0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysBind, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, nullptr, nullptr, &nl_sock);
    if (s_rc < 0) {
        return s_rc;
    }

    if (nl_sock != nullptr) {
        linux_sockaddr_nl nl{};
        const int64_t m_rc = marshal_sockaddr_nl_from_user(proc->address_space().root_paddr(),
                                                           user_addr, raw_addrlen, nl);
        if (m_rc < 0) {
            return m_rc;
        }
        return nl_sock->bind(nl);
    }

    if (inet_sock != nullptr) {
        if (inet_sock->domain() == Kernel::UAPI::AF_INET6) {
            linux_sockaddr_in6 sin6{};
            const int64_t m_rc = marshal_sockaddr_in6_from_user(proc->address_space().root_paddr(),
                                                                user_addr, raw_addrlen, sin6);
            if (m_rc < 0) {
                return m_rc;
            }
            return inet_sock->bind6(sin6);
        }
        linux_sockaddr_in sin{};
        const int64_t m_rc = marshal_sockaddr_in_from_user(proc->address_space().root_paddr(),
                                                           user_addr, raw_addrlen, sin);
        if (m_rc < 0) {
            return m_rc;
        }
        return inet_sock->bind(sin);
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {
            raw_fd, static_cast<uint64_t>(static_cast<uint32_t>(backlog)), 0ULL, 0ULL, 0ULL, 0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysListen, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    const int64_t s_rc = lookup_any_socket(*proc, raw_fd, sock, inet_sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (inet_sock != nullptr) {
        return inet_sock->listen(backlog);
    }

    return sock->listen(backlog);
}

int64_t sys_accept4(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen,
                    int32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd,       user_addr,
                                  user_addrlen, static_cast<uint64_t>(static_cast<uint32_t>(flags)),
                                  0ULL,         0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysAccept4, args);
    }
    const uint32_t flags_u = static_cast<uint32_t>(flags);
    if ((flags_u & ~kAllowedSocketCreateFlags) != 0U) {
        return ERR_EINVAL;
    }

    Kernel::Net::UnixSocket* listener = nullptr;
    Kernel::Net::InetSocket* inet_listener = nullptr;
    uint32_t listener_file_flags = 0U;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, listener, inet_listener, &listener_file_flags);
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

    const bool nonblock = ((flags_u & kSockNonblock) != 0U) ||
                          ((listener_file_flags & Kernel::FS::kOpenNonBlock) != 0U);

    if (inet_listener != nullptr) {
        Kernel::Net::InetSocket* accepted_inet = nullptr;
        const int32_t acc_rc = inet_listener->accept(accepted_inet, nonblock);
        if (acc_rc != Kernel::FS::kOk || accepted_inet == nullptr) {
            return (acc_rc != Kernel::FS::kOk) ? acc_rc : ERR_EAGAIN;
        }
        if (user_addr != 0U && user_addrlen != 0U) {
            int64_t w_rc = 0;
            if (accepted_inet->domain() == Kernel::UAPI::AF_INET6) {
                linux_sockaddr_in6 peer_sin6{};
                (void)accepted_inet->getpeername6(peer_sin6);
                w_rc = write_sockaddr_in6_to_user(root_paddr, user_addr, user_addrlen, peer_sin6);
            } else {
                linux_sockaddr_in peer_sin{};
                (void)accepted_inet->getpeername(peer_sin);
                w_rc = write_sockaddr_in_to_user(root_paddr, user_addr, user_addrlen, peer_sin);
            }
            if (w_rc < 0) {
                accepted_inet->close_endpoint();
                accepted_inet->release();
                return w_rc;
            }
        }
        const uint32_t open_flags =
            Kernel::FS::kOpenReadWrite |
            (((flags_u & kSockNonblock) != 0U) ? Kernel::FS::kOpenNonBlock : 0U);
        const uint32_t fd_flags =
            ((flags_u & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

        Kernel::FS::File* new_file = nullptr;
        const int32_t f_rc =
            Kernel::Net::InetSocket::create_file(accepted_inet, open_flags, &new_file);
        accepted_inet->release();
        if (f_rc != Kernel::FS::kOk || new_file == nullptr) {
            return (f_rc != Kernel::FS::kOk) ? f_rc : ERR_ENOMEM;
        }
        const int new_slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
        if (new_slot < 0) {
            (void)Kernel::FS::vfs_close(new_file);
            return new_slot;
        }
        if (!proc->fds().install(static_cast<size_t>(new_slot), new_file, fd_flags)) {
            (void)Kernel::FS::vfs_close(new_file);
            return ERR_ENOMEM;
        }
        return new_slot;
    }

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

    const int new_slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
    if (new_slot < 0) {
        (void)Kernel::FS::vfs_close(new_file);
        return new_slot;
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd, user_addr, raw_addrlen, 0ULL, 0ULL, 0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysConnect, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc = lookup_any_socket(*proc, raw_fd, sock, inet_sock, &file_flags);
    if (s_rc < 0) {
        return s_rc;
    }

    if (inet_sock != nullptr) {
        const bool nonblock = (file_flags & Kernel::FS::kOpenNonBlock) != 0U;
        if (inet_sock->domain() == Kernel::UAPI::AF_INET6) {
            linux_sockaddr_in6 sin6{};
            const int64_t m_rc = marshal_sockaddr_in6_from_user(proc->address_space().root_paddr(),
                                                                user_addr, raw_addrlen, sin6);
            if (m_rc < 0) {
                return m_rc;
            }
            return inet_sock->connect6(sin6, nonblock);
        }
        linux_sockaddr_in sin{};
        const int64_t m_rc = marshal_sockaddr_in_from_user(proc->address_space().root_paddr(),
                                                           user_addr, raw_addrlen, sin);
        if (m_rc < 0) {
            return m_rc;
        }
        return inet_sock->connect(sin, nonblock);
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd, user_addr, user_addrlen, 0ULL, 0ULL, 0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysGetsockname, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, nullptr, nullptr, &nl_sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (nl_sock != nullptr) {
        linux_sockaddr_nl nl{};
        const int32_t g_rc = nl_sock->getsockname(nl);
        if (g_rc < 0) {
            return g_rc;
        }
        return write_sockaddr_nl_to_user(proc->address_space().root_paddr(), user_addr,
                                         user_addrlen, nl);
    }
    if (inet_sock != nullptr) {
        if (inet_sock->domain() == Kernel::UAPI::AF_INET6) {
            linux_sockaddr_in6 sin6{};
            const int32_t g_rc = inet_sock->getsockname6(sin6);
            if (g_rc < 0) {
                return g_rc;
            }
            return write_sockaddr_in6_to_user(proc->address_space().root_paddr(), user_addr,
                                              user_addrlen, sin6);
        }
        linux_sockaddr_in sin{};
        const int32_t g_rc = inet_sock->getsockname(sin);
        if (g_rc < 0) {
            return g_rc;
        }
        return write_sockaddr_in_to_user(proc->address_space().root_paddr(), user_addr,
                                         user_addrlen, sin);
    }

    return write_sockaddr_un_to_user(proc->address_space().root_paddr(), user_addr, user_addrlen,
                                     sock->bound_addr());
}

int64_t sys_getpeername(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd, user_addr, user_addrlen, 0ULL, 0ULL, 0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysGetpeername, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    const int64_t s_rc = lookup_any_socket(*proc, raw_fd, sock, inet_sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (inet_sock != nullptr) {
        if (inet_sock->domain() == Kernel::UAPI::AF_INET6) {
            linux_sockaddr_in6 sin6{};
            const int32_t g_rc = inet_sock->getpeername6(sin6);
            if (g_rc < 0) {
                return g_rc;
            }
            return write_sockaddr_in6_to_user(proc->address_space().root_paddr(), user_addr,
                                              user_addrlen, sin6);
        }
        linux_sockaddr_in sin{};
        const int32_t g_rc = inet_sock->getpeername(sin);
        if (g_rc < 0) {
            return g_rc;
        }
        return write_sockaddr_in_to_user(proc->address_space().root_paddr(), user_addr,
                                         user_addrlen, sin);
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {
            raw_fd,         user_buf,
            raw_len,        static_cast<uint64_t>(static_cast<uint32_t>(flags)),
            user_dest_addr, raw_addrlen};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysSendto, args);
    }
    if (raw_len > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, &file_flags, nullptr, &nl_sock);
    if (s_rc < 0) {
        return s_rc;
    }

    const auto len = static_cast<size_t>(raw_len);
    const uintptr_t root_paddr = proc->address_space().root_paddr();
    if (len > 0U && !validate_user_read_range(root_paddr, user_buf, len)) {
        return ERR_EFAULT;
    }

    const uint32_t flags_u = static_cast<uint32_t>(flags);
    const bool nonblock = ((flags_u & static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT)) != 0U) ||
                          ((file_flags & Kernel::FS::kOpenNonBlock) != 0U);
    const bool nosignal = (flags_u & static_cast<uint32_t>(Kernel::UAPI::MSG_NOSIGNAL)) != 0U;

    if (nl_sock != nullptr) {
        linux_sockaddr_nl dest_nl{};
        const bool has_dest = (user_dest_addr != 0U) || (raw_addrlen != 0ULL);
        if (has_dest) {
            const int64_t m_rc =
                marshal_sockaddr_nl_from_user(root_paddr, user_dest_addr, raw_addrlen, dest_nl);
            if (m_rc < 0) {
                return m_rc;
            }
        }
        if (len > Kernel::Net::kNlMaxMsgBytes) {
            return ERR_EMSGSIZE;
        }
        uint8_t nl_kbuf[Kernel::Net::kNlMaxMsgBytes]{};
        if (len > 0U && Kernel::MM::copy_from_user(root_paddr, nl_kbuf, user_buf, len) < 0) {
            return ERR_EFAULT;
        }
        return nl_sock->send_msg(nl_kbuf, len, has_dest ? &dest_nl : nullptr, has_dest, nonblock);
    }

    if (inet_sock != nullptr) {
        const bool is_v6 = (inet_sock->domain() == Kernel::UAPI::AF_INET6);
        linux_sockaddr_in dest_sin{};
        linux_sockaddr_in6 dest_sin6{};
        const bool has_dest = (user_dest_addr != 0U) || (raw_addrlen != 0ULL);
        if (has_dest) {
            const int64_t m_rc = is_v6 ? marshal_sockaddr_in6_from_user(root_paddr, user_dest_addr,
                                                                        raw_addrlen, dest_sin6)
                                       : marshal_sockaddr_in_from_user(root_paddr, user_dest_addr,
                                                                       raw_addrlen, dest_sin);
            if (m_rc < 0) {
                return m_rc;
            }
        }
        uint8_t kbuf[Kernel::Net::kInetMaxDgramPayload]{};
        if (len == 0U) {
            if (inet_sock->sock_type() != Kernel::UAPI::SOCK_DGRAM) {
                return inet_sock->stream_write(nullptr, 0U, nonblock, nosignal);
            }
            return is_v6 ? inet_sock->dgram_sendto6(nullptr, 0U, has_dest ? &dest_sin6 : nullptr,
                                                    has_dest, nonblock, nosignal)
                         : inet_sock->dgram_sendto(nullptr, 0U, has_dest ? &dest_sin : nullptr,
                                                   has_dest, nonblock, nosignal);
        }
        size_t total_sent = 0U;
        while (total_sent < len) {
            const size_t rem = len - total_sent;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            if (Kernel::MM::copy_from_user(root_paddr, kbuf, user_buf + total_sent, chunk) < 0) {
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
            }
            int64_t sent = 0;
            if (inet_sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
                sent = is_v6
                           ? inet_sock->dgram_sendto6(kbuf, chunk, has_dest ? &dest_sin6 : nullptr,
                                                      has_dest, nonblock, nosignal)
                           : inet_sock->dgram_sendto(kbuf, chunk, has_dest ? &dest_sin : nullptr,
                                                     has_dest, nonblock, nosignal);
            } else {
                sent = inet_sock->stream_write(kbuf, chunk, nonblock, nosignal);
            }
            if (sent < 0) {
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : sent;
            }
            total_sent += static_cast<size_t>(sent);
            if (static_cast<size_t>(sent) < chunk) {
                break;
            }
        }
        return static_cast<int64_t>(total_sent);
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

        const int64_t sent = Kernel::UAPI::is_unix_dgram_like(sock->sock_type())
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
            Kernel::UAPI::is_unix_dgram_like(sock->sock_type())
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {
            raw_fd,        user_buf,
            raw_len,       static_cast<uint64_t>(static_cast<uint32_t>(flags)),
            user_src_addr, user_addrlen};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysRecvfrom, args);
    }
    if (raw_len > Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, &file_flags, nullptr, &nl_sock);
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
    const bool peek =
        (static_cast<uint32_t>(flags) & static_cast<uint32_t>(Kernel::UAPI::MSG_PEEK)) != 0U;

    if (nl_sock != nullptr) {
        uint8_t nl_kbuf[Kernel::Net::kNlMaxMsgBytes]{};
        linux_sockaddr_nl src_nl{};
        const size_t cap = (len < sizeof(nl_kbuf)) ? len : sizeof(nl_kbuf);
        const int64_t recvd = nl_sock->recv_msg(nl_kbuf, cap, &src_nl, nonblock);
        if (recvd < 0) {
            return recvd;
        }
        if (recvd > 0 && Kernel::MM::copy_to_user(root_paddr, user_buf, nl_kbuf,
                                                  static_cast<size_t>(recvd)) < 0) {
            return ERR_EFAULT;
        }
        if (user_src_addr != 0U && user_addrlen != 0U) {
            const int64_t w_rc =
                write_sockaddr_nl_to_user(root_paddr, user_src_addr, user_addrlen, src_nl);
            if (w_rc < 0) {
                return w_rc;
            }
        }
        return recvd;
    }

    if (inet_sock != nullptr) {
        const bool is_v6 = (inet_sock->domain() == Kernel::UAPI::AF_INET6);
        uint8_t kbuf[Kernel::Net::kInetMaxDgramPayload]{};
        if (inet_sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
            linux_sockaddr_in src_sin{};
            linux_sockaddr_in6 src_sin6{};
            const int64_t recvd =
                is_v6 ? inet_sock->dgram_recvfrom6(kbuf, (len < sizeof(kbuf)) ? len : sizeof(kbuf),
                                                   &src_sin6, nonblock, peek)
                      : inet_sock->dgram_recvfrom(kbuf, (len < sizeof(kbuf)) ? len : sizeof(kbuf),
                                                  &src_sin, nonblock, peek);
            if (recvd < 0) {
                return recvd;
            }
            if (recvd > 0 && Kernel::MM::copy_to_user(root_paddr, user_buf, kbuf,
                                                      static_cast<size_t>(recvd)) < 0) {
                return ERR_EFAULT;
            }
            if (user_src_addr != 0U && user_addrlen != 0U) {
                const int64_t w_rc = is_v6 ? write_sockaddr_in6_to_user(root_paddr, user_src_addr,
                                                                        user_addrlen, src_sin6)
                                           : write_sockaddr_in_to_user(root_paddr, user_src_addr,
                                                                       user_addrlen, src_sin);
                if (w_rc < 0) {
                    return w_rc;
                }
            }
            return recvd;
        }

        size_t total_read = 0U;
        while (total_read < len) {
            const size_t rem = len - total_read;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            const int64_t nread = inet_sock->stream_read(kbuf, chunk, nonblock, peek);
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
            if (peek || static_cast<size_t>(nread) < chunk) {
                break;
            }
        }
        if (user_src_addr != 0U && user_addrlen != 0U) {
            linux_sockaddr_in peer_sin{};
            if (inet_sock->getpeername(peer_sin) == Kernel::FS::kOk) {
                const int64_t w_rc =
                    write_sockaddr_in_to_user(root_paddr, user_src_addr, user_addrlen, peer_sin);
                if (w_rc < 0) {
                    return w_rc;
                }
            }
        }
        return static_cast<int64_t>(total_read);
    }

    if (Kernel::UAPI::is_unix_dgram_like(sock->sock_type())) {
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd,
                                  static_cast<uint64_t>(static_cast<uint32_t>(level)),
                                  static_cast<uint64_t>(static_cast<uint32_t>(optname)),
                                  user_optval,
                                  raw_optlen,
                                  0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysSetsockopt, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    const int64_t s_rc = lookup_any_socket(*proc, raw_fd, sock, inet_sock);
    if (s_rc < 0) {
        return s_rc;
    }

    if (inet_sock != nullptr) {
        if (raw_optlen < sizeof(int32_t)) {
            return ERR_EINVAL;
        }
        if (user_optval == 0U) {
            return ERR_EFAULT;
        }
        uint8_t optbuf[sizeof(linux_linger)]{};
        const size_t copy_len = (raw_optlen < sizeof(optbuf)) ? raw_optlen : sizeof(optbuf);
        if (Kernel::MM::copy_from_user(proc->address_space().root_paddr(), optbuf, user_optval,
                                       copy_len) < 0) {
            return ERR_EFAULT;
        }
        return inet_sock->setsockopt(level, optname, optbuf, copy_len);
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
    case kSoReuseAddr:
    case kSoKeepAlive:
    case kSoPassCred:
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {raw_fd,
                                  static_cast<uint64_t>(static_cast<uint32_t>(level)),
                                  static_cast<uint64_t>(static_cast<uint32_t>(optname)),
                                  user_optval,
                                  user_optlen,
                                  0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysGetsockopt, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    const int64_t s_rc = lookup_any_socket(*proc, raw_fd, sock, inet_sock);
    if (s_rc < 0) {
        return s_rc;
    }

    if (inet_sock != nullptr) {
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
        uint8_t out_buf[sizeof(linux_linger)]{};
        size_t out_sz = (optlen < sizeof(out_buf)) ? static_cast<size_t>(optlen) : sizeof(out_buf);
        const int32_t g_rc = inet_sock->getsockopt(level, optname, out_buf, out_sz);
        if (g_rc < 0) {
            return g_rc;
        }
        if (Kernel::MM::copy_to_user(root_paddr, user_optval, out_buf, out_sz) < 0) {
            return ERR_EFAULT;
        }
        const linux_socklen_t ret_len = static_cast<linux_socklen_t>(out_sz);
        if (Kernel::MM::copy_to_user(root_paddr, user_optlen, &ret_len, sizeof(ret_len)) < 0) {
            return ERR_EFAULT;
        }
        return 0;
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
    if (is_proc_proxy_socket(*proc, raw_fd)) {
        const uint64_t args[6] = {
            raw_fd, static_cast<uint64_t>(static_cast<uint32_t>(how)), 0ULL, 0ULL, 0ULL, 0ULL};
        return SyscallRouter::route_socket_fd_op(*proc, raw_fd, kSysShutdown, args);
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, nullptr, nullptr, &nl_sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (nl_sock != nullptr) {
        return nl_sock->shutdown_rw(how);
    }
    if (inet_sock != nullptr) {
        return inet_sock->shutdown_rw(how);
    }

    return sock->shutdown_rw(how);
}

namespace {

void release_rights_batch_files(Kernel::Net::UnixRightsBatch& batch) noexcept {
    for (size_t idx = 0U; idx < batch.count && idx < Kernel::Net::kUnixMaxRightsPerMsg; ++idx) {
        if (batch.files[idx] != nullptr) {
            batch.files[idx]->release();
            batch.files[idx] = nullptr;
        }
    }
    batch.count = 0U;
    batch.byte_pos = 0ULL;
}

int64_t parse_scm_rights_from_user(Kernel::Process::Process& proc, uintptr_t root_paddr,
                                   const linux_msghdr& msg,
                                   Kernel::Net::UnixRightsBatch& out_rights) noexcept {
    out_rights = Kernel::Net::UnixRightsBatch{};
    const auto ctrl_addr = reinterpret_cast<uintptr_t>(msg.msg_control);
    const size_t ctrl_len = msg.msg_controllen;
    if (ctrl_addr == 0U || ctrl_len == 0U) {
        return 0;
    }
    if (ctrl_len > 4096U) {
        return ERR_EINVAL;
    }

    size_t off = 0U;
    while (off + sizeof(linux_cmsghdr) <= ctrl_len) {
        linux_cmsghdr cmsg{};
        if (Kernel::MM::copy_from_user(root_paddr, &cmsg, ctrl_addr + off, sizeof(cmsg)) < 0) {
            release_rights_batch_files(out_rights);
            return ERR_EFAULT;
        }
        if (cmsg.cmsg_len < sizeof(linux_cmsghdr) || cmsg.cmsg_len > (ctrl_len - off)) {
            release_rights_batch_files(out_rights);
            return ERR_EINVAL;
        }

        if (cmsg.cmsg_level == Kernel::UAPI::SOL_SOCKET &&
            cmsg.cmsg_type == Kernel::UAPI::SCM_RIGHTS) {
            const size_t data_len = cmsg.cmsg_len - sizeof(linux_cmsghdr);
            const size_t num_fds = data_len / sizeof(int32_t);
            if (out_rights.count + num_fds > Kernel::Net::kUnixMaxRightsPerMsg) {
                release_rights_batch_files(out_rights);
                return ERR_EINVAL;
            }
            for (size_t i = 0U; i < num_fds; ++i) {
                int32_t raw_fd = -1;
                const uintptr_t fd_uaddr =
                    ctrl_addr + off + sizeof(linux_cmsghdr) + (i * sizeof(int32_t));
                if (Kernel::MM::copy_from_user(root_paddr, &raw_fd, fd_uaddr, sizeof(raw_fd)) < 0) {
                    release_rights_batch_files(out_rights);
                    return ERR_EFAULT;
                }
                if (raw_fd < 0) {
                    release_rights_batch_files(out_rights);
                    return ERR_EBADF;
                }
                Kernel::Core::KernelHandle* const file =
                    proc.fds().get_handle(static_cast<uint64_t>(raw_fd));
                if (file == nullptr) {
                    release_rights_batch_files(out_rights);
                    return ERR_EBADF;
                }
                file->retain();
                out_rights.files[out_rights.count++] = file;
            }
        }

        const size_t step = Kernel::UAPI::cmsg_align(cmsg.cmsg_len);
        if (step == 0U || step > (ctrl_len - off)) {
            break;
        }
        off += step;
    }

    return 0;
}

int64_t deliver_scm_rights_to_user(Kernel::Process::Process& proc, uintptr_t root_paddr,
                                   linux_msghdr& msg, int32_t recv_flags,
                                   Kernel::Net::UnixRightsBatch& rights) noexcept {
    constexpr auto kCtruncFlag = static_cast<uint32_t>(Kernel::UAPI::MSG_CTRUNC);
    uint32_t msg_flags_u = static_cast<uint32_t>(msg.msg_flags) & ~kCtruncFlag;
    msg.msg_flags = static_cast<int32_t>(msg_flags_u);
    if (rights.count == 0U) {
        msg.msg_controllen = 0U;
        return 0;
    }

    const auto ctrl_addr = reinterpret_cast<uintptr_t>(msg.msg_control);
    const size_t ctrl_cap = msg.msg_controllen;
    const uint32_t fd_flags = ((static_cast<uint32_t>(recv_flags) &
                                static_cast<uint32_t>(Kernel::UAPI::MSG_CMSG_CLOEXEC)) != 0U)
                                  ? Kernel::Process::FD_FLAG_CLOEXEC
                                  : 0U;

    if (ctrl_addr == 0U || ctrl_cap < sizeof(linux_cmsghdr) + sizeof(int32_t)) {
        msg_flags_u |= kCtruncFlag;
        msg.msg_flags = static_cast<int32_t>(msg_flags_u);
        msg.msg_controllen = 0U;
        release_rights_batch_files(rights);
        return 0;
    }

    const size_t max_fds_fit = (ctrl_cap - sizeof(linux_cmsghdr)) / sizeof(int32_t);
    size_t to_install = (rights.count < max_fds_fit) ? rights.count : max_fds_fit;
    if (to_install < rights.count) {
        msg_flags_u |= kCtruncFlag;
        msg.msg_flags = static_cast<int32_t>(msg_flags_u);
    }

    int32_t installed_fds[Kernel::Net::kUnixMaxRightsPerMsg]{};
    size_t installed_count = 0U;

    for (size_t idx = 0U; idx < to_install; ++idx) {
        const int slot = proc.fds().allocate(proc.rlim_nofile().rlim_cur);
        if (slot < 0) {
            msg_flags_u |= kCtruncFlag;
            msg.msg_flags = static_cast<int32_t>(msg_flags_u);
            break;
        }
        if (!proc.fds().install(static_cast<size_t>(slot), rights.files[idx], fd_flags)) {
            msg_flags_u |= kCtruncFlag;
            msg.msg_flags = static_cast<int32_t>(msg_flags_u);
            break;
        }
        rights.files[idx] = nullptr; // Ownership transferred to FdTable
        installed_fds[installed_count++] = static_cast<int32_t>(slot);
    }

    // Close any remaining files that did not fit
    release_rights_batch_files(rights);

    if (installed_count == 0U) {
        msg.msg_controllen = 0U;
        return 0;
    }

    const size_t cmsg_len = sizeof(linux_cmsghdr) + (installed_count * sizeof(int32_t));
    const size_t cmsg_space = Kernel::UAPI::cmsg_align(cmsg_len);
    const linux_cmsghdr cmsg{
        .cmsg_len = cmsg_len,
        .cmsg_level = Kernel::UAPI::SOL_SOCKET,
        .cmsg_type = Kernel::UAPI::SCM_RIGHTS,
    };

    if (Kernel::MM::copy_to_user(root_paddr, ctrl_addr, &cmsg, sizeof(cmsg)) < 0 ||
        Kernel::MM::copy_to_user(root_paddr, ctrl_addr + sizeof(cmsg), installed_fds,
                                 installed_count * sizeof(int32_t)) < 0) {
        for (size_t idx = 0U; idx < installed_count; ++idx) {
            proc.fds().close(static_cast<size_t>(installed_fds[idx]));
        }
        return ERR_EFAULT;
    }

    msg.msg_controllen = (cmsg_space <= ctrl_cap) ? cmsg_space : cmsg_len;
    return 0;
}

} // namespace

namespace {

int64_t inet_sendmsg(Kernel::Process::Process& proc, Kernel::Net::InetSocket& inet_sock,
                     uint32_t file_flags, uintptr_t user_msg, int32_t flags) noexcept {
    const uintptr_t root_paddr = proc.address_space().root_paddr();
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

    linux_sockaddr_in dest_sin{};
    const auto name_addr = reinterpret_cast<uintptr_t>(msg.msg_name);
    const bool has_dest = (name_addr != 0U) || (msg.msg_namelen != 0U);
    if (has_dest) {
        const int64_t m_rc =
            marshal_sockaddr_in_from_user(root_paddr, name_addr, msg.msg_namelen, dest_sin);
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

    uint8_t kbuf[Kernel::Net::kInetMaxDgramPayload]{};
    if (total_iov_bytes == 0U && inet_sock.sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        return inet_sock.dgram_sendto(nullptr, 0U, has_dest ? &dest_sin : nullptr, has_dest,
                                      nonblock, nosignal);
    }

    size_t total_sent = 0U;
    for (size_t idx = 0U; idx < msg.msg_iovlen; ++idx) {
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                       sizeof(iov)) < 0) {
            return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
        }
        const auto seg_len = static_cast<size_t>(iov.iov_len);
        const auto seg_base = static_cast<uintptr_t>(iov.iov_base);
        size_t seg_off = 0U;
        while (seg_off < seg_len) {
            const size_t rem = seg_len - seg_off;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            if (Kernel::MM::copy_from_user(root_paddr, kbuf, seg_base + seg_off, chunk) < 0) {
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
            }
            const int64_t sent =
                (inet_sock.sock_type() == Kernel::UAPI::SOCK_DGRAM)
                    ? inet_sock.dgram_sendto(kbuf, chunk, has_dest ? &dest_sin : nullptr, has_dest,
                                             nonblock, nosignal)
                    : inet_sock.stream_write(kbuf, chunk, nonblock, nosignal);
            if (sent < 0) {
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : sent;
            }
            seg_off += static_cast<size_t>(sent);
            total_sent += static_cast<size_t>(sent);
            if (static_cast<size_t>(sent) < chunk) {
                return static_cast<int64_t>(total_sent);
            }
        }
    }
    return static_cast<int64_t>(total_sent);
}

int64_t inet_recvmsg(Kernel::Process::Process& proc, Kernel::Net::InetSocket& inet_sock,
                     uint32_t file_flags, uintptr_t user_msg, int32_t flags) noexcept {
    const uintptr_t root_paddr = proc.address_space().root_paddr();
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
    const bool peek = (combined_flags & static_cast<uint32_t>(Kernel::UAPI::MSG_PEEK)) != 0U;

    uint8_t kbuf[Kernel::Net::kInetMaxDgramPayload]{};
    if (inet_sock.sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        linux_sockaddr_in src_sin{};
        const size_t cap = (total_iov_bytes < sizeof(kbuf)) ? total_iov_bytes : sizeof(kbuf);
        const int64_t recvd = inet_sock.dgram_recvfrom(kbuf, cap, &src_sin, nonblock, peek);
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
            const size_t copy_n = (static_cast<size_t>(msg.msg_namelen) < sizeof(src_sin))
                                      ? static_cast<size_t>(msg.msg_namelen)
                                      : sizeof(src_sin);
            if (Kernel::MM::copy_to_user(root_paddr, name_addr, &src_sin, copy_n) < 0) {
                return ERR_EFAULT;
            }
            msg.msg_namelen = sizeof(linux_sockaddr_in);
        }
        msg.msg_controllen = 0U;
        msg.msg_flags = 0;
        if (Kernel::MM::copy_to_user(root_paddr, user_msg, &msg, sizeof(msg)) < 0) {
            return ERR_EFAULT;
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
        while (seg_off < seg_len) {
            const size_t rem = seg_len - seg_off;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            const int64_t nread = inet_sock.stream_read(kbuf, chunk, nonblock, peek);
            if (nread < 0) {
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : nread;
            }
            if (nread == 0) {
                return static_cast<int64_t>(total_read);
            }
            if (Kernel::MM::copy_to_user(root_paddr, seg_base + seg_off, kbuf,
                                         static_cast<size_t>(nread)) < 0) {
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
            }
            seg_off += static_cast<size_t>(nread);
            total_read += static_cast<size_t>(nread);
            if (peek || static_cast<size_t>(nread) < chunk) {
                return static_cast<int64_t>(total_read);
            }
        }
    }
    return static_cast<int64_t>(total_read);
}

int64_t nl_sendmsg(Kernel::Process::Process& proc, Kernel::Net::NetlinkSocket& nl_sock,
                   uint32_t file_flags, uintptr_t user_msg, int32_t flags) noexcept {
    const uintptr_t root_paddr = proc.address_space().root_paddr();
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
    if (total_iov_bytes > Kernel::Net::kNlMaxMsgBytes) {
        return ERR_EMSGSIZE;
    }

    linux_sockaddr_nl dest_nl{};
    const auto name_addr = reinterpret_cast<uintptr_t>(msg.msg_name);
    const bool has_dest = (name_addr != 0U) || (msg.msg_namelen != 0U);
    if (has_dest) {
        const int64_t m_rc =
            marshal_sockaddr_nl_from_user(root_paddr, name_addr, msg.msg_namelen, dest_nl);
        if (m_rc < 0) {
            return m_rc;
        }
    }

    uint8_t kbuf[Kernel::Net::kNlMaxMsgBytes]{};
    size_t copied = 0U;
    for (size_t idx = 0U; idx < msg.msg_iovlen; ++idx) {
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                       sizeof(iov)) < 0) {
            return ERR_EFAULT;
        }
        const auto seg_len = static_cast<size_t>(iov.iov_len);
        if (seg_len > 0U &&
            Kernel::MM::copy_from_user(root_paddr, kbuf + copied,
                                       static_cast<uintptr_t>(iov.iov_base), seg_len) < 0) {
            return ERR_EFAULT;
        }
        copied += seg_len;
    }

    const uint32_t combined_flags =
        static_cast<uint32_t>(flags) | static_cast<uint32_t>(msg.msg_flags);
    const bool nonblock =
        ((combined_flags & static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT)) != 0U) ||
        ((file_flags & Kernel::FS::kOpenNonBlock) != 0U);

    return nl_sock.send_msg(kbuf, copied, has_dest ? &dest_nl : nullptr, has_dest, nonblock);
}

int64_t nl_recvmsg(Kernel::Process::Process& proc, Kernel::Net::NetlinkSocket& nl_sock,
                   uint32_t file_flags, uintptr_t user_msg, int32_t flags) noexcept {
    const uintptr_t root_paddr = proc.address_space().root_paddr();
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

    uint8_t kbuf[Kernel::Net::kNlMaxMsgBytes]{};
    linux_sockaddr_nl src_nl{};
    const size_t cap = (total_iov_bytes < sizeof(kbuf)) ? total_iov_bytes : sizeof(kbuf);
    const int64_t recvd = nl_sock.recv_msg(kbuf, cap, &src_nl, nonblock);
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
        const size_t copy_n = (static_cast<size_t>(msg.msg_namelen) < sizeof(src_nl))
                                  ? static_cast<size_t>(msg.msg_namelen)
                                  : sizeof(src_nl);
        if (Kernel::MM::copy_to_user(root_paddr, name_addr, &src_nl, copy_n) < 0) {
            return ERR_EFAULT;
        }
        msg.msg_namelen = sizeof(linux_sockaddr_nl);
    }
    msg.msg_controllen = 0U;
    msg.msg_flags = 0;
    if (Kernel::MM::copy_to_user(root_paddr, user_msg, &msg, sizeof(msg)) < 0) {
        return ERR_EFAULT;
    }
    return static_cast<int64_t>(copied_total);
}

} // namespace

int64_t sys_sendmsg(uint64_t raw_fd, uintptr_t user_msg, int32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_msg == 0U) {
        return ERR_EFAULT;
    }

    Kernel::Net::UnixSocket* sock = nullptr;
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, &file_flags, nullptr, &nl_sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (nl_sock != nullptr) {
        return nl_sendmsg(*proc, *nl_sock, file_flags, user_msg, flags);
    }
    if (inet_sock != nullptr) {
        return inet_sendmsg(*proc, *inet_sock, file_flags, user_msg, flags);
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

    Kernel::Net::UnixRightsBatch in_rights{};
    const int64_t rights_rc = parse_scm_rights_from_user(*proc, root_paddr, msg, in_rights);
    if (rights_rc < 0) {
        return rights_rc;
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
            release_rights_batch_files(in_rights);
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
                release_rights_batch_files(in_rights);
                if (cwd != nullptr) {
                    cwd->release();
                }
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : ERR_EFAULT;
            }

            Kernel::Net::UnixRightsBatch* const rights_arg =
                (in_rights.count > 0U) ? &in_rights : nullptr;
            const int64_t sent =
                Kernel::UAPI::is_unix_dgram_like(sock->sock_type())
                    ? sock->dgram_sendto(kbuf, chunk, has_dest ? &dest_sun : nullptr, has_dest,
                                         nonblock, nosignal, cwd, rights_arg)
                    : sock->stream_write_with_rights(kbuf, chunk, nonblock, nosignal, rights_arg);
            if (sent < 0) {
                release_rights_batch_files(in_rights);
                if (cwd != nullptr) {
                    cwd->release();
                }
                return (total_sent > 0U) ? static_cast<int64_t>(total_sent) : sent;
            }

            seg_off += static_cast<size_t>(sent);
            total_sent += static_cast<size_t>(sent);
            if (static_cast<size_t>(sent) < chunk) {
                release_rights_batch_files(in_rights);
                if (cwd != nullptr) {
                    cwd->release();
                }
                return static_cast<int64_t>(total_sent);
            }
        }
    }

    if (total_iov_bytes == 0U && Kernel::UAPI::is_unix_dgram_like(sock->sock_type())) {
        Kernel::Net::UnixRightsBatch* const rights_arg =
            (in_rights.count > 0U) ? &in_rights : nullptr;
        const int64_t z_rc = sock->dgram_sendto(nullptr, 0U, has_dest ? &dest_sun : nullptr,
                                                has_dest, nonblock, nosignal, cwd, rights_arg);
        release_rights_batch_files(in_rights);
        if (cwd != nullptr) {
            cwd->release();
        }
        return z_rc;
    }

    release_rights_batch_files(in_rights);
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
    Kernel::Net::InetSocket* inet_sock = nullptr;
    Kernel::Net::NetlinkSocket* nl_sock = nullptr;
    uint32_t file_flags = 0U;
    const int64_t s_rc =
        lookup_any_socket(*proc, raw_fd, sock, inet_sock, &file_flags, nullptr, &nl_sock);
    if (s_rc < 0) {
        return s_rc;
    }
    if (nl_sock != nullptr) {
        return nl_recvmsg(*proc, *nl_sock, file_flags, user_msg, flags);
    }
    if (inet_sock != nullptr) {
        return inet_recvmsg(*proc, *inet_sock, file_flags, user_msg, flags);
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
    Kernel::Net::UnixRightsBatch out_rights{};

    if (Kernel::UAPI::is_unix_dgram_like(sock->sock_type())) {
        const size_t cap = (total_iov_bytes < sizeof(kbuf)) ? total_iov_bytes : sizeof(kbuf);
        const int64_t recvd = sock->dgram_recvfrom(kbuf, cap, &src_sun, nonblock, &out_rights);
        if (recvd < 0) {
            release_rights_batch_files(out_rights);
            return recvd;
        }

        size_t copied_total = 0U;
        const auto u_recvd = static_cast<size_t>(recvd);
        for (size_t idx = 0U; idx < msg.msg_iovlen && copied_total < u_recvd; ++idx) {
            linux_iovec iov{};
            if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                           sizeof(iov)) < 0) {
                release_rights_batch_files(out_rights);
                return ERR_EFAULT;
            }
            const auto seg_len = static_cast<size_t>(iov.iov_len);
            const size_t avail = u_recvd - copied_total;
            const size_t to_copy = (seg_len < avail) ? seg_len : avail;
            if (to_copy > 0U &&
                Kernel::MM::copy_to_user(root_paddr, static_cast<uintptr_t>(iov.iov_base),
                                         kbuf + copied_total, to_copy) < 0) {
                release_rights_batch_files(out_rights);
                return ERR_EFAULT;
            }
            copied_total += to_copy;
        }

        if (name_addr != 0U && msg.msg_namelen > 0U) {
            const size_t copy_n = (static_cast<size_t>(msg.msg_namelen) < sizeof(src_sun))
                                      ? static_cast<size_t>(msg.msg_namelen)
                                      : sizeof(src_sun);
            if (Kernel::MM::copy_to_user(root_paddr, name_addr, &src_sun, copy_n) < 0) {
                release_rights_batch_files(out_rights);
                return ERR_EFAULT;
            }
            size_t path_len = 0U;
            while (path_len < sizeof(src_sun.sun_path) && src_sun.sun_path[path_len] != '\0') {
                ++path_len;
            }
            msg.msg_namelen =
                static_cast<linux_socklen_t>(sizeof(linux_sa_family_t) + path_len + 1U);
        }

        const int64_t cmsg_rc =
            deliver_scm_rights_to_user(*proc, root_paddr, msg, flags, out_rights);
        if (cmsg_rc < 0) {
            return cmsg_rc;
        }
        if (Kernel::MM::copy_to_user(root_paddr, user_msg, &msg, sizeof(msg)) < 0) {
            return ERR_EFAULT;
        }

        return static_cast<int64_t>(copied_total);
    }

    size_t total_read = 0U;
    for (size_t idx = 0U; idx < msg.msg_iovlen; ++idx) {
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(root_paddr, &iov, iov_addr + (idx * sizeof(linux_iovec)),
                                       sizeof(iov)) < 0) {
            release_rights_batch_files(out_rights);
            return (total_read > 0U) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
        }
        const auto seg_len = static_cast<size_t>(iov.iov_len);
        const auto seg_base = static_cast<uintptr_t>(iov.iov_base);
        size_t seg_off = 0U;
        bool hit_eof_or_short = false;

        while (seg_off < seg_len) {
            const size_t rem = seg_len - seg_off;
            const size_t chunk = (rem < sizeof(kbuf)) ? rem : sizeof(kbuf);
            const bool read_nonblock = nonblock || (total_read > 0U);
            Kernel::Net::UnixRightsBatch* const rights_ptr =
                (total_read == 0U && out_rights.count == 0U) ? &out_rights : nullptr;
            const int64_t nread =
                sock->stream_read_with_rights(kbuf, chunk, read_nonblock, rights_ptr);
            if (nread < 0) {
                if (total_read > 0U) {
                    hit_eof_or_short = true;
                    break;
                }
                release_rights_batch_files(out_rights);
                return nread;
            }
            if (nread == 0) {
                hit_eof_or_short = true;
                break;
            }
            if (Kernel::MM::copy_to_user(root_paddr, seg_base + seg_off, kbuf,
                                         static_cast<size_t>(nread)) < 0) {
                release_rights_batch_files(out_rights);
                return (total_read > 0U) ? static_cast<int64_t>(total_read) : ERR_EFAULT;
            }
            seg_off += static_cast<size_t>(nread);
            total_read += static_cast<size_t>(nread);
            if (static_cast<size_t>(nread) < chunk || out_rights.count > 0U) {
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
            release_rights_batch_files(out_rights);
            return ERR_EFAULT;
        }
        size_t path_len = 0U;
        while (path_len < sizeof(paddr.sun_path) && paddr.sun_path[path_len] != '\0') {
            ++path_len;
        }
        msg.msg_namelen = static_cast<linux_socklen_t>(sizeof(linux_sa_family_t) + path_len + 1U);
    }

    const int64_t cmsg_rc = deliver_scm_rights_to_user(*proc, root_paddr, msg, flags, out_rights);
    if (cmsg_rc < 0) {
        return cmsg_rc;
    }
    if (Kernel::MM::copy_to_user(root_paddr, user_msg, &msg, sizeof(msg)) < 0) {
        return ERR_EFAULT;
    }

    return static_cast<int64_t>(total_read);
}

namespace {

[[nodiscard]] bool dispatch_socket_syscall(uint64_t syscall_num, const uint64_t args[6],
                                           int64_t& out_ret) noexcept {
    switch (syscall_num) {
    case kSysSocket:
        out_ret = sys_socket(static_cast<int32_t>(static_cast<uint32_t>(args[0])),
                             static_cast<int32_t>(static_cast<uint32_t>(args[1])),
                             static_cast<int32_t>(static_cast<uint32_t>(args[2])));
        return true;

    case kSysSocketpair:
        out_ret = sys_socketpair(static_cast<int32_t>(static_cast<uint32_t>(args[0])),
                                 static_cast<int32_t>(static_cast<uint32_t>(args[1])),
                                 static_cast<int32_t>(static_cast<uint32_t>(args[2])),
                                 static_cast<uintptr_t>(args[3]));
        return true;

    case kSysBind:
        out_ret = sys_bind(args[0], static_cast<uintptr_t>(args[1]), args[2]);
        return true;

    case kSysListen:
        out_ret = sys_listen(args[0], static_cast<int32_t>(static_cast<uint32_t>(args[1])));
        return true;

    case kSysAccept:
        out_ret =
            sys_accept(args[0], static_cast<uintptr_t>(args[1]), static_cast<uintptr_t>(args[2]));
        return true;

    case kSysAccept4:
        out_ret =
            sys_accept4(args[0], static_cast<uintptr_t>(args[1]), static_cast<uintptr_t>(args[2]),
                        static_cast<int32_t>(static_cast<uint32_t>(args[3])));
        return true;

    case kSysConnect:
        out_ret = sys_connect(args[0], static_cast<uintptr_t>(args[1]), args[2]);
        return true;

    case kSysGetsockname:
        out_ret = sys_getsockname(args[0], static_cast<uintptr_t>(args[1]),
                                  static_cast<uintptr_t>(args[2]));
        return true;

    case kSysGetpeername:
        out_ret = sys_getpeername(args[0], static_cast<uintptr_t>(args[1]),
                                  static_cast<uintptr_t>(args[2]));
        return true;

    case kSysSendto:
        out_ret = sys_sendto(args[0], static_cast<uintptr_t>(args[1]), args[2],
                             static_cast<int32_t>(static_cast<uint32_t>(args[3])),
                             static_cast<uintptr_t>(args[4]), args[5]);
        return true;

    case kSysRecvfrom:
        out_ret = sys_recvfrom(args[0], static_cast<uintptr_t>(args[1]), args[2],
                               static_cast<int32_t>(static_cast<uint32_t>(args[3])),
                               static_cast<uintptr_t>(args[4]), static_cast<uintptr_t>(args[5]));
        return true;

    case kSysSetsockopt:
        out_ret = sys_setsockopt(args[0], static_cast<int32_t>(static_cast<uint32_t>(args[1])),
                                 static_cast<int32_t>(static_cast<uint32_t>(args[2])),
                                 static_cast<uintptr_t>(args[3]), args[4]);
        return true;

    case kSysGetsockopt:
        out_ret = sys_getsockopt(args[0], static_cast<int32_t>(static_cast<uint32_t>(args[1])),
                                 static_cast<int32_t>(static_cast<uint32_t>(args[2])),
                                 static_cast<uintptr_t>(args[3]), static_cast<uintptr_t>(args[4]));
        return true;

    case kSysShutdown:
        out_ret = sys_shutdown(args[0], static_cast<int32_t>(static_cast<uint32_t>(args[1])));
        return true;

    case kSysSendmsg:
        out_ret = sys_sendmsg(args[0], static_cast<uintptr_t>(args[1]),
                              static_cast<int32_t>(static_cast<uint32_t>(args[2])));
        return true;

    case kSysRecvmsg:
        out_ret = sys_recvmsg(args[0], static_cast<uintptr_t>(args[1]),
                              static_cast<int32_t>(static_cast<uint32_t>(args[2])));
        return true;

    default:
        return false;
    }
}

class SocketSyscallRegistrar final {
  public:
    SocketSyscallRegistrar() noexcept { register_socket_syscall_handler(dispatch_socket_syscall); }
};

const SocketSyscallRegistrar kSocketSyscallRegistrar{};

} // namespace

} // namespace Kernel::Syscalls