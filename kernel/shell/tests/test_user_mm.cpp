// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_user_mm.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/test_hooks.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_user_mm() noexcept {
    Kernel::Log::info(kTestTag, "Running User Heap (sys_brk) & Anonymous Virtual Memory Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    alignas(16) static uint8_t synth_elf[2048]{};
    for (size_t i = 0U; i < sizeof(synth_elf); ++i) {
        synth_elf[i] = 0U;
    }

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_elf);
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
    ehdr->e_entry = 0x0000000000400100ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_elf + 64U);

    const size_t code_bytes = HAL::Test::write_user_mm_suite_program(synth_elf + 0x100U);
    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x100U;
    phdrs[0].p_vaddr = 0x0000000000400100ULL;
    phdrs[0].p_paddr = 0x0000000000400100ULL;
    phdrs[0].p_filesz = code_bytes;
    phdrs[0].p_memsz = code_bytes;
    phdrs[0].p_align = 0x1000U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x540U;
    phdrs[1].p_vaddr = 0x0000000000401540ULL;
    phdrs[1].p_paddr = 0x0000000000401540ULL;
    phdrs[1].p_filesz = 0x40U;
    phdrs[1].p_memsz = 0x180U;
    phdrs[1].p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(synth_elf, sizeof(synth_elf));
    assert_test(load_res.is_ok(), "Loaded multi-segment ELF with .bss segment");
    if (!load_res.is_ok()) {
        return;
    }

    constexpr uintptr_t EXPECTED_BRK_START = 0x0000000000402000ULL;
    assert_test(load_res->max_vaddr == EXPECTED_BRK_START,
                "LoadedElf::max_vaddr equals page-aligned end of .bss (0x402000)");

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for user_mm test");
    if (proc == nullptr) {
        load_res->address_space.destroy();
        return;
    }

    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
    assert_test(proc->brk_start() == EXPECTED_BRK_START &&
                    proc->brk_current() == EXPECTED_BRK_START,
                "PCB brk_start and brk_current initialized to LoadedElf::max_vaddr");

    constexpr uintptr_t ARGS_VADDR = 0x0000000000401540ULL;
    const HAL::Test::UserMmSuiteArgs mm_args{.expected_brk_start = EXPECTED_BRK_START};
    Kernel::MM::copy_to_user(proc->address_space(), ARGS_VADDR, &mm_args, sizeof(mm_args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    assert_test(stack_res.is_ok(), "Allocated and mapped user stack");
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"user_mm_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0,
                "EL0 sys_brk (expand/shrink/ceiling) & sys_mmap/sys_munmap verified");
    assert_test(proc->brk_current() == EXPECTED_BRK_START,
                "Shrinking brk restored brk_current to brk_start");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB slot released cleanly back to static process table");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All ELF, heap, mmap, stack, and page-table frames freed cleanly");
}

} // namespace Kernel::Shell::Tests