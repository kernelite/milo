// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "process/FdTable.hpp"

#include "mm/heap.hpp"

#include <atomic>
#include <new>

namespace Kernel::Process {

namespace {

constexpr int ERR_EINVAL = -22;
constexpr int ERR_EMFILE = -24;
std::atomic<uint64_t> g_next_fd_generation{1ULL};

[[nodiscard]] uint64_t next_fd_generation() noexcept {
    return g_next_fd_generation.fetch_add(1ULL, std::memory_order_relaxed);
}

} // namespace

bool FdTable::init(size_t initial_capacity) noexcept {
    destroy();
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (initial_capacity == 0U) {
        initial_capacity = INITIAL_FD_CAPACITY;
    }

    auto* const table = static_cast<FileDescriptor*>(
        MM::kzalloc(initial_capacity * sizeof(FileDescriptor), alignof(FileDescriptor)));
    if (table == nullptr) {
        return false;
    }

    for (size_t idx = 0U; idx < initial_capacity; ++idx) {
        new (&table[idx]) FileDescriptor{};
    }

    m_entries = table;
    m_capacity = initial_capacity;
    return true;
}

void FdTable::close_locked(size_t fd_idx, Kernel::Core::KernelHandle*& out_handle) noexcept {
    out_handle = nullptr;
    if (m_entries == nullptr || fd_idx >= m_capacity) {
        return;
    }
    auto& desc = m_entries[fd_idx];
    if (!desc.is_open()) {
        desc.reset();
        return;
    }
    out_handle = desc.handle();
    desc.reset();
}

void FdTable::destroy() noexcept {
    FileDescriptor* entries_to_free = nullptr;
    size_t cap = 0U;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        entries_to_free = m_entries;
        cap = m_capacity;
        m_entries = nullptr;
        m_capacity = 0U;
    }
    if (entries_to_free == nullptr) {
        return;
    }
    for (size_t idx = 0U; idx < cap; ++idx) {
        if (entries_to_free[idx].is_open()) {
            entries_to_free[idx].handle()->release();
            entries_to_free[idx].reset();
        }
    }
    MM::kfree(entries_to_free);
}

bool FdTable::ensure_capacity_locked(size_t required_slots, uint64_t max_fds) noexcept {
    if (required_slots > max_fds) {
        return false;
    }
    if (m_entries != nullptr && required_slots <= m_capacity) {
        return true;
    }

    size_t new_capacity = (m_capacity > 0U) ? m_capacity : INITIAL_FD_CAPACITY;
    while (new_capacity < required_slots) {
        if (new_capacity >= max_fds) {
            new_capacity = static_cast<size_t>(max_fds);
            break;
        }
        if (new_capacity > (SIZE_MAX / 2U)) {
            new_capacity = static_cast<size_t>(max_fds);
            break;
        }
        const size_t doubled = new_capacity * 2U;
        new_capacity = (doubled > max_fds) ? static_cast<size_t>(max_fds) : doubled;
    }

    auto* const grown = static_cast<FileDescriptor*>(
        MM::krealloc(m_entries, new_capacity * sizeof(FileDescriptor), alignof(FileDescriptor)));
    if (grown == nullptr) {
        return false;
    }

    for (size_t idx = m_capacity; idx < new_capacity; ++idx) {
        new (&grown[idx]) FileDescriptor{};
    }

    m_entries = grown;
    m_capacity = new_capacity;
    return true;
}

bool FdTable::ensure_capacity(size_t required_slots, uint64_t max_fds) noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    return ensure_capacity_locked(required_slots, max_fds);
}

int FdTable::allocate_locked(uint64_t max_fds, size_t min_fd) noexcept {
    const auto limit = static_cast<size_t>(max_fds);
    if (min_fd >= limit) {
        return ERR_EMFILE;
    }

    if (m_entries == nullptr || min_fd >= m_capacity) {
        if (!ensure_capacity_locked(min_fd + 1U, max_fds)) {
            return ERR_EMFILE;
        }
    }

    const size_t search_limit = (m_capacity < limit) ? m_capacity : limit;
    for (size_t idx = min_fd; idx < search_limit; ++idx) {
        if (!m_entries[idx].is_open()) {
            return static_cast<int>(idx);
        }
    }

    if (m_capacity >= limit) {
        return ERR_EMFILE;
    }

    const size_t next_slot = m_capacity;
    if (!ensure_capacity_locked(next_slot + 1U, max_fds)) {
        return ERR_EMFILE;
    }

    return static_cast<int>(next_slot);
}

int FdTable::allocate(uint64_t max_fds, size_t min_fd) noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    return allocate_locked(max_fds, min_fd);
}

int FdTable::allocate_and_install(uint64_t max_fds, Kernel::Core::KernelHandle* handle,
                                  uint32_t fd_flags, size_t min_fd) noexcept {
    if (handle == nullptr) {
        return ERR_EINVAL;
    }
    const Sync::IrqSpinLockGuard guard(m_lock);
    const int slot = allocate_locked(max_fds, min_fd);
    if (slot < 0) {
        return slot;
    }
    m_entries[static_cast<size_t>(slot)] = FileDescriptor(handle, fd_flags, next_fd_generation());
    return slot;
}

