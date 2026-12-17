// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/platform.hpp"
#include "ipc/EventLoop.hpp"
#include "ipc/Inotify.hpp"
#if defined(HOST_TEST) || MILO_ENABLE_VFS
#include "fs/Vfs.hpp"
#endif
#include "process/scheduler.hpp"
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
    const uint64_t target_generation = proc->fds().get_generation(static_cast<uint64_t>(target_fd));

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

    return ep->ctl(op, target_fd, target_handle, target_generation, ev_ptr);
}

namespace {

int64_t epoll_pwait_impl(int32_t epfd, uintptr_t user_events, int32_t maxevents, bool zero_timeout,
                         bool has_timeout, const Kernel::Time::Duration& timeout_dur,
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

    uint64_t deadline_ticks = 0ULL;
    if (has_timeout) {
        const uint64_t freq = HAL::Platform::timer_frequency_hz();
        const uint64_t start_ticks = HAL::Platform::timer_counter_ticks();
        const uint64_t wait_ticks = timeout_dur.to_timer_ticks(freq);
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
        Kernel::Scheduler::sleep_for_poll(ep);
    }
}

} // namespace

int64_t sys_epoll_pwait(int32_t epfd, uintptr_t user_events, int32_t maxevents, int32_t timeout_ms,
                        uintptr_t user_sigmask, uint64_t sigsetsize) noexcept {
    const bool zero_timeout = (timeout_ms == 0);
    const bool has_timeout = (timeout_ms > 0);
    const Kernel::Time::Duration timeout_dur =
        has_timeout ? Kernel::Time::Duration::from_microseconds(static_cast<uint64_t>(timeout_ms) *
                                                                uint64_t{1000})
                    : Kernel::Time::Duration::zero();
    return epoll_pwait_impl(epfd, user_events, maxevents, zero_timeout, has_timeout, timeout_dur,
                            user_sigmask, sigsetsize);
}

int64_t sys_epoll_pwait2(int32_t epfd, uintptr_t user_events, int32_t maxevents,
                         uintptr_t user_timeout, uintptr_t user_sigmask,
                         uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    bool zero_timeout = false;
    bool has_timeout = false;
    Kernel::Time::Duration timeout_dur = Kernel::Time::Duration::zero();
    if (user_timeout != 0U) {
        linux_timespec ts{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &ts, user_timeout, sizeof(ts)) < 0) {
            return ERR_EFAULT;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
            return ERR_EINVAL;
        }
        if (ts.tv_sec == 0 && ts.tv_nsec == 0) {
            zero_timeout = true;
        } else {
            has_timeout = true;
            const uint64_t total_ns = (static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL) +
                                      static_cast<uint64_t>(ts.tv_nsec);
            timeout_dur = Kernel::Time::Duration::from_nanoseconds(total_ns);
        }
    }

    return epoll_pwait_impl(epfd, user_events, maxevents, zero_timeout, has_timeout, timeout_dur,
                            user_sigmask, sigsetsize);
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
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    const uint32_t cmd = op & Kernel::UAPI::FUTEX_CMD_MASK;
    const bool clock_realtime = (op & Kernel::UAPI::FUTEX_CLOCK_REALTIME) != 0U;

    if (cmd == Kernel::UAPI::FUTEX_WAIT || cmd == Kernel::UAPI::FUTEX_WAIT_BITSET) {
        const bool abs_timeout = (cmd == Kernel::UAPI::FUTEX_WAIT_BITSET);
        const uint32_t bitset = abs_timeout ? val3 : Kernel::UAPI::FUTEX_BITSET_MATCH_ANY;
        if (bitset == 0U) {
            return ERR_EINVAL;
        }
        bool has_timeout = false;
        uint64_t timeout_ns = 0ULL;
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
        return Kernel::Sync::futex_wait_bitset(uaddr, val, bitset, has_timeout, timeout_ns,
                                               abs_timeout, clock_realtime);
    }

    if (cmd == Kernel::UAPI::FUTEX_WAKE || cmd == Kernel::UAPI::FUTEX_WAKE_BITSET) {
        const uint32_t bitset =
            (cmd == Kernel::UAPI::FUTEX_WAKE_BITSET) ? val3 : Kernel::UAPI::FUTEX_BITSET_MATCH_ANY;
        return Kernel::Sync::futex_wake_bitset(uaddr, val, bitset);
    }

    if (cmd == Kernel::UAPI::FUTEX_REQUEUE || cmd == Kernel::UAPI::FUTEX_CMP_REQUEUE) {
        const uint32_t max_wake = val;
        const auto max_requeue = static_cast<uint32_t>(user_timeout);
        const uint32_t cmp_val = val3;
        return Kernel::Sync::futex_requeue(uaddr, uaddr2, max_wake, max_requeue,
                                           cmd == Kernel::UAPI::FUTEX_CMP_REQUEUE, cmp_val);
    }

    return ERR_ENOSYS;
}

int64_t sys_set_robust_list(uintptr_t head, size_t len) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (len != sizeof(linux_robust_list_head)) {
        return ERR_EINVAL;
    }
    if (head != 0U && head >= Kernel::MM::user_addr_space_limit()) {
        return ERR_EFAULT;
    }
    proc->set_robust_list(head, len);
    return 0;
}

