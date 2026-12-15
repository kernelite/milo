// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "hal/platform.hpp"
#include "hal/test_hooks.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/service.hpp"
#include "uapi/socket.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

namespace {

using Kernel::IPC::Endpoint;
using Kernel::IPC::ServiceRegistry;
using namespace Kernel::UAPI;

constexpr char kEchoSvcName[] = "test.echo.svc";
constexpr uint32_t kEchoOpcode = 0xEC40U;

struct EchoServerArgs {
    int64_t reg_rc{-1};
    int64_t recv_rc{-1};
    int64_t reply_rc{-1};
    bool done{false};
};

struct EchoClientArgs {
    int64_t call_rc{-1};
    uint32_t reply_val{0U};
    int64_t post_exit_lookup_rc{0};
    bool done{false};
};

void echo_server_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<EchoServerArgs*>(raw_arg);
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
    std::memcpy(desc.name, kEchoSvcName, sizeof(kEchoSvcName));
    desc.kind = static_cast<uint32_t>(ServiceKind::Generic);
    desc.flags = SERVICE_FLAG_OPTIONAL;
    desc.fallback_errno = static_cast<int32_t>(ERR_ENOSYS);

    args->reg_rc = ServiceRegistry::register_service(desc, proc->tgid(), ep);
    if (args->reg_rc == 0) {
        ipc_message req{};
        args->recv_rc = ep->recv(req, IPC_NO_TIMEOUT);
        if (args->recv_rc == 0 && req.header.opcode == kEchoOpcode) {
            uint32_t in_val = 0U;
            if (req.header.payload_len >= sizeof(in_val)) {
                std::memcpy(&in_val, req.payload, sizeof(in_val));
            }
            const uint32_t out_val = in_val + 100U;
            ipc_message resp{};
            resp.header.opcode = req.header.opcode;
            resp.header.reply_token = req.header.reply_token;
            resp.header.payload_len = sizeof(out_val);
            resp.header.status = 0;
            std::memcpy(resp.payload, &out_val, sizeof(out_val));
            args->reply_rc = ep->reply(resp);
        }
    }

    ep->release();
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
    // Exiting triggers Endpoint::on_process_exit() and ServiceRegistry::on_process_exit().
}

void echo_client_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<EchoClientArgs*>(raw_arg);
    if (args == nullptr) {
        return;
    }

    // Wait briefly until server registers kEchoSvcName
    Endpoint* ep = nullptr;
    for (size_t attempt = 0U; attempt < 200U; ++attempt) {
        const int64_t lrc = ServiceRegistry::lookup_endpoint(kEchoSvcName, ep);
        if (lrc == 0 && ep != nullptr) {
            break;
        }
        Kernel::Scheduler::yield();
    }

    if (ep != nullptr) {
        const uint32_t val = 23U;
        ipc_message req{};
        req.header.opcode = kEchoOpcode;
        req.header.payload_len = sizeof(val);
        std::memcpy(req.payload, &val, sizeof(val));

        ipc_message resp{};
        args->call_rc = ep->call(req, resp, IPC_NO_TIMEOUT);
        if (args->call_rc == 0 && resp.header.payload_len >= sizeof(uint32_t)) {
            std::memcpy(&args->reply_val, resp.payload, sizeof(uint32_t));
        }
        ep->release();
    }

    // Yield until server exits and service transitions to Stopped, then verify clean fallback
    for (size_t attempt = 0U; attempt < 200U; ++attempt) {
        if (ServiceRegistry::query_state(kEchoSvcName) == ServiceState::Stopped) {
            break;
        }
        Kernel::Scheduler::yield();
    }

    Endpoint* stale = nullptr;
    args->post_exit_lookup_rc = ServiceRegistry::lookup_endpoint(kEchoSvcName, stale);
    if (stale != nullptr) {
        stale->release();
    }
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

} // namespace

