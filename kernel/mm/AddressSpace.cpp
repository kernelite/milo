// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "mm/AddressSpace.hpp"

#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "uapi/sys.hpp"

extern "C" void* memcpy(void* dest, const void* src, size_t count) noexcept;

namespace {

constexpr int64_t ERR_EFAULT = -14;

[[nodiscard]] const Kernel::MM::Vma* find_vma_for_root(uintptr_t root_paddr,
                                                       uintptr_t vaddr) noexcept {
    auto* const cur_proc = Kernel::Process::Process::current();
    if (cur_proc != nullptr && cur_proc->address_space().root_paddr() == root_paddr) {
        return cur_proc->address_space().find_vma(vaddr);
    }
    for (const auto* proc = Kernel::Process::Process::list_head(); proc != nullptr;
         proc = proc->next_global()) {
        if (proc->state() != Kernel::Process::ProcessState::Unused &&
            proc->address_space().root_paddr() == root_paddr) {
            return proc->address_space().find_vma(vaddr);
        }
    }
    return nullptr;
}

} // namespace

namespace Kernel::MM {

void AddressSpace::retain_vma_backing(const Vma& vma) noexcept {
    if (vma.backing_obj != nullptr) {
        vma.backing_obj->retain();
    }
}

void AddressSpace::release_vma_backing(Vma& vma) noexcept {
    if (vma.backing_obj != nullptr) {
        vma.backing_obj->release();
        vma.backing_obj = nullptr;
    }
}

AddressSpace::AddressSpace(AddressSpace&& other) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(other.m_lock);
    // NOLINTBEGIN(cppcoreguidelines-prefer-member-initializer)
    m_root_paddr = other.m_root_paddr;
    m_vmas = other.m_vmas;
    m_vma_count = other.m_vma_count;
    // NOLINTEND(cppcoreguidelines-prefer-member-initializer)
    other.m_root_paddr = 0U;
    other.m_vmas = nullptr;
    other.m_vma_count = 0U;
}

AddressSpace& AddressSpace::operator=(AddressSpace&& other) noexcept {
    if (this != &other) {
        destroy();
        const Kernel::Sync::IrqSpinLockGuard dst_guard(m_lock);
        const Kernel::Sync::IrqSpinLockGuard src_guard(other.m_lock);
        m_root_paddr = other.m_root_paddr;
        m_vmas = other.m_vmas;
        m_vma_count = other.m_vma_count;
        other.m_root_paddr = 0U;
        other.m_vmas = nullptr;
        other.m_vma_count = 0U;
    }
    return *this;
}

void AddressSpace::clear_vmas_locked() noexcept {
    if (m_vmas != nullptr) {
        const size_t page_size = HAL::get_platform_info().page_size;
        const uintptr_t page_mask = page_size - 1U;

        for (size_t idx = 0U; idx < m_vma_count; ++idx) {
            if (m_vmas[idx].backing_obj != nullptr &&
                (m_vmas[idx].map_flags & Kernel::UAPI::MAP_SHARED) != 0ULL) {
                for (uintptr_t page_vaddr = m_vmas[idx].start_vaddr;
                     page_vaddr < m_vmas[idx].end_vaddr; page_vaddr += page_size) {
                    uintptr_t out_paddr = 0U;
                    HAL::PageFlags out_flags = HAL::PageFlags::None;
                    if (HAL::AddressSpaceBackend::query_user_page(m_root_paddr, page_vaddr,
                                                                  out_paddr, out_flags)) {
                        (void)HAL::AddressSpaceBackend::unmap_user_page(m_root_paddr, page_vaddr);
                        Kernel::MM::page_put(out_paddr & ~page_mask);
                    }
                }
            }
            release_vma_backing(m_vmas[idx]);
            m_vmas[idx] = Vma{};
        }
        Kernel::MM::free_frames(virt_to_phys(reinterpret_cast<uintptr_t>(m_vmas)), VMA_TABLE_PAGES);
        m_vmas = nullptr;
    }
    m_vma_count = 0U;
}

void AddressSpace::clear_vmas() noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    clear_vmas_locked();
}

