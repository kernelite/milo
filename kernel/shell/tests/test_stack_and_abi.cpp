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

    Kernel::Loader::LoadedElf dummy_loaded{};
    dummy_loaded.entry_point = 0x00400120ULL;
    dummy_loaded.phdr_vaddr = 0x00400040ULL;
    dummy_loaded.phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    dummy_loaded.phnum = 3U;

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        dummy_loaded, auxv, Kernel::Process::STANDARD_AUXV_COUNT);
    assert_test(auxv_count == Kernel::Process::STANDARD_AUXV_COUNT,
                "populate_standard_auxv emitted full distro ABI auxv entries");

    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 4, test_argv,
                                                                       test_envp, auxv, auxv_count);

    assert_test(abi_res.is_ok(), "System V ABI stack layout built successfully");
    const uintptr_t final_sp_el0 = abi_res.value();

    assert_test((final_sp_el0 % 16U) == 0U,
                "SP_EL0 is strictly 16-byte aligned (final_sp_el0 % 16 == 0)");
    assert_test(user_stack.argc == 4U, "Extracted argc = 4 accurately");
    assert_test(user_stack.argv_vaddr == final_sp_el0 + 8U,
                "argv array virtual address positioned at SP_EL0 + 8");

    const auto* const kstack =
        reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(user_stack.phys_base));
    const uintptr_t argv0_ptr =
        *reinterpret_cast<const uint64_t*>(kstack + (user_stack.argv_vaddr - user_stack.virt_base));
    // Walk past argc (1) + argv[0..3] + NULL (5) + envp[0..2] + NULL (4) = 10 words
    const uintptr_t auxv_vaddr = final_sp_el0 + (10U * sizeof(uint64_t));
    bool saw_hwcap = false;
    bool saw_clktck = false;
    bool saw_execfn = false;
    bool saw_random = false;
    bool saw_null = false;
    for (size_t idx = 0U; idx <= auxv_count; ++idx) {
        const auto* const entry = reinterpret_cast<const Kernel::Loader::Elf64_auxv_t*>(
            kstack + (auxv_vaddr - user_stack.virt_base) +
            (idx * sizeof(Kernel::Loader::Elf64_auxv_t)));
        if (entry->a_type == Kernel::Loader::AT_HWCAP && entry->a_un.a_val == 0x3ULL) {
            saw_hwcap = true;
        } else if (entry->a_type == Kernel::Loader::AT_CLKTCK && entry->a_un.a_val == 100ULL) {
            saw_clktck = true;
        } else if (entry->a_type == Kernel::Loader::AT_EXECFN && entry->a_un.a_val == argv0_ptr) {
            saw_execfn = true;
        } else if (entry->a_type == Kernel::Loader::AT_RANDOM &&
                   entry->a_un.a_val >= user_stack.virt_base &&
                   entry->a_un.a_val + 16U <= user_stack.virt_top) {
            saw_random = true;
        } else if (entry->a_type == Kernel::Loader::AT_NULL && entry->a_un.a_val == 0ULL) {
            saw_null = true;
        }
    }
    assert_test(saw_hwcap && saw_clktck && saw_execfn && saw_random && saw_null,
                "Auxv verified AT_HWCAP, AT_CLKTCK, AT_EXECFN, AT_RANDOM, and AT_NULL");

    address_space.destroy();
}

} // namespace Kernel::Shell::Tests