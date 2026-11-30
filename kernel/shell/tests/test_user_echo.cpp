// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_user_echo.cpp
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

void cmd_test_user_echo() noexcept {
    Kernel::Log::info(kTestTag, "Executing EL0 User Space Echo Test (x0=argc, x1=argv)...");

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res) {
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    auto address_space = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    const uintptr_t code_frame = Kernel::MM::alloc_frame();
    const uintptr_t entry_vaddr = 0x0000000000400000ULL;

    address_space.map_user_page(entry_vaddr, code_frame,
                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                    HAL::PageFlags::Execute);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_frame));
    const size_t code_bytes = HAL::Test::write_user_echo_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(address_space);
    if (!stack_res) {
        address_space.destroy();
        Kernel::Log::error(kTestTag, "Stack creation failed");
        return;
    }
    auto user_stack = stack_res.value();

    const char* const echo_argv[] = {"echo_app", "Param1", "SystemV_ABI_Valid", "AArch64_OK"};
    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 4, echo_argv);

    assert_test(abi_res.is_ok(), "ABI stack layout populated");

    HAL::CpuContext ctx{};
    Kernel::Process::init_user_cpu_context(ctx, entry_vaddr, user_stack.final_sp_el0,
                                           user_stack.argc, user_stack.argv_vaddr);

    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();
    address_space.activate();

    const int64_t exit_status = Kernel::Process::enter_user_context(&ctx);

    Kernel::MM::AddressSpace::activate_root(orig_root);

    assert_test(exit_status == 0,
                "EL0 Echo process received argc/argv, printed payload, and exited status 0");

    address_space.destroy();
}

} // namespace Kernel::Shell::Tests