// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_cow_isolation.cpp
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

void cmd_test_cow_isolation() noexcept {
    Kernel::Log::trace("mm_test", "4: enter cmd_test_cow_isolation");
    Kernel::Log::info(kTestTag, "Running EL0 Copy-on-Write (CoW) Isolation Suite...");
    Kernel::Log::info(kTestTag, "Running EL0 Copy-on-Write (CoW) Isolation Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const parent = Kernel::Process::Process::create(0U);
    assert_test(parent != nullptr, "Allocated parent PCB for CoW isolation test");
    if (parent == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to create parent AddressSpace");
        return;
    }
    parent->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();
    if (code_paddr == 0U || data_paddr == 0U) {
        if (code_paddr != 0U) {
            Kernel::MM::free_frame(code_paddr);
        }
        if (data_paddr != 0U) {
            Kernel::MM::free_frame(data_paddr);
        }
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate test frames");
        return;
    }

    parent->address_space().map_user_page(CODE_VADDR, code_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Execute);
    parent->address_space().map_user_page(DATA_VADDR, data_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_cow_isolation_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto* const k_data = reinterpret_cast<uint64_t*>(Kernel::MM::phys_to_virt(data_paddr));
    *k_data = 0ULL;
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_data), sizeof(uint64_t));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(parent->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    parent->set_user_stack(stack_res.value());

    const char* const argv[] = {"cow_isolation_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(parent->user_stack(), 1, argv);

    parent->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(parent->context(), CODE_VADDR,
                                           parent->user_stack().final_sp_el0, DATA_VADDR, 0ULL);
    Kernel::Log::info(kTestTag, "PRE EXECUTE 3");
    const int64_t exit_status = parent->execute();
    Kernel::Log::info(kTestTag, "PRE EXECUTE 3");
    assert_test(exit_status == 0,
                "CoW isolation verified: child wrote 0x2222 while parent retained 0x1111");

    Kernel::Process::Process::destroy(*parent);

    const size_t free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    free_after == free_before,
                "All CoW shared/copied frames and page tables reclaimed to baseline");
}

} // namespace Kernel::Shell::Tests