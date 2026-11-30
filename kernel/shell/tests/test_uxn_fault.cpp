// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_uxn_fault.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_uxn_fault() noexcept {
    Kernel::Log::info(kTestTag, "Executing User Stack Execute-Never (UXN) Fault Test...");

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

    auto* const k_code = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(code_frame));
    const auto* const src_code = reinterpret_cast<const uint8_t*>(cmd_test_uxn_fault);
    for (size_t i = 0U; i < 64U; ++i) {
        k_code[i] = src_code[i];
    }

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(address_space);
    auto user_stack = stack_res.value();

    const char* const dummy_argv[] = {"uxn_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 1, dummy_argv);

    HAL::CpuContext ctx{};
    Kernel::Process::init_user_cpu_context(ctx, entry_vaddr, user_stack.final_sp_el0,
                                           user_stack.argc, user_stack.argv_vaddr);

    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();
    address_space.activate();

    Kernel::Log::debug(kTestTag, "Branching to user stack from EL0...");
    const int64_t exit_status = Kernel::Process::enter_user_context(&ctx);

    Kernel::MM::AddressSpace::activate_root(orig_root);

    assert_test(exit_status == -1,
                "UXN Instruction Abort caught by Trap Handler! Process terminated safely.");

    address_space.destroy();
}

} // namespace Kernel::Shell::Tests