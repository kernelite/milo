// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/EventLoop.hpp"

#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"
#include "time/Duration.hpp"
#include "uapi/errno.hpp"
#include "uapi/sys.hpp"

#include <cstring>
#include <new>

namespace Kernel::IPC {

namespace {

constexpr uint64_t kNsPerSec = 1000000000ULL;
constexpr uint64_t kMaxEventFdCounter = UINT64_MAX - 1ULL;

[[nodiscard]] uint64_t monotonic_now_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    if (freq == 0ULL) {
        return 0ULL;
    }
    const uint64_t secs = ticks / freq;
    const uint64_t rem = ticks % freq;
    return (secs * kNsPerSec) + ((rem * kNsPerSec) / freq);
}

[[nodiscard]] bool has_signal_interrupt() noexcept {
    const auto* const cur = Kernel::Process::Process::current();
    return cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur);
}

void yield_or_poll_once() noexcept {
    Kernel::Scheduler::sleep_for_poll();
}

[[nodiscard]] bool timespec_valid_nonneg(const linux_timespec& ts) noexcept {
    return ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < static_cast<int64_t>(kNsPerSec);
}

[[nodiscard]] uint64_t timespec_to_ns(const linux_timespec& ts) noexcept {
    return (static_cast<uint64_t>(ts.tv_sec) * kNsPerSec) + static_cast<uint64_t>(ts.tv_nsec);
}

[[nodiscard]] linux_timespec ns_to_timespec(uint64_t ns) noexcept {
    return linux_timespec{
        .tv_sec = static_cast<int64_t>(ns / kNsPerSec),
        .tv_nsec = static_cast<int64_t>(ns % kNsPerSec),
    };
}

class EventFdHandle final : public Kernel::Core::KernelHandle {
  public:
    EventFdHandle(EventFd* efd, uint32_t open_flags) noexcept
        : m_efd(efd), m_open_flags(Kernel::Core::kHandleReadWrite |
                                   (open_flags & Kernel::Core::kHandleNonBlock)) {
        if (m_efd != nullptr) {
            m_efd->retain();
        }
    }
    ~EventFdHandle() noexcept override {
        if (m_efd != nullptr) {
            m_efd->release();
            m_efd = nullptr;
        }
    }

