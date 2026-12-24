// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/Pipe.hpp"

#include "hal/cpu.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/SpinLock.hpp"
#include "uapi/errno.hpp"

#include <atomic>
#include <new>

namespace Kernel::IPC {

namespace {

constexpr int16_t kPollIn = 0x0001;
constexpr int16_t kPollOut = 0x0004;
constexpr int16_t kPollErr = 0x0008;
constexpr int16_t kPollHup = 0x0010;
constexpr int16_t kPollNval = 0x0020;
constexpr int16_t kPollRdNorm = 0x0040;
constexpr int16_t kPollWrNorm = 0x0100;

class PipeEndHandle final : public Kernel::Core::KernelHandle {
  public:
    PipeEndHandle(Pipe* pipe, uint32_t open_flags) noexcept
        : m_pipe(pipe), m_open_flags(open_flags) {}
    ~PipeEndHandle() noexcept override {
        if (m_pipe != nullptr) {
            const uint32_t acc = m_open_flags & Kernel::Core::kHandleAccessMask;
            const bool is_reader =
                (acc == Kernel::Core::kHandleReadOnly || acc == Kernel::Core::kHandleReadWrite);
            const bool is_writer =
                (acc == Kernel::Core::kHandleWriteOnly || acc == Kernel::Core::kHandleReadWrite);
            m_pipe->release_end(is_reader, is_writer);
            m_pipe = nullptr;
        }
    }

