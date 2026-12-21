// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "loader/elf64.hpp"
#include "mm/MemoryObject.hpp"
#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::MM {

using Kernel::Loader::Result;

inline uintptr_t phys_to_virt(uintptr_t paddr) noexcept {
    return paddr + HAL::get_platform_info().higher_half_offset;
}

inline uintptr_t virt_to_phys(uintptr_t vaddr) noexcept {
    return vaddr - HAL::get_platform_info().higher_half_offset;
}

inline uintptr_t user_addr_space_limit() noexcept {
    return HAL::get_platform_info().user_va_limit;
}

enum class AddressSpaceError : uint8_t {
    Success = 0,
    OutOfMemory,
    InvalidVirtualAddress,
    InvalidPhysicalAddress,
    PageAlreadyMapped,
    NotMapped,
    RootAllocationFailed
};

struct Vma {
    uintptr_t start_vaddr{0U};
    uintptr_t end_vaddr{0U};
    HAL::PageFlags page_flags{HAL::PageFlags::None};
    uint64_t prot{0ULL};
    uint64_t map_flags{0ULL};
    MemoryObject* backing_obj{nullptr};
    uint64_t file_offset{0ULL};

    [[nodiscard]] constexpr size_t size() const noexcept {
        return (end_vaddr > start_vaddr) ? (end_vaddr - start_vaddr) : 0U;
    }

    [[nodiscard]] constexpr bool contains(uintptr_t vaddr) const noexcept {
        return vaddr >= start_vaddr && vaddr < end_vaddr;
    }

    [[nodiscard]] constexpr bool is_file_backed() const noexcept { return backing_obj != nullptr; }

    [[nodiscard]] constexpr bool is_anonymous() const noexcept { return backing_obj == nullptr; }
};

const char* address_space_error_str(AddressSpaceError error) noexcept;

class AddressSpace {
  public:
    static constexpr size_t MAX_VMAS = 4096U;
    static constexpr size_t VMA_TABLE_PAGES = 64U;

    constexpr AddressSpace() noexcept = default;
    explicit constexpr AddressSpace(uintptr_t root_paddr) noexcept : m_root_paddr(root_paddr) {}

    ~AddressSpace() noexcept { destroy(); }

    AddressSpace(const AddressSpace&) = delete;
    AddressSpace& operator=(const AddressSpace&) = delete;

    AddressSpace(AddressSpace&& other) noexcept;
    AddressSpace& operator=(AddressSpace&& other) noexcept;

    static Result<AddressSpace, AddressSpaceError> create() noexcept;

    [[nodiscard]] bool is_valid() const noexcept { return m_root_paddr != 0U; }

    [[nodiscard]] uintptr_t root_paddr() const noexcept { return m_root_paddr; }

    [[nodiscard]] Result<AddressSpace, AddressSpaceError> clone() const noexcept;

    [[nodiscard]] bool add_vma(uintptr_t start_vaddr, uintptr_t end_vaddr, HAL::PageFlags flags,
                               uint64_t prot, uint64_t map_flags,
                               MemoryObject* backing_obj = nullptr,
                               uint64_t file_offset = 0ULL) noexcept;
    [[nodiscard]] const Vma* find_vma(uintptr_t vaddr) const noexcept;
    [[nodiscard]] Vma* find_vma(uintptr_t vaddr) noexcept;
    [[nodiscard]] bool unmap_vma_range(uintptr_t start_vaddr, uintptr_t end_vaddr) noexcept;
    [[nodiscard]] bool protect_vma_range(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                         HAL::PageFlags new_flags, uint64_t new_prot) noexcept;
    [[nodiscard]] bool is_range_mapped(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                       size_t page_size) const noexcept;
    [[nodiscard]] bool is_range_free(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                     size_t page_size) const noexcept;
    [[nodiscard]] bool is_page_resident(uintptr_t vaddr) const noexcept;
    void discard_anon_range(uintptr_t start_vaddr, uintptr_t end_vaddr, size_t page_size) noexcept;
    [[nodiscard]] bool extend_vma(uintptr_t start_vaddr, uintptr_t old_end,
                                  uintptr_t new_end) noexcept;
    [[nodiscard]] bool move_pages(uintptr_t src_start, uintptr_t dst_start, size_t byte_len,
                                  size_t page_size) const noexcept;
    void clear_vmas() noexcept;