    EventFdHandle(const EventFdHandle&) = delete;
    EventFdHandle& operator=(const EventFdHandle&) = delete;
    EventFdHandle(EventFdHandle&&) = delete;
    EventFdHandle& operator=(EventFdHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::EventFd;
    }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return m_open_flags; }
    void set_status_flags(uint32_t status_flags) noexcept override {
        m_open_flags = (m_open_flags & ~Kernel::Core::kHandleNonBlock) |
                       (status_flags & Kernel::Core::kHandleNonBlock);
    }

    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override {
        if (m_efd == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        if (count < sizeof(uint64_t) || buf == nullptr) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        const bool nonblock = (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U;
        uint64_t val = 0ULL;
        const int64_t rc = m_efd->read_value(val, nonblock);
        if (rc < 0) {
            return rc;
        }
        std::memcpy(buf, &val, sizeof(val));
        return static_cast<int64_t>(sizeof(val));
    }

    [[nodiscard]] int64_t write(const void* buf, size_t count) noexcept override {
        if (m_efd == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        if (count < sizeof(uint64_t) || buf == nullptr) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        const bool nonblock = (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U;
        uint64_t add_val = 0ULL;
        std::memcpy(&add_val, buf, sizeof(add_val));
        const int64_t rc = m_efd->write_value(add_val, nonblock);
        if (rc < 0) {
            return rc;
        }
        return static_cast<int64_t>(sizeof(add_val));
    }

    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        return (m_efd != nullptr) ? m_efd->poll(events) : Kernel::UAPI::POLLNVAL;
    }
    [[nodiscard]] uint64_t event_epoch() noexcept override {
        return (m_efd != nullptr) ? m_efd->event_epoch() : 0ULL;
    }
    [[nodiscard]] const void* poll_key() const noexcept override {
        return (m_efd != nullptr) ? static_cast<const void*>(m_efd)
                                  : static_cast<const void*>(this);
    }

  private:
    std::atomic<uint32_t> m_refs{1U};
    EventFd* m_efd{nullptr};
    uint32_t m_open_flags{Kernel::Core::kHandleReadWrite};
};

class TimerFdHandle final : public Kernel::Core::KernelHandle {
  public:
    TimerFdHandle(TimerFd* tfd, uint32_t open_flags) noexcept
        : m_tfd(tfd), m_open_flags(Kernel::Core::kHandleReadOnly |
                                   (open_flags & Kernel::Core::kHandleNonBlock)) {
        if (m_tfd != nullptr) {
            m_tfd->retain();
        }
    }
    ~TimerFdHandle() noexcept override {
        if (m_tfd != nullptr) {
            m_tfd->release();
            m_tfd = nullptr;
        }
    }

    TimerFdHandle(const TimerFdHandle&) = delete;
    TimerFdHandle& operator=(const TimerFdHandle&) = delete;
    TimerFdHandle(TimerFdHandle&&) = delete;
    TimerFdHandle& operator=(TimerFdHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::TimerFd;
    }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return m_open_flags; }
    void set_status_flags(uint32_t status_flags) noexcept override {
        m_open_flags = (m_open_flags & ~Kernel::Core::kHandleNonBlock) |
                       (status_flags & Kernel::Core::kHandleNonBlock);
    }

    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override {
        if (m_tfd == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        if (count < sizeof(uint64_t) || buf == nullptr) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        const bool nonblock = (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U;
        uint64_t expirations = 0ULL;
        const int64_t rc = m_tfd->read_expirations(expirations, nonblock);
        if (rc < 0) {
            return rc;
        }
        std::memcpy(buf, &expirations, sizeof(expirations));
        return static_cast<int64_t>(sizeof(expirations));
    }

    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        return (m_tfd != nullptr) ? m_tfd->poll(events) : Kernel::UAPI::POLLNVAL;
    }
    [[nodiscard]] uint64_t event_epoch() noexcept override {
        return (m_tfd != nullptr) ? m_tfd->event_epoch() : 0ULL;
    }

    [[nodiscard]] TimerFd* timerfd() const noexcept { return m_tfd; }

  private:
    std::atomic<uint32_t> m_refs{1U};
    TimerFd* m_tfd{nullptr};
    uint32_t m_open_flags{Kernel::Core::kHandleReadOnly};
};

class EpollHandle final : public Kernel::Core::KernelHandle {
  public:
    explicit EpollHandle(EpollInstance* ep) noexcept : m_ep(ep) {
        if (m_ep != nullptr) {
            m_ep->retain();
        }
    }
    ~EpollHandle() noexcept override {
        if (m_ep != nullptr) {
            m_ep->release();
            m_ep = nullptr;
        }
    }

    EpollHandle(const EpollHandle&) = delete;
    EpollHandle& operator=(const EpollHandle&) = delete;
    EpollHandle(EpollHandle&&) = delete;
    EpollHandle& operator=(EpollHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::Epoll;
    }
    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        return (m_ep != nullptr) ? m_ep->poll(events) : Kernel::UAPI::POLLNVAL;
    }
    [[nodiscard]] EpollInstance* epoll() const noexcept { return m_ep; }

  private:
    std::atomic<uint32_t> m_refs{1U};
    EpollInstance* m_ep{nullptr};
};

} // namespace

// ==========================================================================
// EventFd Implementation
// ==========================================================================

EventFd::EventFd(uint64_t initval, bool semaphore) noexcept
    : m_refs(1U), m_counter(initval), m_semaphore(semaphore) {}

void EventFd::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_acq_rel);
}

void EventFd::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

int64_t EventFd::read_value(uint64_t& out_val, bool nonblock) noexcept {
    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_counter > 0ULL) {
                if (m_semaphore) {
                    out_val = 1ULL;
                    --m_counter;
                } else {
                    out_val = m_counter;
                    m_counter = 0ULL;
                }
                m_write_wq.wake_all();
                return static_cast<int64_t>(sizeof(uint64_t));
            }
            if (nonblock) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
            m_read_wq.sleep();
        }
    }
}

