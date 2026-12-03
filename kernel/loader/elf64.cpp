// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "loader/elf64.hpp"

#include "hal/cpu.hpp"

namespace Kernel::Loader {

const char* elf_status_str(ElfStatus status) noexcept {
    switch (status) {
    case ElfStatus::Success:
        return "Success";
    case ElfStatus::BufferTooSmall:
        return "BufferTooSmall";
    case ElfStatus::InvalidMagic:
        return "InvalidMagic";
    case ElfStatus::UnsupportedClass:
        return "UnsupportedClass";
    case ElfStatus::UnsupportedEndianness:
        return "UnsupportedEndianness";
    case ElfStatus::UnsupportedVersion:
        return "UnsupportedVersion";
    case ElfStatus::UnsupportedMachine:
        return "UnsupportedMachine";
    case ElfStatus::UnsupportedType:
        return "UnsupportedType";
    case ElfStatus::MalformedProgramHeaderTable:
        return "MalformedProgramHeaderTable";
    case ElfStatus::SegmentOutOfBounds:
        return "SegmentOutOfBounds";
    case ElfStatus::InvalidSegmentAlignment:
        return "InvalidSegmentAlignment";
    default:
        return "UnknownError";
    }
}

bool Elf64View::has_interpreter() const noexcept {
    if (m_ehdr == nullptr || m_phdrs == nullptr || m_data == nullptr) {
        return false;
    }
    for (size_t i = 0U; i < m_ehdr->e_phnum; ++i) {
        const auto& phdr = m_phdrs[i];
        if (phdr.p_type == PT_INTERP && phdr.p_filesz > 0U && phdr.p_offset <= m_size &&
            phdr.p_filesz <= (m_size - phdr.p_offset)) {
            return true;
        }
    }
    return false;
}

bool Elf64View::extract_interpreter_path(char* out_buf, size_t out_cap) const noexcept {
    if (out_buf == nullptr || out_cap < 2U || m_ehdr == nullptr || m_phdrs == nullptr ||
        m_data == nullptr) {
        return false;
    }

    for (size_t i = 0U; i < m_ehdr->e_phnum; ++i) {
        const auto& phdr = m_phdrs[i];
        if (phdr.p_type != PT_INTERP) {
            continue;
        }
        if (phdr.p_filesz == 0U || phdr.p_offset > m_size ||
            phdr.p_filesz > (m_size - phdr.p_offset)) {
            return false;
        }

        const auto* const raw = reinterpret_cast<const char*>(m_data + phdr.p_offset);
        const auto max_scan = static_cast<size_t>(phdr.p_filesz);
        size_t path_len = 0U;
        while (path_len < max_scan && raw[path_len] != '\0') {
            ++path_len;
        }
        if (path_len == 0U || path_len >= out_cap) {
            return false;
        }

        for (size_t idx = 0U; idx < path_len; ++idx) {
            out_buf[idx] = raw[idx];
        }
        out_buf[path_len] = '\0';
        return true;
    }

    return false;
}

Result<Elf64View, ElfStatus> Elf64View::parse(const uint8_t* data, size_t size) noexcept {
    // 1. Validate minimum buffer size
    if (data == nullptr || size < sizeof(Elf64_Ehdr)) {
        return ElfStatus::BufferTooSmall;
    }

    const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);

    // 2. Validate magic bytes (0x7F, 'E', 'L', 'F')
    if (ehdr->e_ident[EI_MAG0] != ELFMAG0 || ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
        ehdr->e_ident[EI_MAG2] != ELFMAG2 || ehdr->e_ident[EI_MAG3] != ELFMAG3) {
        return ElfStatus::InvalidMagic;
    }

    // 3. Enforce 64-bit architecture
    if (ehdr->e_ident[EI_CLASS] != ELFCLASS64) {
        return ElfStatus::UnsupportedClass;
    }

    // 4. Enforce Little-Endian byte order
    if (ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
        return ElfStatus::UnsupportedEndianness;
    }

    // 5. Enforce current ELF version
    if (ehdr->e_ident[EI_VERSION] != EV_CURRENT) {
        return ElfStatus::UnsupportedVersion;
    }

    // 6. Enforce target architecture
    if (ehdr->e_machine != HAL::get_platform_info().elf_machine) {
        return ElfStatus::UnsupportedMachine;
    }

    // 7. Enforce executable or position-independent executable type
    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) {
        return ElfStatus::UnsupportedType;
    }

    // 8. Validate execution header size
    if (ehdr->e_ehsize != sizeof(Elf64_Ehdr)) {
        return ElfStatus::MalformedProgramHeaderTable;
    }

    // Executable binaries must contain at least one program header
    if (ehdr->e_phnum == 0U) {
        return ElfStatus::MalformedProgramHeaderTable;
    }

    // Enforce standard 56-byte Program Header entry size
    if (ehdr->e_phentsize != sizeof(Elf64_Phdr)) {
        return ElfStatus::MalformedProgramHeaderTable;
    }

    // Program header table bounds and overflow protection
    const uint64_t ph_table_size = static_cast<uint64_t>(ehdr->e_phnum) * sizeof(Elf64_Phdr);
    if (ehdr->e_phoff > size || ph_table_size > size - ehdr->e_phoff) {
        return ElfStatus::MalformedProgramHeaderTable;
    }

    const auto* phdrs = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);

    // 9. Validate each PT_LOAD and PT_INTERP segment
    for (size_t i = 0U; i < ehdr->e_phnum; ++i) {
        const auto& phdr = phdrs[i];
        if (phdr.p_type == PT_LOAD) {
            // Memory vs. File Size check: filesz <= memsz (difference represents .bss)
            if (phdr.p_filesz > phdr.p_memsz) {
                return ElfStatus::SegmentOutOfBounds;
            }

            // Virtual address range overflow protection
            if (phdr.p_vaddr > UINT64_MAX - phdr.p_memsz) {
                return ElfStatus::SegmentOutOfBounds;
            }

            // Buffer containment with arithmetic overflow protection
            if (phdr.p_offset > size || phdr.p_filesz > size - phdr.p_offset) {
                return ElfStatus::SegmentOutOfBounds;
            }

            // Alignment: p_align must be 0 or a power of 2
            if (phdr.p_align > 1U) {
                if ((phdr.p_align & (phdr.p_align - 1U)) != 0U) {
                    return ElfStatus::InvalidSegmentAlignment;
                }
                // If non-zero, verify congruent offsets modulo alignment
                if ((phdr.p_vaddr % phdr.p_align) != (phdr.p_offset % phdr.p_align)) {
                    return ElfStatus::InvalidSegmentAlignment;
                }
            }
        } else if (phdr.p_type == PT_INTERP) {
            if (phdr.p_filesz == 0U || phdr.p_offset > size ||
                phdr.p_filesz > (size - phdr.p_offset)) {
                return ElfStatus::SegmentOutOfBounds;
            }
        }
    }

    return Elf64View(data, size, ehdr, phdrs);
}
} // namespace Kernel::Loader