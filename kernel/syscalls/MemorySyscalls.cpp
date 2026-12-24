// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/cpu.hpp"
#if !defined(MILO_ENABLE_VFS) || MILO_ENABLE_VFS
#include "fs/Vfs.hpp"
#endif
#include "process/stack_builder.hpp"
#include "sync/SpinLock.hpp"
#include "syscalls/SyscallInternal.hpp"

namespace Kernel::Syscalls {

namespace {

constexpr HAL::PageFlags prot_to_page_flags(uint64_t prot) noexcept {
    if (prot == PROT_NONE) {
        return HAL::PageFlags::None;
    }
    HAL::PageFlags page_flags = HAL::PageFlags::User;
    if ((prot & PROT_READ) != 0U) {
        page_flags |= HAL::PageFlags::Read;
    }
    if ((prot & PROT_WRITE) != 0U) {
        page_flags |= HAL::PageFlags::Write;
    }
    if ((prot & PROT_EXEC) != 0U) {
        page_flags |= HAL::PageFlags::Execute;
    }
    return page_flags;
}

} // namespace

int64_t sys_brk(uintptr_t addr) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return 0;
    }
    const Kernel::Sync::IrqSpinLockGuard vm_guard(proc->vm_lock());

    if (addr == 0U || addr < proc->brk_start()) {
        return static_cast<int64_t>(proc->brk_current());
    }

    const auto platform = HAL::get_platform_info();
    const uintptr_t stack_floor =
        platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE;
    uintptr_t brk_ceiling = (MMAP_ARENA_FLOOR < stack_floor) ? MMAP_ARENA_FLOOR : stack_floor;
    if (proc->brk_start() >= 0x0000000100000000ULL) {
        brk_ceiling = 0x0000000200000000ULL;
    } else if (proc->brk_start() >= 0x80000000ULL) {
        brk_ceiling = 0xF0000000ULL;
    } else if (proc->mmap_next_vaddr() != 0U && proc->mmap_next_vaddr() < brk_ceiling) {
        brk_ceiling = proc->mmap_next_vaddr();
    }

    if (addr > brk_ceiling) {
        return static_cast<int64_t>(proc->brk_current());
    }

    const size_t page_size = platform.page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t old_page_end = (proc->brk_current() + page_mask) & ~page_mask;
    const uintptr_t new_page_end = (addr + page_mask) & ~page_mask;

    if (new_page_end > old_page_end) {
        const HAL::PageFlags heap_flags =
            HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write;

        for (uintptr_t page_vaddr = old_page_end; page_vaddr < new_page_end;
             page_vaddr += page_size) {
            if (!proc->address_space().map_demand_zero(page_vaddr, heap_flags)) {
                unmap_and_free_range(proc->address_space(), old_page_end, page_vaddr, page_size);
                return static_cast<int64_t>(proc->brk_current());
            }
        }
    } else if (new_page_end < old_page_end) {
        unmap_and_free_range(proc->address_space(), new_page_end, old_page_end, page_size);
    }

    proc->set_brk_current(addr);
    return static_cast<int64_t>(proc->brk_current());
}

