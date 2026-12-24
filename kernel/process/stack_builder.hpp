// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/mmu.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Process {

using Kernel::Loader::Elf64_auxv_t;
using Kernel::Loader::Result;

constexpr uintptr_t DEFAULT_USER_STACK_TOP = 0x000000003FFF0000ULL;
constexpr size_t DEFAULT_USER_STACK_SIZE = 256UL * 1024UL;     // 256 KiB (64 pages)
constexpr size_t STANDARD_AUXV_COUNT = 15U;                    // Excludes AT_NULL terminator
constexpr size_t INTERP_AUXV_COUNT = STANDARD_AUXV_COUNT + 1U; // Includes AT_BASE

struct UserStack {
    uintptr_t phys_base{0U};
    size_t size{0U};
    size_t num_pages{0U};
    uintptr_t virt_top{0U};
    uintptr_t virt_base{0U};
    uintptr_t final_sp_el0{0U};
    uintptr_t argv_vaddr{0U};
    uint64_t argc{0U};
};

enum class StackBuilderError : uint8_t {
    Success = 0,
    AllocationFailed,
    MappingFailed,
    BufferOverflow,
    InvalidAlignment,
    NullArgument
};

const char* stack_builder_error_str(StackBuilderError error) noexcept;

// Populates the standard Linux AArch64 auxiliary vector entries (excluding AT_NULL).
// When `at_base != 0`, also emits `AT_BASE` (requires capacity >= INTERP_AUXV_COUNT).
size_t populate_standard_auxv(const Loader::LoadedElf& loaded, Elf64_auxv_t* out_auxv,
                              size_t capacity, uintptr_t at_base = 0U) noexcept;

class UserStackBuilder {
  public:
    static Result<UserStack, StackBuilderError>
    create_and_map(MM::AddressSpace& address_space, uintptr_t virt_top = DEFAULT_USER_STACK_TOP,
                   size_t stack_size = DEFAULT_USER_STACK_SIZE) noexcept;

    static Result<uintptr_t, StackBuilderError> build_abi_layout(UserStack& stack, int argc,
                                                                 const char* const* argv,
                                                                 const char* const* envp = nullptr,
                                                                 const Elf64_auxv_t* auxv = nullptr,
                                                                 size_t auxv_count = 0U) noexcept;
};

} // namespace Kernel::Process