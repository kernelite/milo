// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "ipc/Endpoint.hpp"
#include "process/Process.hpp"
#include "uapi/service.hpp"
#include "uapi/syscall_proxy.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Syscalls {

// Pluggable syscall domain handler (e.g., optional in-tree AF_UNIX subsystem).
// Returns true if syscall_num was claimed and handled (writing the return value to out_ret).
using SyscallDomainHandler = bool (*)(uint64_t syscall_num, const uint64_t args[6],
                                      int64_t& out_ret) noexcept;

class SyscallRouter final {
  public:
    SyscallRouter() = delete;

    // Pluggable in-tree domain handlers
    static bool register_domain_handler(const char* name, SyscallDomainHandler handler) noexcept;
    static void unregister_domain_handler(const char* name) noexcept;
    [[nodiscard]] static size_t domain_handler_count() noexcept;

    // Ring-0 core protection predicate: userspace servers cannot hijack core Ring-0 syscalls
    [[nodiscard]] static bool is_ring0_core_syscall(uint64_t syscall_num) noexcept;

    // Userspace server syscall-number routes
    [[nodiscard]] static int64_t register_syscall_route(uint64_t syscall_num,
                                                        const char* service_name,
                                                        Kernel::UAPI::ServiceKind kind,
                                                        uint32_t owner_pid) noexcept;
    [[nodiscard]] static int64_t unregister_syscall_route(uint64_t syscall_num,
                                                          uint32_t caller_pid) noexcept;

    // Userspace server VFS path-prefix routes (e.g., "/srv/echo")
    [[nodiscard]] static int64_t register_path_route(const char* prefix, const char* service_name,
                                                     Kernel::UAPI::ServiceKind kind,
                                                     uint32_t owner_pid) noexcept;
    [[nodiscard]] static int64_t unregister_path_route(const char* prefix,
                                                       uint32_t caller_pid) noexcept;
    [[nodiscard]] static bool has_path_routes() noexcept;
    [[nodiscard]] static bool try_route_openat(Kernel::Process::Process& proc,
                                               const char* normalized_path, uint32_t vfs_flags,
                                               uint32_t mode, uint32_t fd_flags,
                                               int64_t& out_ret) noexcept;

    // Server-backed proxy FDs (POSIX read/write/ioctl/poll/close + socket ops over IPC)
    [[nodiscard]] static int64_t create_proxy_fd(Kernel::Process::Process& proc,
                                                 Kernel::IPC::Endpoint* ep, uint64_t remote_handle,
                                                 uint32_t open_flags, uint32_t fd_flags,
                                                 bool is_socket) noexcept;
    [[nodiscard]] static bool is_proxy_handle(const Kernel::Core::KernelHandle* handle) noexcept;
    [[nodiscard]] static bool is_proxy_socket(const Kernel::Core::KernelHandle* handle) noexcept;
    [[nodiscard]] static size_t active_proxy_handle_count() noexcept;

    // Server-backed socket routing (AF_INET/AF_INET6 via net.tcpip and proxy socket FDs)
    [[nodiscard]] static int64_t route_socket_create(Kernel::Process::Process& proc, int32_t domain,
                                                     int32_t raw_type, int32_t protocol) noexcept;
    [[nodiscard]] static int64_t route_socket_fd_op(Kernel::Process::Process& proc, uint64_t raw_fd,
                                                    uint64_t syscall_num,
                                                    const uint64_t args[6]) noexcept;

    // Extended dispatch called by SyscallDispatcher after Ring-0 core handlers:
    // 1) Pluggable in-tree domain handlers (e.g., AF_UNIX when built in-tree)
    // 2) Built-in socket routing fallback (works even in kernel-minimal with ENABLE_AF_UNIX=0)
    // 3) Registered userspace server syscall-number routes
    [[nodiscard]] static bool dispatch_extended(uint64_t syscall_num, const uint64_t args[6],
                                                int64_t& out_ret) noexcept;

    [[nodiscard]] static size_t syscall_route_count() noexcept;
    [[nodiscard]] static size_t path_route_count() noexcept;
    static void on_process_exit(uint32_t tgid) noexcept;
    static void reset() noexcept;
};

} // namespace Kernel::Syscalls