int64_t sys_mmap(uintptr_t addr, uint64_t length, uint64_t prot, uint64_t flags, uint64_t raw_fd,
                 uint64_t offset) noexcept {
    constexpr uintptr_t HIGH_MMAP_ARENA_FLOOR = 0x0000000080000000ULL;
    constexpr uintptr_t HIGH_MMAP_SEARCH_STEP = 0x0000000000200000ULL; // 2 MiB L2 step

    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const Kernel::Sync::IrqSpinLockGuard vm_guard(proc->vm_lock());

    const auto platform = HAL::get_platform_info();
    const size_t page_size = platform.page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();
    const uintptr_t stack_floor =
        platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE;

    if (length == 0U || length > (UINT64_MAX - static_cast<uint64_t>(page_mask))) {
        return ERR_EINVAL;
    }
    const uint64_t aligned_len =
        (length + static_cast<uint64_t>(page_mask)) & ~static_cast<uint64_t>(page_mask);
    if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0U) {
        return ERR_EINVAL;
    }

    const bool has_shared = (flags & MAP_SHARED) != 0U;
    const bool has_private = (flags & MAP_PRIVATE) != 0U;
    if (has_shared == has_private) {
        return ERR_EINVAL;
    }

    const bool is_anon = (flags & MAP_ANONYMOUS) != 0U;
    Kernel::Core::KernelHandle* backing_handle = nullptr;
    Kernel::MM::MemoryObject* backing_obj = nullptr;
    bool direct_mmap = false;

    if (is_anon) {
        // Linux ignores fd when MAP_ANONYMOUS is set; only offset must be zero.
        if (offset != 0U) {
            return ERR_EINVAL;
        }
    } else {
        if ((offset & static_cast<uint64_t>(page_mask)) != 0ULL) {
            return ERR_EINVAL;
        }
        if (offset > (UINT64_MAX - aligned_len)) {
            return ERR_EINVAL;
        }
        if (static_cast<int64_t>(raw_fd) < 0) {
            return ERR_EINVAL;
        }
        if (raw_fd > static_cast<uint64_t>(INT32_MAX)) {
            return ERR_EBADF;
        }

        const auto* const desc = proc->fds().at(static_cast<size_t>(raw_fd));
        if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
            return ERR_EBADF;
        }

        backing_handle = desc->handle();
        backing_obj = backing_handle->backing_memory_object();
        direct_mmap = backing_handle->requires_direct_mmap();

        if (direct_mmap) {
            if (!has_shared) {
                return ERR_EINVAL;
            }
            if ((prot & PROT_WRITE) != 0U && !desc->is_writable()) {
                return ERR_EACCES;
            }
        } else {
            if (backing_obj == nullptr) {
                return ERR_ENODEV;
            }
            if ((prot & PROT_READ) != 0U && !desc->is_readable()) {
                return ERR_EACCES;
            }
            if ((prot & PROT_WRITE) != 0U && has_shared && !desc->is_writable()) {
                return ERR_EACCES;
            }
            if ((prot & PROT_WRITE) != 0U && has_shared && backing_handle->is_read_only_backing()) {
                return ERR_EROFS;
            }
        }
    }

    const bool is_fixed = (flags & MAP_FIXED) != 0U;
    uintptr_t map_start = 0U;
    uintptr_t map_end = 0U;
    bool used_arena_bump = false;

    auto is_valid_mmap_span = [&](uintptr_t start, uintptr_t end) noexcept -> bool {
        const bool in_lower = (start >= MMAP_ARENA_FLOOR && end <= stack_floor);
        const bool in_high = (start >= HIGH_MMAP_ARENA_FLOOR && end <= va_limit);
        return in_lower || in_high;
    };

    if (is_fixed) {
        if (addr == 0U || (addr & page_mask) != 0U || addr >= va_limit ||
            aligned_len > (va_limit - addr)) {
            return ERR_EINVAL;
        }
        map_start = addr;
        map_end = addr + static_cast<uintptr_t>(aligned_len);
        if (!is_valid_mmap_span(map_start, map_end)) {
            return ERR_ENOMEM;
        }
        unmap_and_free_range(proc->address_space(), map_start, map_end, page_size);
        if (!proc->address_space().unmap_vma_range(map_start, map_end)) {
            return ERR_ENOMEM;
        }
    } else if (addr != 0U && (addr & page_mask) == 0U && addr < va_limit &&
               aligned_len <= (va_limit - addr) &&
               is_valid_mmap_span(addr, addr + static_cast<uintptr_t>(aligned_len))) {
        if (proc->address_space().is_range_free(addr, addr + static_cast<uintptr_t>(aligned_len),
                                                page_size)) {
            map_start = addr;
            map_end = addr + static_cast<uintptr_t>(aligned_len);
        }
    }

    if (map_start == 0U) {
        const uintptr_t arena_top = proc->mmap_next_vaddr();
        if (aligned_len <= arena_top &&
            (arena_top - static_cast<uintptr_t>(aligned_len)) >= MMAP_ARENA_FLOOR) {
            const uintptr_t candidate_start = arena_top - static_cast<uintptr_t>(aligned_len);
            if (candidate_start > proc->brk_current() &&
                proc->address_space().is_range_free(candidate_start, arena_top, page_size)) {
                map_start = candidate_start;
                map_end = arena_top;
                used_arena_bump = true;
            }
        }
    }

    if (map_start == 0U && va_limit > HIGH_MMAP_ARENA_FLOOR &&
        aligned_len <= (va_limit - HIGH_MMAP_ARENA_FLOOR)) {
        const uintptr_t max_start = va_limit - static_cast<uintptr_t>(aligned_len);
        uintptr_t cand = HIGH_MMAP_ARENA_FLOOR;
        while (cand <= max_start) {
            const uintptr_t cand_end = cand + static_cast<uintptr_t>(aligned_len);
            uintptr_t skip_to = 0U;
            const size_t vma_n = proc->address_space().vma_count();
            for (size_t idx = 0U; idx < vma_n; ++idx) {
                const auto* const vma = proc->address_space().vma_at(idx);
                if (vma != nullptr && cand_end > vma->start_vaddr && cand < vma->end_vaddr) {
                    if (vma->end_vaddr > skip_to) {
                        skip_to = vma->end_vaddr;
                    }
                }
            }
            if (proc->brk_start() >= HIGH_MMAP_ARENA_FLOOR) {
                const uintptr_t brk_end = (proc->brk_start() >= 0x0000000100000000ULL)
                                              ? 0x0000000200000000ULL
                                              : 0x00000000F0000000ULL;
                if (cand_end > proc->brk_start() && cand < brk_end && brk_end > skip_to) {
                    skip_to = brk_end;
                }
            }
            if (skip_to == 0U) {
                const uintptr_t mapped = proc->address_space().next_mapped_vaddr(cand, cand_end);
                if (mapped < cand_end) {
                    skip_to = mapped + page_size;
                }
            }
            if (skip_to == 0U) {
                map_start = cand;
                map_end = cand_end;
                break;
            }
            const uintptr_t next_cand =
                (skip_to + HIGH_MMAP_SEARCH_STEP - 1U) & ~(HIGH_MMAP_SEARCH_STEP - 1U);
            if (next_cand <= cand || next_cand > max_start) {
                break;
            }
            cand = next_cand;
        }
    }

    if (map_start == 0U) {
        return ERR_ENOMEM;
    }

    HAL::PageFlags page_flags = prot_to_page_flags(prot);
    if (has_shared) {
        page_flags |= HAL::PageFlags::Shared;
    }
    const uint64_t recorded_map_flags =
        (flags & (MAP_SHARED | MAP_PRIVATE | MAP_ANONYMOUS)) | (is_anon ? MAP_ANONYMOUS : 0ULL);

    if (!proc->address_space().add_vma(map_start, map_end, page_flags, prot, recorded_map_flags,
                                       backing_obj, is_anon ? 0ULL : offset)) {
        return ERR_ENOMEM;
    }

    if (!is_anon && direct_mmap && backing_handle != nullptr) {
        const int32_t mmap_rc = backing_handle->mmap(
            proc->address_space(), map_start, static_cast<size_t>(aligned_len), page_flags, offset);
        if (mmap_rc != 0) {
            (void)proc->address_space().unmap_vma_range(map_start, map_end);
            return mmap_rc;
        }
    }

    if (used_arena_bump) {
        proc->set_mmap_next_vaddr(map_start);
    }
    return static_cast<int64_t>(map_start);
}

