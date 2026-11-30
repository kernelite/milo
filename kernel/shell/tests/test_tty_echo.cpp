// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_tty_echo.cpp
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

void cmd_test_tty_echo() noexcept {
    Kernel::Log::info(kTestTag, "Launching Interactive EL0 TTY Echo Process...");

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        Kernel::Log::error(kTestTag, "Failed to allocate PCB");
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
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();

    proc->address_space().map_user_page(CODE_VADDR, code_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Execute);
    proc->address_space().map_user_page(DATA_VADDR, data_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Write);

    const char prompt[] = "  [EL0 TTY] Type a line and press Enter: ";
    const char prefix[] = "  [EL0 TTY] Echoed line: ";
    constexpr size_t PROMPT_LEN = sizeof(prompt) - 1U;
    constexpr size_t PREFIX_LEN = sizeof(prefix) - 1U;
    constexpr uintptr_t PROMPT_VADDR = DATA_VADDR;
    constexpr uintptr_t PREFIX_VADDR = DATA_VADDR + 0x080ULL;
    constexpr uintptr_t ARGS_VADDR = DATA_VADDR + 0x100ULL;
    constexpr uintptr_t LINE_BUF_VADDR = DATA_VADDR + 0x200ULL;
    constexpr size_t LINE_BUF_CAP = 128U;

    const HAL::Test::TtyEchoArgs echo_args{
        .prompt_vaddr = PROMPT_VADDR,
        .prompt_len = PROMPT_LEN,
        .prefix_vaddr = PREFIX_VADDR,
        .prefix_len = PREFIX_LEN,
        .line_buf_vaddr = LINE_BUF_VADDR,
        .line_buf_cap = LINE_BUF_CAP,
    };

    Kernel::MM::copy_to_user(proc->address_space(), PROMPT_VADDR, prompt, PROMPT_LEN);
    Kernel::MM::copy_to_user(proc->address_space(), PREFIX_VADDR, prefix, PREFIX_LEN);
    Kernel::MM::copy_to_user(proc->address_space(), ARGS_VADDR, &echo_args, sizeof(echo_args));

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_tty_echo_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"tty_echo"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0, "EL0 interactive TTY read/write echo completed cleanly");

    Kernel::Process::Process::destroy(*proc);
}

} // namespace Kernel::Shell::Tests