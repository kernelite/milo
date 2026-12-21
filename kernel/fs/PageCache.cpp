// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/PageCache.hpp"

#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Vfs.hpp"
#include "hal/cpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"

namespace Kernel::FS {

namespace {

PageCache g_page_cache{};

int32_t page_cache_resolve_file_page(Inode* inode, uint64_t page_offset, size_t page_size,
                                     uintptr_t& out_paddr) noexcept {
    return g_page_cache.get_or_load_page(inode, page_offset, page_size, out_paddr);
}

struct PageCacheResolverRegistrar final {
    PageCacheResolverRegistrar() noexcept {
        Inode::set_default_page_resolver(page_cache_resolve_file_page);
    }
};

const PageCacheResolverRegistrar g_page_cache_resolver_registrar{};

constexpr uint64_t align_down_u64(uint64_t val, uint64_t align) noexcept {
    return (align == 0ULL) ? val : ((val / align) * align);
}

} // namespace

PageCache& PageCache::instance() noexcept {
    return g_page_cache;
}

void PageCache::reset() noexcept {
    Inode::set_default_page_resolver(page_cache_resolve_file_page);
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        release_slot(idx);
    }
    m_evict_cursor = 0U;
}

void PageCache::release_slot(size_t slot_idx) noexcept {
    if (slot_idx >= kMaxPageCacheEntries) {
        return;
    }
    PageCacheEntry& entry = m_entries[slot_idx];
    if (entry.valid && entry.paddr != 0U) {
        Kernel::MM::page_put(entry.paddr);
    }
    entry.inode = nullptr;
    entry.page_offset = 0ULL;
    entry.paddr = 0U;
    entry.valid = false;
}

int32_t PageCache::find_slot(const Inode* inode, uint64_t page_offset) const noexcept {
    if (inode == nullptr) {
        return -1;
    }
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        const PageCacheEntry& entry = m_entries[idx];
        if (entry.valid && entry.inode == inode && entry.page_offset == page_offset) {
            return static_cast<int32_t>(idx);
        }
    }
    return -1;
}

int32_t PageCache::find_free_or_evict_slot() noexcept {
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        if (!m_entries[idx].valid) {
            return static_cast<int32_t>(idx);
        }
    }

    if (kMaxPageCacheEntries == 0U) {
        return -1;
    }

    const size_t victim = m_evict_cursor % kMaxPageCacheEntries;
    m_evict_cursor = (m_evict_cursor + 1U) % kMaxPageCacheEntries;
    release_slot(victim);
    return static_cast<int32_t>(victim);
}

bool PageCache::lookup_and_retain(const Inode* inode, uint64_t page_offset,
                                  uintptr_t& out_paddr) noexcept {
    out_paddr = 0U;
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    const int32_t slot = find_slot(inode, page_offset);
    if (slot < 0) {
        return false;
    }
    const PageCacheEntry& entry = m_entries[static_cast<size_t>(slot)];
    if (!entry.valid || entry.paddr == 0U) {
        return false;
    }
    Kernel::MM::page_get(entry.paddr);
    out_paddr = entry.paddr;
    return true;
}

int32_t PageCache::get_or_load_page(Inode* inode, uint64_t page_offset, size_t page_size,
                                    uintptr_t& out_paddr) noexcept {
    out_paddr = 0U;
    if (inode == nullptr || page_size == 0U) {
        return kEinval;
    }
    if (inode->is_dir()) {
        return kEisdir;
    }

    const uint64_t aligned_offset = align_down_u64(page_offset, static_cast<uint64_t>(page_size));

    if (lookup_and_retain(inode, aligned_offset, out_paddr)) {
        return kOk;
    }

    const uintptr_t frame_paddr = Kernel::MM::alloc_frame();
    if (frame_paddr == 0U) {
        return kEnomem;
    }

    auto* const frame_kva = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(frame_paddr));
    for (size_t idx = 0U; idx < page_size; ++idx) {
        frame_kva[idx] = 0U;
    }

    if (inode->get_f_ops() != nullptr && inode->get_f_ops()->read != nullptr &&
        aligned_offset < inode->get_size()) {
        File temp_file{};
        temp_file.set_inode(inode);
        temp_file.set_flags(kOpenReadOnly);
        temp_file.set_f_ops(inode->get_f_ops());
        temp_file.set_active(true);

        uint64_t read_cursor = aligned_offset;
        size_t total_read = 0U;
        while (total_read < page_size && read_cursor < inode->get_size()) {
            const int64_t nread = inode->get_f_ops()->read(&temp_file, frame_kva + total_read,
                                                           page_size - total_read, &read_cursor);
            if (nread < 0) {
                Kernel::MM::free_frame(frame_paddr);
                return static_cast<int32_t>(nread);
            }
            if (nread == 0) {
                break;
            }
            total_read += static_cast<size_t>(nread);
        }
    }

    uintptr_t redundant_frame = 0U;
    {
        const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
        const int32_t existing = find_slot(inode, aligned_offset);
        if (existing >= 0) {
            const PageCacheEntry& entry = m_entries[static_cast<size_t>(existing)];
            if (entry.valid && entry.paddr != 0U) {
                Kernel::MM::page_get(entry.paddr);
                out_paddr = entry.paddr;
                redundant_frame = frame_paddr;
            }
        }
        if (out_paddr == 0U) {
            const int32_t slot = find_free_or_evict_slot();
            if (slot < 0) {
                redundant_frame = frame_paddr;
            } else {
                // Cache holds 1 PFA ref; caller receives 1 retained PFA ref (total 2).
                Kernel::MM::page_get(frame_paddr);
                PageCacheEntry& cache_entry = m_entries[static_cast<size_t>(slot)];
                cache_entry.inode = inode;
                cache_entry.page_offset = aligned_offset;
                cache_entry.paddr = frame_paddr;
                cache_entry.valid = true;
                out_paddr = frame_paddr;
            }
        }
    }

    if (redundant_frame != 0U) {
        Kernel::MM::free_frame(redundant_frame);
    }
    return (out_paddr != 0U) ? kOk : kEnomem;
}

void PageCache::invalidate_inode(const Inode* inode) noexcept {
    if (inode == nullptr) {
        return;
    }
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        if (m_entries[idx].valid && m_entries[idx].inode == inode) {
            release_slot(idx);
        }
    }
}

void PageCache::truncate_inode(const Inode* inode, uint64_t new_size, size_t page_size) noexcept {
    if (inode == nullptr || page_size == 0U) {
        return;
    }
    const uint64_t page_sz_u64 = static_cast<uint64_t>(page_size);
    const uint64_t keep_page_offset = ((new_size + page_sz_u64 - 1ULL) / page_sz_u64) * page_sz_u64;

    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        const PageCacheEntry& entry = m_entries[idx];
        if (entry.valid && entry.inode == inode && entry.page_offset >= keep_page_offset) {
            release_slot(idx);
        }
    }
}

size_t PageCache::entry_count_for_inode(const Inode* inode) const noexcept {
    if (inode == nullptr) {
        return 0U;
    }
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    size_t count = 0U;
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        if (m_entries[idx].valid && m_entries[idx].inode == inode) {
            ++count;
        }
    }
    return count;
}

size_t PageCache::total_cached_entries() const noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    size_t count = 0U;
    for (size_t idx = 0U; idx < kMaxPageCacheEntries; ++idx) {
        if (m_entries[idx].valid) {
            ++count;
        }
    }
    return count;
}

} // namespace Kernel::FS