int64_t sys_munmap(uintptr_t addr, uint64_t length) noexcept {
    constexpr uintptr_t HIGH_MMAP_ARENA_FLOOR = 0x0000000080000000ULL;

    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const Kernel::Sync::IrqSpinLockGuard vm_guard(proc->vm_lock());

    const auto platform = HAL::get_platform_info();
    const size_t page_size = platform.page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();
    const uintptr_t stack_floor =
        platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE;

    if ((addr & page_mask) != 0U || length == 0U ||
        length > (UINT64_MAX - static_cast<uint64_t>(page_mask))) {
        return ERR_EINVAL;
    }
    const uint64_t aligned_len =
        (length + static_cast<uint64_t>(page_mask)) & ~static_cast<uint64_t>(page_mask);
    if (addr >= va_limit || aligned_len > (va_limit - addr)) {
        return ERR_EINVAL;
    }

    const uintptr_t end_addr = addr + static_cast<uintptr_t>(aligned_len);
    const bool in_lower_arena = (addr >= MMAP_ARENA_FLOOR && end_addr <= stack_floor);
    const bool in_high_arena = (addr >= HIGH_MMAP_ARENA_FLOOR && end_addr <= va_limit);
    if (!in_lower_arena && !in_high_arena) {
        return ERR_EINVAL;
    }

    unmap_and_free_range(proc->address_space(), addr, end_addr, page_size);
    if (!proc->address_space().unmap_vma_range(addr, end_addr)) {
        return ERR_ENOMEM;
    }

    if (in_lower_arena && addr == proc->mmap_next_vaddr()) {
        proc->set_mmap_next_vaddr(end_addr);
    }

    return 0;
}

