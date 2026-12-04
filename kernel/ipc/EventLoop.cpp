// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/EventLoop.hpp"

#include "fs/Vfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"
#include "time/Duration.hpp"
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
    if (Kernel::Process::Process::has_runnable()) {
        Kernel::Scheduler::yield();
    } else {
        HAL::get_cpu().poll_interrupts_once();
    }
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

[[nodiscard]] bool attach_anon_inode(Kernel::FS::File* file,
                                     const Kernel::FS::FileOperations* f_ops) noexcept {
    auto* const inode = Kernel::FS::vfs_alloc_inode(nullptr);
    if (inode == nullptr) {
        return false;
    }
    inode->set_ino(4ULL);
    inode->set_mode(Kernel::FS::kModeReg | 0600U);
    inode->set_f_ops(f_ops);
    file->set_inode(inode);
    return true;
}

// --- EventFd FileOperations ---

int64_t eventfd_file_read(Kernel::FS::File* file, void* buf, size_t count,
                          uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    if (count < sizeof(uint64_t) || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const efd = static_cast<EventFd*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    uint64_t val = 0ULL;
    const int64_t rc = efd->read_value(val, nonblock);
    if (rc < 0) {
        return rc;
    }
    std::memcpy(buf, &val, sizeof(val));
    return static_cast<int64_t>(sizeof(val));
}

int64_t eventfd_file_write(Kernel::FS::File* file, const void* buf, size_t count,
                           uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    if (count < sizeof(uint64_t) || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const efd = static_cast<EventFd*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    uint64_t add_val = 0ULL;
    std::memcpy(&add_val, buf, sizeof(add_val));
    const int64_t rc = efd->write_value(add_val, nonblock);
    if (rc < 0) {
        return rc;
    }
    return static_cast<int64_t>(sizeof(add_val));
}

int32_t eventfd_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const efd = static_cast<EventFd*>(file->get_private_data());
    file->set_private_data(nullptr);
    efd->release();
    return Kernel::FS::kOk;
}

int64_t eventfd_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                           Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t eventfd_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::UAPI::POLLNVAL;
    }
    const auto* const efd = static_cast<const EventFd*>(file->get_private_data());
    return efd->poll(events);
}

const Kernel::FS::FileOperations kEventFdFileOps{
    .read = eventfd_file_read,
    .write = eventfd_file_write,
    .open = nullptr,
    .release = eventfd_file_release,
    .lseek = eventfd_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = eventfd_file_poll,
    .mmap = nullptr,
};

// --- TimerFd FileOperations ---

int64_t timerfd_file_read(Kernel::FS::File* file, void* buf, size_t count,
                          uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    if (count < sizeof(uint64_t) || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const tfd = static_cast<TimerFd*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    uint64_t expirations = 0ULL;
    const int64_t rc = tfd->read_expirations(expirations, nonblock);
    if (rc < 0) {
        return rc;
    }
    std::memcpy(buf, &expirations, sizeof(expirations));
    return static_cast<int64_t>(sizeof(expirations));
}

int32_t timerfd_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const tfd = static_cast<TimerFd*>(file->get_private_data());
    file->set_private_data(nullptr);
    tfd->release();
    return Kernel::FS::kOk;
}

int64_t timerfd_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                           Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t timerfd_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::UAPI::POLLNVAL;
    }
    auto* const tfd = static_cast<TimerFd*>(file->get_private_data());
    return tfd->poll(events);
}

const Kernel::FS::FileOperations kTimerFdFileOps{
    .read = timerfd_file_read,
    .write = nullptr,
    .open = nullptr,
    .release = timerfd_file_release,
    .lseek = timerfd_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = timerfd_file_poll,
    .mmap = nullptr,
};

// --- Epoll FileOperations ---

int32_t epoll_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const ep = static_cast<EpollInstance*>(file->get_private_data());
    file->set_private_data(nullptr);
    ep->release();
    return Kernel::FS::kOk;
}

