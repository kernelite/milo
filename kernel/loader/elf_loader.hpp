// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/traits.hpp"
#include "loader/elf64.hpp"
#include "mm/AddressSpace.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Loader {

enum class ElfLoaderError : uint8_t {
    Success = 0,
    InvalidElf,
    NoLoadSegments,
    OutOfMemory,
    PageMappingFailed,
    InvalidSegmentAlignment,
    ArithmeticOverflow,
    SegmentOutOfBounds,
};

struct LoadedElf {
    Kernel::MM::AddressSpace address_space;
    uintptr_t entry_point{0U};
    uintptr_t max_vaddr{0U};
    uintptr_t phdr_vaddr{0U};
    uint16_t phentsize{0U};
    uint16_t phnum{0U};
    size_t loaded_segment_count{0U};
};

struct LoadedInterpreter {
    uintptr_t base_addr{0U};
    uintptr_t entry_point{0U};
    size_t loaded_segment_count{0U};
};

// Function prototypes
Result<LoadedElf, ElfLoaderError> load_elf(const uint8_t* elf_data, size_t size) noexcept;

inline Result<LoadedElf, ElfLoaderError> load_elf(const void* elf_data, size_t size) noexcept {
    return load_elf(static_cast<const uint8_t*>(elf_data), size);
}

Result<LoadedInterpreter, ElfLoaderError>
load_elf_interpreter(const uint8_t* elf_data, size_t size, MM::AddressSpace& address_space,
                     uintptr_t min_base_hint = 0U) noexcept;

inline Result<LoadedInterpreter, ElfLoaderError>
load_elf_interpreter(const void* elf_data, size_t size, MM::AddressSpace& address_space,
                     uintptr_t min_base_hint = 0U) noexcept {
    return load_elf_interpreter(static_cast<const uint8_t*>(elf_data), size, address_space,
                                min_base_hint);
}

} // namespace Kernel::Loader