int64_t sys_mprotect(uintptr_t addr, uint64_t length, uint64_t prot) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const Kernel::Sync::IrqSpinLockGuard vm_guard(proc->vm_lock());

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();

    if ((addr & page_mask) != 0U) {
        return ERR_EINVAL;
    }
    if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0U) {
        return ERR_EINVAL;
    }
    if (addr >= va_limit) {
        return ERR_ENOMEM;
    }
    if (length == 0U) {
        return 0;
    }
    if (length > (UINT64_MAX - page_mask)) {
        return ERR_ENOMEM;
    }

    const uint64_t aligned_len = (length + page_mask) & ~page_mask;
    if (aligned_len > (va_limit - addr)) {
        return ERR_ENOMEM;
    }

    const HAL::PageFlags page_flags = prot_to_page_flags(prot);
    const uintptr_t end_addr = addr + static_cast<uintptr_t>(aligned_len);

    if (!proc->address_space().protect_vma_range(addr, end_addr, page_flags, prot)) {
        return ERR_ENOMEM;
    }

    for (uintptr_t page_vaddr = proc->address_space().next_mapped_vaddr(addr, end_addr);
         page_vaddr < end_addr;
         page_vaddr = proc->address_space().next_mapped_vaddr(page_vaddr + page_size, end_addr)) {
        uintptr_t mapped_paddr = 0U;
        HAL::PageFlags mapped_flags = HAL::PageFlags::None;
        HAL::PageFlags dz_flags = HAL::PageFlags::None;
        if (proc->address_space().query_user_page(page_vaddr, mapped_paddr, mapped_flags)) {
            const HAL::PageFlags final_flags =
                page_flags |
                (HAL::has_flag(mapped_flags, HAL::PageFlags::Shared) ? HAL::PageFlags::Shared
                                                                     : HAL::PageFlags::None);
            (void)proc->address_space().protect_user_page(page_vaddr, final_flags);
        } else if (proc->address_space().query_demand_zero_page(page_vaddr, dz_flags)) {
            const HAL::PageFlags final_dz =
                (page_flags == HAL::PageFlags::None) ? HAL::PageFlags::User : page_flags;
            (void)proc->address_space().map_demand_zero(page_vaddr, final_dz);
        } else {
            // Re-protecting a previously PROT_NONE mapped L3 page where AP_USER_BIT was cleared.
            (void)proc->address_space().protect_user_page(page_vaddr, page_flags);
        }
    }

    if ((prot & PROT_EXEC) != 0U) {
        HAL::get_cpu().invalidate_icache();
    }

    return 0;
}