int64_t EventFd::write_value(uint64_t add_val, bool nonblock) noexcept {
    if (add_val == UINT64_MAX) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            if (add_val <= (kMaxEventFdCounter - m_counter)) {
                m_counter += add_val;
                m_event_epoch.fetch_add(1ULL, std::memory_order_release);
                if (m_counter > 0ULL) {
                    m_read_wq.wake_all();
                    Kernel::Scheduler::wake_poll_waiters_for(this);
                }
                return static_cast<int64_t>(sizeof(uint64_t));
            }
            if (nonblock) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
            m_write_wq.sleep();
        }
    }
}

int16_t EventFd::poll(int16_t events) const noexcept {
    const Sync::IrqGuard irq_guard;
    uint16_t revents = 0U;
    const auto req = static_cast<uint16_t>(events);
    constexpr auto kPollInBits =
        static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                              static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
    constexpr auto kPollOutBits =
        static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLOUT) |
                              static_cast<uint16_t>(Kernel::UAPI::POLLWRNORM));
    if (m_counter > 0ULL) {
        revents |= static_cast<uint16_t>(req & kPollInBits);
    }
    if (m_counter < kMaxEventFdCounter) {
        revents |= static_cast<uint16_t>(req & kPollOutBits);
    }
    return static_cast<int16_t>(revents);
}

int32_t EventFd::create_handle(uint64_t initval, uint32_t open_flags, bool semaphore,
                               Kernel::Core::KernelHandle** out_handle) noexcept {
    if (out_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_handle = nullptr;

    auto* const efd = new (std::nothrow) EventFd(initval, semaphore);
    if (efd == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    auto* const handle = new (std::nothrow) EventFdHandle(efd, open_flags);
    efd->release(); // Handle owns active ref (or drops on failure)
    if (handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    *out_handle = handle;
    return 0;
}

// ==========================================================================
// TimerFd Implementation
// ==========================================================================

TimerFd::TimerFd(int32_t clockid) noexcept : m_refs(1U), m_clockid(clockid) {}

void TimerFd::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_acq_rel);
}

void TimerFd::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

void TimerFd::advance_locked(uint64_t now_ns) noexcept {
    if (!m_armed || now_ns < m_next_expiry_ns) {
        return;
    }
    if (m_interval_ns == 0ULL) {
        ++m_expirations;
        m_event_epoch.fetch_add(1ULL, std::memory_order_release);
        m_armed = false;
        m_next_expiry_ns = 0ULL;
        return;
    }
    const uint64_t elapsed = now_ns - m_next_expiry_ns;
    const uint64_t ticks = (elapsed / m_interval_ns) + 1ULL;
    m_expirations += ticks;
    m_event_epoch.fetch_add(1ULL, std::memory_order_release);
    m_next_expiry_ns += ticks * m_interval_ns;
}

int32_t TimerFd::settime(uint32_t flags, const linux_itimerspec& new_spec,
                         linux_itimerspec* old_spec) noexcept {
    if ((flags & ~Kernel::UAPI::TFD_TIMER_ABSTIME) != 0U) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    if (!timespec_valid_nonneg(new_spec.it_value) || !timespec_valid_nonneg(new_spec.it_interval)) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }

    const Sync::IrqGuard irq_guard;
    const uint64_t now_ns = monotonic_now_ns();
    advance_locked(now_ns);

    if (old_spec != nullptr) {
        old_spec->it_interval = ns_to_timespec(m_interval_ns);
        if (m_armed && m_next_expiry_ns > now_ns) {
            old_spec->it_value = ns_to_timespec(m_next_expiry_ns - now_ns);
        } else {
            old_spec->it_value = linux_timespec{0, 0};
        }
    }

    const uint64_t val_ns = timespec_to_ns(new_spec.it_value);
    const uint64_t int_ns = timespec_to_ns(new_spec.it_interval);

    m_expirations = 0ULL;
    m_interval_ns = int_ns;
    if (val_ns == 0ULL) {
        m_armed = false;
        m_next_expiry_ns = 0ULL;
    } else {
        m_armed = true;
        m_next_expiry_ns =
            ((flags & Kernel::UAPI::TFD_TIMER_ABSTIME) != 0U) ? val_ns : (now_ns + val_ns);
    }
    return 0;
}

