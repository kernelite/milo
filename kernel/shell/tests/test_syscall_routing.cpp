// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "hal/test_hooks.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "syscalls/SyscallRouter.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/service.hpp"
#include "uapi/socket.hpp"
#include "uapi/syscall_proxy.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

namespace {

using Kernel::IPC::Endpoint;
using Kernel::IPC::ServiceRegistry;
using Kernel::Syscalls::SyscallRouter;
using namespace Kernel::UAPI;

constexpr char kNetSvcName[] = "net.tcpip";
constexpr char kSrvPrefix[] = "/srv/echo";
constexpr char kSrvPath[] = "/srv/echo/ping";
constexpr uint64_t kSysSocket = 198U;
constexpr uint64_t kSysConnect = 203U;
constexpr uint64_t kCustomSyscallNr = 600U;
constexpr uint64_t kEchoIoctlReq = 0x5401U;
constexpr uintptr_t kClientUserPage = 0x20000000ULL;

struct RouterServerArgs {
    uint32_t handled_ops{0U};
    bool ready{false};
    bool stop_requested{false};
    bool done{false};
};

struct RouterClientArgs {
    RouterServerArgs* srv_args{nullptr};
    bool local_unix_ok{false};
    bool net_route_ok{false};
    bool vfs_route_ok{false};
    bool custom_nr_ok{false};
    bool post_exit_fallback_ok{false};
    bool done{false};
};

void router_server_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<RouterServerArgs*>(raw_arg);
    auto* const proc = Kernel::Process::Process::current();
    if (args == nullptr || proc == nullptr) {
        return;
    }