void cmd_test_svc_mgr() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Userspace Server Startup & Optional-Module Fallback Suite...");

    const size_t procs_before = Kernel::Process::Process::active_count();
    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();

    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();

    // 1) Missing optional services return clean errnos (ENOSYS, EAFNOSUPPORT, ENETDOWN)
    {
        Endpoint* ep = nullptr;
        const int64_t generic_rc = ServiceRegistry::lookup_endpoint("missing.service", ep);
        const int64_t sock_rc =
            ServiceRegistry::lookup_endpoint("missing.sock", ep, ServiceKind::SocketDomain);
        const int64_t net_rc = ServiceRegistry::lookup_endpoint(SVC_NAME_NET_TCPIP, ep);

        auto* const probe = Kernel::Process::Process::create(0U);
        int64_t af_inet_absent_rc = -1;
        int64_t af_inet6_absent_rc = 0;
        int64_t af_inet_down_rc = 0;
        if (probe != nullptr) {
            Kernel::Process::Process::set_current(probe);
            af_inet_absent_rc = Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0);
            if (af_inet_absent_rc >= 0) {
                (void)Kernel::Syscalls::sys_close(static_cast<uint64_t>(af_inet_absent_rc));
            }
            af_inet6_absent_rc = Kernel::Syscalls::sys_socket(AF_INET6, SOCK_STREAM, 0);
            if (af_inet6_absent_rc >= 0) {
                (void)Kernel::Syscalls::sys_close(static_cast<uint64_t>(af_inet6_absent_rc));
            }
            (void)ServiceRegistry::mark_starting(SVC_NAME_NET_TCPIP, ServiceKind::NetStack,
                                                 SERVICE_FLAG_OPTIONAL, 0, probe->tgid());
            af_inet_down_rc = Kernel::Syscalls::sys_socket(AF_INET, SOCK_STREAM, 0);
            Kernel::Process::Process::set_current(nullptr);
            Kernel::Process::Process::destroy(*probe);
        }
        ServiceRegistry::reset();

        assert_test(generic_rc == ERR_ENOSYS && sock_rc == ERR_EAFNOSUPPORT &&
                        net_rc == ERR_ENETDOWN && af_inet_absent_rc >= 0 &&
                        af_inet6_absent_rc >= 0 && af_inet_down_rc == ERR_ENETDOWN,
                    "Missing/stopped optional services return ENOSYS, EAFNOSUPPORT, and ENETDOWN");
    }

    // 2) Live server registration, client lookup + RPC, and automatic Stopped fallback on exit
    {
        auto* const srv = Kernel::Process::Process::create(0U);
        auto* const cli = Kernel::Process::Process::create(0U);
        assert_test(srv != nullptr && cli != nullptr, "Allocated server/client lifecycle tasks");

        if (srv != nullptr && cli != nullptr) {
            EchoServerArgs srv_args{};
            EchoClientArgs cli_args{};

            HAL::Test::init_kernel_thread_context(srv->kctx(), srv->kstack_top(),
                                                  &echo_server_entry,
                                                  reinterpret_cast<uintptr_t>(&srv_args));
            srv->set_kctx_initialized(true);

            HAL::Test::init_kernel_thread_context(cli->kctx(), cli->kstack_top(),
                                                  &echo_client_entry,
                                                  reinterpret_cast<uintptr_t>(&cli_args));
            cli->set_kctx_initialized(true);

            Kernel::Scheduler::enqueue(srv);
            Kernel::Scheduler::enqueue(cli);
            while (srv->state() != Kernel::Process::ProcessState::Zombie ||
                   cli->state() != Kernel::Process::ProcessState::Zombie) {
                Kernel::Scheduler::run_until_idle();
            }

            assert_test(srv_args.done && srv_args.reg_rc == 0 && srv_args.recv_rc == 0 &&
                            srv_args.reply_rc == 0 && cli_args.done && cli_args.call_rc == 0 &&
                            cli_args.reply_val == 123U,
                        "Client discovered server via ServiceRegistry and completed IPC RPC");
            assert_test(ServiceRegistry::query_state(kEchoSvcName) == ServiceState::Stopped &&
                            cli_args.post_exit_lookup_rc == ERR_ENOSYS,
                        "Exiting optional server transitioned to Stopped with clean ENOSYS");
        }

        Kernel::MM::AddressSpace::activate_root(orig_root);
        if (srv != nullptr) {
            Kernel::Process::Process::destroy(*srv);
        }
        if (cli != nullptr) {
            Kernel::Process::Process::destroy(*cli);
        }
    }

    // 3) Server spawn handles missing ELF cleanly (ERR_ENOENT) and launches a real EL0 ELF binary
    {
        uint32_t missing_pid = 0U;
        const int64_t missing_rc = ServiceRegistry::spawn_server(
            "/bin/no_such_server", "opt.missing", ServiceKind::Generic, SERVICE_FLAG_OPTIONAL, 0U,
            missing_pid);

        uint32_t spawned_pid = 0U;
        const int64_t spawn_rc =
            ServiceRegistry::spawn_server("/bin/hello_musl", "test.el0.srv", ServiceKind::Generic,
                                          SERVICE_FLAG_OPTIONAL, 0U, spawned_pid);

        bool ran_to_exit = false;
        if (spawn_rc > 0 && spawned_pid != 0U) {
            auto* const child = Kernel::Process::Process::find_by_pid(spawned_pid);
            if (child != nullptr) {
                while (child->state() != Kernel::Process::ProcessState::Zombie) {
                    Kernel::Scheduler::run_until_idle();
                }
                Kernel::MM::AddressSpace::activate_root(orig_root);
                ran_to_exit = (child->exit_status() == 0);
                Kernel::Process::Process::destroy(*child);
            }
        }

        assert_test(missing_rc == ERR_ENOENT && spawn_rc > 0 && ran_to_exit &&
                        ServiceRegistry::query_state("test.el0.srv") == ServiceState::Stopped,
                    "ServiceRegistry::spawn_server handles missing ELF and runs EL0 server binary");
    }

    ServiceRegistry::reset();
    Kernel::MM::AddressSpace::activate_root(orig_root);
    assert_test(ServiceRegistry::active_service_count() == 0U &&
                    Kernel::Process::Process::active_count() == procs_before,
                "ServiceRegistry and active process count returned cleanly to baseline");
}

} // namespace Kernel::Shell::Tests
