// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "process/wait_queue.hpp"
#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::IPC {

constexpr size_t PIPE_BUF_SIZE = 65536U;

class Pipe final {
  public:
    constexpr Pipe() noexcept = default;
    ~Pipe() noexcept = default;

    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    Pipe(Pipe&&) = delete;
    Pipe& operator=(Pipe&&) = delete;

    // Allocates a Pipe ring buffer and read/write KernelHandle endpoints.
    [[nodiscard]] static int32_t create_handles(Kernel::Core::KernelHandle** out_read_handle,
                                                Kernel::Core::KernelHandle** out_write_handle,
                                                uint32_t extra_flags = 0U) noexcept;

    [[nodiscard]] int64_t read(void* dst, size_t count, bool nonblock) noexcept;
    [[nodiscard]] int64_t write(const void* src, size_t count, bool nonblock) noexcept;
    [[nodiscard]] int16_t poll(uint32_t acc_mode, int16_t events) const noexcept;
    [[nodiscard]] uint64_t event_epoch() const noexcept { return m_event_epoch; }

    void retain_reader() noexcept;
    void retain_writer() noexcept;
    void release_end(bool release_reader, bool release_writer) noexcept;

    [[nodiscard]] bool is_in_use() const noexcept { return m_in_use; }

  private:
    mutable Sync::IrqSpinLock m_lock;
    bool m_in_use{false};
    uint32_t m_readers{0U};
    uint32_t m_writers{0U};
    size_t m_read_pos{0U};
    size_t m_write_pos{0U};
    size_t m_count{0U};
    uint64_t m_event_epoch{1ULL};
    Process::WaitQueue m_read_wq;
    Process::WaitQueue m_write_wq;
    uint8_t m_buffer[PIPE_BUF_SIZE]{};
};

[[nodiscard]] inline int32_t create_pipe_handles(Kernel::Core::KernelHandle** out_read_handle,
                                                 Kernel::Core::KernelHandle** out_write_handle,
                                                 uint32_t extra_flags = 0U) noexcept {
    return Pipe::create_handles(out_read_handle, out_write_handle, extra_flags);
}

} // namespace Kernel::IPC