namespace {

[[nodiscard]] uintptr_t find_free_remap_range(Kernel::Process::Process& proc, uint64_t aligned_len,
                                              size_t page_size) noexcept {
    constexpr uintptr_t HIGH_MMAP_ARENA_FLOOR = 0x0000000080000000ULL;
    constexpr uintptr_t HIGH_MMAP_SEARCH_STEP = 0x0000000000200000ULL;

    const auto platform = HAL::get_platform_info();
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();
    const uintptr_t stack_floor =
        platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE;

    const uintptr_t arena_top =
        (proc.mmap_next_vaddr() != 0U && proc.mmap_next_vaddr() <= stack_floor)
            ? proc.mmap_next_vaddr()
            : stack_floor;
    if (aligned_len <= (arena_top - MMAP_ARENA_FLOOR)) {
        const uintptr_t cand = arena_top - static_cast<uintptr_t>(aligned_len);
        if (cand >= proc.brk_current() &&
            proc.address_space().is_range_free(cand, arena_top, page_size)) {
            proc.set_mmap_next_vaddr(cand);
            return cand;
        }
    }

    if (aligned_len <= (va_limit - HIGH_MMAP_ARENA_FLOOR)) {
        const uintptr_t max_start = va_limit - static_cast<uintptr_t>(aligned_len);
        for (uintptr_t cand = max_start & ~(HIGH_MMAP_SEARCH_STEP - 1U);
             cand >= HIGH_MMAP_ARENA_FLOOR; cand -= HIGH_MMAP_SEARCH_STEP) {
            const uintptr_t cand_end = cand + static_cast<uintptr_t>(aligned_len);
            if (proc.brk_start() >= HIGH_MMAP_ARENA_FLOOR) {
                const uintptr_t brk_end = (proc.brk_start() >= 0x0000000100000000ULL)
                                              ? 0x0000000200000000ULL
                                              : 0x00000000F0000000ULL;
                if (cand_end > proc.brk_start() && cand < brk_end) {
                    if (cand < HIGH_MMAP_SEARCH_STEP) {
                        break;
                    }
                    continue;
                }
            }
            if (proc.address_space().is_range_free(cand, cand_end, page_size)) {
                return cand;
            }
            if (cand < HIGH_MMAP_SEARCH_STEP) {
                break;
            }
        }
    }

    return 0U;
}

} // namespace