bool AddressSpace::add_vma(uintptr_t start_vaddr, uintptr_t end_vaddr, HAL::PageFlags flags,
                           uint64_t prot, uint64_t map_flags, MemoryObject* backing_obj,
                           uint64_t file_offset) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (start_vaddr >= end_vaddr) {
        return false;
    }

    if (m_vmas == nullptr) {
        static_assert(MAX_VMAS * sizeof(Vma) <= VMA_TABLE_PAGES * 4096U,
                      "VMA table must fit in allocated pages");
        const uintptr_t vma_page_paddr = Kernel::MM::alloc_frames(VMA_TABLE_PAGES);
        if (vma_page_paddr == 0U) {
            return false;
        }
        m_vmas = reinterpret_cast<Vma*>(phys_to_virt(vma_page_paddr));
        for (size_t idx = 0U; idx < MAX_VMAS; ++idx) {
            m_vmas[idx] = Vma{};
        }
    }

    for (size_t idx = 0U; idx < m_vma_count; ++idx) {
        const Vma& existing = m_vmas[idx];
        if (start_vaddr < existing.end_vaddr && end_vaddr > existing.start_vaddr) {
            return false;
        }
    }

    size_t insert_idx = m_vma_count;
    for (size_t idx = 0U; idx < m_vma_count; ++idx) {
        if (start_vaddr < m_vmas[idx].start_vaddr) {
            insert_idx = idx;
            break;
        }
    }

    Vma entry{
        .start_vaddr = start_vaddr,
        .end_vaddr = end_vaddr,
        .page_flags = flags,
        .prot = prot,
        .map_flags = map_flags,
        .backing_obj = backing_obj,
        .file_offset = file_offset,
    };

    // Coalesce adjacent anonymous VMAs with identical flags/prot to avoid exhausting MAX_VMAS
    // under large allocators (e.g., GCC's ggc-page.cc issuing thousands of 2 MiB anonymous mmaps).
    auto can_merge = [](const Vma& left, const Vma& right) noexcept -> bool {
        return left.backing_obj == nullptr && right.backing_obj == nullptr &&
               left.end_vaddr == right.start_vaddr && left.page_flags == right.page_flags &&
               left.prot == right.prot && left.map_flags == right.map_flags;
    };

    if (insert_idx > 0U && can_merge(m_vmas[insert_idx - 1U], entry)) {
        m_vmas[insert_idx - 1U].end_vaddr = end_vaddr;
        if (insert_idx < m_vma_count && can_merge(m_vmas[insert_idx - 1U], m_vmas[insert_idx])) {
            m_vmas[insert_idx - 1U].end_vaddr = m_vmas[insert_idx].end_vaddr;
            for (size_t idx = insert_idx; idx + 1U < m_vma_count; ++idx) {
                m_vmas[idx] = m_vmas[idx + 1U];
            }
            --m_vma_count;
            m_vmas[m_vma_count] = Vma{};
        }
        return true;
    }

    if (insert_idx < m_vma_count && can_merge(entry, m_vmas[insert_idx])) {
        m_vmas[insert_idx].start_vaddr = start_vaddr;
        return true;
    }

    if (m_vma_count >= MAX_VMAS) {
        return false;
    }

    for (size_t idx = m_vma_count; idx > insert_idx; --idx) {
        m_vmas[idx] = m_vmas[idx - 1U];
    }

    retain_vma_backing(entry);
    m_vmas[insert_idx] = entry;
    ++m_vma_count;
    return true;
}

const Vma* AddressSpace::find_vma(uintptr_t vaddr) const noexcept {
    if (m_vmas == nullptr) {
        return nullptr;
    }
    for (size_t idx = 0U; idx < m_vma_count; ++idx) {
        if (m_vmas[idx].contains(vaddr)) {
            return &m_vmas[idx];
        }
    }
    return nullptr;
}

Vma* AddressSpace::find_vma(uintptr_t vaddr) noexcept {
    if (m_vmas == nullptr) {
        return nullptr;
    }
    for (size_t idx = 0U; idx < m_vma_count; ++idx) {
        if (m_vmas[idx].contains(vaddr)) {
            return &m_vmas[idx];
        }
    }
    return nullptr;
}

