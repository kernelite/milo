// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/VfsTypes.hpp"
#include "hal/cpu.hpp"
#include "ipc/Pipe.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/signal.hpp"

#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::IPC;
using namespace Kernel::Process;
using namespace Kernel::Syscalls;

void init_test_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();
    HAL::get_cpu().enable_interrupts();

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
    Kernel::Scheduler::init();
}

} // namespace

TEST_CASE("sys_clone3 validates CLONE_VFORK and rejects bare CLONE_VM", "[vfork][clone3]") {
    init_test_env();
    auto* const parent = Process::create(0U);
    REQUIRE(parent != nullptr);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    parent->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    REQUIRE(parent->address_space().map_user_page(0x400000ULL, Kernel::MM::alloc_frame(),
                                                  HAL::PageFlags::User | HAL::PageFlags::Read |
                                                      HAL::PageFlags::Write));
    Process::set_current(parent);

    // 1. Bare CLONE_VM without CLONE_VFORK or CLONE_THREAD must be rejected.
    linux_clone_args args{};
    args.flags = CLONE_VM;
    args.exit_signal = SIGCHLD_NUM;
    REQUIRE(Kernel::MM::copy_to_user(parent->address_space(), 0x400000ULL, &args, sizeof(args)) ==
            0);

    uint64_t legacy_flags = 0ULL;
    uintptr_t child_stack = 0U;
    uintptr_t parent_tid = 0U;
    uint64_t tls = 0ULL;
    uintptr_t child_tid = 0U;
    REQUIRE(validate_and_decode_clone3_args(parent->address_space(), 0x400000ULL, sizeof(args),
                                            legacy_flags, child_stack, parent_tid, tls,
                                            child_tid) == ERR_EINVAL);

    // 2. CLONE_VM | CLONE_VFORK | SIGCHLD must be accepted.
    args.flags = CLONE_VM | CLONE_VFORK;
    args.exit_signal = SIGCHLD_NUM;
    REQUIRE(Kernel::MM::copy_to_user(parent->address_space(), 0x400000ULL, &args, sizeof(args)) ==
            0);
    REQUIRE(validate_and_decode_clone3_args(parent->address_space(), 0x400000ULL, sizeof(args),
                                            legacy_flags, child_stack, parent_tid, tls,
                                            child_tid) == 0);
    REQUIRE((legacy_flags & (CLONE_VM | CLONE_VFORK | SIGCHLD_NUM)) ==
            (CLONE_VM | CLONE_VFORK | SIGCHLD_NUM));

    Process::set_current(nullptr);
    Process::destroy(*parent);
}

TEST_CASE("Process vfork_pending clears on complete_vfork", "[vfork][process]") {
    init_test_env();
    auto* const child = Process::create(1U);
    REQUIRE(child != nullptr);

    REQUIRE(!child->vfork_pending());
    child->set_vfork_pending(true);
    REQUIRE(child->vfork_pending());
    child->complete_vfork();
    REQUIRE(!child->vfork_pending());

    Process::destroy(*child);
}

TEST_CASE("Pipe supports 64 KiB Linux buffer capacity without blocking", "[pipe][vfs]") {
    init_test_env();
    REQUIRE(PIPE_BUF_SIZE >= 65536U);
    REQUIRE(Kernel::FS::kMaxInodes >= 8192U);
    REQUIRE(Kernel::FS::kMaxDentries >= 8192U);
    REQUIRE(Kernel::FS::kMaxFiles >= 4096U);

    Kernel::Core::KernelHandle* r_handle = nullptr;
    Kernel::Core::KernelHandle* w_handle = nullptr;
    REQUIRE(create_pipe_handles(&r_handle, &w_handle, 0U) == 0);
    REQUIRE(r_handle != nullptr);
    REQUIRE(w_handle != nullptr);

    static uint8_t write_buf[32768]{};
    static uint8_t read_buf[32768]{};
    for (size_t i = 0U; i < sizeof(write_buf); ++i) {
        write_buf[i] = static_cast<uint8_t>(i & 0xFFU);
    }

    // 32 KiB write must complete in a single non-blocking call without EAGAIN.
    REQUIRE(w_handle->write(write_buf, sizeof(write_buf)) ==
            static_cast<int64_t>(sizeof(write_buf)));
    REQUIRE(r_handle->read(read_buf, sizeof(read_buf)) == static_cast<int64_t>(sizeof(read_buf)));
    for (size_t i = 0U; i < sizeof(read_buf); ++i) {
        REQUIRE(read_buf[i] == write_buf[i]);
    }

    w_handle->release();
    // EOF after writer closed.
    REQUIRE(r_handle->read(read_buf, 16U) == 0);
    r_handle->release();
}
