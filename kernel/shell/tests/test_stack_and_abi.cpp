// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_stack_and_abi.cpp
// ==========================================================================

#include "core/log.hpp"
#include "mm/AddressSpace.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_stack_and_abi() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running User Stack Allocation & System V ABI Construction Tests...");

    auto as_res = Kernel::MM::AddressSpace::create();
    assert_test(as_res.is_ok(), "Target process AddressSpace initialized");
    auto address_space = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(address_space);
    assert_test(stack_res.is_ok(),
                "Allocated 64 KiB stack physical frames and mapped into user space");

    auto user_stack = stack_res.value();
    assert_test(user_stack.virt_top == Kernel::Process::DEFAULT_USER_STACK_TOP,
                "Stack top virtual address configured at 0x3FFF0000");

    const char* const test_argv[] = {"milo_init", "hello_aarch64", "system_v_abi", "test_arg"};
    const char* const test_envp[] = {"PATH=/usr/bin:/bin", "USER=milo", "TERM=vt100", nullptr};

    auto abi_res =
        Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 4, test_argv, test_envp);

    assert_test(abi_res.is_ok(), "System V ABI stack layout built successfully");
    const uintptr_t final_sp_el0 = abi_res.value();

    assert_test((final_sp_el0 % 16U) == 0U,
                "SP_EL0 is strictly 16-byte aligned (final_sp_el0 % 16 == 0)");
    assert_test(user_stack.argc == 4U, "Extracted argc = 4 accurately");
    assert_test(user_stack.argv_vaddr == final_sp_el0 + 8U,
                "argv array virtual address positioned at SP_EL0 + 8");

    address_space.destroy();
}

} // namespace Kernel::Shell::Tests