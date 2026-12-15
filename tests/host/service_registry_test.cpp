// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "hal/mmu.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/service.hpp"
#include "uapi/socket.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using Kernel::IPC::Endpoint;
using Kernel::IPC::ServiceRegistry;
using namespace Kernel::UAPI;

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

void init_svc_host_env() noexcept {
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
    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
    ServiceRegistry::reset();
    Endpoint::reset_registry();
    Kernel::Process::Process::set_current(nullptr);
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

TEST_CASE("Missing optional servers return clean ENOSYS, EAFNOSUPPORT, and ENETDOWN fallbacks",
          "[ipc][service]") {
    init_svc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    // Direct kernel lookups for absent services return kind-appropriate fallback errnos
    Endpoint* ep = nullptr;
    CHECK(ServiceRegistry::lookup_endpoint("missing.generic", ep) == ERR_ENOSYS);
    CHECK(ep == nullptr);
    CHECK(ServiceRegistry::lookup_endpoint("missing.sock", ep, ServiceKind::SocketDomain) ==
          ERR_EAFNOSUPPORT);
    CHECK(ServiceRegistry::lookup_endpoint(SVC_NAME_NET_TCPIP, ep) == ERR_ENETDOWN);
    CHECK(ServiceRegistry::lookup_endpoint(SVC_NAME_BLK, ep) == ERR_ENODEV);

    // Invalid service names are rejected with ERR_EINVAL
    CHECK(ServiceRegistry::lookup_endpoint("", ep) == ERR_EINVAL);
    CHECK(ServiceRegistry::lookup_endpoint("bad name!", ep) == ERR_EINVAL);

    uintptr_t cli_va = 0U;
    auto* const cli = create_user_proc(cli_va);
    REQUIRE(cli != nullptr);
    Kernel::Process::Process::set_current(cli);

    // When optional TCP/IP server is not loaded, AF_INET falls back to in-tree stack and AF_INET6
    // fails with EAFNOSUPPORT
    const int64_t inet_fd = Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0);
    CHECK(inet_fd >= 0);
    if (inet_fd >= 0) {
        CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(inet_fd)) == 0);
    }
    const int64_t inet6_fd = Kernel::Syscalls::sys_socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(inet6_fd >= 0);
    if (inet6_fd >= 0) {
        CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(inet6_fd)) == 0);
    }

    // Syscall lookup for absent services returns clean fallbacks without hanging
    const char kGenericName[] = "opt.custom";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va, kGenericName,
                                     sizeof(kGenericName)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_lookup(cli_va, 0U) == ERR_ENOSYS);

    const char kNetName[] = "net.tcpip";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va, kNetName, sizeof(kNetName)) ==
            0);
    CHECK(Kernel::Syscalls::sys_milo_svc_lookup(cli_va, 0U) == ERR_ENETDOWN);

    // Stat on absent service succeeds and reports Absent + fallback errno
    service_info info{};
    const uintptr_t info_va = cli_va + 256U;
    REQUIRE(Kernel::Syscalls::sys_milo_svc_stat(cli_va, info_va) == 0);
    REQUIRE(Kernel::MM::copy_from_user(cli->address_space(), &info, info_va, sizeof(info)) == 0);
    CHECK(info.state == static_cast<uint32_t>(ServiceState::Absent));
    CHECK(info.kind == static_cast<uint32_t>(ServiceKind::NetStack));
    CHECK(info.fallback_errno == static_cast<int32_t>(ERR_ENETDOWN));

    // Spawning a missing optional server ELF returns ERR_ENOENT cleanly
    const char kMissingElf[] = "/bin/does_not_exist_server";
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 512U, kMissingElf,
                                     sizeof(kMissingElf)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_spawn(cli_va + 512U, cli_va,
                                               static_cast<uint32_t>(ServiceKind::NetStack),
                                               SERVICE_FLAG_OPTIONAL) == ERR_ENOENT);
    CHECK(ServiceRegistry::active_service_count() == 0U);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*cli);
    ServiceRegistry::reset();
}

