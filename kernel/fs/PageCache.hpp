// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/VfsTypes.hpp"
#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::FS {

inline constexpr size_t kMaxPageCacheEntries = 256U;

struct PageCacheEntry {
    const Inode* inode{nullptr};
    uint64_t page_offset{0ULL};
    uintptr_t paddr{0U};
    bool valid{false};
};

class PageCache final {
  public:
    constexpr PageCache() noexcept = default;
    ~PageCache() noexcept { reset(); }

    PageCache(const PageCache&) = delete;
    PageCache& operator=(const PageCache&) = delete;
    PageCache(PageCache&&) = delete;
    PageCache& operator=(PageCache&&) = delete;

    [[nodiscard]] static PageCache& instance() noexcept;

    void reset() noexcept;

    // Looks up a cached frame for (inode, page_offset). On hit, retains a PFA
    // reference via Kernel::MM::page_get(out_paddr) and returns true.
    [[nodiscard]] bool lookup_and_retain(const Inode* inode, uint64_t page_offset,
                                         uintptr_t& out_paddr) noexcept;

    // Reads a 4 KiB frame for (inode, page_offset), populating the cache on miss
    // via `f_ops->read` (or zero-filling past EOF). On return, the caller owns
    // one retained PFA reference to `out_paddr` that must be released via
    // `Kernel::MM::page_put(out_paddr)`.
    [[nodiscard]] int32_t get_or_load_page(Inode* inode, uint64_t page_offset, size_t page_size,
                                           uintptr_t& out_paddr) noexcept;

    // Releases all cached frames associated with `inode` (and drops their PFA refs).
    void invalidate_inode(const Inode* inode) noexcept;

    // Releases cached frames for `inode` with `page_offset >= new_size_aligned`.
    void truncate_inode(const Inode* inode, uint64_t new_size, size_t page_size) noexcept;

    [[nodiscard]] size_t entry_count_for_inode(const Inode* inode) const noexcept;
    [[nodiscard]] size_t total_cached_entries() const noexcept;

  private:
    [[nodiscard]] int32_t find_slot(const Inode* inode, uint64_t page_offset) const noexcept;
    [[nodiscard]] int32_t find_free_or_evict_slot() noexcept;
    void release_slot(size_t slot_idx) noexcept;

    mutable Kernel::Sync::IrqSpinLock m_lock;
    PageCacheEntry m_entries[kMaxPageCacheEntries]{};
    size_t m_evict_cursor{0U};
};

inline void page_cache_reset() noexcept {
    PageCache::instance().reset();
}

inline void page_cache_invalidate_inode(const Inode* inode) noexcept {
    PageCache::instance().invalidate_inode(inode);
}

inline void page_cache_truncate_inode(const Inode* inode, uint64_t new_size,
                                      size_t page_size) noexcept {
    PageCache::instance().truncate_inode(inode, new_size, page_size);
}

} // namespace Kernel::FS