bool AddressSpace::unmap_vma_range(uintptr_t start_vaddr, uintptr_t end_vaddr) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (start_vaddr >= end_vaddr) {
        return false;
    }
    if (m_vmas == nullptr) {
        return true;
    }

    size_t idx = 0U;
    while (idx < m_vma_count) {
        const Vma cur = m_vmas[idx];
        if (end_vaddr <= cur.start_vaddr || start_vaddr >= cur.end_vaddr) {
            ++idx;
            continue;
        }

        const bool trim_front = (start_vaddr <= cur.start_vaddr) && (end_vaddr < cur.end_vaddr);
        const bool trim_back = (start_vaddr > cur.start_vaddr) && (end_vaddr >= cur.end_vaddr);
        const bool split_middle = (start_vaddr > cur.start_vaddr) && (end_vaddr < cur.end_vaddr);

        if (split_middle) {
            if (m_vma_count >= MAX_VMAS) {
                return false;
            }

            Vma tail_vma{
                .start_vaddr = end_vaddr,
                .end_vaddr = cur.end_vaddr,
                .page_flags = cur.page_flags,
                .prot = cur.prot,
                .map_flags = cur.map_flags,
                .backing_obj = cur.backing_obj,
                .file_offset = cur.file_offset + static_cast<uint64_t>(end_vaddr - cur.start_vaddr),
            };
            retain_vma_backing(tail_vma);

            m_vmas[idx].end_vaddr = start_vaddr;

            for (size_t shift = m_vma_count; shift > idx + 1U; --shift) {
                m_vmas[shift] = m_vmas[shift - 1U];
            }
            m_vmas[idx + 1U] = tail_vma;
            ++m_vma_count;
            idx += 2U;
            continue;
        }

        if (trim_front) {
            m_vmas[idx].start_vaddr = end_vaddr;
            m_vmas[idx].file_offset =
                cur.file_offset + static_cast<uint64_t>(end_vaddr - cur.start_vaddr);
            ++idx;
            continue;
        }

        if (trim_back) {
            m_vmas[idx].end_vaddr = start_vaddr;
            ++idx;
            continue;
        }

        release_vma_backing(m_vmas[idx]);
        for (size_t shift = idx; shift + 1U < m_vma_count; ++shift) {
            m_vmas[shift] = m_vmas[shift + 1U];
        }
        --m_vma_count;
        m_vmas[m_vma_count] = Vma{};
    }

    return true;
}

bool AddressSpace::protect_vma_range(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                     HAL::PageFlags new_flags, uint64_t new_prot) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (start_vaddr >= end_vaddr) {
        return false;
    }
    if (m_vmas == nullptr) {
        return true;
    }

    size_t idx = 0U;
    while (idx < m_vma_count) {
        const Vma cur = m_vmas[idx];
        if (end_vaddr <= cur.start_vaddr || start_vaddr >= cur.end_vaddr) {
            ++idx;
            continue;
        }
        if (cur.page_flags == new_flags && cur.prot == new_prot) {
            ++idx;
            continue;
        }

        const bool trim_front = (start_vaddr <= cur.start_vaddr) && (end_vaddr < cur.end_vaddr);
        const bool trim_back = (start_vaddr > cur.start_vaddr) && (end_vaddr >= cur.end_vaddr);
        const bool split_middle = (start_vaddr > cur.start_vaddr) && (end_vaddr < cur.end_vaddr);

        if (split_middle) {
            if (m_vma_count + 2U > MAX_VMAS) {
                return false;
            }

            Vma mid_vma{
                .start_vaddr = start_vaddr,
                .end_vaddr = end_vaddr,
                .page_flags = new_flags,
                .prot = new_prot,
                .map_flags = cur.map_flags,
                .backing_obj = cur.backing_obj,
                .file_offset =
                    cur.file_offset + static_cast<uint64_t>(start_vaddr - cur.start_vaddr),
            };
            Vma tail_vma{
                .start_vaddr = end_vaddr,
                .end_vaddr = cur.end_vaddr,
                .page_flags = cur.page_flags,
                .prot = cur.prot,
                .map_flags = cur.map_flags,
                .backing_obj = cur.backing_obj,
                .file_offset = cur.file_offset + static_cast<uint64_t>(end_vaddr - cur.start_vaddr),
            };
            retain_vma_backing(mid_vma);
            retain_vma_backing(tail_vma);

            m_vmas[idx].end_vaddr = start_vaddr;

            for (size_t shift = m_vma_count + 1U; shift > idx + 2U; --shift) {
                m_vmas[shift] = m_vmas[shift - 2U];
            }
            m_vmas[idx + 1U] = mid_vma;
            m_vmas[idx + 2U] = tail_vma;
            m_vma_count += 2U;
            idx += 3U;
            continue;
        }

        if (trim_front) {
            if (m_vma_count >= MAX_VMAS) {
                return false;
            }

            Vma head_vma{
                .start_vaddr = cur.start_vaddr,
                .end_vaddr = end_vaddr,
                .page_flags = new_flags,
                .prot = new_prot,
                .map_flags = cur.map_flags,
                .backing_obj = cur.backing_obj,
                .file_offset = cur.file_offset,
            };
            retain_vma_backing(head_vma);

            m_vmas[idx].start_vaddr = end_vaddr;
            m_vmas[idx].file_offset =
                cur.file_offset + static_cast<uint64_t>(end_vaddr - cur.start_vaddr);

            for (size_t shift = m_vma_count; shift > idx; --shift) {
                m_vmas[shift] = m_vmas[shift - 1U];
            }
            m_vmas[idx] = head_vma;
            ++m_vma_count;
            idx += 2U;
            continue;
        }

        if (trim_back) {
            if (m_vma_count >= MAX_VMAS) {
                return false;
            }

            Vma tail_vma{
                .start_vaddr = start_vaddr,
                .end_vaddr = cur.end_vaddr,
                .page_flags = new_flags,
                .prot = new_prot,
                .map_flags = cur.map_flags,
                .backing_obj = cur.backing_obj,
                .file_offset =
                    cur.file_offset + static_cast<uint64_t>(start_vaddr - cur.start_vaddr),
            };
            retain_vma_backing(tail_vma);

            m_vmas[idx].end_vaddr = start_vaddr;

            for (size_t shift = m_vma_count; shift > idx + 1U; --shift) {
                m_vmas[shift] = m_vmas[shift - 1U];
            }
            m_vmas[idx + 1U] = tail_vma;
            ++m_vma_count;
            idx += 2U;
            continue;
        }

        m_vmas[idx].page_flags = new_flags;
        m_vmas[idx].prot = new_prot;
        ++idx;
    }

    // Coalesce adjacent compatible anonymous VMAs to prevent fragmentation under repeated mprotect
    // splits.
    size_t write_idx = 0U;
    for (size_t read_idx = 0U; read_idx < m_vma_count; ++read_idx) {
        if (write_idx > 0U) {
            Vma& prev = m_vmas[write_idx - 1U];
            Vma& cur = m_vmas[read_idx];
            if (prev.backing_obj == nullptr && cur.backing_obj == nullptr &&
                prev.end_vaddr == cur.start_vaddr && prev.page_flags == cur.page_flags &&
                prev.prot == cur.prot && prev.map_flags == cur.map_flags) {
                prev.end_vaddr = cur.end_vaddr;
                continue;
            }
        }
        if (write_idx != read_idx) {
            m_vmas[write_idx] = m_vmas[read_idx];
        }
        ++write_idx;
    }
    for (size_t clear_idx = write_idx; clear_idx < m_vma_count; ++clear_idx) {
        m_vmas[clear_idx] = Vma{};
    }
    m_vma_count = write_idx;

    return true;
}

