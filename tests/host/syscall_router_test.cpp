// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/mmu.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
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
#include <snitch/snitch.hpp>

namespace {

using Kernel::IPC::Endpoint;
using Kernel::IPC::ServiceRegistry;
using Kernel::Syscalls::SyscallRouter;
using namespace Kernel::UAPI;

constexpr uint64_t kSysSocket = 198U;
constexpr uint64_t kSysBind = 200U;
constexpr uint64_t kSysListen = 201U;
constexpr uint64_t kSysConnect = 203U;
constexpr uint64_t kSysGetsockname = 204U;
constexpr uint64_t kSysSendto = 206U;
constexpr uint64_t kSysRecvfrom = 207U;
constexpr uint64_t kSysSetsockopt = 208U;
constexpr uint64_t kSysGetsockopt = 209U;
constexpr uint64_t kSysShutdown = 210U;
constexpr uint64_t kCustomSyscallNr = 600U;
constexpr uint64_t kEchoIoctlReq = 0x5401U;

class ScopedStdioOverride final {
  public:
    explicit ScopedStdioOverride(Kernel::Process::StdioInitFn fn) noexcept
        : m_prev(Kernel::Process::default_stdio_initializer()) {
        Kernel::Process::set_default_stdio_initializer(fn);
    }
    ~ScopedStdioOverride() noexcept { Kernel::Process::set_default_stdio_initializer(m_prev); }

