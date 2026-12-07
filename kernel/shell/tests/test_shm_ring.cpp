// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "hal/platform.hpp"
#include "hal/test_hooks.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/ShmRegion.hpp"
#include "ipc/ShmRing.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/shm.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

namespace {

using Kernel::IPC::Endpoint;
using Kernel::IPC::ShmRegion;
using Kernel::IPC::ShmRingView;
using namespace Kernel::UAPI;

constexpr uint32_t kNumStreamPackets = 48U;
constexpr uint32_t kPacketBytes = 96U;
constexpr uint32_t kOpcodeShmHandover = 0x53484DU;

struct ShmProducerArgs {
    Endpoint* ctrl_ep{nullptr};
    uint32_t consumer_pid{0U};
    uintptr_t mapped_va{0U};
    uintptr_t mapped_pa{0U};
    int64_t call_rc{-1};
    int64_t reply_status{-1};
    bool ok{false};
    bool done{false};
};

struct ShmConsumerArgs {
    Endpoint* ctrl_ep{nullptr};
    uintptr_t mapped_va{0U};
    uintptr_t mapped_pa{0U};
    uint32_t received_count{0U};
    bool payload_mismatch{false};
    bool ok{false};
    bool done{false};
};

void shm_producer_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<ShmProducerArgs*>(raw_arg);
    auto* const proc = Kernel::Process::Process::current();
    if (args == nullptr || args->ctrl_ep == nullptr || proc == nullptr) {
        return;
    }

    const int64_t fd_i64 = Kernel::Syscalls::sys_milo_shm_create(4096ULL, 0U);
    if (fd_i64 < 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    const auto fd = static_cast<int32_t>(fd_i64);

    const int64_t va_i64 =
        Kernel::Syscalls::sys_milo_shm_map(fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 4096ULL);
    if (va_i64 <= 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    args->mapped_va = static_cast<uintptr_t>(va_i64);

    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    if (!proc->address_space().query_user_page(args->mapped_va, args->mapped_pa, mapped_flags)) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }

    void* const ring_kva = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(args->mapped_pa));
    ShmRingView ring{};
    if (!ShmRingView::init(ring_kva, 4096U, ring)) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }

    const int64_t shm_id_i64 = Kernel::Syscalls::sys_milo_shm_grant(fd, args->consumer_pid, 0U);
    if (shm_id_i64 <= 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    const auto shm_id = static_cast<uint64_t>(shm_id_i64);

    // Send shm_id to consumer via one-way IPC message so consumer attaches and maps
    ipc_message handover{};
    handover.header.opcode = kOpcodeShmHandover;
    handover.header.payload_len = sizeof(shm_id);
    std::memcpy(handover.payload, &shm_id, sizeof(shm_id));
    if (args->ctrl_ep->send(handover, IPC_NO_TIMEOUT) != 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }

    // Stream kNumStreamPackets framed packets concurrently across the lock-free SPSC ring
    uint8_t pkt[kPacketBytes]{};
    bool all_pushed = true;
    for (uint32_t seq = 0U; seq < kNumStreamPackets; ++seq) {
        std::memset(pkt, static_cast<int>((seq * 13U + 5U) & 0xFFU), sizeof(pkt));
        std::memcpy(pkt, &seq, sizeof(seq));
        while (true) {
            const int64_t prc = ring.push_record(200U + seq, pkt, sizeof(pkt));
            if (prc == static_cast<int64_t>(sizeof(pkt))) {
                break;
            }
            if (prc != ERR_EAGAIN) {
                all_pushed = false;
                break;
            }
            Kernel::Scheduler::yield();
        }
        if (!all_pushed) {
            break;
        }
    }

    // Wait for consumer completion acknowledgement via synchronous IPC call()
    ipc_message sync_req{};
    sync_req.header.opcode = kOpcodeShmHandover + 1U;
    ipc_message sync_resp{};
    args->call_rc = args->ctrl_ep->call(sync_req, sync_resp, IPC_NO_TIMEOUT);
    args->reply_status = sync_resp.header.status;
    args->ok = all_pushed && (args->call_rc == 0) && (args->reply_status == 0);
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void shm_consumer_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<ShmConsumerArgs*>(raw_arg);
    auto* const proc = Kernel::Process::Process::current();
    if (args == nullptr || args->ctrl_ep == nullptr || proc == nullptr) {
        return;
    }

    ipc_message handover{};
    if (args->ctrl_ep->recv(handover, IPC_NO_TIMEOUT) != 0 ||
        handover.header.opcode != kOpcodeShmHandover ||
        handover.header.payload_len != sizeof(uint64_t)) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    uint64_t shm_id = 0ULL;
    std::memcpy(&shm_id, handover.payload, sizeof(shm_id));

    const int64_t fd_i64 = Kernel::Syscalls::sys_milo_shm_attach(shm_id, 0U);
    if (fd_i64 < 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    const auto fd = static_cast<int32_t>(fd_i64);

    const int64_t va_i64 =
        Kernel::Syscalls::sys_milo_shm_map(fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 0ULL);
    if (va_i64 <= 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    args->mapped_va = static_cast<uintptr_t>(va_i64);

    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    if (!proc->address_space().query_user_page(args->mapped_va, args->mapped_pa, mapped_flags)) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }

    void* const ring_kva = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(args->mapped_pa));
    ShmRingView ring{};
    if (!ShmRingView::attach(ring_kva, 4096U, ring)) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }

    uint8_t rx[kPacketBytes]{};
    uint8_t expected[kPacketBytes]{};
    for (uint32_t seq = 0U; seq < kNumStreamPackets; ++seq) {
        uint32_t rec_type = 0U;
        uint32_t rec_len = 0U;
        while (true) {
            const int64_t rrc = ring.pop_record(rec_type, rx, sizeof(rx), rec_len);
            if (rrc == static_cast<int64_t>(sizeof(rx))) {
                break;
            }
            if (rrc != ERR_EAGAIN) {
                args->payload_mismatch = true;
                break;
            }
            Kernel::Scheduler::yield();
        }
        if (args->payload_mismatch) {
            break;
        }
        std::memset(expected, static_cast<int>((seq * 13U + 5U) & 0xFFU), sizeof(expected));
        std::memcpy(expected, &seq, sizeof(seq));
        if (rec_type != (200U + seq) || rec_len != sizeof(expected) ||
            std::memcmp(rx, expected, sizeof(expected)) != 0) {
            args->payload_mismatch = true;
            break;
        }
        ++args->received_count;
    }

    // Acknowledge completion to producer
    ipc_message sync_req{};
    if (args->ctrl_ep->recv(sync_req, IPC_NO_TIMEOUT) == 0 && sync_req.header.reply_token != 0ULL) {
        ipc_message sync_resp{};
        sync_resp.header.opcode = sync_req.header.opcode;
        sync_resp.header.reply_token = sync_req.header.reply_token;
        sync_resp.header.status =
            (!args->payload_mismatch && args->received_count == kNumStreamPackets) ? 0 : ERR_EIO;
        (void)args->ctrl_ep->reply(sync_resp);
    }

    args->ok = !args->payload_mismatch && (args->received_count == kNumStreamPackets);
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

} // namespace