Result<AddressSpace, AddressSpaceError> AddressSpace::create() noexcept {
    const uintptr_t root_phys = HAL::AddressSpaceBackend::create_root();
    if (root_phys == 0U) {
        return AddressSpaceError::RootAllocationFailed;
    }
    return AddressSpace(root_phys);
}

bool AddressSpace::map_user_page(uintptr_t vaddr, uintptr_t paddr,
                                 HAL::PageFlags flags) const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    return HAL::AddressSpaceBackend::map_user_page(m_root_paddr, vaddr, paddr, flags);
}

bool AddressSpace::unmap_user_page(uintptr_t vaddr) const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    return HAL::AddressSpaceBackend::unmap_user_page(m_root_paddr, vaddr);
}

bool AddressSpace::query_user_page(uintptr_t vaddr, uintptr_t& out_paddr,
                                   HAL::PageFlags& out_flags) const noexcept {
    return HAL::AddressSpaceBackend::query_user_page(m_root_paddr, vaddr, out_paddr, out_flags);
}

bool AddressSpace::query_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t& out_paddr,
                                   HAL::PageFlags& out_flags) noexcept {
    return HAL::AddressSpaceBackend::query_user_page(root_paddr, vaddr, out_paddr, out_flags);
}

void AddressSpace::activate() const noexcept {
    HAL::AddressSpaceBackend::activate_root(m_root_paddr);
}

void AddressSpace::activate_root(uintptr_t root_paddr) noexcept {
    HAL::AddressSpaceBackend::activate_root(root_paddr);
}

uintptr_t AddressSpace::current_root_paddr() noexcept {
    return HAL::AddressSpaceBackend::current_root_paddr();
}

void AddressSpace::destroy() noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    clear_vmas_locked();
    if (m_root_paddr != 0U) {
        const auto platform = HAL::get_platform_info();
        const uintptr_t sigreturn_vaddr = platform.user_stack_top;
        uintptr_t tramp_paddr = 0U;
        HAL::PageFlags tramp_flags = HAL::PageFlags::None;
        if (HAL::AddressSpaceBackend::query_user_page(m_root_paddr, sigreturn_vaddr, tramp_paddr,
                                                      tramp_flags)) {
            (void)HAL::AddressSpaceBackend::unmap_user_page(m_root_paddr, sigreturn_vaddr);
            Kernel::MM::page_put(tramp_paddr & ~(platform.page_size - 1U));
        }
        HAL::AddressSpaceBackend::destroy_root(m_root_paddr);
        m_root_paddr = 0U;
    }
}

