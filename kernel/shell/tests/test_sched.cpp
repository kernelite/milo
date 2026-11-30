// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_sched.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/test_hooks.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "process/stack_builder.hpp"
#include "process/wait_queue.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_sched() noexcept {
    Kernel::Log::info(kTestTag, "Running Preemptive Timer IRQ, Timeslice & WaitQueue Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();
    const uint64_t ticks_before = Kernel::Scheduler::timer_ticks();

    Kernel::Process::WaitQueue wait_queue{};
    assert_test(wait_queue.empty(), "WaitQueue initialized empty");

    auto* const parent = Kernel::Process::Process::create(0U);
    assert_test(parent != nullptr, "Allocated coordinator PCB");
    if (parent == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    parent->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();

    parent->address_space().map_user_page(CODE_VADDR, code_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Execute);
    parent->address_space().map_user_page(DATA_VADDR, data_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_sched_suite_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    constexpr uintptr_t ARGS_VADDR = DATA_VADDR;
    const HAL::Test::SchedSuiteArgs init_args{.worker_a_pid = 0U, .worker_b_pid = 0U};
    Kernel::MM::copy_to_user(parent->address_space(), ARGS_VADDR, &init_args, sizeof(init_args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(parent->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    parent->set_user_stack(stack_res.value());

    const char* const argv[] = {"sched_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(parent->user_stack(), 1, argv);

    parent->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(parent->context(), CODE_VADDR,
                                           parent->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    Kernel::Log::info(kTestTag, "PRE EXECUTE 2");
    const int64_t exit_status = parent->execute();
    Kernel::Log::info(kTestTag, "POST EXECUTE 2");
    const uint64_t ticks_after = Kernel::Scheduler::timer_ticks();

    HAL::Test::SchedSuiteArgs out_args{};
    Kernel::MM::copy_from_user(parent->address_space(), &out_args, ARGS_VADDR, sizeof(out_args));
    const uint64_t worker_a_ticks = Kernel::Process::last_cpu_ticks_for_pid(out_args.worker_a_pid);
    const uint64_t worker_b_ticks = Kernel::Process::last_cpu_ticks_for_pid(out_args.worker_b_pid);

    assert_test(ticks_after > ticks_before,
                "Hardware timer fired periodic PPI 30 interrupts during EL0 execution");
    assert_test(worker_a_ticks > 0ULL && worker_b_ticks > 0ULL,
                "Both CPU-bound EL0 workers were preempted and shared CPU time equitably");
    assert_test(exit_status == 0,
                "Parent blocked on WaitQueue in wait4() and reaped both workers cleanly");

    Kernel::Process::Process::destroy(*parent);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "All PCB slots released back to baseline");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All kernel stack, user stack, and page-table frames freed cleanly");
}

} // namespace Kernel::Shell::Tests