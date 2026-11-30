// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_proc_exit.cpp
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

void cmd_test_proc_exit() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Process PID & Exit Lifecycle Suite (getpid/_exit/exit_group)...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();
    const uintptr_t kernel_root = Kernel::MM::AddressSpace::current_root_paddr();

    auto* const proc1 = Kernel::Process::Process::create(0U);
    assert_test(proc1 != nullptr && proc1->pid() > 0U,
                "Allocated PCB 1 with non-zero monotonic PID");
    if (proc1 == nullptr) {
        return;
    }
    const uint32_t pid1 = proc1->pid();

    auto as1_res = Kernel::MM::AddressSpace::create();
    if (!as1_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc1);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace for PCB 1");
        return;
    }
    proc1->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as1_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    const uintptr_t code1_paddr = Kernel::MM::alloc_frame();
    proc1->address_space().map_user_page(CODE_VADDR, code1_paddr,
                                         HAL::PageFlags::User | HAL::PageFlags::Read |
                                             HAL::PageFlags::Execute);

    auto* const k_code1 = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code1_paddr));
    const size_t code1_bytes = HAL::Test::write_user_proc_lifecycle_program(k_code1);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code1), code1_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack1_res = Kernel::Process::UserStackBuilder::create_and_map(proc1->address_space());
    if (!stack1_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc1);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack for PCB 1");
        return;
    }
    proc1->set_user_stack(stack1_res.value());

    const char* const argv1[] = {"proc_exit_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc1->user_stack(), 1, argv1);

    proc1->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc1->context(), CODE_VADDR,
                                           proc1->user_stack().final_sp_el0, pid1, 0ULL);

    const int64_t status1 = proc1->execute();
    assert_test(status1 == 42 && proc1->state() == Kernel::Process::ProcessState::Zombie &&
                    proc1->exit_status() == 42,
                "SYS_GETPID & SYS_EXIT(42) transitioned PCB 1 to Zombie with status 42");
    assert_test(Kernel::MM::AddressSpace::current_root_paddr() == kernel_root,
                "TTBR0_EL1 restored to kernel root after SYS_EXIT");

    Kernel::Process::Process::destroy(*proc1);
    assert_test(Kernel::Process::Process::find_by_pid(pid1) == nullptr &&
                    Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "Reaping PCB 1 freed all physical frames back to baseline");

    alignas(16) static uint8_t synth_elf[512]{};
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
    ehdr->e_phnum = 1U;

    const size_t elf_code_bytes = HAL::Test::write_user_proc_lifecycle_program(synth_elf + 0x100U);
    auto* const phdr = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_elf + 64U);
    phdr->p_type = Kernel::Loader::PT_LOAD;
    phdr->p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdr->p_offset = 0x100U;
    phdr->p_vaddr = 0x0000000000400100ULL;
    phdr->p_paddr = 0x0000000000400100ULL;
    phdr->p_filesz = elf_code_bytes;
    phdr->p_memsz = elf_code_bytes;
    phdr->p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(synth_elf, sizeof(synth_elf));
    assert_test(load_res.is_ok(), "Loaded ELF image for SYS_EXIT_GROUP test");
    if (!load_res.is_ok()) {
        return;
    }

    auto* const proc2 = Kernel::Process::Process::create(0U);
    assert_test(proc2 != nullptr && proc2->pid() > pid1,
                "Allocated PCB 2 with strictly monotonic PID");
    if (proc2 == nullptr) {
        load_res->address_space.destroy();
        return;
    }

    proc2->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack2_res = Kernel::Process::UserStackBuilder::create_and_map(proc2->address_space());
    if (!stack2_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc2);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack for PCB 2");
        return;
    }
    proc2->set_user_stack(stack2_res.value());

    const char* const argv2[] = {"proc_exit_group_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc2->user_stack(), 1, argv2);

    Kernel::Process::init_user_cpu_context(proc2->context(), proc2->entry_point(),
                                           proc2->user_stack().final_sp_el0, proc2->pid(), 1ULL);

    const int64_t status2 = proc2->execute();
    assert_test(status2 == 42 && proc2->state() == Kernel::Process::ProcessState::Zombie &&
                    proc2->exit_status() == 42,
                "SYS_EXIT_GROUP(42) terminated EL0 process and delivered exit status 42");
    assert_test(Kernel::MM::AddressSpace::current_root_paddr() == kernel_root,
                "TTBR0_EL1 restored to kernel root after SYS_EXIT_GROUP");

    Kernel::Process::Process::destroy(*proc2);
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "Reaping PCB 2 reclaimed all ELF, stack, and page-table frames");
}

} // namespace Kernel::Shell::Tests