void TimerFd::gettime(linux_itimerspec& out_spec) noexcept {
    const Sync::IrqGuard irq_guard;
    const uint64_t now_ns = monotonic_now_ns();
    advance_locked(now_ns);
    out_spec.it_interval = ns_to_timespec(m_interval_ns);
    if (m_armed && m_next_expiry_ns > now_ns) {
        out_spec.it_value = ns_to_timespec(m_next_expiry_ns - now_ns);
    } else {
        out_spec.it_value = linux_timespec{0, 0};
    }
}

int64_t TimerFd::read_expirations(uint64_t& out_count, bool nonblock) noexcept {
    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            advance_locked(monotonic_now_ns());
            if (m_expirations > 0ULL) {
                out_count = m_expirations;
                m_expirations = 0ULL;
                return static_cast<int64_t>(sizeof(uint64_t));
            }
            if (nonblock) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
        }
        yield_or_poll_once();
    }
}

int16_t TimerFd::poll(int16_t events) noexcept {
    const Sync::IrqGuard irq_guard;
    advance_locked(monotonic_now_ns());
    if (m_expirations > 0ULL) {
        constexpr auto kPollInBits =
            static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                  static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
        return static_cast<int16_t>(static_cast<uint16_t>(events) & kPollInBits);
    }
    return 0;
}

int32_t TimerFd::create_handle(int32_t clockid, uint32_t open_flags,
                               Kernel::Core::KernelHandle** out_handle) noexcept {
    if (out_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_handle = nullptr;

    auto* const tfd = new (std::nothrow) TimerFd(clockid);
    if (tfd == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    auto* const handle = new (std::nothrow) TimerFdHandle(tfd, open_flags);
    tfd->release();
    if (handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    *out_handle = handle;
    return 0;
}

TimerFd* TimerFd::from_handle(Kernel::Core::KernelHandle* handle) noexcept {
    if (handle == nullptr || handle->handle_kind() != Kernel::Core::HandleKind::TimerFd) {
        return nullptr;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    return static_cast<TimerFdHandle*>(handle)->timerfd();
}

// ==========================================================================
// EpollInstance Implementation
// ==========================================================================

void EpollInstance::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_acq_rel);
}

void EpollInstance::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

int32_t EpollInstance::ctl(int32_t op, int32_t target_fd,
                           const Kernel::Core::KernelHandle* target_handle,
                           uint64_t target_generation, const linux_epoll_event* event) noexcept {
    if (target_fd < 0 || target_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EBADF);
    }

    const Sync::IrqGuard irq_guard;

    WatchEntry* existing = nullptr;
    WatchEntry* free_slot = nullptr;
    for (auto& slot : m_watches) {
        if (slot.active && slot.fd == target_fd) {
            if (slot.handle == target_handle && slot.generation == target_generation) {
                existing = &slot;
                break;
            }
            // Evict stale watch registered for a previously closed handle on this FD.
            slot = WatchEntry{};
            if (free_slot == nullptr) {
                free_slot = &slot;
            }
            continue;
        }
        if (!slot.active && free_slot == nullptr) {
            free_slot = &slot;
        }
    }

    if (op == Kernel::UAPI::EPOLL_CTL_ADD) {
        if (event == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EFAULT);
        }
        if (existing != nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EEXIST);
        }
        if (free_slot == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
        }
        free_slot->active = true;
        free_slot->armed = true;
        free_slot->fd = target_fd;
        free_slot->handle = target_handle;
        free_slot->poll_key = target_handle->poll_key();
        free_slot->generation = target_generation;
        free_slot->events = event->events | Kernel::UAPI::EPOLLERR | Kernel::UAPI::EPOLLHUP;
        free_slot->last_ready = 0U;
        free_slot->last_epoch = 0ULL;
        free_slot->data = event->data;
        const size_t slot_idx = static_cast<size_t>(free_slot - m_watches);
        if (slot_idx + 1U > m_active_hi) {
            m_active_hi = slot_idx + 1U;
        }
        return 0;
    }

    if (op == Kernel::UAPI::EPOLL_CTL_MOD) {
        if (event == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EFAULT);
        }
        if (existing == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_ENOENT);
        }
        existing->armed = true;
        existing->events = event->events | Kernel::UAPI::EPOLLERR | Kernel::UAPI::EPOLLHUP;
        existing->last_ready = 0U;
        existing->last_epoch = 0ULL;
        existing->data = event->data;
        return 0;
    }

    if (op == Kernel::UAPI::EPOLL_CTL_DEL) {
        if (existing == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_ENOENT);
        }
        *existing = WatchEntry{};
        while (m_active_hi > 0U && !m_watches[m_active_hi - 1U].active) {
            --m_active_hi;
        }
        return 0;
    }

    return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
}