bool AddressSpace::protect_user_page(uintptr_t vaddr, HAL::PageFlags flags) const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    return HAL::AddressSpaceBackend::protect_user_page(m_root_paddr, vaddr, flags);
}

bool AddressSpace::resolve_file_backed_page(uintptr_t root_paddr, uintptr_t vaddr,
                                            bool require_write, bool require_exec,
                                            uintptr_t& out_paddr) noexcept {
    out_paddr = 0U;
    if (root_paddr == 0U || vaddr >= user_addr_space_limit()) {
        return false;
    }

    const Vma* const vma = find_vma_for_root(root_paddr, vaddr);
    if (vma == nullptr || (vma->is_file_backed() && vma->backing_obj == nullptr)) {
        return false;
    }

    const HAL::PageFlags intended_flags = vma->page_flags;
    if (!HAL::has_flag(intended_flags, HAL::PageFlags::User) ||
        !HAL::has_flag(intended_flags, HAL::PageFlags::Read)) {
        return false;
    }
    if (require_write && !HAL::has_flag(intended_flags, HAL::PageFlags::Write)) {
        return false;
    }
    if (require_exec && !HAL::has_flag(intended_flags, HAL::PageFlags::Execute)) {
        return false;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t aligned_vaddr = vaddr & ~page_mask;
    if (!vma->is_file_backed()) {
        if (!HAL::AddressSpaceBackend::map_demand_zero(root_paddr, aligned_vaddr, intended_flags)) {
            return false;
        }
        return HAL::AddressSpaceBackend::resolve_demand_zero_page(root_paddr, vaddr, require_write,
                                                                  out_paddr);
    }
    const uintptr_t page_offset_in_page = vaddr & page_mask;
    const uint64_t page_offset =
        vma->file_offset + static_cast<uint64_t>(aligned_vaddr - vma->start_vaddr);

    uintptr_t cached_paddr = 0U;
    const int32_t pc_rc = vma->backing_obj->resolve_page(page_offset, page_size, cached_paddr);
    if (pc_rc != 0 || cached_paddr == 0U) {
        return false;
    }

    const bool is_private = (vma->map_flags & Kernel::UAPI::MAP_PRIVATE) != 0ULL;
    const bool wants_write = HAL::has_flag(intended_flags, HAL::PageFlags::Write);
    const bool use_cow_pte = is_private && wants_write;

    // Retain one PFA reference owned by this user PTE before dropping the temporary
    // PageCache caller reference so PageCache's frame remains shared and protected.
    Kernel::MM::page_get(cached_paddr);

    const bool mapped = use_cow_pte ? HAL::AddressSpaceBackend::map_cow_user_page(
                                          root_paddr, aligned_vaddr, cached_paddr, intended_flags)
                                    : HAL::AddressSpaceBackend::map_user_page(
                                          root_paddr, aligned_vaddr, cached_paddr, intended_flags);
    if (!mapped) {
        Kernel::MM::page_put(cached_paddr);
        Kernel::MM::page_put(cached_paddr);
        return false;
    }

    Kernel::MM::page_put(cached_paddr);

    if (HAL::has_flag(intended_flags, HAL::PageFlags::Execute)) {
        HAL::get_cpu().invalidate_icache();
    }

    if (use_cow_pte && require_write) {
        uintptr_t cow_paddr = 0U;
        if (!HAL::AddressSpaceBackend::resolve_cow_page(root_paddr, vaddr, cow_paddr)) {
            return false;
        }
        out_paddr = cow_paddr;
        return true;
    }

    out_paddr = cached_paddr | page_offset_in_page;
    return true;
}

int64_t copy_from_user(uintptr_t root_paddr, void* dst, uintptr_t user_src, size_t len) noexcept {
    const uintptr_t va_limit = user_addr_space_limit();
    if (user_src >= va_limit) {
        return ERR_EFAULT;
    }
    if (len == 0U) {
        return 0;
    }
    if (root_paddr == 0U || dst == nullptr || len > (va_limit - user_src)) {
        return ERR_EFAULT;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_offset_mask = page_size - 1U;

    auto* dst_bytes = static_cast<uint8_t*>(dst);
    uintptr_t curr_vaddr = user_src;
    size_t remaining = len;

    while (remaining > 0U) {
        uintptr_t out_paddr = 0U;
        HAL::PageFlags out_flags = HAL::PageFlags::None;
        if (AddressSpace::query_user_page(root_paddr, curr_vaddr, out_paddr, out_flags)) {
            if (!HAL::has_flag(out_flags, HAL::PageFlags::User) ||
                !HAL::has_flag(out_flags, HAL::PageFlags::Read)) {
                return ERR_EFAULT;
            }
        } else if (!HAL::AddressSpaceBackend::resolve_demand_zero_page(root_paddr, curr_vaddr,
                                                                       false, out_paddr) &&
                   !AddressSpace::resolve_file_backed_page(root_paddr, curr_vaddr, false, false,
                                                           out_paddr)) {
            return ERR_EFAULT;
        }

        const size_t page_offset = static_cast<size_t>(curr_vaddr & page_offset_mask);
        const size_t bytes_in_page = page_size - page_offset;
        const size_t chunk = (remaining < bytes_in_page) ? remaining : bytes_in_page;

        const auto* const src_kva = reinterpret_cast<const uint8_t*>(phys_to_virt(out_paddr));
        memcpy(dst_bytes, src_kva, chunk);

        dst_bytes += chunk;
        curr_vaddr += chunk;
        remaining -= chunk;
    }

    return 0;
}

int64_t copy_to_user(uintptr_t root_paddr, uintptr_t user_dst, const void* src,
                     size_t len) noexcept {
    const uintptr_t va_limit = user_addr_space_limit();
    if (user_dst >= va_limit) {
        return ERR_EFAULT;
    }
    if (len == 0U) {
        return 0;
    }
    if (root_paddr == 0U || src == nullptr || len > (va_limit - user_dst)) {
        return ERR_EFAULT;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_offset_mask = page_size - 1U;

    const auto* src_bytes = static_cast<const uint8_t*>(src);
    uintptr_t curr_vaddr = user_dst;
    size_t remaining = len;

    while (remaining > 0U) {
        uintptr_t out_paddr = 0U;
        HAL::PageFlags out_flags = HAL::PageFlags::None;
        if (AddressSpace::query_user_page(root_paddr, curr_vaddr, out_paddr, out_flags)) {
            if (!HAL::has_flag(out_flags, HAL::PageFlags::User)) {
                return ERR_EFAULT;
            }
            if (!HAL::has_flag(out_flags, HAL::PageFlags::Write) &&
                !HAL::AddressSpaceBackend::resolve_cow_page(root_paddr, curr_vaddr, out_paddr)) {
                return ERR_EFAULT;
            }
        } else if (!HAL::AddressSpaceBackend::resolve_demand_zero_page(root_paddr, curr_vaddr, true,
                                                                       out_paddr) &&
                   !AddressSpace::resolve_file_backed_page(root_paddr, curr_vaddr, true, false,
                                                           out_paddr)) {
            return ERR_EFAULT;
        }

        const size_t page_offset = static_cast<size_t>(curr_vaddr & page_offset_mask);
        const size_t bytes_in_page = page_size - page_offset;
        const size_t chunk = (remaining < bytes_in_page) ? remaining : bytes_in_page;

        auto* const dst_kva = reinterpret_cast<uint8_t*>(phys_to_virt(out_paddr));
        memcpy(dst_kva, src_bytes, chunk);

        src_bytes += chunk;
        curr_vaddr += chunk;
        remaining -= chunk;
    }
    return 0;
}

Result<AddressSpace, AddressSpaceError> AddressSpace::clone() const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (m_root_paddr == 0U) {
        return AddressSpaceError::NotMapped;
    }

    auto dst_res = create();
    if (!dst_res.is_ok()) {
        return dst_res.error();
    }

    AddressSpace dst_space = static_cast<AddressSpace&&>(dst_res.value());
    if (!HAL::AddressSpaceBackend::clone_user_space(m_root_paddr, dst_space.root_paddr())) {
        return AddressSpaceError::OutOfMemory;
    }

    if (m_vmas != nullptr) {
        for (size_t idx = 0U; idx < m_vma_count; ++idx) {
            const Vma& src_vma = m_vmas[idx];
            if (!dst_space.add_vma(src_vma.start_vaddr, src_vma.end_vaddr, src_vma.page_flags,
                                   src_vma.prot, src_vma.map_flags, src_vma.backing_obj,
                                   src_vma.file_offset)) {
                return AddressSpaceError::OutOfMemory;
            }
        }
    }

    return dst_space;
}

bool AddressSpace::query_pte_flags(uintptr_t vaddr, uint64_t& out_raw_pte) const noexcept {
    return query_pte_flags(m_root_paddr, vaddr, out_raw_pte);
}

bool AddressSpace::query_pte_flags(uintptr_t root_paddr, uintptr_t vaddr,
                                   uint64_t& out_raw_pte) noexcept {
    if (root_paddr == 0U || vaddr >= user_addr_space_limit()) {
        return false;
    }
    return HAL::AddressSpaceBackend::query_pte_flags(root_paddr, vaddr, out_raw_pte);
}

bool AddressSpace::query_demand_zero_page(uintptr_t vaddr,
                                          HAL::PageFlags& out_expected_flags) const noexcept {
    return query_demand_zero_page(m_root_paddr, vaddr, out_expected_flags);
}

bool AddressSpace::query_demand_zero_page(uintptr_t root_paddr, uintptr_t vaddr,
                                          HAL::PageFlags& out_expected_flags) noexcept {
    if (root_paddr == 0U || vaddr >= user_addr_space_limit()) {
        return false;
    }
    return HAL::AddressSpaceBackend::query_demand_zero_page(root_paddr, vaddr, out_expected_flags);
}

bool AddressSpace::is_cow_page(uintptr_t vaddr) const noexcept {
    return is_cow_page(m_root_paddr, vaddr);
}

bool AddressSpace::is_cow_page(uintptr_t root_paddr, uintptr_t vaddr) noexcept {
    if (root_paddr == 0U || vaddr >= user_addr_space_limit()) {
        return false;
    }
    return HAL::AddressSpaceBackend::is_cow_page(root_paddr, vaddr);
}

bool AddressSpace::remap_user_page(uintptr_t vaddr, uintptr_t paddr,
                                   HAL::PageFlags flags) const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    return remap_user_page(m_root_paddr, vaddr, paddr, flags);
}

bool AddressSpace::remap_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t paddr,
                                   HAL::PageFlags flags) noexcept {
    if (root_paddr == 0U || vaddr >= user_addr_space_limit()) {
        return false;
    }
    return HAL::AddressSpaceBackend::remap_user_page(root_paddr, vaddr, paddr, flags);
}