int64_t sys_get_robust_list(int32_t pid, uintptr_t head_ptr, uintptr_t len_ptr) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || pid < 0) {
        return ERR_EINVAL;
    }
    const Kernel::Process::Process* target =
        (pid == 0) ? proc : Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(pid));
    if (target == nullptr || target->state() == Kernel::Process::ProcessState::Unused ||
        target->state() == Kernel::Process::ProcessState::Zombie) {
        return ERR_ESRCH;
    }
    if (head_ptr == 0U || len_ptr == 0U) {
        return ERR_EFAULT;
    }
    const uint64_t head_val = target->robust_list_head();
    const uint64_t len_val = target->robust_list_len();
    if (Kernel::MM::copy_to_user(proc->address_space(), head_ptr, &head_val, sizeof(head_val)) <
            0 ||
        Kernel::MM::copy_to_user(proc->address_space(), len_ptr, &len_val, sizeof(len_val)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_rseq(uintptr_t /*rseq*/, uint32_t /*rseq_len*/, int32_t /*flags*/,
                 uint32_t /*sig*/) noexcept {
    return ERR_ENOSYS;
}

int64_t sys_signalfd4(int32_t ufd, uintptr_t user_mask, uint64_t sizemask,
                      uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (sizemask != sizeof(uint64_t)) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags = Kernel::UAPI::SFD_NONBLOCK | Kernel::UAPI::SFD_CLOEXEC;
    if ((flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    uint64_t mask = 0ULL;
    if (Kernel::MM::copy_from_user(proc->address_space(), &mask, user_mask, sizeof(mask)) < 0) {
        return ERR_EFAULT;
    }

    const uint32_t open_flags =
        ((flags & Kernel::UAPI::SFD_NONBLOCK) != 0U) ? Kernel::Core::kHandleNonBlock : 0U;
    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::SFD_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    if (ufd != -1) {
        if (ufd < 0) {
            return ERR_EBADF;
        }
        auto* const desc = proc->fds().at(static_cast<size_t>(ufd));
        if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
            return ERR_EBADF;
        }
        auto* const sfd = Kernel::IPC::SignalFd::from_handle(desc->handle());
        if (sfd == nullptr) {
            return ERR_EINVAL;
        }
        sfd->set_mask(mask);
        desc->handle()->set_status_flags(open_flags);
        desc->set_cloexec((flags & Kernel::UAPI::SFD_CLOEXEC) != 0U);
        return ufd;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    Kernel::Core::KernelHandle* sfd_handle = nullptr;
    const int32_t rc = Kernel::IPC::SignalFd::create_handle(mask, open_flags, &sfd_handle);
    if (rc != 0 || sfd_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    if (!proc->fds().install(static_cast<size_t>(fd), sfd_handle, fd_flags)) {
        sfd_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_inotify_init1(uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags = Kernel::UAPI::IN_NONBLOCK | Kernel::UAPI::IN_CLOEXEC;
    if ((flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags =
        ((flags & Kernel::UAPI::IN_NONBLOCK) != 0U) ? Kernel::Core::kHandleNonBlock : 0U;
    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::IN_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    Kernel::Core::KernelHandle* in_handle = nullptr;
    const int32_t rc = Kernel::IPC::InotifyInstance::create_handle(open_flags, &in_handle);
    if (rc != 0 || in_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    if (!proc->fds().install(static_cast<size_t>(fd), in_handle, fd_flags)) {
        in_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_inotify_add_watch(int32_t fd, uintptr_t user_pathname, uint32_t mask) noexcept {
#if !(defined(HOST_TEST) || MILO_ENABLE_VFS)
    (void)fd;
    (void)user_pathname;
    (void)mask;
    return ERR_ENOSYS;
#else
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    auto* const desc = proc->fds().at(static_cast<size_t>(fd));
    if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
        return ERR_EBADF;
    }
    auto* const inst = Kernel::IPC::InotifyInstance::from_handle(desc->handle());
    if (inst == nullptr) {
        return ERR_EINVAL;
    }

    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t path_rc = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                              raw_path, sizeof(raw_path), path_len);
    if (path_rc < 0) {
        return path_rc;
    }

    Kernel::FS::Dentry* base_dentry = nullptr;
    if (raw_path[0] != '/') {
        const int64_t dir_res = resolve_dirfd_dentry(*proc, AT_FDCWD, base_dentry);
        if (dir_res < 0) {
            return dir_res;
        }
    }

    const bool follow_symlinks = (mask & Kernel::UAPI::IN_DONT_FOLLOW) == 0U;
    Kernel::FS::Dentry* target = nullptr;
    const int32_t vfs_rc = Kernel::FS::vfs_namei(Kernel::FS::StringView(raw_path, path_len),
                                                 base_dentry, &target, follow_symlinks);
    if (base_dentry != nullptr) {
        base_dentry->release();
    }
    if (vfs_rc != Kernel::FS::kOk || target == nullptr) {
        return (vfs_rc != Kernel::FS::kOk) ? vfs_rc : ERR_ENOENT;
    }

    Kernel::FS::Inode* const inode = target->get_inode();
    if (inode == nullptr) {
        target->release();
        return ERR_ENOENT;
    }
    if ((mask & Kernel::UAPI::IN_ONLYDIR) != 0U && !inode->is_dir()) {
        target->release();
        return ERR_ENOTDIR;
    }

    inode->retain();
    target->release();

    auto release_cb = [](void* ctx) noexcept {
        if (ctx != nullptr) {
            static_cast<Kernel::FS::Inode*>(ctx)->release();
        }
    };
    return inst->add_watch(inode, inode, release_cb, mask);
#endif
}

int64_t sys_inotify_rm_watch(int32_t fd, int32_t wd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    auto* const desc = proc->fds().at(static_cast<size_t>(fd));
    if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
        return ERR_EBADF;
    }
    auto* const inst = Kernel::IPC::InotifyInstance::from_handle(desc->handle());
    if (inst == nullptr) {
        return ERR_EINVAL;
    }
    return inst->rm_watch(wd);
}

} // namespace Kernel::Syscalls