int64_t sys_mremap(uintptr_t old_addr, uint64_t old_size, uint64_t new_size, uint64_t flags,
                   uintptr_t new_addr) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const Kernel::Sync::IrqSpinLockGuard vm_guard(proc->vm_lock());

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();

    if ((old_addr & page_mask) != 0U || old_size == 0U || new_size == 0U) {
        return ERR_EINVAL;
    }
    if ((flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP)) != 0ULL) {
        return ERR_EINVAL;
    }
    if ((flags & MREMAP_FIXED) != 0ULL && (flags & MREMAP_MAYMOVE) == 0ULL) {
        return ERR_EINVAL;
    }
    if (old_size > (UINT64_MAX - page_mask) || new_size > (UINT64_MAX - page_mask)) {
        return ERR_ENOMEM;
    }

    const uint64_t old_len = (old_size + page_mask) & ~page_mask;
    const uint64_t new_len = (new_size + page_mask) & ~page_mask;
    if (old_addr >= va_limit || old_len > (va_limit - old_addr)) {
        return ERR_EFAULT;
    }
    const uintptr_t old_end = old_addr + static_cast<uintptr_t>(old_len);

    const Kernel::MM::Vma* const found_vma = proc->address_space().find_vma(old_addr);
    if (found_vma == nullptr || old_addr < found_vma->start_vaddr ||
        old_end > found_vma->end_vaddr) {
        return ERR_EFAULT;
    }
    const Kernel::MM::Vma orig_vma = *found_vma;

    if ((flags & MREMAP_FIXED) == 0ULL) {
        if (new_len == old_len) {
            return static_cast<int64_t>(old_addr);
        }
        if (new_len < old_len) {
            const uintptr_t trim_start = old_addr + static_cast<uintptr_t>(new_len);
            unmap_and_free_range(proc->address_space(), trim_start, old_end, page_size);
            if (!proc->address_space().unmap_vma_range(trim_start, old_end)) {
                return ERR_ENOMEM;
            }
            return static_cast<int64_t>(old_addr);
        }
        if (old_end == orig_vma.end_vaddr && new_len <= (va_limit - old_addr)) {
            const uintptr_t cand_end = old_addr + static_cast<uintptr_t>(new_len);
            if (proc->address_space().is_range_free(old_end, cand_end, page_size) &&
                proc->address_space().extend_vma(orig_vma.start_vaddr, orig_vma.end_vaddr,
                                                 cand_end)) {
                return static_cast<int64_t>(old_addr);
            }
        }
        if ((flags & MREMAP_MAYMOVE) == 0ULL) {
            return ERR_ENOMEM;
        }
    }

    uintptr_t dst_start = 0U;
    if ((flags & MREMAP_FIXED) != 0ULL) {
        if ((new_addr & page_mask) != 0U || new_addr < MMAP_ARENA_FLOOR || new_addr >= va_limit ||
            new_len > (va_limit - new_addr)) {
            return ERR_EINVAL;
        }
        const uintptr_t dst_end = new_addr + static_cast<uintptr_t>(new_len);
        if (dst_end > old_addr && new_addr < old_end) {
            return ERR_EINVAL;
        }
        unmap_and_free_range(proc->address_space(), new_addr, dst_end, page_size);
        (void)proc->address_space().unmap_vma_range(new_addr, dst_end);
        dst_start = new_addr;
    } else {
        dst_start = find_free_remap_range(*proc, new_len, page_size);
        if (dst_start == 0U) {
            return ERR_ENOMEM;
        }
    }

    const uintptr_t dst_end = dst_start + static_cast<uintptr_t>(new_len);
    const uint64_t dst_file_off =
        orig_vma.file_offset + static_cast<uint64_t>(old_addr - orig_vma.start_vaddr);
    if (!proc->address_space().add_vma(dst_start, dst_end, orig_vma.page_flags, orig_vma.prot,
                                       orig_vma.map_flags, orig_vma.backing_obj, dst_file_off)) {
        return ERR_ENOMEM;
    }

    const size_t copy_bytes = static_cast<size_t>((old_len < new_len) ? old_len : new_len);
    if (!proc->address_space().move_pages(old_addr, dst_start, copy_bytes, page_size)) {
        (void)proc->address_space().unmap_vma_range(dst_start, dst_end);
        return ERR_ENOMEM;
    }

    if (new_len < old_len) {
        unmap_and_free_range(proc->address_space(), old_addr + static_cast<uintptr_t>(new_len),
                             old_end, page_size);
    }
    if ((flags & MREMAP_DONTUNMAP) == 0ULL) {
        const uintptr_t src_start_vaddr = old_addr;
        const uintptr_t src_end_vaddr = old_end;
        (void)proc->address_space().unmap_vma_range(src_start_vaddr, src_end_vaddr);
    }

    return static_cast<int64_t>(dst_start);
}

int64_t sys_msync(uintptr_t addr, uint64_t length, uint64_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();

    if ((addr & page_mask) != 0U || (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) != 0ULL) {
        return ERR_EINVAL;
    }
    if ((flags & MS_ASYNC) != 0ULL && (flags & MS_SYNC) != 0ULL) {
        return ERR_EINVAL;
    }
    if (length == 0U) {
        return 0;
    }
    if (addr >= va_limit || length > (UINT64_MAX - page_mask)) {
        return ERR_ENOMEM;
    }
    const uint64_t aligned_len = (length + page_mask) & ~page_mask;
    if (aligned_len > (va_limit - addr)) {
        return ERR_ENOMEM;
    }
    if (!proc->address_space().is_range_mapped(addr, addr + static_cast<uintptr_t>(aligned_len),
                                               page_size)) {
        return ERR_ENOMEM;
    }

#if !defined(MILO_ENABLE_VFS) || MILO_ENABLE_VFS
    if ((flags & MS_SYNC) != 0ULL) {
        Kernel::FS::vfs_sync_all();
    }
#endif
    return 0;
}

