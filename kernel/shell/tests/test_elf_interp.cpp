// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_elf_interp.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

void cmd_test_elf_interp() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running PT_INTERP, Dynamic Linker Placement & AT_BASE Integration Suite...");

    alignas(16) static uint8_t main_bin[1024]{};
    alignas(16) static uint8_t interp_bin[1024]{};

    auto* const m_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(main_bin);
    m_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    m_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    m_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    m_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    m_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    m_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    m_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    m_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    m_ehdr->e_type = Kernel::Loader::ET_EXEC;
    m_ehdr->e_machine = HAL::get_platform_info().elf_machine;
    m_ehdr->e_version = Kernel::Loader::EV_CURRENT;
    m_ehdr->e_entry = 0x00400200ULL;
    m_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    m_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    m_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    m_ehdr->e_phnum = 2U;

    auto* const m_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        main_bin + sizeof(Kernel::Loader::Elf64_Ehdr));
    m_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    m_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    m_phdrs[0].p_offset = 0x200U;
    m_phdrs[0].p_vaddr = 0x00400200ULL;
    m_phdrs[0].p_paddr = 0x00400200ULL;
    m_phdrs[0].p_filesz = 0x40U;
    m_phdrs[0].p_memsz = 0x40U;
    m_phdrs[0].p_align = 0x1000U;

    static constexpr char kInterpPath[] = "/lib/ld-musl-aarch64.so.1";
    std::memcpy(main_bin + 0x100U, kInterpPath, sizeof(kInterpPath));
    m_phdrs[1].p_type = Kernel::Loader::PT_INTERP;
    m_phdrs[1].p_flags = Kernel::Loader::PF_R;
    m_phdrs[1].p_offset = 0x100U;
    m_phdrs[1].p_vaddr = 0ULL;
    m_phdrs[1].p_paddr = 0ULL;
    m_phdrs[1].p_filesz = sizeof(kInterpPath);
    m_phdrs[1].p_memsz = sizeof(kInterpPath);
    m_phdrs[1].p_align = 1U;

    auto parsed_main = Kernel::Loader::Elf64View::parse(main_bin, sizeof(main_bin));
    char extracted_path[64]{};
    const bool got_interp =
        parsed_main.is_ok() && parsed_main->has_interpreter() &&
        parsed_main->extract_interpreter_path(extracted_path, sizeof(extracted_path));
    assert_test(got_interp && str_equal(extracted_path, kInterpPath),
                "Elf64View parsed PT_INTERP interpreter path");
    if (!got_interp) {
        return;
    }

    auto* const i_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(interp_bin);
    i_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    i_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    i_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    i_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    i_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    i_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    i_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    i_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    i_ehdr->e_type = Kernel::Loader::ET_DYN;
    i_ehdr->e_machine = HAL::get_platform_info().elf_machine;
    i_ehdr->e_version = Kernel::Loader::EV_CURRENT;
    i_ehdr->e_entry = 0x0000000000000400ULL;
    i_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    i_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    i_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    i_ehdr->e_phnum = 1U;

    auto* const i_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        interp_bin + sizeof(Kernel::Loader::Elf64_Ehdr));
    i_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    i_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    i_phdrs[0].p_offset = 0x200U;
    i_phdrs[0].p_vaddr = 0x0000000000000200ULL;
    i_phdrs[0].p_paddr = 0x0000000000000200ULL;
    i_phdrs[0].p_filesz = 0x80U;
    i_phdrs[0].p_memsz = 0x100U;
    i_phdrs[0].p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(main_bin, sizeof(main_bin));
    assert_test(load_res.is_ok(), "Loaded main ELF64 binary into target AddressSpace");
    if (!load_res.is_ok()) {
        return;
    }

    auto interp_res = Kernel::Loader::load_elf_interpreter(
        interp_bin, sizeof(interp_bin), load_res->address_space, load_res->max_vaddr);
    assert_test(interp_res.is_ok(),
                "Loaded dynamic interpreter into non-overlapping user VA range");
    if (!interp_res.is_ok()) {
        load_res->address_space.destroy();
        return;
    }

    const auto interp = interp_res.value();
    uintptr_t mapped_pa = 0U;
    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    const bool interp_mapped =
        load_res->address_space.query_user_page(interp.base_addr + 0x200U, mapped_pa,
                                                mapped_flags) &&
        HAL::has_flag(mapped_flags, HAL::PageFlags::User | HAL::PageFlags::Execute);
    assert_test(interp.base_addr != 0U && interp.base_addr >= load_res->max_vaddr &&
                    interp.entry_point == interp.base_addr + 0x400ULL && interp_mapped,
                "Interpreter AT_BASE and entry_point computed without overlapping main binary");

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT, interp.base_addr);
    bool saw_at_base = false;
    bool saw_at_entry = false;
    for (size_t idx = 0U; idx < auxv_count; ++idx) {
        if (auxv[idx].a_type == Kernel::Loader::AT_BASE &&
            auxv[idx].a_un.a_val == interp.base_addr) {
            saw_at_base = true;
        }
        if (auxv[idx].a_type == Kernel::Loader::AT_ENTRY &&
            auxv[idx].a_un.a_val == load_res->entry_point) {
            saw_at_entry = true;
        }
    }
    assert_test(auxv_count == Kernel::Process::INTERP_AUXV_COUNT && saw_at_base && saw_at_entry,
                "Auxiliary vector populated AT_BASE while preserving main AT_ENTRY");

    load_res->address_space.destroy();
}

} // namespace Kernel::Shell::Tests