void cmd_test_shm() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Cross-Address-Space Shared Memory & Lock-Free Ring Suite...");

    const size_t shm_before = ShmRegion::active_region_count();
    const size_t procs_before = Kernel::Process::Process::active_count();
    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();

    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();

    Endpoint* const ctrl_ep = Endpoint::create(0U);
    auto* const prod = Kernel::Process::Process::create(0U);
    auto* const cons = Kernel::Process::Process::create(0U);

    bool as_ok = false;
    if (prod != nullptr && cons != nullptr) {
        auto prod_as = Kernel::MM::AddressSpace::create();
        auto cons_as = Kernel::MM::AddressSpace::create();
        if (prod_as.is_ok() && cons_as.is_ok()) {
            prod->address_space() = static_cast<Kernel::MM::AddressSpace&&>(prod_as.value());
            cons->address_space() = static_cast<Kernel::MM::AddressSpace&&>(cons_as.value());
            const auto platform = HAL::get_platform_info();
            const uintptr_t mmap_top =
                platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE;
            prod->set_mmap_next_vaddr(mmap_top);
            cons->set_mmap_next_vaddr(mmap_top);
            as_ok = true;
        }
    }

    assert_test(ctrl_ep != nullptr && prod != nullptr && cons != nullptr && as_ok,
                "Allocated two distinct AddressSpace tasks and control IPC Endpoint");

    if (ctrl_ep != nullptr && prod != nullptr && cons != nullptr && as_ok) {
        ShmProducerArgs prod_args{.ctrl_ep = ctrl_ep, .consumer_pid = cons->tgid()};
        ShmConsumerArgs cons_args{.ctrl_ep = ctrl_ep};

        HAL::Test::init_kernel_thread_context(prod->kctx(), prod->kstack_top(), &shm_producer_entry,
                                              reinterpret_cast<uintptr_t>(&prod_args));
        prod->set_kctx_initialized(true);

        HAL::Test::init_kernel_thread_context(cons->kctx(), cons->kstack_top(), &shm_consumer_entry,
                                              reinterpret_cast<uintptr_t>(&cons_args));
        cons->set_kctx_initialized(true);

        Kernel::Scheduler::enqueue(prod);
        Kernel::Scheduler::enqueue(cons);
        while (prod->state() != Kernel::Process::ProcessState::Zombie ||
               cons->state() != Kernel::Process::ProcessState::Zombie) {
            Kernel::Scheduler::run_until_idle();
        }
        Kernel::MM::AddressSpace::activate_root(orig_root);

        assert_test(prod_args.mapped_pa != 0U && cons_args.mapped_pa != 0U &&
                        prod_args.mapped_pa == cons_args.mapped_pa,
                    "Producer and Consumer mapped identical physical frame across distinct TTBR0s");
        assert_test(prod_args.done && prod_args.ok && cons_args.done && cons_args.ok &&
                        cons_args.received_count == kNumStreamPackets,
                    "48 framed packets streamed zero-copy over SPSC ShmRing with wrap-around");
    }

    if (prod != nullptr) {
        Kernel::Process::Process::destroy(*prod);
    }
    if (cons != nullptr) {
        Kernel::Process::Process::destroy(*cons);
    }
    if (ctrl_ep != nullptr) {
        ctrl_ep->release();
    }

    assert_test(ShmRegion::active_region_count() == shm_before &&
                    Kernel::Process::Process::active_count() == procs_before,
                "ShmRegion registry and active process count returned cleanly to baseline");
}

} // namespace Kernel::Shell::Tests