bool EpollInstance::watches_poll_key(const void* key) const noexcept {
    if (key == nullptr) {
        return true;
    }
    const size_t limit = (m_active_hi <= kEpollMaxWatches) ? m_active_hi : kEpollMaxWatches;
    for (size_t i = 0U; i < limit; ++i) {
        if (m_watches[i].active && m_watches[i].poll_key == key) {
            return true;
        }
    }
    return false;
}

int32_t EpollInstance::poll_ready(Kernel::Process::Process& proc, linux_epoll_event* out_events,
                                  size_t max_events) noexcept {
    if (out_events == nullptr || max_events == 0U) {
        return 0;
    }

    size_t ready_count = 0U;
    for (auto& watch : m_watches) {
        if (!watch.active || !watch.armed) {
            continue;
        }
        Kernel::Core::KernelHandle* const cur_handle =
            proc.fds().get_handle(static_cast<uint64_t>(watch.fd));
        const uint64_t cur_gen = proc.fds().get_generation(static_cast<uint64_t>(watch.fd));
        if (cur_handle == nullptr || cur_handle != watch.handle || cur_gen != watch.generation) {
            // Target FD was closed; auto-evict stale watch
            watch = WatchEntry{};
            continue;
        }

        constexpr auto kPollInBits =
            static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                  static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
        constexpr auto kPollOutBits =
            static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLOUT) |
                                  static_cast<uint16_t>(Kernel::UAPI::POLLWRNORM));
        uint16_t poll_mask_u = 0U;
        if ((watch.events & Kernel::UAPI::EPOLLIN) != 0U) {
            poll_mask_u = static_cast<uint16_t>(poll_mask_u | kPollInBits);
        }
        if ((watch.events & Kernel::UAPI::EPOLLOUT) != 0U) {
            poll_mask_u = static_cast<uint16_t>(poll_mask_u | kPollOutBits);
        }

        const auto rev_u =
            static_cast<uint16_t>(cur_handle->poll(static_cast<int16_t>(poll_mask_u)));
        uint32_t ep_rev = 0U;
        if ((rev_u & kPollInBits) != 0U) {
            ep_rev |= (watch.events & Kernel::UAPI::EPOLLIN);
        }
        if ((rev_u & kPollOutBits) != 0U) {
            ep_rev |= (watch.events & Kernel::UAPI::EPOLLOUT);
        }
        if ((rev_u & static_cast<uint16_t>(Kernel::UAPI::POLLERR)) != 0U) {
            ep_rev |= Kernel::UAPI::EPOLLERR;
        }
        if ((rev_u & static_cast<uint16_t>(Kernel::UAPI::POLLHUP)) != 0U) {
            ep_rev |= Kernel::UAPI::EPOLLHUP;
            if ((watch.events & Kernel::UAPI::EPOLLRDHUP) != 0U) {
                ep_rev |= Kernel::UAPI::EPOLLRDHUP;
            }
        }

        const uint64_t cur_epoch = cur_handle->event_epoch();
        const bool in_epoch_changed = (cur_epoch != 0ULL && cur_epoch != watch.last_epoch);
        const bool edge_triggered = (watch.events & Kernel::UAPI::EPOLLET) != 0U;
        uint32_t trigger_bits = edge_triggered ? (ep_rev & ~watch.last_ready) : ep_rev;
        if (edge_triggered && in_epoch_changed) {
            trigger_bits |= (ep_rev & (Kernel::UAPI::EPOLLIN | Kernel::UAPI::EPOLLHUP |
                                       Kernel::UAPI::EPOLLRDHUP | Kernel::UAPI::EPOLLERR));
        }
        watch.last_ready = ep_rev;
        watch.last_epoch = cur_epoch;

        if (trigger_bits != 0U) {
            if (ready_count < max_events) {
                out_events[ready_count].events = ep_rev;
                out_events[ready_count]._pad = 0U;
                out_events[ready_count].data = watch.data;
                ++ready_count;
                if ((watch.events & Kernel::UAPI::EPOLLONESHOT) != 0U) {
                    watch.armed = false;
                }
            } else {
                break;
            }
        }
    }

    return static_cast<int32_t>(ready_count);
}

