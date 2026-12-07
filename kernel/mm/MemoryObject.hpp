// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::MM {

// Abstract reference-counted backing memory object for file-backed or pager-backed VMAs.
// Decouples AddressSpace fault resolution from concrete VFS Inode / PageCache types.
class MemoryObject {
  public:
    constexpr MemoryObject() noexcept = default;
    virtual ~MemoryObject() noexcept = default;

    MemoryObject(const MemoryObject&) = delete;
    MemoryObject& operator=(const MemoryObject&) = delete;
    MemoryObject(MemoryObject&&) = delete;
    MemoryObject& operator=(MemoryObject&&) = delete;

    virtual void retain() noexcept = 0;
    virtual void release() noexcept = 0;

    [[nodiscard]] virtual int32_t resolve_page(uint64_t page_offset, size_t page_size,
                                               uintptr_t& out_paddr) noexcept = 0;
};

} // namespace Kernel::MM