    ScopedStdioOverride(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride& operator=(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride(ScopedStdioOverride&&) = delete;
    ScopedStdioOverride& operator=(ScopedStdioOverride&&) = delete;

  private:
    Kernel::Process::StdioInitFn m_prev{nullptr};
};

struct MockServerContext {
    Endpoint* ep{nullptr};
    Kernel::Process::Process* caller{nullptr};
    uint8_t buf[SYSCALL_PROXY_MAX_REQ_DATA]{};
    size_t buf_len{0U};
    uint8_t bound_addr[16]{};
    size_t bound_addr_len{0U};
    uint32_t opt_val{0U};
    uint32_t close_count{0U};
    uint32_t shutdown_count{0U};
    uint32_t ioctl_count{0U};
    uint64_t next_handle{100ULL};
};

MockServerContext* g_active_mock_srv = nullptr;

void pump_mock_server_once() noexcept {
    auto* const ctx = g_active_mock_srv;
    if (ctx == nullptr || ctx->ep == nullptr) {
        return;
    }

    ipc_message req_msg{};
    while (ctx->ep->recv(req_msg, IPC_TIMEOUT_IMMEDIATE) == 0) {
        syscall_proxy_request preq{};
        const size_t copy_len = (req_msg.header.payload_len <= sizeof(preq))
                                    ? req_msg.header.payload_len
                                    : sizeof(preq);
        std::memcpy(&preq, req_msg.payload, copy_len);

        if (req_msg.header.opcode == SYSCALL_PROXY_OP_FD_CLOSE) {
            ++ctx->close_count;
            continue;
        }

        syscall_proxy_reply preply{};
        switch (req_msg.header.opcode) {
        case SYSCALL_PROXY_OP_OPEN: {
            preply.result = 0;
            preply.remote_handle = ctx->next_handle++;
            preply.flags = SYSCALL_PROXY_REPLY_CREATE_FD;
            break;
        }
        case SYSCALL_PROXY_OP_FD_WRITE: {
            const size_t n = (preq.data_len <= sizeof(ctx->buf)) ? preq.data_len : sizeof(ctx->buf);
            std::memcpy(ctx->buf, preq.data, n);
            ctx->buf_len = n;
            preply.result = static_cast<int64_t>(n);
            break;
        }
        case SYSCALL_PROXY_OP_FD_READ: {
            const size_t want = static_cast<size_t>(preq.args[0]);
            const size_t n = (ctx->buf_len < want) ? ctx->buf_len : want;
            if (n > 0U) {
                std::memcpy(preply.data, ctx->buf, n);
            }
            preply.data_len = static_cast<uint32_t>(n);
            preply.result = static_cast<int64_t>(n);
            break;
        }
        case SYSCALL_PROXY_OP_FD_IOCTL: {
            ++ctx->ioctl_count;
            preply.result = (preq.args[0] == kEchoIoctlReq) ? 42 : ERR_ENOTTY;
            break;
        }
        case SYSCALL_PROXY_OP_SOCK_OP: {
            switch (preq.syscall_num) {
            case kSysSocket:
                preply.result = 0;
                preply.remote_handle = ctx->next_handle++;
                preply.flags = SYSCALL_PROXY_REPLY_CREATE_FD | SYSCALL_PROXY_REPLY_IS_SOCKET;
                break;
            case kSysBind:
            case kSysConnect: {
                const size_t alen = (preq.data_len <= sizeof(ctx->bound_addr))
                                        ? preq.data_len
                                        : sizeof(ctx->bound_addr);
                std::memcpy(ctx->bound_addr, preq.data, alen);
                ctx->bound_addr_len = alen;
                preply.result = 0;
                break;
            }
            case kSysListen:
                preply.result = 0;
                break;
            case kSysGetsockname:
                std::memcpy(preply.data, ctx->bound_addr, ctx->bound_addr_len);
                preply.data_len = static_cast<uint32_t>(ctx->bound_addr_len);
                preply.aux = static_cast<uint32_t>(ctx->bound_addr_len);
                preply.result = 0;
                break;
            case kSysSendto: {
                const size_t msg_len = static_cast<size_t>(preq.args[0]);
                const size_t n = (msg_len <= sizeof(ctx->buf)) ? msg_len : sizeof(ctx->buf);
                std::memcpy(ctx->buf, preq.data, n);
                ctx->buf_len = n;
                preply.result = static_cast<int64_t>(n);
                break;
            }
            case kSysRecvfrom: {
                const size_t want = static_cast<size_t>(preq.args[0]);
                const size_t n = (ctx->buf_len < want) ? ctx->buf_len : want;
                std::memcpy(preply.data, ctx->buf, n);
                std::memcpy(preply.data + n, ctx->bound_addr, ctx->bound_addr_len);
                preply.data_len = static_cast<uint32_t>(n + ctx->bound_addr_len);
                preply.aux = static_cast<uint32_t>(ctx->bound_addr_len);
                preply.result = static_cast<int64_t>(n);
                break;
            }
            case kSysSetsockopt:
                if (preq.data_len >= sizeof(uint32_t)) {
                    std::memcpy(&ctx->opt_val, preq.data, sizeof(uint32_t));
                }
                preply.result = 0;
                break;
            case kSysGetsockopt:
                std::memcpy(preply.data, &ctx->opt_val, sizeof(uint32_t));
                preply.data_len = sizeof(uint32_t);
                preply.aux = sizeof(uint32_t);
                preply.result = 0;
                break;
            case kSysShutdown:
                ++ctx->shutdown_count;
                preply.result = 0;
                break;
            default:
                preply.result = ERR_ENOSYS;
                break;
            }
            break;
        }
        case SYSCALL_PROXY_OP_DISPATCH: {
            if (preq.syscall_num == kCustomSyscallNr) {
                preply.result = static_cast<int64_t>(preq.args[0] + preq.args[1]);
            } else {
                preply.result = ERR_ENOSYS;
            }
            break;
        }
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
        (void)ctx->ep->reply(resp);
    }

    if (ctx->caller != nullptr) {
        Kernel::Scheduler::remove(ctx->caller);
        ctx->caller->set_state(Kernel::Process::ProcessState::Running);
        Kernel::Process::Process::set_current(ctx->caller);
    }
}

void init_router_host_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
    Kernel::MM::heap_init();
    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::tmpfs_reset();
    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);

    SyscallRouter::reset();
    ServiceRegistry::reset();
    Endpoint::reset_registry();
    Kernel::Process::Process::set_current(nullptr);
    g_active_mock_srv = nullptr;
}

Kernel::Process::Process* create_user_proc(uintptr_t& out_page_va) noexcept {
    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        return nullptr;
    }
    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t kPageVa = 0x20000000ULL;
    const uintptr_t frame_pa = Kernel::MM::alloc_frame();
    if (frame_pa == 0U ||
        !proc->address_space().map_user_page(kPageVa, frame_pa,
                                             HAL::PageFlags::User | HAL::PageFlags::Read |
                                                 HAL::PageFlags::Write)) {
        if (frame_pa != 0U) {
            Kernel::MM::free_frame(frame_pa);
        }
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    out_page_va = kPageVa;
    return proc;
}

} // namespace

TEST_CASE("SyscallRouter protects Ring-0 core syscalls and enforces route ownership",
          "[syscalls][router]") {
    init_router_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    CHECK(SyscallRouter::is_ring0_core_syscall(63U));  // read
    CHECK(SyscallRouter::is_ring0_core_syscall(222U)); // mmap
    CHECK(SyscallRouter::is_ring0_core_syscall(93U));  // exit
    CHECK(SyscallRouter::is_ring0_core_syscall(SYS_MILO_IPC_CREATE));
    CHECK(SyscallRouter::is_ring0_core_syscall(SYS_MILO_SVC_ROUTE));
    CHECK(!SyscallRouter::is_ring0_core_syscall(kCustomSyscallNr));

    // Direct core syscall hijack and invalid path prefixes are rejected
    CHECK(SyscallRouter::register_syscall_route(63U, "evil.srv", ServiceKind::Generic, 1U) ==
          ERR_EPERM);
    CHECK(SyscallRouter::register_path_route("/", "evil.fs", ServiceKind::Filesystem, 1U) ==
          ERR_EINVAL);
    CHECK(SyscallRouter::register_path_route("/srv/", "evil.fs", ServiceKind::Filesystem, 1U) ==
          ERR_EINVAL);
    CHECK(SyscallRouter::register_path_route("/srv/../etc", "evil.fs", ServiceKind::Filesystem,
                                             1U) == ERR_EINVAL);

    uintptr_t srv_va = 0U;
    uintptr_t other_va = 0U;
    auto* const srv = create_user_proc(srv_va);
    auto* const other = create_user_proc(other_va);
    REQUIRE(srv != nullptr);
    REQUIRE(other != nullptr);

    // Owner registers service "opt.calc"
    Kernel::Process::Process::set_current(srv);
    const int64_t ep_fd = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(ep_fd >= 0);

    service_desc sdesc{};
    std::memcpy(sdesc.name, "opt.calc", 9U);
    sdesc.kind = static_cast<uint32_t>(ServiceKind::Generic);
    sdesc.flags = SERVICE_FLAG_OPTIONAL;
    sdesc.endpoint_fd = static_cast<int32_t>(ep_fd);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &sdesc, sizeof(sdesc)) == 0);
    REQUIRE(Kernel::Syscalls::sys_milo_svc_register(srv_va) == 0);

    // Non-owner cannot bind a route for srv's service
    Kernel::Process::Process::set_current(other);
    service_route_desc rdesc{};
    rdesc.syscall_num = kCustomSyscallNr;
    rdesc.route_type = static_cast<uint32_t>(ServiceRouteType::SyscallNumber);
    std::memcpy(rdesc.service_name, "opt.calc", 9U);
    REQUIRE(Kernel::MM::copy_to_user(other->address_space(), other_va, &rdesc, sizeof(rdesc)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_route(other_va) == ERR_EPERM);

    // Owner succeeds binding and unregistering via sys_milo_svc_route
    Kernel::Process::Process::set_current(srv);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &rdesc, sizeof(rdesc)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_route(srv_va) == 0);
    CHECK(SyscallRouter::syscall_route_count() == 1U);

    // Non-owner cannot unregister srv's route
    Kernel::Process::Process::set_current(other);
    rdesc.flags = SERVICE_ROUTE_FLAG_UNREGISTER;
    REQUIRE(Kernel::MM::copy_to_user(other->address_space(), other_va, &rdesc, sizeof(rdesc)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_route(other_va) == ERR_EPERM);

    // Owner unregisters cleanly
    Kernel::Process::Process::set_current(srv);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &rdesc, sizeof(rdesc)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_route(srv_va) == 0);
    CHECK(SyscallRouter::syscall_route_count() == 0U);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*srv);
    Kernel::Process::Process::destroy(*other);
    SyscallRouter::reset();
    ServiceRegistry::reset();
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("AF_INET sockets route to userspace net.tcpip server alongside local AF_UNIX sockets",
          "[syscalls][router][net]") {
    init_router_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    uintptr_t srv_va = 0U;
    uintptr_t cli_va = 0U;
    auto* const srv = create_user_proc(srv_va);
    auto* const cli = create_user_proc(cli_va);
    REQUIRE(srv != nullptr);
    REQUIRE(cli != nullptr);

    // Before net.tcpip is loaded, local AF_INET/AF_INET6/AF_UNIX work
    Kernel::Process::Process::set_current(cli);
    const int64_t inet6_fd = Kernel::Syscalls::sys_socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(inet6_fd >= 0);
    if (inet6_fd >= 0) {
        CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(inet6_fd)) == 0);
    }
    const int64_t local_inet_fd = Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(local_inet_fd >= 0);
    CHECK(!SyscallRouter::is_proxy_socket(
        cli->fds().get_handle(static_cast<uint64_t>(local_inet_fd))));
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(local_inet_fd)) == 0);
    const int64_t local_unix_fd = Kernel::Syscalls::sys_socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(local_unix_fd >= 0);
    CHECK(!SyscallRouter::is_proxy_socket(
        cli->fds().get_handle(static_cast<uint64_t>(local_unix_fd))));
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(local_unix_fd)) == 0);

    // Start mock net.tcpip userspace server
    Kernel::Process::Process::set_current(srv);
    const int64_t srv_ep_fd = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(srv_ep_fd >= 0);
    auto* const srv_ep =
        Endpoint::from_handle(srv->fds().get_handle(static_cast<uint64_t>(srv_ep_fd)));
    REQUIRE(srv_ep != nullptr);

    service_desc net_desc{};
    std::memcpy(net_desc.name, SVC_NAME_NET_TCPIP, std::strlen(SVC_NAME_NET_TCPIP) + 1U);
    net_desc.kind = static_cast<uint32_t>(ServiceKind::NetStack);
    net_desc.flags = SERVICE_FLAG_OPTIONAL;
    net_desc.endpoint_fd = static_cast<int32_t>(srv_ep_fd);
    net_desc.fallback_errno = static_cast<int32_t>(ERR_ENETDOWN);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &net_desc, sizeof(net_desc)) ==
            0);
    REQUIRE(Kernel::Syscalls::sys_milo_svc_register(srv_va) == 0);

    MockServerContext mock_ctx{};
    mock_ctx.ep = srv_ep;
    mock_ctx.caller = cli;
    g_active_mock_srv = &mock_ctx;
    HostTest::set_switch_callback(pump_mock_server_once);

    // Client opens AF_INET socket -> routed to net.tcpip and wrapped in a proxy socket FD
    Kernel::Process::Process::set_current(cli);
    const int64_t inet_fd_i64 = Kernel::Syscalls::sys_socket(
        AF_INET, static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) | 0x80000U), 0);
    REQUIRE(inet_fd_i64 >= 0);
    const auto inet_fd = static_cast<uint64_t>(inet_fd_i64);
    CHECK(SyscallRouter::is_proxy_socket(cli->fds().get_handle(inet_fd)));
    CHECK(SyscallRouter::active_proxy_handle_count() == 1U);

    // connect + getsockname
    const uint8_t fake_sockaddr[16] = {2U, 0U, 0x1FU, 0x90U, 127U, 0U, 0U, 1U};
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va, fake_sockaddr,
                                     sizeof(fake_sockaddr)) == 0);
    CHECK(Kernel::Syscalls::sys_connect(inet_fd, cli_va, sizeof(fake_sockaddr)) == 0);

    const linux_socklen_t out_len_init = 16U;
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 64U, &out_len_init,
                                     sizeof(out_len_init)) == 0);
    CHECK(Kernel::Syscalls::sys_getsockname(inet_fd, cli_va + 128U, cli_va + 64U) == 0);
    uint8_t got_addr[16]{};
    REQUIRE(Kernel::MM::copy_from_user(cli->address_space(), got_addr, cli_va + 128U,
                                       sizeof(got_addr)) == 0);
    CHECK(std::memcmp(got_addr, fake_sockaddr, sizeof(fake_sockaddr)) == 0);

    // Standard POSIX write/read routed transparently via ServerProxyFile
    const char kPayload[] = "hello-tcpip";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 256U, kPayload,
                                     sizeof(kPayload) - 1U) == 0);
    CHECK(Kernel::Syscalls::sys_write(inet_fd, cli_va + 256U, sizeof(kPayload) - 1U) ==
          static_cast<int64_t>(sizeof(kPayload) - 1U));
    CHECK(Kernel::Syscalls::sys_read(inet_fd, cli_va + 384U, 32U) ==
          static_cast<int64_t>(sizeof(kPayload) - 1U));
    char rx_buf[32]{};
    REQUIRE(Kernel::MM::copy_from_user(cli->address_space(), rx_buf, cli_va + 384U,
                                       sizeof(kPayload) - 1U) == 0);
    CHECK(std::memcmp(rx_buf, kPayload, sizeof(kPayload) - 1U) == 0);

    // sendto/recvfrom + setsockopt/getsockopt + shutdown
    const char kDgram[] = "udp-frame";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 512U, kDgram,
                                     sizeof(kDgram) - 1U) == 0);
    CHECK(Kernel::Syscalls::sys_sendto(inet_fd, cli_va + 512U, sizeof(kDgram) - 1U, 0, cli_va,
                                       sizeof(fake_sockaddr)) ==
          static_cast<int64_t>(sizeof(kDgram) - 1U));
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 64U, &out_len_init,
                                     sizeof(out_len_init)) == 0);
    CHECK(Kernel::Syscalls::sys_recvfrom(inet_fd, cli_va + 640U, 32U, 0, cli_va + 768U,
                                         cli_va + 64U) ==
          static_cast<int64_t>(sizeof(kDgram) - 1U));
    char rx_dgram[32]{};
    REQUIRE(Kernel::MM::copy_from_user(cli->address_space(), rx_dgram, cli_va + 640U,
                                       sizeof(kDgram) - 1U) == 0);
    CHECK(std::memcmp(rx_dgram, kDgram, sizeof(kDgram) - 1U) == 0);

    const uint32_t opt_in = 8192U;
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 896U, &opt_in,
                                     sizeof(opt_in)) == 0);
    CHECK(Kernel::Syscalls::sys_setsockopt(inet_fd, 1, 7, cli_va + 896U, sizeof(opt_in)) == 0);
    const linux_socklen_t opt_len = sizeof(uint32_t);
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 904U, &opt_len,
                                     sizeof(opt_len)) == 0);
    CHECK(Kernel::Syscalls::sys_getsockopt(inet_fd, 1, 7, cli_va + 912U, cli_va + 904U) == 0);
    uint32_t opt_out = 0U;
    REQUIRE(Kernel::MM::copy_from_user(cli->address_space(), &opt_out, cli_va + 912U,
                                       sizeof(opt_out)) == 0);
    CHECK(opt_out == opt_in);

    CHECK(Kernel::Syscalls::sys_shutdown(inet_fd, 2) == 0);
    CHECK(mock_ctx.shutdown_count == 1U);

    // Closing the proxy FD notifies the server and frees the proxy handle
    CHECK(Kernel::Syscalls::sys_close(inet_fd) == 0);
    pump_mock_server_once();
    CHECK(mock_ctx.close_count == 1U);
    CHECK(SyscallRouter::active_proxy_handle_count() == 0U);

    // Server exit transitions net.tcpip to Stopped -> AF_INET cleanly returns ENETDOWN
    HostTest::set_switch_callback(nullptr);
    g_active_mock_srv = nullptr;
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*srv);

    Kernel::Process::Process::set_current(cli);
    CHECK(Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0) == ERR_ENETDOWN);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*cli);
    SyscallRouter::reset();
    ServiceRegistry::reset();
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("Path-prefix and custom syscall routes dispatch cleanly alongside local VFS primitives",
          "[syscalls][router][vfs]") {
    init_router_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    uintptr_t srv_va = 0U;
    uintptr_t cli_va = 0U;
    auto* const srv = create_user_proc(srv_va);
    auto* const cli = create_user_proc(cli_va);
    REQUIRE(srv != nullptr);
    REQUIRE(cli != nullptr);

    // Register "vfs.echo" service and bind both "/srv/echo" path prefix and custom syscall 600
    Kernel::Process::Process::set_current(srv);
    const int64_t srv_ep_fd = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(srv_ep_fd >= 0);
    auto* const srv_ep =
        Endpoint::from_handle(srv->fds().get_handle(static_cast<uint64_t>(srv_ep_fd)));
    REQUIRE(srv_ep != nullptr);

    service_desc desc{};
    std::memcpy(desc.name, "vfs.echo", 9U);
    desc.kind = static_cast<uint32_t>(ServiceKind::Filesystem);
    desc.flags = SERVICE_FLAG_OPTIONAL;
    desc.endpoint_fd = static_cast<int32_t>(srv_ep_fd);
    desc.fallback_errno = static_cast<int32_t>(ERR_ENOSYS);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &desc, sizeof(desc)) == 0);
    REQUIRE(Kernel::Syscalls::sys_milo_svc_register(srv_va) == 0);

    service_route_desc path_route{};
    path_route.route_type = static_cast<uint32_t>(ServiceRouteType::PathPrefix);
    std::memcpy(path_route.service_name, "vfs.echo", 9U);
    std::memcpy(path_route.path_prefix, "/srv/echo", 10U);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &path_route,
                                     sizeof(path_route)) == 0);
    REQUIRE(Kernel::Syscalls::sys_milo_svc_route(srv_va) == 0);

    service_route_desc nr_route{};
    nr_route.route_type = static_cast<uint32_t>(ServiceRouteType::SyscallNumber);
    nr_route.syscall_num = kCustomSyscallNr;
    std::memcpy(nr_route.service_name, "vfs.echo", 9U);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &nr_route, sizeof(nr_route)) ==
            0);
    REQUIRE(Kernel::Syscalls::sys_milo_svc_route(srv_va) == 0);

    MockServerContext mock_ctx{};
    mock_ctx.ep = srv_ep;
    mock_ctx.caller = cli;
    g_active_mock_srv = &mock_ctx;
    HostTest::set_switch_callback(pump_mock_server_once);

    // 1) Server-backed path "/srv/echo/item" routes openat/write/read/ioctl/close through IPC
    Kernel::Process::Process::set_current(cli);
    const char kSrvPath[] = "/srv/echo/item";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va, kSrvPath, sizeof(kSrvPath)) ==
            0);
    const int64_t srv_fd_i64 = Kernel::Syscalls::sys_openat(AT_FDCWD, cli_va, O_RDWR, 0644U);
    REQUIRE(srv_fd_i64 >= 0);
    const auto srv_fd = static_cast<uint64_t>(srv_fd_i64);
    CHECK(SyscallRouter::is_proxy_handle(cli->fds().get_handle(srv_fd)));
    CHECK(!SyscallRouter::is_proxy_socket(cli->fds().get_handle(srv_fd)));

    const char kMsg[] = "routed-vfs";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 64U, kMsg, sizeof(kMsg) - 1U) ==
            0);
    CHECK(Kernel::Syscalls::sys_write(srv_fd, cli_va + 64U, sizeof(kMsg) - 1U) ==
          static_cast<int64_t>(sizeof(kMsg) - 1U));
    CHECK(Kernel::Syscalls::sys_read(srv_fd, cli_va + 128U, 32U) ==
          static_cast<int64_t>(sizeof(kMsg) - 1U));
    char got_vfs[32]{};
    REQUIRE(Kernel::MM::copy_from_user(cli->address_space(), got_vfs, cli_va + 128U,
                                       sizeof(kMsg) - 1U) == 0);
    CHECK(std::memcmp(got_vfs, kMsg, sizeof(kMsg) - 1U) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(srv_fd, kEchoIoctlReq, 0U) == 42);
    CHECK(mock_ctx.ioctl_count == 1U);
    CHECK(Kernel::Syscalls::sys_close(srv_fd) == 0);
    pump_mock_server_once();
    CHECK(mock_ctx.close_count == 1U);

    // 2) Local "/tmp/local.txt" still uses in-tree tmpfs unaffected by server path routes
    const char kLocalPath[] = "/tmp/local.txt";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 256U, kLocalPath,
                                     sizeof(kLocalPath)) == 0);
    const int64_t local_fd =
        Kernel::Syscalls::sys_openat(AT_FDCWD, cli_va + 256U, O_CREAT | O_RDWR, 0644U);
    REQUIRE(local_fd >= 0);
    CHECK(!SyscallRouter::is_proxy_handle(cli->fds().get_handle(static_cast<uint64_t>(local_fd))));
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(local_fd)) == 0);

    // 3) Custom syscall route dispatches cleanly via SyscallRouter::dispatch_extended
    const uint64_t custom_args[6] = {19ULL, 23ULL, 0ULL, 0ULL, 0ULL, 0ULL};
    int64_t custom_ret = 0;
    CHECK(SyscallRouter::dispatch_extended(kCustomSyscallNr, custom_args, custom_ret));
    CHECK(custom_ret == 42);

    // 4) After server exits, both path route and custom syscall route return clean ERR_ENOSYS
    HostTest::set_switch_callback(nullptr);
    g_active_mock_srv = nullptr;
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*srv);

    Kernel::Process::Process::set_current(cli);
    CHECK(Kernel::Syscalls::sys_openat(AT_FDCWD, cli_va, O_RDWR, 0644U) == ERR_ENOSYS);
    CHECK(SyscallRouter::dispatch_extended(kCustomSyscallNr, custom_args, custom_ret));
    CHECK(custom_ret == ERR_ENOSYS);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*cli);
    SyscallRouter::reset();
    ServiceRegistry::reset();
    CHECK(SyscallRouter::active_proxy_handle_count() == 0U);
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("SyscallRouter registration validation, unknown extended syscall, and cleanup",
          "[syscall][router][edge]") {
    init_router_host_env();

    // Unregistered extended syscall returns false
    uint64_t args[6]{};
    int64_t ret = 0;
    CHECK_FALSE(SyscallRouter::dispatch_extended(9999U, args, ret));

    // Register path route & syscall route validation
    const auto kind0 = static_cast<Kernel::UAPI::ServiceKind>(0);
    CHECK(SyscallRouter::register_path_route(nullptr, "", kind0, 0U) != 0);
    CHECK(SyscallRouter::register_syscall_route(1000U, nullptr, kind0, 0U) != 0);
    CHECK(SyscallRouter::unregister_path_route("/missing", 0U) != 0);
    CHECK(SyscallRouter::unregister_syscall_route(9999U, 0U) != 0);

    // Cleanup on process exit
    auto* const p = Kernel::Process::Process::create(0U);
    REQUIRE(p != nullptr);
    SyscallRouter::on_process_exit(p->pid());
    Kernel::Process::Process::destroy(*p);
    SyscallRouter::reset();
    ServiceRegistry::reset();
}