bool AddressSpace::map_demand_zero(uintptr_t vaddr, HAL::PageFlags expected_flags) const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    return map_demand_zero(m_root_paddr, vaddr, expected_flags);
}

bool AddressSpace::map_demand_zero(uintptr_t root_paddr, uintptr_t vaddr,
                                   HAL::PageFlags expected_flags) noexcept {
    if (root_paddr == 0U || vaddr >= user_addr_space_limit()) {
        return false;
    }
    return HAL::AddressSpaceBackend::map_demand_zero(root_paddr, vaddr, expected_flags);
}

bool AddressSpace::is_range_mapped(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                   size_t page_size) const noexcept {
    if (m_root_paddr == 0U || start_vaddr >= end_vaddr || page_size == 0U) {
        return false;
    }
    uintptr_t vaddr = start_vaddr;
    while (vaddr < end_vaddr) {
        if (const Vma* const vma = find_vma(vaddr); vma != nullptr) {
            vaddr = (vma->end_vaddr < end_vaddr) ? vma->end_vaddr : end_vaddr;
            continue;
        }
        uintptr_t paddr = 0U;
        HAL::PageFlags flags = HAL::PageFlags::None;
        if (query_user_page(vaddr, paddr, flags)) {
            vaddr += page_size;
            continue;
        }
        if (query_demand_zero_page(vaddr, flags)) {
            vaddr += page_size;
            continue;
        }
        return false;
    }
    return true;
}

