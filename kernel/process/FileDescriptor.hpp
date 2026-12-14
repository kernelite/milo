// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Process {

constexpr size_t INITIAL_FD_CAPACITY = 16U;

constexpr uint32_t FD_FLAG_READ = 1U << 0U;
constexpr uint32_t FD_FLAG_WRITE = 1U << 1U;
constexpr uint32_t FD_FLAG_NONBLOCK = 1U << 2U;
constexpr uint32_t FD_FLAG_CLOEXEC = 1U << 3U;

class FileDescriptor {
  public:
    constexpr FileDescriptor() noexcept = default;
    constexpr FileDescriptor(Kernel::Core::KernelHandle* handle, uint32_t fd_flags,
                             uint64_t generation = 0ULL) noexcept
        : m_handle(handle), m_generation(generation), m_fd_flags(fd_flags) {}

    [[nodiscard]] constexpr Kernel::Core::KernelHandle* handle() const noexcept { return m_handle; }
    [[nodiscard]] constexpr uint64_t generation() const noexcept { return m_generation; }
    [[nodiscard]] constexpr uint32_t flags() const noexcept { return m_fd_flags; }

    [[nodiscard]] constexpr bool has_cloexec() const noexcept {
        return (m_fd_flags & FD_FLAG_CLOEXEC) != 0U;
    }

    constexpr void set_cloexec(bool enable) noexcept {
        if (enable) {
            m_fd_flags |= FD_FLAG_CLOEXEC;
        } else {
            m_fd_flags &= ~FD_FLAG_CLOEXEC;
        }
    }

    constexpr void reset() noexcept {
        m_handle = nullptr;
        m_generation = 0ULL;
        m_fd_flags = 0U;
    }

    [[nodiscard]] bool is_open() const noexcept {
        return m_handle != nullptr && m_handle->is_active();
    }

    [[nodiscard]] bool is_readable() const noexcept {
        if (!is_open()) {
            return false;
        }
        const uint32_t acc = m_handle->open_flags() & Kernel::Core::kHandleAccessMask;
        return acc == Kernel::Core::kHandleReadOnly || acc == Kernel::Core::kHandleReadWrite;
    }

    [[nodiscard]] bool is_writable() const noexcept {
        if (!is_open()) {
            return false;
        }
        const uint32_t acc = m_handle->open_flags() & Kernel::Core::kHandleAccessMask;
        return acc == Kernel::Core::kHandleWriteOnly || acc == Kernel::Core::kHandleReadWrite;
    }

    [[nodiscard]] bool is_tty() const noexcept { return is_open() && m_handle->is_tty(); }

  private:
    Kernel::Core::KernelHandle* m_handle{nullptr};
    uint64_t m_generation{0ULL};
    uint32_t m_fd_flags{0U};
};

} // namespace Kernel::Process