    PipeEndHandle(const PipeEndHandle&) = delete;
    PipeEndHandle& operator=(const PipeEndHandle&) = delete;
    PipeEndHandle(PipeEndHandle&&) = delete;
    PipeEndHandle& operator=(PipeEndHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::PipeEnd;
    }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return m_open_flags; }
    void set_status_flags(uint32_t status_flags) noexcept override {
        constexpr uint32_t kMutableMask =
            Kernel::Core::kHandleNonBlock | Kernel::Core::kHandleAppend;
        m_open_flags = (m_open_flags & ~kMutableMask) | (status_flags & kMutableMask);
    }

    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override {
        if (m_pipe == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        const uint32_t acc = m_open_flags & Kernel::Core::kHandleAccessMask;
        if (acc == Kernel::Core::kHandleWriteOnly) {
            return Kernel::UAPI::ERR_EBADF;
        }
        const bool nonblock = (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U;
        return m_pipe->read(buf, count, nonblock);
    }

    [[nodiscard]] int64_t write(const void* buf, size_t count) noexcept override {
        if (m_pipe == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        const uint32_t acc = m_open_flags & Kernel::Core::kHandleAccessMask;
        if (acc == Kernel::Core::kHandleReadOnly) {
            return Kernel::UAPI::ERR_EBADF;
        }
        const bool nonblock = (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U;
        return m_pipe->write(buf, count, nonblock);
    }

    [[nodiscard]] int64_t seek_raw(int64_t /*offset*/, int32_t /*whence*/) noexcept override {
        return Kernel::UAPI::ERR_ESPIPE;
    }

    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        if (m_pipe == nullptr) {
            return kPollNval;
        }
        const uint32_t acc = m_open_flags & Kernel::Core::kHandleAccessMask;
        return m_pipe->poll(acc, events);
    }

    [[nodiscard]] uint64_t event_epoch() noexcept override {
        return (m_pipe != nullptr) ? m_pipe->event_epoch() : 0ULL;
    }
    [[nodiscard]] const void* poll_key() const noexcept override {
        return (m_pipe != nullptr) ? static_cast<const void*>(m_pipe)
                                   : static_cast<const void*>(this);
    }

  private:
    std::atomic<uint32_t> m_refs{1U};
    Pipe* m_pipe{nullptr};
    uint32_t m_open_flags{0U};
};

} // namespace

void Pipe::retain_reader() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(m_lock);
    if (m_in_use) {
        ++m_readers;
    }
}

void Pipe::retain_writer() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(m_lock);
    if (m_in_use) {
        ++m_writers;
    }
}

void Pipe::release_end(bool release_reader, bool release_writer) noexcept {
    if (!release_reader && !release_writer) {
        return;
    }

    bool should_delete = false;
    bool wake_writers = false;
    bool wake_readers = false;
    {
        const Sync::IrqSpinLockGuard irq_guard(m_lock);
        if (!m_in_use) {
            return;
        }

        if (release_reader) {
            if (m_readers > 0U) {
                --m_readers;
            }
            wake_writers = true;
        }
        if (release_writer) {
            if (m_writers > 0U) {
                --m_writers;
            }
            wake_readers = true;
        }

        should_delete = (m_readers == 0U && m_writers == 0U);
        if (should_delete) {
            m_in_use = false;
        }
    }

    if (wake_writers) {
        m_write_wq.wake_all();
    }
    if (wake_readers) {
        m_read_wq.wake_all();
    }

    if (should_delete) {
        delete this;
    }
}

int64_t Pipe::read(void* dst, size_t count, bool nonblock) noexcept {
    if (!m_in_use) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if (count == 0U) {
        return 0;
    }
    if (dst == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    size_t to_read = 0U;
    while (true) {
        {
            const Sync::IrqSpinLockGuard irq_guard(m_lock);
            if (m_count > 0U) {
                to_read = (count < m_count) ? count : m_count;
                auto* const out = static_cast<uint8_t*>(dst);
                for (size_t idx = 0U; idx < to_read; ++idx) {
                    out[idx] = m_buffer[m_read_pos];
                    m_read_pos = (m_read_pos + 1U) % PIPE_BUF_SIZE;
                }
                m_count -= to_read;
                break;
            }
            if (m_writers == 0U) {
                return 0; // EOF
            }
            if (nonblock) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            const auto* const cur = Kernel::Process::Process::current();
            if (cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur)) {
                return Kernel::UAPI::ERR_EINTR;
            }
        }
        m_read_wq.sleep_if(
            [](void* ctx) noexcept -> bool {
                auto* const pipe = static_cast<Pipe*>(ctx);
                const Sync::IrqSpinLockGuard guard(pipe->m_lock);
                const auto* const cur = Kernel::Process::Process::current();
                const bool has_sig =
                    (cur != nullptr) && Kernel::Process::has_unblocked_pending_signal(*cur);
                return pipe->m_in_use && pipe->m_count == 0U && pipe->m_writers > 0U && !has_sig;
            },
            this);
    }

    m_write_wq.wake_all();
    return static_cast<int64_t>(to_read);
}

int64_t Pipe::write(const void* src, size_t count, bool nonblock) noexcept {
    if (!m_in_use) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if (count == 0U) {
        return 0;
    }
    if (src == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const auto* const in_bytes = static_cast<const uint8_t*>(src);
    size_t total_written = 0U;

    while (total_written < count) {
        bool need_sleep = false;
        bool send_sigpipe = false;
        int64_t early_ret = 0;
        bool has_early_ret = false;
        {
            const Sync::IrqSpinLockGuard irq_guard(m_lock);
            if (m_readers == 0U) {
                send_sigpipe = true;
                early_ret = (total_written > 0U) ? static_cast<int64_t>(total_written)
                                                 : Kernel::UAPI::ERR_EPIPE;
                has_early_ret = true;
            } else if (m_count == PIPE_BUF_SIZE) {
                if (nonblock) {
                    early_ret = (total_written > 0U) ? static_cast<int64_t>(total_written)
                                                     : Kernel::UAPI::ERR_EAGAIN;
                    has_early_ret = true;
                } else {
                    const auto* const cur = Kernel::Process::Process::current();
                    if (cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur)) {
                        early_ret = (total_written > 0U) ? static_cast<int64_t>(total_written)
                                                         : Kernel::UAPI::ERR_EINTR;
                        has_early_ret = true;
                    } else {
                        need_sleep = true;
                    }
                }
            } else {
                const size_t space = PIPE_BUF_SIZE - m_count;
                const size_t rem = count - total_written;
                const size_t batch = (rem < space) ? rem : space;

                for (size_t idx = 0U; idx < batch; ++idx) {
                    m_buffer[m_write_pos] = in_bytes[total_written + idx];
                    m_write_pos = (m_write_pos + 1U) % PIPE_BUF_SIZE;
                }
                m_count += batch;
                ++m_event_epoch;
                total_written += batch;
            }
        }
        if (send_sigpipe) {
            m_read_wq.wake_all();
            if (auto* const cur = Kernel::Process::Process::current(); cur != nullptr) {
                Kernel::Process::send_signal(*cur, Kernel::Process::SIG_PIPE);
            }
            return early_ret;
        }
        if (has_early_ret) {
            if (nonblock) {
                m_read_wq.wake_all();
            }
            return early_ret;
        }
        if (need_sleep) {
            m_write_wq.sleep_if(
                [](void* ctx) noexcept -> bool {
                    auto* const pipe = static_cast<Pipe*>(ctx);
                    const Sync::IrqSpinLockGuard guard(pipe->m_lock);
                    const auto* const cur = Kernel::Process::Process::current();
                    const bool has_sig =
                        (cur != nullptr) && Kernel::Process::has_unblocked_pending_signal(*cur);
                    return pipe->m_in_use && pipe->m_count == PIPE_BUF_SIZE &&
                           pipe->m_readers > 0U && !has_sig;
                },
                this);
        } else {
            m_read_wq.wake_all();
            Kernel::Scheduler::wake_poll_waiters_for(this);
        }
    }

    return static_cast<int64_t>(total_written);
}

int16_t Pipe::poll(uint32_t acc_mode, int16_t events) const noexcept {
    if (!m_in_use) {
        return kPollNval;
    }

    const auto event_mask = static_cast<uint16_t>(events);
    constexpr auto kInMask =
        static_cast<uint16_t>(static_cast<uint16_t>(kPollIn) | static_cast<uint16_t>(kPollRdNorm));
    constexpr auto kOutMask =
        static_cast<uint16_t>(static_cast<uint16_t>(kPollOut) | static_cast<uint16_t>(kPollWrNorm));

    uint16_t revents = 0U;
    if (acc_mode == Kernel::Core::kHandleReadOnly) {
        if (m_count > 0U) {
            revents |= static_cast<uint16_t>(event_mask & kInMask);
        }
        if (m_writers == 0U) {
            revents |= static_cast<uint16_t>(kPollHup);
        }
    } else if (acc_mode == Kernel::Core::kHandleWriteOnly) {
        if (m_readers == 0U) {
            revents |= static_cast<uint16_t>(kPollErr);
        } else if (m_count < PIPE_BUF_SIZE) {
            revents |= static_cast<uint16_t>(event_mask & kOutMask);
        }
    }
    return static_cast<int16_t>(revents);
}

int32_t Pipe::create_handles(Kernel::Core::KernelHandle** out_read_handle,
                             Kernel::Core::KernelHandle** out_write_handle,
                             uint32_t extra_flags) noexcept {
    if (out_read_handle == nullptr || out_write_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_read_handle = nullptr;
    *out_write_handle = nullptr;

    auto* const pipe = new (std::nothrow) Pipe{};
    if (pipe == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    pipe->m_in_use = true;
    pipe->m_readers = 1U;
    pipe->m_writers = 1U;

    auto* const read_handle =
        new (std::nothrow) PipeEndHandle(pipe, Kernel::Core::kHandleReadOnly | extra_flags);
    if (read_handle == nullptr) {
        delete pipe;
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    auto* const write_handle =
        new (std::nothrow) PipeEndHandle(pipe, Kernel::Core::kHandleWriteOnly | extra_flags);
    if (write_handle == nullptr) {
        read_handle->release();
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    *out_read_handle = read_handle;
    *out_write_handle = write_handle;
    return 0;
}

} // namespace Kernel::IPC