    Endpoint* const ep = Endpoint::create(proc->tgid());
    if (ep == nullptr) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }

    service_desc desc{};
    std::memcpy(desc.name, kNetSvcName, sizeof(kNetSvcName));
    desc.kind = static_cast<uint32_t>(ServiceKind::NetStack);
    desc.flags = SERVICE_FLAG_OPTIONAL;
    desc.fallback_errno = static_cast<int32_t>(ERR_ENETDOWN);

    if (ServiceRegistry::register_service(desc, proc->tgid(), ep) == 0 &&
        SyscallRouter::register_path_route(kSrvPrefix, kNetSvcName, ServiceKind::NetStack,
                                           proc->tgid()) == 0 &&
        SyscallRouter::register_syscall_route(kCustomSyscallNr, kNetSvcName, ServiceKind::NetStack,
                                              proc->tgid()) == 0) {
        __atomic_store_n(&args->ready, true, __ATOMIC_RELEASE);

        uint8_t echo_buf[64]{};
        size_t echo_len = 0U;
        uint64_t next_handle = 10ULL;

        while (!__atomic_load_n(&args->stop_requested, __ATOMIC_ACQUIRE)) {
            ipc_message req_msg{};
            const int64_t rrc = ep->recv(req_msg, IPC_TIMEOUT_IMMEDIATE);
            if (rrc == ERR_EAGAIN) {
                Kernel::Scheduler::yield();
                continue;
            }
            if (rrc < 0) {
                break;
            }

            syscall_proxy_request preq{};
            const size_t copy_len = (req_msg.header.payload_len <= sizeof(preq))
                                        ? req_msg.header.payload_len
                                        : sizeof(preq);
            std::memcpy(&preq, req_msg.payload, copy_len);

            if (req_msg.header.opcode == SYSCALL_PROXY_OP_FD_CLOSE) {
                ++args->handled_ops;
                continue;
            }

            syscall_proxy_reply preply{};
            switch (req_msg.header.opcode) {
            case SYSCALL_PROXY_OP_SOCK_OP:
                if (preq.syscall_num == kSysSocket) {
                    preply.result = 0;
                    preply.remote_handle = next_handle++;
                    preply.flags = SYSCALL_PROXY_REPLY_CREATE_FD | SYSCALL_PROXY_REPLY_IS_SOCKET;
                } else if (preq.syscall_num == kSysConnect) {
                    preply.result = 0;
                } else {
                    preply.result = ERR_ENOSYS;
                }
                break;

            case SYSCALL_PROXY_OP_OPEN:
                preply.result = 0;
                preply.remote_handle = next_handle++;
                preply.flags = SYSCALL_PROXY_REPLY_CREATE_FD;
                break;

            case SYSCALL_PROXY_OP_FD_WRITE: {
                const size_t n =
                    (preq.data_len <= sizeof(echo_buf)) ? preq.data_len : sizeof(echo_buf);
                std::memcpy(echo_buf, preq.data, n);
                echo_len = n;
                preply.result = static_cast<int64_t>(n);
                break;
            }

            case SYSCALL_PROXY_OP_FD_READ: {
                const size_t want = static_cast<size_t>(preq.args[0]);
                const size_t n = (echo_len < want) ? echo_len : want;
                if (n > 0U) {
                    std::memcpy(preply.data, echo_buf, n);
                }
                preply.data_len = static_cast<uint32_t>(n);
                preply.result = static_cast<int64_t>(n);
                break;
            }

            case SYSCALL_PROXY_OP_FD_IOCTL:
                preply.result = (preq.args[0] == kEchoIoctlReq) ? 42 : ERR_ENOTTY;
                break;

            case SYSCALL_PROXY_OP_DISPATCH:
                if (preq.syscall_num == kCustomSyscallNr) {
                    preply.result = static_cast<int64_t>(preq.args[0] + preq.args[1]);
                } else {
                    preply.result = ERR_ENOSYS;
                }
                break;

            default:
                preply.result = ERR_ENOSYS;
                break;
            }

            ipc_message resp{};
            resp.header.opcode = req_msg.header.opcode;
            resp.header.reply_token = req_msg.header.reply_token;
            resp.header.payload_len =
                static_cast<uint32_t>(SYSCALL_PROXY_REPLY_HEADER_BYTES + preply.data_len);
            std::memcpy(resp.payload, &preply, resp.header.payload_len);
            (void)ep->reply(resp);
            ++args->handled_ops;
        }
    }

    ep->release();
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void router_client_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<RouterClientArgs*>(raw_arg);
    auto* const proc = Kernel::Process::Process::current();
    if (args == nullptr || args->srv_args == nullptr || proc == nullptr) {
        return;
    }

    for (size_t attempt = 0U; attempt < 200000U; ++attempt) {
        if (__atomic_load_n(&args->srv_args->ready, __ATOMIC_ACQUIRE)) {
            break;
        }
        HAL::get_cpu().cpu_relax();
        Kernel::Scheduler::yield();
    }

    // 1) Local Ring-0/in-tree AF_UNIX socket continues working directly
    const int64_t unix_fd = Kernel::Syscalls::sys_socket(AF_UNIX, SOCK_STREAM, 0);
    if (unix_fd >= 0) {
        const bool is_local =
            !SyscallRouter::is_proxy_socket(proc->fds().get_handle(static_cast<uint64_t>(unix_fd)));
        const int64_t cl_rc = Kernel::Syscalls::sys_close(static_cast<uint64_t>(unix_fd));
        args->local_unix_ok = is_local && (cl_rc == 0);
    }

    // 2) Server-backed AF_INET socket: socket -> connect -> write -> read -> close
    const int64_t inet_fd = Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0);
    if (inet_fd >= 0 &&
        SyscallRouter::is_proxy_socket(proc->fds().get_handle(static_cast<uint64_t>(inet_fd)))) {
        const uint8_t addr[16] = {2U, 0U, 0x00U, 0x50U, 10U, 0U, 2U, 15U};
        constexpr char kNetMsg[] = "milo-net";
        constexpr size_t kNetLen = sizeof(kNetMsg) - 1U;
        (void)Kernel::MM::copy_to_user(proc->address_space(), kClientUserPage, addr, sizeof(addr));
        (void)Kernel::MM::copy_to_user(proc->address_space(), kClientUserPage + 64U, kNetMsg,
                                       kNetLen);

        const int64_t conn_rc = Kernel::Syscalls::sys_connect(static_cast<uint64_t>(inet_fd),
                                                              kClientUserPage, sizeof(addr));
        const int64_t wr_rc = Kernel::Syscalls::sys_write(static_cast<uint64_t>(inet_fd),
                                                          kClientUserPage + 64U, kNetLen);
        const int64_t rd_rc =
            Kernel::Syscalls::sys_read(static_cast<uint64_t>(inet_fd), kClientUserPage + 128U, 32U);
        char rx[32]{};
        (void)Kernel::MM::copy_from_user(proc->address_space(), rx, kClientUserPage + 128U,
                                         kNetLen);
        const int64_t cl_rc = Kernel::Syscalls::sys_close(static_cast<uint64_t>(inet_fd));
        args->net_route_ok = (conn_rc == 0) && (wr_rc == static_cast<int64_t>(kNetLen)) &&
                             (rd_rc == static_cast<int64_t>(kNetLen)) &&
                             (std::memcmp(rx, kNetMsg, kNetLen) == 0) && (cl_rc == 0);
    }

    // 3) Server-backed VFS path "/srv/echo/ping": openat -> write -> read -> ioctl -> close
    (void)Kernel::MM::copy_to_user(proc->address_space(), kClientUserPage + 256U, kSrvPath,
                                   sizeof(kSrvPath));
    const int64_t vfs_fd =
        Kernel::Syscalls::sys_openat(AT_FDCWD, kClientUserPage + 256U, O_RDWR, 0644U);
    if (vfs_fd >= 0 &&
        SyscallRouter::is_proxy_handle(proc->fds().get_handle(static_cast<uint64_t>(vfs_fd)))) {
        constexpr char kFsMsg[] = "milo-fs";
        constexpr size_t kFsLen = sizeof(kFsMsg) - 1U;
        (void)Kernel::MM::copy_to_user(proc->address_space(), kClientUserPage + 320U, kFsMsg,
                                       kFsLen);
        const int64_t wr_rc = Kernel::Syscalls::sys_write(static_cast<uint64_t>(vfs_fd),
                                                          kClientUserPage + 320U, kFsLen);
        const int64_t rd_rc =
            Kernel::Syscalls::sys_read(static_cast<uint64_t>(vfs_fd), kClientUserPage + 384U, 32U);
        char rx[32]{};
        (void)Kernel::MM::copy_from_user(proc->address_space(), rx, kClientUserPage + 384U, kFsLen);
        const int64_t io_rc =
            Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(vfs_fd), kEchoIoctlReq, 0U);
        const int64_t cl_rc = Kernel::Syscalls::sys_close(static_cast<uint64_t>(vfs_fd));
        args->vfs_route_ok =
            (wr_rc == static_cast<int64_t>(kFsLen)) && (rd_rc == static_cast<int64_t>(kFsLen)) &&
            (std::memcmp(rx, kFsMsg, kFsLen) == 0) && (io_rc == 42) && (cl_rc == 0);
    }

    // 4) Server-backed custom syscall route via SyscallRouter::dispatch_extended
    const uint64_t custom_args[6] = {17ULL, 25ULL, 0ULL, 0ULL, 0ULL, 0ULL};
    int64_t custom_ret = 0;
    const bool claimed =
        SyscallRouter::dispatch_extended(kCustomSyscallNr, custom_args, custom_ret);
    args->custom_nr_ok = claimed && (custom_ret == 42);

    // Ask server to stop and wait until net.tcpip transitions to Stopped
    __atomic_store_n(&args->srv_args->stop_requested, true, __ATOMIC_RELEASE);
    for (size_t attempt = 0U; attempt < 200000U; ++attempt) {
        if (ServiceRegistry::query_state(kNetSvcName) == ServiceState::Stopped) {
            break;
        }
        HAL::get_cpu().cpu_relax();
        Kernel::Scheduler::yield();
    }

    // Verify clean post-exit fallback across socket, VFS path, and custom syscall routes
    const int64_t net_down = Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0);
    const int64_t fs_down =
        Kernel::Syscalls::sys_openat(AT_FDCWD, kClientUserPage + 256U, O_RDWR, 0644U);
    int64_t nr_down = 0;
    const bool nr_claimed =
        SyscallRouter::dispatch_extended(kCustomSyscallNr, custom_args, nr_down);
    args->post_exit_fallback_ok = (net_down == ERR_ENETDOWN) && (fs_down == ERR_ENETDOWN) &&
                                  nr_claimed && (nr_down == ERR_ENETDOWN);

    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

} // namespace