int FdTable::allocate_pair_and_install(uint64_t max_fds, Kernel::Core::KernelHandle* handle0,
                                       Kernel::Core::KernelHandle* handle1, uint32_t fd_flags,
                                       int& out_fd0, int& out_fd1) noexcept {
    out_fd0 = -1;
    out_fd1 = -1;
    if (handle0 == nullptr || handle1 == nullptr) {
        return ERR_EINVAL;
    }
    const Sync::IrqSpinLockGuard guard(m_lock);
    const int fd0 = allocate_locked(max_fds, 0U);
    if (fd0 < 0) {
        return fd0;
    }
    // Temporarily occupy fd0 so the second allocate_locked picks a distinct slot.
    m_entries[static_cast<size_t>(fd0)] = FileDescriptor(handle0, fd_flags, next_fd_generation());
    const int fd1 = allocate_locked(max_fds, static_cast<size_t>(fd0) + 1U);
    if (fd1 < 0) {
        m_entries[static_cast<size_t>(fd0)] = FileDescriptor();
        return fd1;
    }
    m_entries[static_cast<size_t>(fd1)] = FileDescriptor(handle1, fd_flags, next_fd_generation());
    out_fd0 = fd0;
    out_fd1 = fd1;
    return 0;
}

bool FdTable::install(size_t fd_idx, Kernel::Core::KernelHandle* handle,
                      uint32_t fd_flags) noexcept {
    Kernel::Core::KernelHandle* old_handle = nullptr;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        if (m_entries == nullptr || fd_idx >= m_capacity) {
            return false;
        }
        if (m_entries[fd_idx].is_open()) {
            close_locked(fd_idx, old_handle);
        }
        m_entries[fd_idx] = FileDescriptor(handle, fd_flags, next_fd_generation());
    }
    if (old_handle != nullptr) {
        old_handle->release();
    }
    return true;
}

FileDescriptor* FdTable::at(size_t fd_idx) noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (m_entries == nullptr || fd_idx >= m_capacity) {
        return nullptr;
    }
    return &m_entries[fd_idx];
}

const FileDescriptor* FdTable::at(size_t fd_idx) const noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (m_entries == nullptr || fd_idx >= m_capacity) {
        return nullptr;
    }
    return &m_entries[fd_idx];
}

Kernel::Core::KernelHandle* FdTable::get_handle(uint64_t raw_fd) const noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (m_entries == nullptr || raw_fd >= m_capacity) {
        return nullptr;
    }
    const auto& desc = m_entries[static_cast<size_t>(raw_fd)];
    return desc.is_open() ? desc.handle() : nullptr;
}

uint64_t FdTable::get_generation(uint64_t raw_fd) const noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (m_entries == nullptr || raw_fd >= m_capacity) {
        return 0ULL;
    }
    const auto& desc = m_entries[static_cast<size_t>(raw_fd)];
    return desc.is_open() ? desc.generation() : 0ULL;
}

bool FdTable::dup_slot(size_t dst_idx, size_t src_idx, bool clear_cloexec) noexcept {
    Kernel::Core::KernelHandle* old_handle = nullptr;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        if (m_entries == nullptr || dst_idx >= m_capacity || src_idx >= m_capacity) {
            return false;
        }
        if (dst_idx == src_idx) {
            return true;
        }
        if (m_entries[dst_idx].is_open()) {
            close_locked(dst_idx, old_handle);
        }

        const FileDescriptor& src_desc = m_entries[src_idx];
        uint32_t new_flags = src_desc.flags();
        if (clear_cloexec) {
            new_flags &= ~FD_FLAG_CLOEXEC;
        }
        if (src_desc.is_open()) {
            src_desc.handle()->retain();
        }
        m_entries[dst_idx] = FileDescriptor(src_desc.handle(), new_flags,
                                            src_desc.is_open() ? next_fd_generation() : 0ULL);
    }
    if (old_handle != nullptr) {
        old_handle->release();
    }
    return true;
}

void FdTable::close(size_t fd_idx) noexcept {
    Kernel::Core::KernelHandle* old_handle = nullptr;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        close_locked(fd_idx, old_handle);
    }
    if (old_handle != nullptr) {
        old_handle->release();
    }
}

void FdTable::close_cloexec() noexcept {
    size_t idx = 0U;
    while (true) {
        Kernel::Core::KernelHandle* old_handle = nullptr;
        bool done = false;
        {
            const Sync::IrqSpinLockGuard guard(m_lock);
            if (m_entries == nullptr || idx >= m_capacity) {
                done = true;
            } else {
                while (idx < m_capacity) {
                    if (m_entries[idx].is_open() && m_entries[idx].has_cloexec()) {
                        close_locked(idx, old_handle);
                        ++idx;
                        break;
                    }
                    ++idx;
                }
                if (old_handle == nullptr && idx >= m_capacity) {
                    done = true;
                }
            }
        }
        if (old_handle != nullptr) {
            old_handle->release();
        }
        if (done) {
            break;
        }
    }
}

bool FdTable::clone_from(const FdTable& src) noexcept {
    if (src.m_entries == nullptr || src.m_capacity == 0U) {
        destroy();
        return true;
    }

    destroy();
    const Sync::IrqSpinLockGuard dst_guard(m_lock);
    const Sync::IrqSpinLockGuard src_guard(src.m_lock);

    if (src.m_entries == nullptr || src.m_capacity == 0U) {
        return true;
    }

    if (m_capacity < src.m_capacity) {
        if (!ensure_capacity_locked(src.m_capacity, src.m_capacity)) {
            return false;
        }
    }

    for (size_t idx = 0U; idx < src.m_capacity; ++idx) {
        const FileDescriptor& src_desc = src.m_entries[idx];
        m_entries[idx] = src_desc;
        if (src_desc.is_open()) {
            src_desc.handle()->retain();
        }
    }
    return true;
}

} // namespace Kernel::Process
