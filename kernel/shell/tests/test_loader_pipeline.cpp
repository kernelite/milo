// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_loader_pipeline.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_loader_pipeline() noexcept {
    Kernel::Log::info(kTestTag, "Running Segment Loader Pipeline & OOM Rollback Suite...");

    alignas(16) static uint8_t test_elf_buf[1024] = {0};
    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(test_elf_buf);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x00400180ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(test_elf_buf + 64U);

    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x180U;
    phdrs[0].p_vaddr = 0x00400180ULL;
    phdrs[0].p_paddr = 0x00400180ULL;
    phdrs[0].p_filesz = 0x40U;
    phdrs[0].p_memsz = 0x40U;
    phdrs[0].p_align = 0x1000U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x240U;
    phdrs[1].p_vaddr = 0x00401240ULL;
    phdrs[1].p_paddr = 0x00401240ULL;
    phdrs[1].p_filesz = 0x20U;
    phdrs[1].p_memsz = 0x80U;
    phdrs[1].p_align = 0x1000U;

    for (size_t i = 0U; i < 0x20U; ++i) {
        test_elf_buf[0x240U + i] = static_cast<uint8_t>(0xAAU);
    }

    const size_t pages_initial = Kernel::MM::pfa_allocated_pages_count();

    auto load_res = Kernel::Loader::load_elf(test_elf_buf, sizeof(test_elf_buf));
    assert_test(load_res.is_ok(), "Segment Loader loaded valid multi-segment ELF");
    assert_test(load_res->entry_point == 0x00400180ULL, "Extracted accurate execution entry point");

    load_res->address_space.destroy();
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_initial,
                "Clean teardown returned all allocated frames to PFA");

    Kernel::Log::debug(kTestTag, "Simulating OOM condition on Segment 1 memsz...");
    const size_t pages_before_oom = Kernel::MM::pfa_allocated_pages_count();

    phdrs[1].p_vaddr = 0x80000240ULL;
    phdrs[1].p_paddr = 0x80000240ULL;
    phdrs[1].p_memsz = HAL::get_platform_info().ram_size + (16ULL * 1024ULL * 1024ULL);
    auto oom_res = Kernel::Loader::load_elf(test_elf_buf, sizeof(test_elf_buf));
    if (oom_res.is_ok()) {
        oom_res->address_space.destroy();
    }

    assert_test(oom_res.is_err() && oom_res.error() == Kernel::Loader::ElfLoaderError::OutOfMemory,
                "Loader detected OutOfMemory and aborted instantiation safely");

    const size_t pages_after_oom = Kernel::MM::pfa_allocated_pages_count();
    assert_test(pages_before_oom == pages_after_oom,
                "OOM Rollback Verification: Zero physical frames leaked");

    // Shared 4 KiB boundary page between two PT_LOAD segments (RX + RW)
    alignas(16) static uint8_t shared_elf_buf[1024] = {0};
    auto* const sh_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(shared_elf_buf);
    sh_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    sh_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    sh_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    sh_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    sh_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    sh_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    sh_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    sh_ehdr->e_type = Kernel::Loader::ET_EXEC;
    sh_ehdr->e_machine = HAL::get_platform_info().elf_machine;
    sh_ehdr->e_version = Kernel::Loader::EV_CURRENT;
    sh_ehdr->e_entry = 0x00400200ULL;
    sh_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    sh_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    sh_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    sh_ehdr->e_phnum = 2U;

    auto* const sh_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        shared_elf_buf + sizeof(Kernel::Loader::Elf64_Ehdr));
    sh_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    sh_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    sh_phdrs[0].p_offset = 0x200U;
    sh_phdrs[0].p_vaddr = 0x00400200ULL;
    sh_phdrs[0].p_paddr = 0x00400200ULL;
    sh_phdrs[0].p_filesz = 0x40U;
    sh_phdrs[0].p_memsz = 0x40U;
    sh_phdrs[0].p_align = 0x1000U;
    shared_elf_buf[0x200U] = 0xAAU;

    sh_phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    sh_phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    sh_phdrs[1].p_offset = 0x300U;
    sh_phdrs[1].p_vaddr = 0x00400300ULL;
    sh_phdrs[1].p_paddr = 0x00400300ULL;
    sh_phdrs[1].p_filesz = 0x20U;
    sh_phdrs[1].p_memsz = 0x20U;
    sh_phdrs[1].p_align = 0x1000U;
    shared_elf_buf[0x300U] = 0x55U;

    auto shared_res = Kernel::Loader::load_elf(shared_elf_buf, sizeof(shared_elf_buf));
    assert_test(shared_res.is_ok(), "Loader handled shared 4 KiB boundary PT_LOAD page");
    if (shared_res.is_ok()) {
        uintptr_t pa = 0U;
        HAL::PageFlags fl = HAL::PageFlags::None;
        const bool mapped = shared_res->address_space.query_user_page(0x00400000ULL, pa, fl);
        assert_test(mapped && HAL::has_flag(fl, HAL::PageFlags::Execute) &&
                        HAL::has_flag(fl, HAL::PageFlags::Write),
                    "Shared boundary page merged RX and RW permissions");
        if (mapped) {
            const auto* const p0 = reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(pa));
            assert_test(p0[0x200U] == 0xAAU && p0[0x300U] == 0x55U,
                        "Shared boundary page preserved both segment payloads");
        }
        shared_res->address_space.destroy();
    }
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_initial,
                "Shared boundary page teardown returned all frames to PFA");

    sh_phdrs[1].p_vaddr = UINT64_MAX - 0x100ULL;
    sh_phdrs[1].p_memsz = 0x200ULL;
    sh_phdrs[1].p_align = 1U;
    const auto overflow_res =
        Kernel::Loader::Elf64View::parse(shared_elf_buf, sizeof(shared_elf_buf));
    assert_test(overflow_res.is_err() &&
                    overflow_res.error() == Kernel::Loader::ElfStatus::SegmentOutOfBounds,
                "Elf64View rejected p_vaddr + p_memsz overflow as SegmentOutOfBounds");

    phdrs[1].p_memsz = 0x80U;
}

} // namespace Kernel::Shell::Tests