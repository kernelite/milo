// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "hal/platform.hpp"
#include "hal/test_hooks.hpp"
#include "ipc/Endpoint.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

namespace {

using Kernel::IPC::Endpoint;
using namespace Kernel::UAPI;

struct RpcServerArgs {
    Endpoint* ep{nullptr};
    int64_t recv_rc{-1};
    int64_t reply_rc{-1};
    uint32_t observed_opcode{0U};
    uint32_t observed_sender_pid{0U};
    bool done{false};
};

struct RpcClientArgs {
    Endpoint* ep{nullptr};
    int64_t call_rc{-1};
    int64_t reply_status{-1};
    uint32_t reply_opcode{0U};
    uint32_t reply_flags{0U};
    uint32_t expected_val{0U};
    uint32_t actual_val{0U};
    bool done{false};
};

struct TimeoutWorkerArgs {
    Endpoint* ep{nullptr};
    int64_t recv_rc{0};
    int64_t call_rc{0};
    uint64_t elapsed_ticks{0ULL};
    bool done{false};
};

struct TeardownServerArgs {
    Endpoint* ep{nullptr};
    int64_t recv_rc{-1};
    bool done{false};
};

struct TeardownClientArgs {
    Endpoint* ep{nullptr};
    int64_t call_rc{0};
    bool done{false};
};

void rpc_server_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<RpcServerArgs*>(raw_arg);
    if (args == nullptr || args->ep == nullptr) {
        return;
    }

    ipc_message req{};
    args->recv_rc = args->ep->recv(req, IPC_NO_TIMEOUT);
    if (args->recv_rc == 0) {
        args->observed_opcode = req.header.opcode;
        args->observed_sender_pid = req.header.sender_pid;

        uint32_t val = 0U;
        if (req.header.payload_len >= sizeof(val)) {
            std::memcpy(&val, req.payload, sizeof(val));
        }
        const uint32_t doubled = val * 2U;

        ipc_message resp{};
        resp.header.opcode = req.header.opcode;
        resp.header.reply_token = req.header.reply_token;
        resp.header.payload_len = sizeof(doubled);
        resp.header.status = 0;
        std::memcpy(resp.payload, &doubled, sizeof(doubled));
        args->reply_rc = args->ep->reply(resp);
    }
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void rpc_client_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<RpcClientArgs*>(raw_arg);
    if (args == nullptr || args->ep == nullptr) {
        return;
    }

    const uint32_t input_val = 21U;
    ipc_message req{};
    req.header.opcode = 0x55AAU;
    req.header.payload_len = sizeof(input_val);
    std::memcpy(req.payload, &input_val, sizeof(input_val));

    ipc_message resp{};
    args->call_rc = args->ep->call(req, resp, IPC_NO_TIMEOUT);
    if (args->call_rc == 0) {
        args->reply_status = resp.header.status;
        args->reply_opcode = resp.header.opcode;
        args->reply_flags = resp.header.flags;
        if (resp.header.payload_len >= sizeof(uint32_t)) {
            std::memcpy(&args->actual_val, resp.payload, sizeof(uint32_t));
        }
    }
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void timeout_worker_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<TimeoutWorkerArgs*>(raw_arg);
    if (args == nullptr || args->ep == nullptr) {
        return;
    }

    const uint64_t t0 = HAL::Platform::timer_counter_ticks();
    ipc_message rx{};
    args->recv_rc = args->ep->recv(rx, 5000000ULL); // 5 ms
    const uint64_t t1 = HAL::Platform::timer_counter_ticks();
    args->elapsed_ticks = (t1 >= t0) ? (t1 - t0) : 0ULL;

    ipc_message req{};
    req.header.opcode = 0x99U;
    ipc_message resp{};
    args->call_rc = args->ep->call(req, resp, 5000000ULL); // 5 ms
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void teardown_server_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<TeardownServerArgs*>(raw_arg);
    if (args == nullptr || args->ep == nullptr) {
        return;
    }

    ipc_message req{};
    args->recv_rc = args->ep->recv(req, IPC_NO_TIMEOUT);
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
    // Return into kthread_exit_trampoline -> exit_current_process -> Endpoint::on_process_exit()
    // without sending a reply, simulating a server crash mid-RPC.
}

void teardown_client_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<TeardownClientArgs*>(raw_arg);
    if (args == nullptr || args->ep == nullptr) {
        return;
    }

    ipc_message req{};
    req.header.opcode = 0x77U;
    ipc_message resp{};
    args->call_rc = args->ep->call(req, resp, IPC_NO_TIMEOUT);
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void run_two_workers(Kernel::Process::Process* a, Kernel::Process::Process* b) noexcept {
    Kernel::Scheduler::enqueue(a);
    Kernel::Scheduler::enqueue(b);
    while (a->state() != Kernel::Process::ProcessState::Zombie ||
           b->state() != Kernel::Process::ProcessState::Zombie) {
        Kernel::Scheduler::run_until_idle();
    }
}

} // namespace

