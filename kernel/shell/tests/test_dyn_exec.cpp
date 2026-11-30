// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_dyn_exec.cpp
// ==========================================================================

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "fs/cpio.hpp"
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
#include <cstring>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

void cmd_test_dyn_exec() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Dynamic C Binary, ld.so/libc.so & Shared RO Frame Suite...");

    const size_t pages_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc_a = Kernel::Process::Process::create(0U);
    assert_test(proc_a != nullptr, "Allocated Process A for dynamic execution test");
    if (proc_a == nullptr) {
        return;
    }

    uintptr_t interp_base_addr = 0U;
    uintptr_t interp_entry_pc = 0U;
    bool used_initrd_dyn = false;

    if (g_initrd_loc.valid && g_initrd_loc.start_paddr != 0U && g_initrd_loc.size > 0U) {
        const auto* const cpio_kva =
            reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr));
        Kernel::FS::CpioEntry dyn_entry{};
        if (Kernel::FS::cpio_lookup(cpio_kva, g_initrd_loc.size, "/bin/hello_dyn", dyn_entry) ==
                Kernel::FS::CpioStatus::Success &&
            dyn_entry.is_regular_file) {
            auto parsed = Kernel::Loader::Elf64View::parse(dyn_entry.data, dyn_entry.size);
            char interp_path[Kernel::Process::MAX_PATH_LEN]{};
            if (parsed.is_ok() &&
                parsed->extract_interpreter_path(interp_path, sizeof(interp_path))) {
                Kernel::FS::CpioEntry interp_entry{};
                if (Kernel::FS::cpio_lookup(cpio_kva, g_initrd_loc.size, interp_path,
                                            interp_entry) == Kernel::FS::CpioStatus::Success &&
                    interp_entry.is_regular_file) {
                    auto load_res = Kernel::Loader::load_elf(dyn_entry.data, dyn_entry.size);
                    if (load_res.is_ok()) {
                        auto interp_res = Kernel::Loader::load_elf_interpreter(
                            interp_entry.data, interp_entry.size, load_res->address_space,
                            load_res->max_vaddr);
                        if (interp_res.is_ok()) {
                            auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(
                                load_res->address_space);
                            if (stack_res.is_ok()) {
                                auto stack = stack_res.value();
                                Kernel::Loader::Elf64_auxv_t
                                    auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
                                const size_t auxv_count = Kernel::Process::populate_standard_auxv(
                                    *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT,
                                    interp_res->base_addr);
                                const char* const argv[] = {"/bin/hello_dyn", nullptr};
                                const char* const envp[] = {"PATH=/bin:/lib", "TERM=vt100",
                                                            nullptr};
                                if (Kernel::Process::UserStackBuilder::build_abi_layout(
                                        stack, 1, argv, envp, auxv, auxv_count)
                                        .is_ok()) {
                                    interp_base_addr = interp_res->base_addr;
                                    interp_entry_pc = interp_res->entry_point;
                                    proc_a->set_exe_path("/bin/hello_dyn");
                                    proc_a->attach_elf(
                                        static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
                                    proc_a->set_user_stack(stack);
                                    Kernel::Process::init_user_cpu_context(
                                        proc_a->context(), interp_entry_pc, stack.final_sp_el0,
                                        stack.argc, stack.argv_vaddr);
                                    used_initrd_dyn = true;
                                } else {
                                    load_res->address_space.destroy();
                                }
                            } else {
                                load_res->address_space.destroy();
                            }
                        } else {
                            load_res->address_space.destroy();
                        }
                    }
                }
            }
        }
    }

    if (!used_initrd_dyn) {
        alignas(16) static uint8_t synth_dyn[1024]{};
        alignas(16) static uint8_t synth_ldso[1024]{};
        std::memset(synth_dyn, 0, sizeof(synth_dyn));
        std::memset(synth_ldso, 0, sizeof(synth_ldso));

        auto* const d_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_dyn);
        d_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
        d_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
        d_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
        d_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
        d_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
        d_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
        d_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
        d_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
        d_ehdr->e_type = Kernel::Loader::ET_EXEC;
        d_ehdr->e_machine = HAL::get_platform_info().elf_machine;
        d_ehdr->e_version = Kernel::Loader::EV_CURRENT;
        d_ehdr->e_entry = 0x00400200ULL;
        d_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
        d_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
        d_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
        d_ehdr->e_phnum = 2U;

        auto* const d_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            synth_dyn + sizeof(Kernel::Loader::Elf64_Ehdr));
        d_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
        d_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
        d_phdrs[0].p_offset = 0x200U;
        d_phdrs[0].p_vaddr = 0x00400200ULL;
        d_phdrs[0].p_paddr = 0x00400200ULL;
        d_phdrs[0].p_filesz = 0x20U;
        d_phdrs[0].p_memsz = 0x20U;
        d_phdrs[0].p_align = 0x1000U;

        static constexpr char kInterp[] = "/lib/ld.so";
        std::memcpy(synth_dyn + 0x100U, kInterp, sizeof(kInterp));
        d_phdrs[1].p_type = Kernel::Loader::PT_INTERP;
        d_phdrs[1].p_flags = Kernel::Loader::PF_R;
        d_phdrs[1].p_offset = 0x100U;
        d_phdrs[1].p_vaddr = 0ULL;
        d_phdrs[1].p_paddr = 0ULL;
        d_phdrs[1].p_filesz = sizeof(kInterp);
        d_phdrs[1].p_memsz = sizeof(kInterp);
        d_phdrs[1].p_align = 1U;

        auto* const l_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_ldso);
        l_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
        l_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
        l_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
        l_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
        l_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
        l_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
        l_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
        l_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
        l_ehdr->e_type = Kernel::Loader::ET_DYN;
        l_ehdr->e_machine = HAL::get_platform_info().elf_machine;
        l_ehdr->e_version = Kernel::Loader::EV_CURRENT;
        l_ehdr->e_entry = 0x0000000000000200ULL;
        l_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
        l_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
        l_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
        l_ehdr->e_phnum = 1U;

        auto* const l_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            synth_ldso + sizeof(Kernel::Loader::Elf64_Ehdr));
        l_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
        l_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
        l_phdrs[0].p_offset = 0x200U;
        l_phdrs[0].p_vaddr = 0x0000000000000200ULL;
        l_phdrs[0].p_paddr = 0x0000000000000200ULL;
        l_phdrs[0].p_filesz = 0x20U;
        l_phdrs[0].p_memsz = 0x20U;
        l_phdrs[0].p_align = 0x1000U;

        auto load_res = Kernel::Loader::load_elf(synth_dyn, sizeof(synth_dyn));
        if (!load_res.is_ok()) {
            Kernel::Process::Process::destroy(*proc_a);
            assert_test(false, "Loaded synthetic dynamic ELF");
            return;
        }
        auto interp_res = Kernel::Loader::load_elf_interpreter(
            synth_ldso, sizeof(synth_ldso), load_res->address_space, load_res->max_vaddr);
        if (!interp_res.is_ok()) {
            load_res->address_space.destroy();
            Kernel::Process::Process::destroy(*proc_a);
            assert_test(false, "Loaded synthetic dynamic linker");
            return;
        }
        auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(load_res->address_space);
        if (!stack_res.is_ok()) {
            load_res->address_space.destroy();
            Kernel::Process::Process::destroy(*proc_a);
            assert_test(false, "Created stack for dynamic process");
            return;
        }
        auto stack = stack_res.value();
        Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
        const size_t auxv_count = Kernel::Process::populate_standard_auxv(
            *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT, interp_res->base_addr);
        const char* const argv[] = {"/bin/hello_dyn", nullptr};
        (void)Kernel::Process::UserStackBuilder::build_abi_layout(stack, 1, argv, nullptr, auxv,
                                                                  auxv_count);

        auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt([&]() -> uintptr_t {
            uintptr_t pa = 0U;
            HAL::PageFlags fl = HAL::PageFlags::None;
            (void)load_res->address_space.query_user_page(interp_res->entry_point, pa, fl);
            return pa;
        }()));
        const size_t code_bytes = HAL::Test::write_user_exit_program(k_code, 0);
        HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
        HAL::get_cpu().invalidate_icache();

        interp_base_addr = interp_res->base_addr;
        interp_entry_pc = interp_res->entry_point;
        proc_a->set_exe_path("/bin/hello_dyn");
        proc_a->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
        proc_a->set_user_stack(stack);
        Kernel::Process::init_user_cpu_context(proc_a->context(), interp_entry_pc,
                                               stack.final_sp_el0, stack.argc, stack.argv_vaddr);
    }

    auto* const proc_b = Kernel::Process::Process::create(proc_a->pid());
    if (proc_b == nullptr) {
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Allocated concurrent Process B");
        return;
    }
    proc_b->set_state(Kernel::Process::ProcessState::Zombie);

    auto cloned_as_res = proc_a->address_space().clone();
    if (!cloned_as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc_b);
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Cloned AddressSpace for concurrent dynamic process");
        return;
    }

    auto stack_b_res = Kernel::Process::UserStackBuilder::create_and_map(cloned_as_res.value());
    if (!stack_b_res.is_ok()) {
        cloned_as_res.value().destroy();
        Kernel::Process::Process::destroy(*proc_b);
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Allocated stack for concurrent dynamic process");
        return;
    }

    auto stack_b = stack_b_res.value();
    Kernel::Loader::LoadedElf main_meta_b{};
    main_meta_b.entry_point = proc_a->entry_point();
    main_meta_b.max_vaddr = proc_a->brk_start();
    Kernel::Loader::Elf64_auxv_t auxv_b[Kernel::Process::INTERP_AUXV_COUNT]{};
    const size_t auxv_b_count = Kernel::Process::populate_standard_auxv(
        main_meta_b, auxv_b, Kernel::Process::INTERP_AUXV_COUNT, interp_base_addr);
    const char* const argv_b[] = {"/bin/hello_dyn", nullptr};
    const char* const envp_b[] = {"PATH=/bin:/lib", "TERM=vt100", nullptr};
    if (!Kernel::Process::UserStackBuilder::build_abi_layout(stack_b, 1, argv_b, envp_b, auxv_b,
                                                             auxv_b_count)
             .is_ok()) {
        cloned_as_res.value().destroy();
        Kernel::Process::Process::destroy(*proc_b);
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Built System V ABI stack for concurrent Process B");
        return;
    }

    proc_b->set_exe_path(proc_a->exe_path());
    proc_b->address_space() = static_cast<Kernel::MM::AddressSpace&&>(cloned_as_res.value());
    proc_b->set_user_stack(stack_b);
    proc_b->set_entry_point(proc_a->entry_point());
    Kernel::Process::init_user_cpu_context(proc_b->context(), interp_entry_pc, stack_b.final_sp_el0,
                                           stack_b.argc, stack_b.argv_vaddr);

    uintptr_t pa_a = 0U;
    uintptr_t pa_b = 0U;
    HAL::PageFlags fl_a = HAL::PageFlags::None;
    HAL::PageFlags fl_b = HAL::PageFlags::None;
    const bool found_a = proc_a->address_space().query_user_page(interp_entry_pc, pa_a, fl_a);
    const bool found_b = proc_b->address_space().query_user_page(interp_entry_pc, pa_b, fl_b);
    const uintptr_t frame_a = pa_a & ~(HAL::get_platform_info().page_size - 1U);
    const uintptr_t frame_b = pa_b & ~(HAL::get_platform_info().page_size - 1U);
    const bool shared_ro_frame = found_a && found_b && (frame_a == frame_b) &&
                                 !HAL::has_flag(fl_b, HAL::PageFlags::Write) &&
                                 Kernel::MM::page_ref_count(frame_a) >= 2U;
    assert_test(shared_ro_frame,
                "Concurrent dynamic processes share read-only library/interpreter physical frame");

    const int64_t status_a = proc_a->execute();
    proc_b->set_state(Kernel::Process::ProcessState::Ready);
    const int64_t status_b = proc_b->execute();
    assert_test(status_a == 0 && status_b == 0,
                "Both concurrent dynamic processes executed and exited cleanly with status 0");

    const uintptr_t stack_a_paddr = proc_a->user_stack().phys_base;
    const size_t stack_a_pages = proc_a->user_stack().num_pages;
    const uintptr_t stack_b_paddr = proc_b->user_stack().phys_base;
    const size_t stack_b_pages = proc_b->user_stack().num_pages;

    Kernel::Process::Process::destroy(*proc_b);
    Kernel::Process::Process::destroy(*proc_a);

    if (stack_b_paddr != 0U && stack_b_pages > 0U &&
        Kernel::MM::pfa_is_page_allocated(stack_b_paddr)) {
        Kernel::MM::free_frames(stack_b_paddr, stack_b_pages);
    }
    if (stack_a_paddr != 0U && stack_a_pages > 0U &&
        Kernel::MM::pfa_is_page_allocated(stack_a_paddr)) {
        Kernel::MM::free_frames(stack_a_paddr, stack_a_pages);
    }

    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_free_pages_count() == pages_before,
                "Zero leaks after concurrent dynamic process execution and teardown");
}

} // namespace Kernel::Shell::Tests