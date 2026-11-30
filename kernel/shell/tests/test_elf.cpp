// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_elf.cpp
// ==========================================================================

#include "core/log.hpp"
#include "loader/elf64.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_elf() noexcept {
    Kernel::Log::info(kTestTag, "Running ELF64 In-Memory Parser Verification Suite...");

    assert_test(sizeof(Kernel::Loader::Elf64_Ehdr) == 64U,
                "Kernel::Loader::Elf64_Ehdr size is exactly 64 bytes");
    assert_test(sizeof(Kernel::Loader::Elf64_Phdr) == 56U,
                "Kernel::Loader::Elf64_Phdr size is exactly 56 bytes");

    alignas(16) static uint8_t synth_elf[512];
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
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x0000000040080000ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_elf + 64U);
    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x100U;
    phdrs[0].p_vaddr = 0x400100ULL;
    phdrs[0].p_paddr = 0x400100ULL;
    phdrs[0].p_filesz = 0x40U;
    phdrs[0].p_memsz = 0x40U;
    phdrs[0].p_align = 0x1000U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x140U;
    phdrs[1].p_vaddr = 0x401140ULL;
    phdrs[1].p_paddr = 0x401140ULL;
    phdrs[1].p_filesz = 0x20U;
    phdrs[1].p_memsz = 0x60U;
    phdrs[1].p_align = 0x1000U;

    const size_t valid_elf_size = 0x140U + 0x20U;

    auto res_exec = Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size);
    assert_test(res_exec.is_ok(), "Parsed valid AArch64 Kernel::Loader::ET_EXEC binary");
    assert_test(res_exec->entry_point() == 0x0000000040080000ULL,
                "Extracted correct entry point address");
    assert_test(res_exec->segment_count() == 2U, "Extracted correct program header segment count");
    assert_test(res_exec->load_segment_count() == 2U,
                "Identified all Kernel::Loader::PT_LOAD segments");

    size_t inspected_load_segs = 0U;
    bool bss_calculated_correctly = false;
    res_exec->for_each_load_segment([&](const Kernel::Loader::Elf64Segment& seg) noexcept {
        inspected_load_segs++;
        if (seg.is_writable() && seg.bss_size() == 0x40U) {
            bss_calculated_correctly = true;
        }
    });
    assert_test(inspected_load_segs == 2U,
                "Iterated all Kernel::Loader::PT_LOAD segments without heap allocation");
    assert_test(bss_calculated_correctly,
                "Calculated zero-fill .bss byte count accurately (0x40 bytes)");

    ehdr->e_type = Kernel::Loader::ET_DYN;
    auto res_dyn = Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size);
    assert_test(res_dyn.is_ok() && res_dyn->is_position_independent(),
                "Parsed valid AArch64 Kernel::Loader::ET_DYN (PIE) binary");
    ehdr->e_type = Kernel::Loader::ET_EXEC;

    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, 50U).error() ==
                    Kernel::Loader::ElfStatus::BufferTooSmall,
                "Safely rejected truncated buffer (< 64 bytes) as BufferTooSmall");

    ehdr->e_ident[Kernel::Loader::EI_MAG1] = 'Z';
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::InvalidMagic,
                "Safely rejected corrupted magic bytes as InvalidMagic");
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = 'E';

    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS32;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedClass,
                "Safely rejected 32-bit ELF as UnsupportedClass");
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;

    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2MSB;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedEndianness,
                "Safely rejected Big-Endian ELF as UnsupportedEndianness");
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;

    ehdr->e_machine = Kernel::Loader::EM_X86_64;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedMachine,
                "Safely rejected x86_64 machine architecture as UnsupportedMachine");
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;

    ehdr->e_type = Kernel::Loader::ET_REL;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedType,
                "Safely rejected Kernel::Loader::ET_REL relocatable object as UnsupportedType");
    ehdr->e_type = Kernel::Loader::ET_EXEC;

    ehdr->e_phoff = 0xFFFFFFFFFF000000ULL;
    assert_test(
        Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
            Kernel::Loader::ElfStatus::MalformedProgramHeaderTable,
        "Safely rejected out-of-bounds Program Header Table as MalformedProgramHeaderTable");
    ehdr->e_phoff = 64U;

    phdrs[0].p_filesz = 0x80U;
    phdrs[0].p_memsz = 0x40U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::SegmentOutOfBounds,
                "Safely rejected segment where p_filesz > p_memsz as SegmentOutOfBounds");
    phdrs[0].p_filesz = 0x40U;

    phdrs[0].p_offset = valid_elf_size - 0x10U;
    phdrs[0].p_filesz = 0x40U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::SegmentOutOfBounds,
                "Safely rejected truncated segment payload as SegmentOutOfBounds");
    phdrs[0].p_offset = 0x100U;

    phdrs[0].p_align = 3U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::InvalidSegmentAlignment,
                "Safely rejected non-power-of-2 alignment as InvalidSegmentAlignment");

    phdrs[0].p_align = 0x1000U;
    phdrs[0].p_vaddr = 0x400200ULL;
    phdrs[0].p_offset = 0x100U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::InvalidSegmentAlignment,
                "Safely rejected incongruent virtual address alignment as InvalidSegmentAlignment");
    phdrs[0].p_vaddr = 0x400100ULL;
}

} // namespace Kernel::Shell::Tests