void cmd_test_ipc() noexcept {
    Kernel::Log::info(
        kTestTag, "Running Core IPC Endpoint Transport (Blocking, Timeout & Teardown) Suite...");

    const size_t ep_before = Endpoint::active_endpoint_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();

    // 1) Concurrent blocking call() <-> recv()/reply() across two scheduled tasks
    {
        Endpoint* const ep = Endpoint::create(0U);
        assert_test(ep != nullptr, "Allocated core IPC Endpoint");
        if (ep != nullptr) {
            auto* const srv = Kernel::Process::Process::create(0U);
            auto* const cli = Kernel::Process::Process::create(0U);
            assert_test(srv != nullptr && cli != nullptr, "Allocated IPC RPC server/client tasks");
            if (srv != nullptr && cli != nullptr) {
                RpcServerArgs srv_args{.ep = ep};
                RpcClientArgs cli_args{.ep = ep, .expected_val = 42U};

                HAL::Test::init_kernel_thread_context(srv->kctx(), srv->kstack_top(),
                                                      &rpc_server_entry,
                                                      reinterpret_cast<uintptr_t>(&srv_args));
                srv->set_kctx_initialized(true);

                HAL::Test::init_kernel_thread_context(cli->kctx(), cli->kstack_top(),
                                                      &rpc_client_entry,
                                                      reinterpret_cast<uintptr_t>(&cli_args));
                cli->set_kctx_initialized(true);

                run_two_workers(srv, cli);

                assert_test(srv_args.done && srv_args.recv_rc == 0 && srv_args.reply_rc == 0 &&
                                srv_args.observed_opcode == 0x55AAU &&
                                srv_args.observed_sender_pid == cli->tgid(),
                            "IPC server blocked in recv(), saw stamped sender_pid, and replied");
                assert_test(cli_args.done && cli_args.call_rc == 0 && cli_args.reply_status == 0 &&
                                cli_args.reply_opcode == 0x55AAU &&
                                (cli_args.reply_flags & IPC_FLAG_IS_REPLY) != 0U &&
                                cli_args.actual_val == cli_args.expected_val,
                            "IPC client blocked in call() and received matching reply payload");
            }
            if (srv != nullptr) {
                Kernel::Process::Process::destroy(*srv);
            }
            if (cli != nullptr) {
                Kernel::Process::Process::destroy(*cli);
            }
            ep->release();
        }
    }

    // 2) Real ARM Generic Timer timeout on blocking recv() and call() + stale pruning
    {
        Endpoint* const ep = Endpoint::create(0U);
        auto* const worker = Kernel::Process::Process::create(0U);
        assert_test(ep != nullptr && worker != nullptr, "Allocated IPC timeout test resources");
        if (ep != nullptr && worker != nullptr) {
            TimeoutWorkerArgs args{.ep = ep};
            HAL::Test::init_kernel_thread_context(worker->kctx(), worker->kstack_top(),
                                                  &timeout_worker_entry,
                                                  reinterpret_cast<uintptr_t>(&args));
            worker->set_kctx_initialized(true);

            Kernel::Scheduler::enqueue(worker);
            while (worker->state() != Kernel::Process::ProcessState::Zombie) {
                Kernel::Scheduler::run_until_idle();
            }

            assert_test(args.done && args.recv_rc == ERR_ETIMEDOUT && args.elapsed_ticks > 0ULL,
                        "IPC blocking recv() timed out cleanly with ERR_ETIMEDOUT on HW timer");
            assert_test(args.call_rc == ERR_ETIMEDOUT && ep->pending_call_count() == 0U &&
                            ep->queued_count() == 0U,
                        "IPC blocking call() timed out with ERR_ETIMEDOUT and pruned stale call");
        }
        if (worker != nullptr) {
            Kernel::Process::Process::destroy(*worker);
        }
        if (ep != nullptr) {
            ep->release();
        }
    }

    // 3) Server task exit mid-RPC automatically closes owner endpoint and wakes blocked caller
    {
        auto* const srv = Kernel::Process::Process::create(0U);
        auto* const cli = Kernel::Process::Process::create(0U);
        Endpoint* const ep = (srv != nullptr) ? Endpoint::create(srv->tgid()) : nullptr;
        assert_test(srv != nullptr && cli != nullptr && ep != nullptr,
                    "Allocated IPC teardown test tasks and owner-bound Endpoint");
        if (srv != nullptr && cli != nullptr && ep != nullptr) {
            TeardownServerArgs srv_args{.ep = ep};
            TeardownClientArgs cli_args{.ep = ep};

            HAL::Test::init_kernel_thread_context(srv->kctx(), srv->kstack_top(),
                                                  &teardown_server_entry,
                                                  reinterpret_cast<uintptr_t>(&srv_args));
            srv->set_kctx_initialized(true);

            HAL::Test::init_kernel_thread_context(cli->kctx(), cli->kstack_top(),
                                                  &teardown_client_entry,
                                                  reinterpret_cast<uintptr_t>(&cli_args));
            cli->set_kctx_initialized(true);

            run_two_workers(srv, cli);

            assert_test(srv_args.done && srv_args.recv_rc == 0 && ep->is_closed(),
                        "Exiting server task automatically closed its owned IPC Endpoint");
            assert_test(cli_args.done && cli_args.call_rc == ERR_EPIPE,
                        "Blocked client call() woke immediately with ERR_EPIPE on server teardown");
        }
        if (srv != nullptr) {
            Kernel::Process::Process::destroy(*srv);
        }
        if (cli != nullptr) {
            Kernel::Process::Process::destroy(*cli);
        }
        if (ep != nullptr) {
            ep->release();
        }
    }

    assert_test(Endpoint::active_endpoint_count() == ep_before &&
                    Kernel::Process::Process::active_count() == procs_before,
                "IPC Endpoint registry and active process count returned cleanly to baseline");
}

} // namespace Kernel::Shell::Tests
