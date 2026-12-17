// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "process/wait_queue.hpp"
#include "uapi/event.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Process {
class Process;
} // namespace Kernel::Process

namespace Kernel::IPC {

inline constexpr size_t kEpollMaxWatches = 256U;

class EventFd final {
  public:
    EventFd(uint64_t initval, bool semaphore) noexcept;
    ~EventFd() noexcept = default;

    EventFd(const EventFd&) = delete;
    EventFd& operator=(const EventFd&) = delete;
    EventFd(EventFd&&) = delete;
    EventFd& operator=(EventFd&&) = delete;

    void retain() noexcept;
    void release() noexcept;

    [[nodiscard]] int64_t read_value(uint64_t& out_val, bool nonblock) noexcept;
    [[nodiscard]] int64_t write_value(uint64_t add_val, bool nonblock) noexcept;
    [[nodiscard]] int16_t poll(int16_t events) const noexcept;
    [[nodiscard]] uint64_t event_epoch() const noexcept {
        return m_event_epoch.load(std::memory_order_acquire);
    }

    [[nodiscard]] static int32_t create_handle(uint64_t initval, uint32_t open_flags,
                                               bool semaphore,
                                               Kernel::Core::KernelHandle** out_handle) noexcept;

  private:
    std::atomic<uint32_t> m_refs{1U};
    std::atomic<uint64_t> m_event_epoch{1ULL};
    uint64_t m_counter{0ULL};
    bool m_semaphore{false};
    Process::WaitQueue m_read_wq;
    Process::WaitQueue m_write_wq;
};

class TimerFd final {
  public:
    explicit TimerFd(int32_t clockid) noexcept;
    ~TimerFd() noexcept = default;

    TimerFd(const TimerFd&) = delete;
    TimerFd& operator=(const TimerFd&) = delete;
    TimerFd(TimerFd&&) = delete;
    TimerFd& operator=(TimerFd&&) = delete;

    void retain() noexcept;
    void release() noexcept;

    [[nodiscard]] int32_t clockid() const noexcept { return m_clockid; }
    [[nodiscard]] int32_t settime(uint32_t flags, const linux_itimerspec& new_spec,
                                  linux_itimerspec* old_spec) noexcept;
    void gettime(linux_itimerspec& out_spec) noexcept;
    [[nodiscard]] int64_t read_expirations(uint64_t& out_count, bool nonblock) noexcept;
    [[nodiscard]] int16_t poll(int16_t events) noexcept;
    [[nodiscard]] uint64_t event_epoch() const noexcept {
        return m_event_epoch.load(std::memory_order_acquire);
    }

    [[nodiscard]] static int32_t create_handle(int32_t clockid, uint32_t open_flags,
                                               Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static TimerFd* from_handle(Kernel::Core::KernelHandle* handle) noexcept;

  private:
    void advance_locked(uint64_t now_ns) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    std::atomic<uint64_t> m_event_epoch{1ULL};
    int32_t m_clockid{1};
    bool m_armed{false};
    uint64_t m_next_expiry_ns{0ULL};
    uint64_t m_interval_ns{0ULL};
    uint64_t m_expirations{0ULL};
};

class EpollInstance final {
  public:
    EpollInstance() noexcept = default;
    ~EpollInstance() noexcept = default;

    EpollInstance(const EpollInstance&) = delete;
    EpollInstance& operator=(const EpollInstance&) = delete;
    EpollInstance(EpollInstance&&) = delete;
    EpollInstance& operator=(EpollInstance&&) = delete;

    void retain() noexcept;
    void release() noexcept;

    [[nodiscard]] int32_t ctl(int32_t op, int32_t target_fd,
                              const Kernel::Core::KernelHandle* target_handle,
                              uint64_t target_generation, const linux_epoll_event* event) noexcept;
    [[nodiscard]] int32_t poll_ready(Kernel::Process::Process& proc, linux_epoll_event* out_events,
                                     size_t max_events) noexcept;
    [[nodiscard]] int16_t poll(int16_t events) noexcept;
    [[nodiscard]] bool watches_poll_key(const void* key) const noexcept;

    [[nodiscard]] static int32_t create_handle(Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static EpollInstance* from_handle(Kernel::Core::KernelHandle* handle) noexcept;

  private:
    struct WatchEntry {
        bool active{false};
        bool armed{true};
        int32_t fd{-1};
        const Kernel::Core::KernelHandle* handle{nullptr};
        const void* poll_key{nullptr};
        uint64_t generation{0ULL};
        uint32_t events{0U};
        uint32_t last_ready{0U};
        uint64_t last_epoch{0ULL};
        uint64_t data{0ULL};
    };

    std::atomic<uint32_t> m_refs{1U};
    size_t m_active_hi{0U};
    WatchEntry m_watches[kEpollMaxWatches]{};
};

class SignalFd final {
  public:
    explicit SignalFd(uint64_t mask) noexcept;
    ~SignalFd() noexcept = default;

    SignalFd(const SignalFd&) = delete;
    SignalFd& operator=(const SignalFd&) = delete;
    SignalFd(SignalFd&&) = delete;
    SignalFd& operator=(SignalFd&&) = delete;

    void retain() noexcept;
    void release() noexcept;

    void set_mask(uint64_t mask) noexcept;
    [[nodiscard]] constexpr uint64_t mask() const noexcept { return m_mask; }

    [[nodiscard]] int64_t read_signals(void* buf, size_t count, bool nonblock) const noexcept;
    [[nodiscard]] int16_t poll(int16_t events) const noexcept;

    [[nodiscard]] static int32_t create_handle(uint64_t mask, uint32_t open_flags,
                                               Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static SignalFd* from_handle(Kernel::Core::KernelHandle* handle) noexcept;

  private:
    std::atomic<uint32_t> m_refs{1U};
    uint64_t m_mask{0ULL};
};

} // namespace Kernel::IPC
