// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_demand_paging.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/test_hooks.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_demand_paging() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 Demand-Zero 1 GiB Capacity Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for 1 GiB demand-paging capacity test");
    if (proc == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    if (code_paddr == 0U) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate code frame");
        return;
    }

    proc->address_space().map_user_page(CODE_VADDR, code_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Execute);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_demand_paging_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"demand_paging_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, 0ULL, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(
        exit_status == 0,
        "1 GiB SYS_MMAP (>256 MiB RAM) succeeded & persisted 0xBEEF across first/mid/last pages");

    Kernel::Process::Process::destroy(*proc);

    const size_t free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    free_after == free_before,
                "All demand-zero page tables and touched frames reclaimed to baseline");
}

} // namespace Kernel::Shell::Tests