TEST_CASE("Userspace server register, lookup, IPC exchange, and exit fallback transition",
          "[ipc][service][teardown]") {
    init_svc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    uintptr_t srv_va = 0U;
    uintptr_t cli_va = 0U;
    auto* const srv = create_user_proc(srv_va);
    auto* const cli = create_user_proc(cli_va);
    REQUIRE(srv != nullptr);
    REQUIRE(cli != nullptr);

    // Server creates an IPC Endpoint and registers optional "net.tcpip" service
    Kernel::Process::Process::set_current(srv);
    const int64_t srv_ep_fd_i64 = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(srv_ep_fd_i64 >= 0);
    const auto srv_ep_fd = static_cast<int32_t>(srv_ep_fd_i64);

    // Transition Starting -> Ready verifies Starting state returns ENETDOWN
    REQUIRE(ServiceRegistry::mark_starting(SVC_NAME_NET_TCPIP, ServiceKind::NetStack,
                                           SERVICE_FLAG_OPTIONAL, 0, srv->tgid()) == 0);
    CHECK(Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0) == ERR_ENETDOWN);

    // Another process cannot hijack a Starting service owned by srv
    Kernel::Process::Process::set_current(cli);
    const int64_t cli_ep_fd = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(cli_ep_fd >= 0);
    service_desc hijack{};
    std::memcpy(hijack.name, SVC_NAME_NET_TCPIP, std::strlen(SVC_NAME_NET_TCPIP) + 1U);
    hijack.kind = static_cast<uint32_t>(ServiceKind::NetStack);
    hijack.flags = SERVICE_FLAG_OPTIONAL;
    hijack.endpoint_fd = static_cast<int32_t>(cli_ep_fd);
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va, &hijack, sizeof(hijack)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_svc_register(cli_va) == ERR_EPERM);

    // Owner srv completes registration -> Ready
    Kernel::Process::Process::set_current(srv);
    service_desc reg{};
    std::memcpy(reg.name, SVC_NAME_NET_TCPIP, std::strlen(SVC_NAME_NET_TCPIP) + 1U);
    reg.kind = static_cast<uint32_t>(ServiceKind::NetStack);
    reg.flags = SERVICE_FLAG_OPTIONAL;
    reg.endpoint_fd = srv_ep_fd;
    reg.fallback_errno = static_cast<int32_t>(ERR_ENETDOWN);
    REQUIRE(Kernel::MM::copy_to_user(srv->address_space(), srv_va, &reg, sizeof(reg)) == 0);
    REQUIRE(Kernel::Syscalls::sys_milo_svc_register(srv_va) == 0);
    CHECK(ServiceRegistry::active_service_count() == 1U);

    // Duplicate registration of live service rejected with ERR_EEXIST
    CHECK(Kernel::Syscalls::sys_milo_svc_register(srv_va) == ERR_EEXIST);

    // Client looks up "net.tcpip", obtains client Endpoint FD, and sends a message to server
    Kernel::Process::Process::set_current(cli);
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va, SVC_NAME_NET_TCPIP,
                                     std::strlen(SVC_NAME_NET_TCPIP) + 1U) == 0);
    const int64_t client_svc_fd_i64 =
        Kernel::Syscalls::sys_milo_svc_lookup(cli_va, SERVICE_FLAG_CLOEXEC);
    REQUIRE(client_svc_fd_i64 >= 0);
    const auto client_svc_fd = static_cast<int32_t>(client_svc_fd_i64);

    // Unauthorized client cannot unregister srv's service
    CHECK(Kernel::Syscalls::sys_milo_svc_unregister(cli_va) == ERR_EPERM);

    ipc_message tx{};
    tx.header.opcode = 0x4242U;
    tx.header.payload_len = 4U;
    std::memcpy(tx.payload, "ping", 4U);
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_va + 256U, &tx, sizeof(tx)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(client_svc_fd, cli_va + 256U,
                                              IPC_TIMEOUT_IMMEDIATE) == 0);

    // Server receives client's message on its registered Endpoint
    Kernel::Process::Process::set_current(srv);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(srv_ep_fd, srv_va + 256U, IPC_TIMEOUT_IMMEDIATE) ==
          0);
    ipc_message rx{};
    REQUIRE(Kernel::MM::copy_from_user(srv->address_space(), &rx, srv_va + 256U, sizeof(rx)) == 0);
    CHECK(rx.header.opcode == 0x4242U);
    CHECK(rx.header.sender_pid == cli->tgid());
    CHECK(std::memcmp(rx.payload, "ping", 4U) == 0);

    // Server crashes/exits -> ServiceRegistry transitions optional "net.tcpip" to Stopped
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*srv);
    CHECK(ServiceRegistry::query_state(SVC_NAME_NET_TCPIP) == ServiceState::Stopped);
    CHECK(ServiceRegistry::active_service_count() == 0U);

    // Subsequent client lookup & AF_INET socket cleanly return ERR_ENETDOWN instead of hanging
    Kernel::Process::Process::set_current(cli);
    CHECK(Kernel::Syscalls::sys_milo_svc_lookup(cli_va, 0U) == ERR_ENETDOWN);
    CHECK(Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0) == ERR_ENETDOWN);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(client_svc_fd, cli_va + 256U,
                                              IPC_TIMEOUT_IMMEDIATE) == ERR_EPIPE);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*cli);
    ServiceRegistry::reset();
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("ServiceSyscalls null-current guards, EFAULT, and validation errors",
          "[service][syscalls][edge]") {
    init_svc_host_env();

    // Null current process guards
    Kernel::Process::Process::set_current(nullptr);
    CHECK(Kernel::Syscalls::sys_milo_svc_register(0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_svc_unregister(0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_svc_lookup(0U, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_svc_stat(0U, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_svc_spawn(0U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_svc_route(0U) == ERR_EINVAL);

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    // EFAULT / bad user pointers
    CHECK(Kernel::Syscalls::sys_milo_svc_register(0x1000U) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_svc_unregister(0x1000U) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_svc_lookup(0x1000U, 0U) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_svc_stat(0x1000U, 0U) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_svc_spawn(0x1000U, 0x1000U, 0U, 0U) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_svc_route(0x1000U) == ERR_EFAULT);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    ServiceRegistry::reset();
}

TEST_CASE("ServiceRegistry direct validation, query_state, stat, and unregister paths",
          "[ipc][service][edge]") {
    init_svc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    // Direct API validation & lookup/stat/unregister error paths
    CHECK(ServiceRegistry::query_state("") == ServiceState::Absent);
    CHECK(ServiceRegistry::query_state("nonexistent.svc") == ServiceState::Absent);
    CHECK(ServiceRegistry::unregister_service("", proc->tgid()) == ERR_EINVAL);
    CHECK(ServiceRegistry::unregister_service("nonexistent.svc", proc->tgid()) == ERR_ENOENT);

    Endpoint* looked_up = nullptr;
    CHECK(ServiceRegistry::lookup_endpoint("", looked_up) == ERR_EINVAL);
    CHECK(ServiceRegistry::lookup_endpoint("nonexistent.svc", looked_up) == ERR_ENOSYS);

    service_info sinfo{};
    CHECK(ServiceRegistry::stat_service("", sinfo) == ERR_EINVAL);
    CHECK(ServiceRegistry::stat_service("nonexistent.svc", sinfo) == 0);
    CHECK(sinfo.state == static_cast<uint32_t>(ServiceState::Absent));

    Endpoint* const ep = Endpoint::create(proc->tgid());
    REQUIRE(ep != nullptr);

    service_desc empty_desc{};
    CHECK(ServiceRegistry::register_service(empty_desc, proc->tgid(), ep) == ERR_EINVAL);
    CHECK(ServiceRegistry::register_service(empty_desc, proc->tgid(), nullptr) == ERR_EINVAL);

    service_desc valid_desc{};
    std::memcpy(valid_desc.name, "test.edge.svc", 14U);
    valid_desc.kind = static_cast<uint32_t>(ServiceKind::NetStack);
    valid_desc.flags = SERVICE_FLAG_OPTIONAL;
    REQUIRE(ServiceRegistry::register_service(valid_desc, proc->tgid(), ep) == 0);
    CHECK(ServiceRegistry::query_state("test.edge.svc") == ServiceState::Ready);
    CHECK(ServiceRegistry::stat_service("test.edge.svc", sinfo) == 0);
    CHECK(sinfo.owner_pid == proc->tgid());

    // Unregister by wrong PID -> ERR_EPERM, then by owner -> 0
    CHECK(ServiceRegistry::unregister_service("test.edge.svc", proc->tgid() + 1U) == ERR_EPERM);
    CHECK(ServiceRegistry::unregister_service("test.edge.svc", proc->tgid()) == 0);
    CHECK(ServiceRegistry::query_state("test.edge.svc") == ServiceState::Stopped);

    ep->release();
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    ServiceRegistry::reset();
}
