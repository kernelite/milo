// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_fork_exec.cpp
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

void cmd_test_fork_exec() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 Process Fork (clone), Execve & Wait4 Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const parent = Kernel::Process::Process::create(0U);
    assert_test(parent != nullptr, "Allocated parent PCB for fork/execve/wait4 test");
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

    parent->address_space().map_user_page(CODE_VADDR, code_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Execute);
    parent->address_space().map_user_page(DATA_VADDR, data_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_fork_exec_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    const char exec_path[] = "/bin/hello";
    const char bad_path[] = "/nonexistent";
    const char arg1[] = "hello_arg1";
    const char env0[] = "PATH=/bin";

    constexpr uintptr_t EXEC_PATH_VADDR = DATA_VADDR + 0x000ULL;
    constexpr uintptr_t BAD_PATH_VADDR = DATA_VADDR + 0x040ULL;
    constexpr uintptr_t ARG1_VADDR = DATA_VADDR + 0x080ULL;
    constexpr uintptr_t ENV0_VADDR = DATA_VADDR + 0x0C0ULL;
    constexpr uintptr_t ARGV_VADDR = DATA_VADDR + 0x100ULL;
    constexpr uintptr_t ENVP_VADDR = DATA_VADDR + 0x140ULL;
    constexpr uintptr_t WSTATUS_VADDR = DATA_VADDR + 0x180ULL;
    constexpr uintptr_t CANARY_VADDR = DATA_VADDR + 0x188ULL;
    constexpr uintptr_t ARGS_VADDR = DATA_VADDR + 0x200ULL;

    const uint64_t user_argv[3] = {EXEC_PATH_VADDR, ARG1_VADDR, 0ULL};
    const uint64_t user_envp[2] = {ENV0_VADDR, 0ULL};
    const HAL::Test::ForkExecSuiteArgs suite_args{
        .exec_path_vaddr = EXEC_PATH_VADDR,
        .bad_path_vaddr = BAD_PATH_VADDR,
        .argv_vaddr = ARGV_VADDR,
        .envp_vaddr = ENVP_VADDR,
        .wstatus_vaddr = WSTATUS_VADDR,
        .canary_vaddr = CANARY_VADDR,
    };

    Kernel::MM::copy_to_user(parent->address_space(), EXEC_PATH_VADDR, exec_path,
                             sizeof(exec_path));
    Kernel::MM::copy_to_user(parent->address_space(), BAD_PATH_VADDR, bad_path, sizeof(bad_path));
    Kernel::MM::copy_to_user(parent->address_space(), ARG1_VADDR, arg1, sizeof(arg1));
    Kernel::MM::copy_to_user(parent->address_space(), ENV0_VADDR, env0, sizeof(env0));
    Kernel::MM::copy_to_user(parent->address_space(), ARGV_VADDR, user_argv, sizeof(user_argv));
    Kernel::MM::copy_to_user(parent->address_space(), ENVP_VADDR, user_envp, sizeof(user_envp));
    Kernel::MM::copy_to_user(parent->address_space(), ARGS_VADDR, &suite_args, sizeof(suite_args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(parent->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    parent->set_user_stack(stack_res.value());

    const char* const init_argv[] = {"fork_exec_parent"};
    Kernel::Process::UserStackBuilder::build_abi_layout(parent->user_stack(), 1, init_argv);

    parent->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(parent->context(), CODE_VADDR,
                                           parent->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    Kernel::Log::info(kTestTag, "PRE EXECUTE 1");
    const int64_t exit_status = parent->execute();
    Kernel::Log::info(kTestTag, "POST EXECUTE 1");
    assert_test(exit_status == 0,
                "EL0 clone(), failed execve(-ENOENT), execve(/bin/hello), and wait4() verified");

    Kernel::Process::Process::destroy(*parent);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "All parent and child PCB slots released back to baseline");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All cloned, execve, stack, and page-table frames freed cleanly");
}

} // namespace Kernel::Shell::Tests