bool AddressSpace::is_range_free(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                 size_t page_size) const noexcept {
    if (m_root_paddr == 0U || start_vaddr >= end_vaddr || page_size == 0U) {
        return false;
    }
    if (m_vmas != nullptr) {
        for (size_t idx = 0U; idx < m_vma_count; ++idx) {
            if (end_vaddr > m_vmas[idx].start_vaddr && start_vaddr < m_vmas[idx].end_vaddr) {
                return false;
            }
        }
    }
    return next_mapped_vaddr(start_vaddr, end_vaddr) >= end_vaddr;
}

uintptr_t AddressSpace::next_mapped_vaddr(uintptr_t start_vaddr,
                                          uintptr_t end_vaddr) const noexcept {
    return next_mapped_vaddr(m_root_paddr, start_vaddr, end_vaddr);
}

uintptr_t AddressSpace::next_mapped_vaddr(uintptr_t root_paddr, uintptr_t start_vaddr,
                                          uintptr_t end_vaddr) noexcept {
    if (root_paddr == 0U || start_vaddr >= end_vaddr) {
        return end_vaddr;
    }
    return HAL::AddressSpaceBackend::next_mapped_vaddr(root_paddr, start_vaddr, end_vaddr);
}

bool AddressSpace::is_page_resident(uintptr_t vaddr) const noexcept {
    uintptr_t paddr = 0U;
    HAL::PageFlags flags = HAL::PageFlags::None;
    return query_user_page(vaddr, paddr, flags) && paddr != 0U;
}