    [[nodiscard]] size_t vma_count() const noexcept { return m_vma_count; }
    [[nodiscard]] const Vma* vma_at(size_t index) const noexcept {
        return (m_vmas != nullptr && index < m_vma_count) ? &m_vmas[index] : nullptr;
    }

    bool map_user_page(uintptr_t vaddr, uintptr_t paddr, HAL::PageFlags flags) const noexcept;

    bool unmap_user_page(uintptr_t vaddr) const noexcept;

    bool protect_user_page(uintptr_t vaddr, HAL::PageFlags flags) const noexcept;

    bool query_user_page(uintptr_t vaddr, uintptr_t& out_paddr,
                         HAL::PageFlags& out_flags) const noexcept;

    static bool query_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t& out_paddr,
                                HAL::PageFlags& out_flags) noexcept;

    bool map_demand_zero(uintptr_t vaddr, HAL::PageFlags expected_flags) const noexcept;

    static bool map_demand_zero(uintptr_t root_paddr, uintptr_t vaddr,
                                HAL::PageFlags expected_flags) noexcept;

    bool query_pte_flags(uintptr_t vaddr, uint64_t& out_raw_pte) const noexcept;

    static bool query_pte_flags(uintptr_t root_paddr, uintptr_t vaddr,
                                uint64_t& out_raw_pte) noexcept;

    [[nodiscard]] uintptr_t next_mapped_vaddr(uintptr_t start_vaddr,
                                              uintptr_t end_vaddr) const noexcept;

    [[nodiscard]] static uintptr_t next_mapped_vaddr(uintptr_t root_paddr, uintptr_t start_vaddr,
                                                     uintptr_t end_vaddr) noexcept;

    bool query_demand_zero_page(uintptr_t vaddr, HAL::PageFlags& out_expected_flags) const noexcept;

    static bool query_demand_zero_page(uintptr_t root_paddr, uintptr_t vaddr,
                                       HAL::PageFlags& out_expected_flags) noexcept;

    [[nodiscard]] bool is_cow_page(uintptr_t vaddr) const noexcept;

    [[nodiscard]] static bool is_cow_page(uintptr_t root_paddr, uintptr_t vaddr) noexcept;

    bool remap_user_page(uintptr_t vaddr, uintptr_t paddr, HAL::PageFlags flags) const noexcept;

    static bool remap_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t paddr,
                                HAL::PageFlags flags) noexcept;

    // Resolves a translation fault on a file/pager-backed VMA via MemoryObject::resolve_page.
    [[nodiscard]] static bool resolve_file_backed_page(uintptr_t root_paddr, uintptr_t vaddr,
                                                       bool require_write, bool require_exec,
                                                       uintptr_t& out_paddr) noexcept;

    void activate() const noexcept;

    void destroy() noexcept;

    static void activate_root(uintptr_t root_paddr) noexcept;

    static uintptr_t current_root_paddr() noexcept;

  private:
    static void release_vma_backing(Vma& vma) noexcept;
    static void retain_vma_backing(const Vma& vma) noexcept;
    void clear_vmas_locked() noexcept;

    mutable Kernel::Sync::IrqSpinLock m_lock;
    uintptr_t m_root_paddr{0U};
    Vma* m_vmas{nullptr};
    size_t m_vma_count{0U};
};

// Safe freestanding user-memory transfer helpers.
// Returns 0 on success, or -14 (-EFAULT) if any byte falls outside valid EL0 mappings.
int64_t copy_from_user(uintptr_t root_paddr, void* dst, uintptr_t user_src, size_t len) noexcept;
int64_t copy_to_user(uintptr_t root_paddr, uintptr_t user_dst, const void* src,
                     size_t len) noexcept;

inline int64_t copy_from_user(const AddressSpace& adrsp, void* dst, uintptr_t user_src,
                              size_t len) noexcept {
    return copy_from_user(adrsp.root_paddr(), dst, user_src, len);
}

inline int64_t copy_to_user(const AddressSpace& adrsp, uintptr_t user_dst, const void* src,
                            size_t len) noexcept {
    return copy_to_user(adrsp.root_paddr(), user_dst, src, len);
}

inline int64_t copy_from_user(void* dst, uintptr_t user_src, size_t len) noexcept {
    return copy_from_user(AddressSpace::current_root_paddr(), dst, user_src, len);
}

inline int64_t copy_to_user(uintptr_t user_dst, const void* src, size_t len) noexcept {
    return copy_to_user(AddressSpace::current_root_paddr(), user_dst, src, len);
}

} // namespace Kernel::MM