int64_t epoll_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                         Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t epoll_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::UAPI::POLLNVAL;
    }
    auto* const ep = static_cast<EpollInstance*>(file->get_private_data());
    return ep->poll(events);
}

const Kernel::FS::FileOperations kEpollFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = epoll_file_release,
    .lseek = epoll_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = epoll_file_poll,
    .mmap = nullptr,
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
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        m_read_wq.sleep();
    }
}

int64_t EventFd::write_value(uint64_t add_val, bool nonblock) noexcept {
    if (add_val == UINT64_MAX) {
        return Kernel::FS::kEinval;
    }
    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            if (add_val <= (kMaxEventFdCounter - m_counter)) {
                m_counter += add_val;
                if (m_counter > 0ULL) {
                    m_read_wq.wake_all();
                }
                return static_cast<int64_t>(sizeof(uint64_t));
            }
            if (nonblock) {
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        m_write_wq.sleep();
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

int32_t EventFd::create_file(uint64_t initval, uint32_t open_flags, bool semaphore,
                             Kernel::FS::File** out_file) noexcept {
    if (out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto* const efd = new (std::nothrow) EventFd(initval, semaphore);
    if (efd == nullptr) {
        return Kernel::FS::kEnomem;
    }

    Kernel::FS::File* const file = Kernel::FS::vfs_alloc_file();
    if (file == nullptr || !attach_anon_inode(file, &kEventFdFileOps)) {
        if (file != nullptr) {
            file->release();
        }
        efd->release();
        return Kernel::FS::kEnomem;
    }

    file->set_flags(Kernel::FS::kOpenReadWrite | (open_flags & Kernel::FS::kOpenNonBlock));
    file->set_f_ops(&kEventFdFileOps);
    file->set_private_data(efd);
    *out_file = file;
    return Kernel::FS::kOk;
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
        m_armed = false;
        m_next_expiry_ns = 0ULL;
        return;
    }
    const uint64_t elapsed = now_ns - m_next_expiry_ns;
    const uint64_t ticks = (elapsed / m_interval_ns) + 1ULL;
    m_expirations += ticks;
    m_next_expiry_ns += ticks * m_interval_ns;
}

int32_t TimerFd::settime(uint32_t flags, const linux_itimerspec& new_spec,
                         linux_itimerspec* old_spec) noexcept {
    if ((flags & ~Kernel::UAPI::TFD_TIMER_ABSTIME) != 0U) {
        return Kernel::FS::kEinval;
    }
    if (!timespec_valid_nonneg(new_spec.it_value) || !timespec_valid_nonneg(new_spec.it_interval)) {
        return Kernel::FS::kEinval;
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
    return Kernel::FS::kOk;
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
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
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

int32_t TimerFd::create_file(int32_t clockid, uint32_t open_flags,
                             Kernel::FS::File** out_file) noexcept {
    if (out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto* const tfd = new (std::nothrow) TimerFd(clockid);
    if (tfd == nullptr) {
        return Kernel::FS::kEnomem;
    }

    Kernel::FS::File* const file = Kernel::FS::vfs_alloc_file();
    if (file == nullptr || !attach_anon_inode(file, &kTimerFdFileOps)) {
        if (file != nullptr) {
            file->release();
        }
        tfd->release();
        return Kernel::FS::kEnomem;
    }

    file->set_flags(Kernel::FS::kOpenReadOnly | (open_flags & Kernel::FS::kOpenNonBlock));
    file->set_f_ops(&kTimerFdFileOps);
    file->set_private_data(tfd);
    *out_file = file;
    return Kernel::FS::kOk;
}

TimerFd* TimerFd::from_file(Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_f_ops() != &kTimerFdFileOps) {
        return nullptr;
    }
    return static_cast<TimerFd*>(file->get_private_data());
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

int32_t EpollInstance::ctl(int32_t op, int32_t target_fd, const Kernel::FS::File* target_file,
                           const linux_epoll_event* event) noexcept {
    if (target_fd < 0 || target_file == nullptr) {
        return Kernel::FS::kEbadf;
    }

    const Sync::IrqGuard irq_guard;

    WatchEntry* existing = nullptr;
    WatchEntry* free_slot = nullptr;
    for (auto& slot : m_watches) {
        if (slot.active && slot.fd == target_fd && slot.file == target_file) {
            existing = &slot;
            break;
        }
        if (!slot.active && free_slot == nullptr) {
            free_slot = &slot;
        }
    }

    if (op == Kernel::UAPI::EPOLL_CTL_ADD) {
        if (event == nullptr) {
            return Kernel::FS::kEfault;
        }
        if (existing != nullptr) {
            return Kernel::FS::kEexist;
        }
        if (free_slot == nullptr) {
            return Kernel::FS::kEnomem;
        }
        free_slot->active = true;
        free_slot->armed = true;
        free_slot->fd = target_fd;
        free_slot->file = target_file;
        free_slot->events = event->events | Kernel::UAPI::EPOLLERR | Kernel::UAPI::EPOLLHUP;
        free_slot->last_ready = 0U;
        free_slot->data = event->data;
        return Kernel::FS::kOk;
    }

    if (op == Kernel::UAPI::EPOLL_CTL_MOD) {
        if (event == nullptr) {
            return Kernel::FS::kEfault;
        }
        if (existing == nullptr) {
            return Kernel::FS::kEnoent;
        }
        existing->armed = true;
        existing->events = event->events | Kernel::UAPI::EPOLLERR | Kernel::UAPI::EPOLLHUP;
        existing->last_ready = 0U;
        existing->data = event->data;
        return Kernel::FS::kOk;
    }

    if (op == Kernel::UAPI::EPOLL_CTL_DEL) {
        if (existing == nullptr) {
            return Kernel::FS::kEnoent;
        }
        *existing = WatchEntry{};
        return Kernel::FS::kOk;
    }

    return Kernel::FS::kEinval;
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
        Kernel::FS::File* const cur_file = proc.fds().get_file(static_cast<uint64_t>(watch.fd));
        if (cur_file == nullptr || cur_file != watch.file) {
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

        const auto rev_u = static_cast<uint16_t>(
            Kernel::FS::vfs_poll(cur_file, static_cast<int16_t>(poll_mask_u)));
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

        const bool edge_triggered = (watch.events & Kernel::UAPI::EPOLLET) != 0U;
        const uint32_t trigger_bits = edge_triggered ? (ep_rev & ~watch.last_ready) : ep_rev;
        watch.last_ready = ep_rev;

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
        Kernel::FS::File* const cur_file = proc->fds().get_file(static_cast<uint64_t>(watch.fd));
        if (cur_file == nullptr || cur_file != watch.file) {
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
        if (Kernel::FS::vfs_poll(cur_file, static_cast<int16_t>(poll_mask_u)) != 0) {
            (void)probe;
            constexpr auto kPollInBits =
                static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                      static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
            return static_cast<int16_t>(static_cast<uint16_t>(events) & kPollInBits);
        }
    }
    return 0;
}

int32_t EpollInstance::create_file(Kernel::FS::File** out_file) noexcept {
    if (out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto* const ep = new (std::nothrow) EpollInstance();
    if (ep == nullptr) {
        return Kernel::FS::kEnomem;
    }

    Kernel::FS::File* const file = Kernel::FS::vfs_alloc_file();
    if (file == nullptr || !attach_anon_inode(file, &kEpollFileOps)) {
        if (file != nullptr) {
            file->release();
        }
        ep->release();
        return Kernel::FS::kEnomem;
    }

    file->set_flags(Kernel::FS::kOpenReadWrite);
    file->set_f_ops(&kEpollFileOps);
    file->set_private_data(ep);
    *out_file = file;
    return Kernel::FS::kOk;
}

EpollInstance* EpollInstance::from_file(Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_f_ops() != &kEpollFileOps) {
        return nullptr;
    }
    return static_cast<EpollInstance*>(file->get_private_data());
}

} // namespace Kernel::IPC
