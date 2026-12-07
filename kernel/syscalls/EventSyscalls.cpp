// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/platform.hpp"
#include "ipc/EventLoop.hpp"
#include "sync/Futex.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/event.hpp"

namespace Kernel::Syscalls {

int64_t sys_eventfd2(uint32_t initval, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags =
        Kernel::UAPI::EFD_SEMAPHORE | Kernel::UAPI::EFD_NONBLOCK | Kernel::UAPI::EFD_CLOEXEC;
    if ((flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags =
        ((flags & Kernel::UAPI::EFD_NONBLOCK) != 0U) ? Kernel::Core::kHandleNonBlock : 0U;
    const bool semaphore = (flags & Kernel::UAPI::EFD_SEMAPHORE) != 0U;

    Kernel::Core::KernelHandle* efd_handle = nullptr;
    const int32_t rc =
        Kernel::IPC::EventFd::create_handle(initval, open_flags, semaphore, &efd_handle);
    if (rc != 0 || efd_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::EFD_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), efd_handle, fd_flags)) {
        efd_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_epoll_create1(uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~Kernel::UAPI::EPOLL_CLOEXEC) != 0U) {
        return ERR_EINVAL;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    Kernel::Core::KernelHandle* ep_handle = nullptr;
    const int32_t rc = Kernel::IPC::EpollInstance::create_handle(&ep_handle);
    if (rc != 0 || ep_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::EPOLL_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), ep_handle, fd_flags)) {
        ep_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_epoll_ctl(int32_t epfd, int32_t op, int32_t target_fd, uintptr_t user_event) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (epfd < 0 || target_fd < 0) {
        return ERR_EBADF;
    }
    if (epfd == target_fd) {
        return ERR_EINVAL;
    }

    Kernel::Core::KernelHandle* const ep_handle =
        proc->fds().get_handle(static_cast<uint64_t>(epfd));
    if (ep_handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const ep = Kernel::IPC::EpollInstance::from_handle(ep_handle);
    if (ep == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::Core::KernelHandle* const target_handle =
        proc->fds().get_handle(static_cast<uint64_t>(target_fd));
    if (target_handle == nullptr) {
        return ERR_EBADF;
    }

    linux_epoll_event ev{};
    const linux_epoll_event* ev_ptr = nullptr;
    if (op != Kernel::UAPI::EPOLL_CTL_DEL) {
        if (user_event == 0U) {
            return ERR_EFAULT;
        }
        if (Kernel::MM::copy_from_user(proc->address_space(), &ev, user_event, sizeof(ev)) < 0) {
            return ERR_EFAULT;
        }
        ev_ptr = &ev;
    }

    return ep->ctl(op, target_fd, target_handle, ev_ptr);
}

int64_t sys_epoll_pwait(int32_t epfd, uintptr_t user_events, int32_t maxevents, int32_t timeout_ms,
                        uintptr_t user_sigmask, uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (epfd < 0) {
        return ERR_EBADF;
    }
    if (maxevents <= 0) {
        return ERR_EINVAL;
    }
    if (user_events == 0U) {
        return ERR_EFAULT;
    }

    Kernel::Core::KernelHandle* const ep_handle =
        proc->fds().get_handle(static_cast<uint64_t>(epfd));
    if (ep_handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const ep = Kernel::IPC::EpollInstance::from_handle(ep_handle);
    if (ep == nullptr) {
        return ERR_EINVAL;
    }

    const uintptr_t root_paddr = proc->address_space().root_paddr();
    const size_t capped_max = (static_cast<size_t>(maxevents) < Kernel::IPC::kEpollMaxWatches)
                                  ? static_cast<size_t>(maxevents)
                                  : Kernel::IPC::kEpollMaxWatches;
    if (!validate_user_write_range(root_paddr, user_events,
                                   capped_max * sizeof(linux_epoll_event))) {
        return ERR_EFAULT;
    }

    bool swapped_mask = false;
    uint64_t saved_mask = 0ULL;
    if (user_sigmask != 0U) {
        if (sigsetsize != sizeof(uint64_t)) {
            return ERR_EINVAL;
        }
        uint64_t new_mask = 0ULL;
        if (Kernel::MM::copy_from_user(root_paddr, &new_mask, user_sigmask, sizeof(new_mask)) < 0) {
            return ERR_EFAULT;
        }
        saved_mask = proc->signals().blocked();
        proc->signals().set_blocked(new_mask);
        swapped_mask = true;
    }

    auto restore_mask_normal = [&]() noexcept {
        if (swapped_mask) {
            proc->signals().set_blocked(saved_mask);
        }
    };
    auto restore_mask_eintr = [&]() noexcept {
        if (swapped_mask) {
            proc->signals().preserve_saved_mask_for_eintr(saved_mask);
        }
    };

    const bool zero_timeout = (timeout_ms == 0);
    const bool has_timeout = (timeout_ms > 0);
    uint64_t deadline_ticks = 0ULL;
    if (has_timeout) {
        const uint64_t freq = HAL::Platform::timer_frequency_hz();
        const uint64_t start_ticks = HAL::Platform::timer_counter_ticks();
        const uint64_t wait_ticks = Kernel::Time::Duration::from_microseconds(
                                        static_cast<uint64_t>(timeout_ms) * uint64_t{1000})
                                        .to_timer_ticks(freq);
        deadline_ticks = start_ticks + wait_ticks;
    }

    linux_epoll_event k_events[Kernel::IPC::kEpollMaxWatches]{};
    while (true) {
        const int32_t ready = ep->poll_ready(*proc, k_events, capped_max);
        if (ready > 0) {
            if (Kernel::MM::copy_to_user(root_paddr, user_events, k_events,
                                         static_cast<size_t>(ready) * sizeof(linux_epoll_event)) <
                0) {
                restore_mask_normal();
                return ERR_EFAULT;
            }
            restore_mask_normal();
            return ready;
        }
        if (zero_timeout ||
            (has_timeout && HAL::Platform::timer_counter_ticks() >= deadline_ticks)) {
            restore_mask_normal();
            return 0;
        }
        if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
            restore_mask_eintr();
            return ERR_EINTR;
        }
        wait_for_event_or_tick();
    }
}

int64_t sys_timerfd_create(int32_t clockid, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (clockid != 0 && clockid != 1) { // CLOCK_REALTIME (0) or CLOCK_MONOTONIC (1)
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags = Kernel::UAPI::TFD_NONBLOCK | Kernel::UAPI::TFD_CLOEXEC;
    if ((flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags =
        ((flags & Kernel::UAPI::TFD_NONBLOCK) != 0U) ? Kernel::Core::kHandleNonBlock : 0U;
    Kernel::Core::KernelHandle* tfd_handle = nullptr;
    const int32_t rc = Kernel::IPC::TimerFd::create_handle(clockid, open_flags, &tfd_handle);
    if (rc != 0 || tfd_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::TFD_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), tfd_handle, fd_flags)) {
        tfd_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_timerfd_settime(int32_t fd, uint32_t flags, uintptr_t user_new_value,
                            uintptr_t user_old_value) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    if (user_new_value == 0U) {
        return ERR_EFAULT;
    }

    Kernel::Core::KernelHandle* const tfd_handle =
        proc->fds().get_handle(static_cast<uint64_t>(fd));
    if (tfd_handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const tfd = Kernel::IPC::TimerFd::from_handle(tfd_handle);
    if (tfd == nullptr) {
        return ERR_EINVAL;
    }

    linux_itimerspec new_spec{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &new_spec, user_new_value,
                                   sizeof(new_spec)) < 0) {
        return ERR_EFAULT;
    }

    linux_itimerspec old_spec{};
    const int32_t rc = tfd->settime(flags, new_spec, (user_old_value != 0U) ? &old_spec : nullptr);
    if (rc < 0) {
        return rc;
    }
    if (user_old_value != 0U && Kernel::MM::copy_to_user(proc->address_space(), user_old_value,
                                                         &old_spec, sizeof(old_spec)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_timerfd_gettime(int32_t fd, uintptr_t user_curr_value) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    if (user_curr_value == 0U) {
        return ERR_EFAULT;
    }

    Kernel::Core::KernelHandle* const tfd_handle =
        proc->fds().get_handle(static_cast<uint64_t>(fd));
    if (tfd_handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const tfd = Kernel::IPC::TimerFd::from_handle(tfd_handle);
    if (tfd == nullptr) {
        return ERR_EINVAL;
    }

    linux_itimerspec curr_spec{};
    tfd->gettime(curr_spec);
    if (Kernel::MM::copy_to_user(proc->address_space(), user_curr_value, &curr_spec,
                                 sizeof(curr_spec)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_futex(uintptr_t uaddr, uint32_t op, uint32_t val, uintptr_t user_timeout,
                  uintptr_t uaddr2, uint32_t val3) noexcept {
    (void)uaddr2;
    (void)val3;

    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    const uint32_t cmd = op & Kernel::UAPI::FUTEX_CMD_MASK;
    if (cmd == Kernel::UAPI::FUTEX_WAIT || cmd == Kernel::UAPI::FUTEX_WAIT_BITSET) {
        bool has_timeout = false;
        uint64_t timeout_ns = 0ULL;
        const bool abs_timeout = (cmd == Kernel::UAPI::FUTEX_WAIT_BITSET);
        if (user_timeout != 0U) {
            linux_timespec ts{};
            if (Kernel::MM::copy_from_user(proc->address_space(), &ts, user_timeout, sizeof(ts)) <
                0) {
                return ERR_EFAULT;
            }
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
                return ERR_EINVAL;
            }
            has_timeout = true;
            timeout_ns = (static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL) +
                         static_cast<uint64_t>(ts.tv_nsec);
        }
        return Kernel::Sync::futex_wait(uaddr, val, has_timeout, timeout_ns, abs_timeout);
    }

    if (cmd == Kernel::UAPI::FUTEX_WAKE || cmd == Kernel::UAPI::FUTEX_WAKE_BITSET) {
        return Kernel::Sync::futex_wake(uaddr, val);
    }

    return ERR_ENOSYS;
}

} // namespace Kernel::Syscalls