int64_t sys_mlock(uintptr_t addr, uint64_t length) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (length == 0U) {
        return 0;
    }
    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();

    const uintptr_t start = addr & ~page_mask;
    if (start >= va_limit || length > (UINT64_MAX - (addr - start) - page_mask)) {
        return ERR_ENOMEM;
    }
    const uint64_t total_len = ((addr - start) + length + page_mask) & ~page_mask;
    if (total_len > (va_limit - start)) {
        return ERR_ENOMEM;
    }
    if (!proc->address_space().is_range_mapped(start, start + static_cast<uintptr_t>(total_len),
                                               page_size)) {
        return ERR_ENOMEM;
    }
    return 0;
}

int64_t sys_munlock(uintptr_t addr, uint64_t length) noexcept {
    return sys_mlock(addr, length);
}

int64_t sys_mlockall(uint64_t flags) noexcept {
    if (flags == 0ULL || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) != 0ULL) {
        return ERR_EINVAL;
    }
    return 0;
}

int64_t sys_munlockall() noexcept {
    return 0;
}

int64_t sys_mincore(uintptr_t addr, uint64_t length, uintptr_t user_vec) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();

    if ((addr & page_mask) != 0U) {
        return ERR_EINVAL;
    }
    if (length == 0U) {
        return 0;
    }
    if (addr >= va_limit || length > (UINT64_MAX - page_mask)) {
        return ERR_ENOMEM;
    }
    const uint64_t aligned_len = (length + page_mask) & ~page_mask;
    if (aligned_len > (va_limit - addr)) {
        return ERR_ENOMEM;
    }
    const uintptr_t end_addr = addr + static_cast<uintptr_t>(aligned_len);
    if (!proc->address_space().is_range_mapped(addr, end_addr, page_size)) {
        return ERR_ENOMEM;
    }
    if (user_vec == 0U) {
        return ERR_EFAULT;
    }

    const size_t num_pages = static_cast<size_t>(aligned_len / page_size);
    for (size_t idx = 0U; idx < num_pages; ++idx) {
        const uint8_t resident =
            proc->address_space().is_page_resident(addr + (idx * page_size)) ? 1U : 0U;
        if (Kernel::MM::copy_to_user(proc->address_space(), user_vec + idx, &resident,
                                     sizeof(resident)) < 0) {
            return ERR_EFAULT;
        }
    }
    return 0;
}

int64_t sys_madvise(uintptr_t addr, uint64_t length, uint64_t advice) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const Kernel::Sync::IrqSpinLockGuard vm_guard(proc->vm_lock());
    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t va_limit = Kernel::MM::user_addr_space_limit();

    if ((addr & page_mask) != 0U) {
        return ERR_EINVAL;
    }
    if (length == 0U) {
        return 0;
    }
    if (addr >= va_limit || length > (UINT64_MAX - page_mask)) {
        return ERR_EINVAL;
    }
    const uint64_t aligned_len = (length + page_mask) & ~page_mask;
    if (aligned_len > (va_limit - addr)) {
        return ERR_ENOMEM;
    }
    const uintptr_t end_addr = addr + static_cast<uintptr_t>(aligned_len);
    if (!proc->address_space().is_range_mapped(addr, end_addr, page_size)) {
        return ERR_ENOMEM;
    }

    switch (advice) {
    case MADV_DONTNEED:
        proc->address_space().discard_anon_range(addr, end_addr, page_size);
        return 0;
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_FREE:
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
        return 0;
    default:
        return ERR_EINVAL;
    }
}

} // namespace Kernel::Syscalls