void AddressSpace::discard_anon_range(uintptr_t start_vaddr, uintptr_t end_vaddr,
                                      size_t page_size) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (m_root_paddr == 0U || start_vaddr >= end_vaddr || page_size == 0U) {
        return;
    }
    const uintptr_t page_mask = page_size - 1U;
    uintptr_t vaddr = next_mapped_vaddr(start_vaddr, end_vaddr);
    while (vaddr < end_vaddr) {
        const Vma* const vma = find_vma(vaddr);
        if (vma != nullptr &&
            (!vma->is_anonymous() || (vma->map_flags & Kernel::UAPI::MAP_SHARED) != 0ULL)) {
            const uintptr_t skip_to = (vma->end_vaddr < end_vaddr) ? vma->end_vaddr : end_vaddr;
            vaddr = next_mapped_vaddr(skip_to, end_vaddr);
            continue;
        }
        uintptr_t out_paddr = 0U;
        HAL::PageFlags out_flags = HAL::PageFlags::None;
        if (HAL::AddressSpaceBackend::query_user_page(m_root_paddr, vaddr, out_paddr, out_flags) &&
            out_paddr != 0U) {
            (void)HAL::AddressSpaceBackend::unmap_user_page(m_root_paddr, vaddr);
            if (!HAL::has_flag(out_flags, HAL::PageFlags::Device)) {
                Kernel::MM::free_frame(out_paddr & ~page_mask);
            }
            const HAL::PageFlags dz_flags =
                (vma != nullptr && vma->page_flags != HAL::PageFlags::None)
                    ? vma->page_flags
                    : (HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write);
            (void)HAL::AddressSpaceBackend::map_demand_zero(m_root_paddr, vaddr, dz_flags);
        }
        if (vaddr > (UINTPTR_MAX - page_size)) {
            break;
        }
        vaddr = next_mapped_vaddr(vaddr + page_size, end_vaddr);
    }
}

bool AddressSpace::extend_vma(uintptr_t start_vaddr, uintptr_t old_end,
                              uintptr_t new_end) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (m_vmas == nullptr || new_end <= old_end) {
        return false;
    }
    for (size_t idx = 0U; idx < m_vma_count; ++idx) {
        if (m_vmas[idx].start_vaddr == start_vaddr && m_vmas[idx].end_vaddr == old_end) {
            if (idx + 1U < m_vma_count && new_end > m_vmas[idx + 1U].start_vaddr) {
                return false;
            }
            m_vmas[idx].end_vaddr = new_end;
            return true;
        }
    }
    return false;
}

bool AddressSpace::move_pages(uintptr_t src_start, uintptr_t dst_start, size_t byte_len,
                              size_t page_size) const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (m_root_paddr == 0U || page_size == 0U) {
        return false;
    }
    for (size_t off = 0U; off < byte_len; off += page_size) {
        const uintptr_t src_page = src_start + off;
        const uintptr_t dst_page = dst_start + off;
        uintptr_t paddr = 0U;
        HAL::PageFlags flags = HAL::PageFlags::None;
        HAL::PageFlags dz_flags = HAL::PageFlags::None;
        if (HAL::AddressSpaceBackend::query_user_page(m_root_paddr, src_page, paddr, flags) &&
            paddr != 0U) {
            if (!HAL::AddressSpaceBackend::map_user_page(m_root_paddr, dst_page, paddr, flags)) {
                return false;
            }
            (void)HAL::AddressSpaceBackend::unmap_user_page(m_root_paddr, src_page);
        } else if (HAL::AddressSpaceBackend::query_demand_zero_page(m_root_paddr, src_page,
                                                                    dz_flags)) {
            if (!HAL::AddressSpaceBackend::map_demand_zero(m_root_paddr, dst_page, dz_flags)) {
                return false;
            }
            (void)HAL::AddressSpaceBackend::unmap_user_page(m_root_paddr, src_page);
        }
    }
    return true;
}

} // namespace Kernel::MM