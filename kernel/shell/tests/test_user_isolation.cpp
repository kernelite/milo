// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_user_isolation.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/test_hooks.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_user_isolation() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 User Execution & Fault Isolation Tests...");

    alignas(16) static uint8_t synth_bin[512] = {0};
    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_bin);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x00400100ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 1U;

    const size_t code_bytes = HAL::Test::write_user_exit_program(synth_bin + 0x100U, 42);

    auto* const phdr = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_bin + 64U);
    phdr->p_type = Kernel::Loader::PT_LOAD;
    phdr->p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdr->p_offset = 0x100U;
    phdr->p_vaddr = 0x00400100ULL;
    phdr->p_paddr = 0x00400100ULL;
    phdr->p_filesz = code_bytes;
    phdr->p_memsz = code_bytes;
    phdr->p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(synth_bin, sizeof(synth_bin));
    assert_test(load_res.is_ok(), "Loaded user-space test payload");
    if (!load_res.is_ok()) {
        return;
    }

    const uintptr_t user_stack_frame = Kernel::MM::alloc_frame();
    load_res->address_space.map_user_page(0x0000000000800000ULL, user_stack_frame,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();

    load_res->address_space.activate();
    assert_test(Kernel::MM::AddressSpace::current_root_paddr() ==
                    load_res->address_space.root_paddr(),
                "TTBR0_EL1 switched to isolated user address space");

    const int64_t exit_code =
        HAL::get_cpu().enter_user_mode(load_res->entry_point, 0x0000000000801000ULL);
    assert_test(exit_code == 42, "EL0 process executed and exited with clean status 42");

    Kernel::MM::AddressSpace::activate_root(orig_root);

    Kernel::MM::free_frame(user_stack_frame);
    load_res->address_space.destroy();
}

} // namespace Kernel::Shell::Tests