void cmd_test_sys_route() noexcept {
    Kernel::Log::info(kTestTag, "Running Ring-0 vs. Userspace Server Syscall Routing Suite...");

    const size_t procs_before = Kernel::Process::Process::active_count();
    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();

    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();

    // 1) Ring-0 core syscall protection check
    assert_test(SyscallRouter::is_ring0_core_syscall(63U) &&
                    SyscallRouter::is_ring0_core_syscall(222U) &&
                    SyscallRouter::register_syscall_route(63U, kNetSvcName, ServiceKind::Generic,
                                                          1U) == ERR_EPERM,
                "SyscallRouter blocks userspace hijacking of Ring-0 core syscalls");

    // 2) Concurrent local primitive + server-backed AF_INET, VFS path, and custom syscall routing
    auto* const srv = Kernel::Process::Process::create(0U);
    auto* const cli = Kernel::Process::Process::create(0U);
    bool cli_mapped = false;
    if (cli != nullptr) {
        auto as_res = Kernel::MM::AddressSpace::create();
        if (as_res.is_ok()) {
            cli->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            const uintptr_t page_pa = Kernel::MM::alloc_frame();
            if (page_pa != 0U) {
                cli_mapped = cli->address_space().map_user_page(
                    kClientUserPage, page_pa,
                    HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write);
                if (!cli_mapped) {
                    Kernel::MM::free_frame(page_pa);
                }
            }
        }
    }
    assert_test(srv != nullptr && cli != nullptr && cli_mapped,
                "Allocated syscall routing server/client tasks and client user buffer");

    if (srv != nullptr && cli != nullptr && cli_mapped) {
        RouterServerArgs srv_args{};
        RouterClientArgs cli_args{};
        cli_args.srv_args = &srv_args;

        HAL::Test::init_kernel_thread_context(srv->kctx(), srv->kstack_top(), &router_server_entry,
                                              reinterpret_cast<uintptr_t>(&srv_args));
        srv->set_kctx_initialized(true);

        HAL::Test::init_kernel_thread_context(cli->kctx(), cli->kstack_top(), &router_client_entry,
                                              reinterpret_cast<uintptr_t>(&cli_args));
        cli->set_kctx_initialized(true);

        Kernel::Scheduler::enqueue(srv);
        Kernel::Scheduler::enqueue(cli);
        while (srv->state() != Kernel::Process::ProcessState::Zombie ||
               cli->state() != Kernel::Process::ProcessState::Zombie) {
            Kernel::Scheduler::run_until_idle();
        }

        assert_test(cli_args.done && srv_args.done && cli_args.local_unix_ok &&
                        cli_args.net_route_ok,
                    "AF_INET sockets routed to net.tcpip server alongside local AF_UNIX sockets");
        assert_test(cli_args.vfs_route_ok && cli_args.custom_nr_ok,
                    "VFS path-prefix and custom syscall routes completed over Ring-0 IPC");
        assert_test(cli_args.post_exit_fallback_ok,
                    "Stopped optional server returned clean ENETDOWN across all routed paths");
    }

    Kernel::MM::AddressSpace::activate_root(orig_root);
    if (srv != nullptr) {
        Kernel::Process::Process::destroy(*srv);
    }
    if (cli != nullptr) {
        Kernel::Process::Process::destroy(*cli);
    }

    SyscallRouter::reset();
    ServiceRegistry::reset();
    assert_test(SyscallRouter::active_proxy_handle_count() == 0U &&
                    SyscallRouter::syscall_route_count() == 0U &&
                    SyscallRouter::path_route_count() == 0U &&
                    ServiceRegistry::active_service_count() == 0U &&
                    Kernel::Process::Process::active_count() == procs_before,
                "SyscallRouter, proxy handles, and processes returned cleanly to baseline");
}

} // namespace Kernel::Shell::Tests