int16_t EpollInstance::poll(int16_t events) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return 0;
    }
    linux_epoll_event probe{};
    for (const auto& watch : m_watches) {
        if (!watch.active || !watch.armed) {
            continue;
        }
        Kernel::Core::KernelHandle* const cur_handle =
            proc->fds().get_handle(static_cast<uint64_t>(watch.fd));
        if (cur_handle == nullptr || cur_handle != watch.handle) {
            continue;
        }
        uint16_t poll_mask_u = 0U;
        if ((watch.events & Kernel::UAPI::EPOLLIN) != 0U) {
            poll_mask_u =
                static_cast<uint16_t>(poll_mask_u | static_cast<uint16_t>(Kernel::UAPI::POLLIN));
        }
        if ((watch.events & Kernel::UAPI::EPOLLOUT) != 0U) {
            poll_mask_u =
                static_cast<uint16_t>(poll_mask_u | static_cast<uint16_t>(Kernel::UAPI::POLLOUT));
        }
        if (cur_handle->poll(static_cast<int16_t>(poll_mask_u)) != 0) {
            (void)probe;
            constexpr auto kPollInBits =
                static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                      static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
            return static_cast<int16_t>(static_cast<uint16_t>(events) & kPollInBits);
        }
    }
    return 0;
}

int32_t EpollInstance::create_handle(Kernel::Core::KernelHandle** out_handle) noexcept {
    if (out_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_handle = nullptr;

    auto* const ep = new (std::nothrow) EpollInstance();
    if (ep == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    auto* const handle = new (std::nothrow) EpollHandle(ep);
    ep->release();
    if (handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    *out_handle = handle;
    return 0;
}

EpollInstance* EpollInstance::from_handle(Kernel::Core::KernelHandle* handle) noexcept {
    if (handle == nullptr || handle->handle_kind() != Kernel::Core::HandleKind::Epoll) {
        return nullptr;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    return static_cast<EpollHandle*>(handle)->epoll();
}

// ==========================================================================
// SignalFd Implementation
// ==========================================================================

namespace {

class SignalFdHandle final : public Kernel::Core::KernelHandle {
  public:
    SignalFdHandle(SignalFd* sfd, uint32_t open_flags) noexcept
        : m_sfd(sfd), m_open_flags(open_flags & Kernel::Core::kHandleNonBlock) {
        if (m_sfd != nullptr) {
            m_sfd->retain();
        }
    }
    ~SignalFdHandle() noexcept override {
        if (m_sfd != nullptr) {
            m_sfd->release();
            m_sfd = nullptr;
        }
    }

    SignalFdHandle(const SignalFdHandle&) = delete;
    SignalFdHandle& operator=(const SignalFdHandle&) = delete;
    SignalFdHandle(SignalFdHandle&&) = delete;
    SignalFdHandle& operator=(SignalFdHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::SignalFd;
    }
    [[nodiscard]] bool is_active() const noexcept override { return m_sfd != nullptr; }
    [[nodiscard]] uint32_t open_flags() const noexcept override {
        return Kernel::Core::kHandleReadOnly | m_open_flags;
    }
    void set_status_flags(uint32_t flags) noexcept override {
        m_open_flags = flags & Kernel::Core::kHandleNonBlock;
    }
    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override {
        if (m_sfd == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        return m_sfd->read_signals(buf, count,
                                   (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U);
    }
    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        return (m_sfd != nullptr) ? m_sfd->poll(events) : int16_t{0};
    }
    [[nodiscard]] SignalFd* signalfd() const noexcept { return m_sfd; }

  private:
    std::atomic<uint32_t> m_refs{1U};
    SignalFd* m_sfd{nullptr};
    uint32_t m_open_flags{0U};
};

} // namespace

SignalFd::SignalFd(uint64_t mask) noexcept
    : m_mask(mask & ~Process::SignalTable::UNMASKABLE_MASK) {}

void SignalFd::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_acq_rel);
}

void SignalFd::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

void SignalFd::set_mask(uint64_t mask) noexcept {
    const Sync::IrqGuard irq_guard;
    m_mask = mask & ~Process::SignalTable::UNMASKABLE_MASK;
}

int16_t SignalFd::poll(int16_t events) const noexcept {
    const auto* const proc = Process::Process::current();
    if (proc == nullptr) {
        return 0;
    }
    const Sync::IrqGuard irq_guard;
    if ((proc->signals().pending() & m_mask) != 0ULL) {
        const auto kPollInBits =
            static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                  static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
        return static_cast<int16_t>(static_cast<uint16_t>(events) & kPollInBits);
    }
    return 0;
}

int64_t SignalFd::read_signals(void* buf, size_t count, bool nonblock) const noexcept {
    if (buf == nullptr) {
        return Kernel::UAPI::ERR_EFAULT;
    }
    if (count < sizeof(linux_signalfd_siginfo)) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    auto* const proc = Process::Process::current();
    if (proc == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    auto* const out_bytes = static_cast<uint8_t*>(buf);
    size_t bytes_written = 0U;

    while (true) {
        uint64_t watch_mask = 0ULL;
        {
            const Sync::IrqGuard irq_guard;
            watch_mask = m_mask;
            while (bytes_written + sizeof(linux_signalfd_siginfo) <= count) {
                uint32_t sig = 0U;
                linux_siginfo_t info{};
                if (!proc->signals().dequeue_matching(watch_mask, sig, info)) {
                    break;
                }
                linux_signalfd_siginfo ssi{};
                ssi.ssi_signo = sig;
                ssi.ssi_errno = info.si_errno;
                ssi.ssi_code = info.si_code;
                ssi.ssi_pid = static_cast<uint32_t>(info.si_pid);
                ssi.ssi_uid = info.si_uid;
                ssi.ssi_ptr = info.si_value;
                std::memcpy(out_bytes + bytes_written, &ssi, sizeof(ssi));
                bytes_written += sizeof(ssi);
            }
        }

        if (bytes_written > 0U) {
            return static_cast<int64_t>(bytes_written);
        }
        if (nonblock) {
            return Kernel::UAPI::ERR_EAGAIN;
        }
        if (Process::has_unblocked_pending_signal(*proc)) {
            return Kernel::UAPI::ERR_EINTR;
        }
        if (Process::Process::has_runnable()) {
            Kernel::Scheduler::yield();
        } else {
            HAL::get_cpu().poll_interrupts_once();
        }
    }
}

int32_t SignalFd::create_handle(uint64_t mask, uint32_t open_flags,
                                Kernel::Core::KernelHandle** out_handle) noexcept {
    if (out_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_handle = nullptr;

    auto* const sfd = new (std::nothrow) SignalFd(mask);
    if (sfd == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    auto* const handle = new (std::nothrow) SignalFdHandle(sfd, open_flags);
    sfd->release();
    if (handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    *out_handle = handle;
    return 0;
}

SignalFd* SignalFd::from_handle(Kernel::Core::KernelHandle* handle) noexcept {
    if (handle == nullptr || handle->handle_kind() != Kernel::Core::HandleKind::SignalFd) {
        return nullptr;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    return static_cast<SignalFdHandle*>(handle)->signalfd();
}

} // namespace Kernel::IPC
