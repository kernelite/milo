// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "time/Duration.hpp"
#include "uapi/event.hpp"
#include "uapi/time.hpp"

namespace Kernel::Syscalls {

namespace {

[[nodiscard]] constexpr bool is_valid_posix_clock(uint64_t clk_id) noexcept {
    return clk_id == CLOCK_REALTIME || clk_id == CLOCK_MONOTONIC ||
           clk_id == CLOCK_PROCESS_CPUTIME_ID || clk_id == CLOCK_THREAD_CPUTIME_ID ||
           clk_id == CLOCK_BOOTTIME;
}

[[nodiscard]] constexpr bool is_valid_sleep_clock(uint64_t clk_id) noexcept {
    return clk_id == CLOCK_REALTIME || clk_id == CLOCK_MONOTONIC || clk_id == CLOCK_BOOTTIME;
}

[[nodiscard]] constexpr bool timeval_valid(const linux_timeval& tv) noexcept {
    return tv.tv_sec >= 0 && tv.tv_usec >= 0 && tv.tv_usec < 1000000;
}

[[nodiscard]] uint64_t timeval_to_ns(const linux_timeval& tv) noexcept {
    return (static_cast<uint64_t>(tv.tv_sec) * 1000000000ULL) +
           (static_cast<uint64_t>(tv.tv_usec) * 1000ULL);
}

[[nodiscard]] linux_timeval ns_to_timeval(uint64_t ns) noexcept {
    return Kernel::Time::Duration::from_nanoseconds(ns).to_linux_timeval();
}

} // namespace

int64_t sys_getitimer(int32_t which, uintptr_t user_curr_value) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (which != ITIMER_REAL && which != ITIMER_VIRTUAL && which != ITIMER_PROF) {
        return ERR_EINVAL;
    }
    if (user_curr_value == 0U) {
        return ERR_EFAULT;
    }

    const uint64_t now_ns = monotonic_now().nanoseconds();
    proc->tick_timers(now_ns);

    linux_itimerval out{};
    if (which == ITIMER_REAL) {
        const uint64_t dl = proc->itimer_real_deadline_ns();
        const uint64_t rem_ns = (dl > now_ns) ? (dl - now_ns) : 0ULL;
        out.it_value = ns_to_timeval(rem_ns);
        out.it_interval = ns_to_timeval(proc->itimer_real_interval_ns());
    }
    return Kernel::MM::copy_to_user(proc->address_space(), user_curr_value, &out, sizeof(out));
}

int64_t sys_setitimer(int32_t which, uintptr_t user_new_value, uintptr_t user_old_value) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (which != ITIMER_REAL && which != ITIMER_VIRTUAL && which != ITIMER_PROF) {
        return ERR_EINVAL;
    }
    if (user_new_value == 0U) {
        return ERR_EFAULT;
    }

    linux_itimerval new_val{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &new_val, user_new_value,
                                   sizeof(new_val)) < 0) {
        return ERR_EFAULT;
    }
    if (!timeval_valid(new_val.it_value) || !timeval_valid(new_val.it_interval)) {
        return ERR_EINVAL;
    }

    const uint64_t now_ns = monotonic_now().nanoseconds();
    proc->tick_timers(now_ns);

    if (user_old_value != 0U) {
        linux_itimerval old_val{};
        if (which == ITIMER_REAL) {
            const uint64_t dl = proc->itimer_real_deadline_ns();
            const uint64_t rem_ns = (dl > now_ns) ? (dl - now_ns) : 0ULL;
            old_val.it_value = ns_to_timeval(rem_ns);
            old_val.it_interval = ns_to_timeval(proc->itimer_real_interval_ns());
        }
        if (Kernel::MM::copy_to_user(proc->address_space(), user_old_value, &old_val,
                                     sizeof(old_val)) < 0) {
            return ERR_EFAULT;
        }
    }

    if (which == ITIMER_REAL) {
        const uint64_t val_ns = timeval_to_ns(new_val.it_value);
        if (val_ns == 0ULL) {
            proc->set_itimer_real(0ULL, 0ULL);
        } else {
            const uint64_t int_ns = timeval_to_ns(new_val.it_interval);
            proc->set_itimer_real(now_ns + val_ns, int_ns);
        }
    }
    return 0;
}

int64_t sys_timer_create(uint64_t clockid, uintptr_t user_sevp, uintptr_t user_timerid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (!is_valid_posix_clock(clockid)) {
        return ERR_EINVAL;
    }
    if (user_timerid == 0U) {
        return ERR_EFAULT;
    }

    int32_t notify = SIGEV_SIGNAL;
    uint32_t signo = Kernel::Process::SIG_ALRM;
    uint64_t sigev_val = 0ULL;

    if (user_sevp != 0U) {
        linux_sigevent sevp{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &sevp, user_sevp, sizeof(sevp)) < 0) {
            return ERR_EFAULT;
        }
        if (sevp.sigev_notify != SIGEV_SIGNAL && sevp.sigev_notify != SIGEV_NONE &&
            sevp.sigev_notify != SIGEV_THREAD_ID) {
            return ERR_EINVAL;
        }
        notify = (sevp.sigev_notify == SIGEV_NONE) ? SIGEV_NONE : SIGEV_SIGNAL;
        if (notify == SIGEV_SIGNAL) {
            if (sevp.sigev_signo <= 0 ||
                static_cast<uint32_t>(sevp.sigev_signo) > Kernel::UAPI::MAX_SIGNALS) {
                return ERR_EINVAL;
            }
            signo = static_cast<uint32_t>(sevp.sigev_signo);
        } else {
            signo = 0U;
        }
        sigev_val = sevp.sigev_value;
    }

    const int32_t id =
        proc->alloc_posix_timer(static_cast<uint32_t>(clockid), notify, signo, sigev_val);
    if (id < 0) {
        return ERR_EAGAIN;
    }
    if (Kernel::MM::copy_to_user(proc->address_space(), user_timerid, &id, sizeof(id)) < 0) {
        (void)proc->free_posix_timer(id);
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_timer_gettime(int32_t timerid, uintptr_t user_curr_value) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_curr_value == 0U) {
        return ERR_EFAULT;
    }

    const uint64_t now_ns = monotonic_now().nanoseconds();
    proc->tick_timers(now_ns);

    const auto* const slot = proc->posix_timer_at(timerid);
    if (slot == nullptr) {
        return ERR_EINVAL;
    }

    const uint64_t rem_ns = (slot->deadline_ns > now_ns) ? (slot->deadline_ns - now_ns) : 0ULL;
    const linux_itimerspec out{
        .it_interval =
            Kernel::Time::Duration::from_nanoseconds(slot->interval_ns).to_linux_timespec(),
        .it_value = Kernel::Time::Duration::from_nanoseconds(rem_ns).to_linux_timespec(),
    };
    return Kernel::MM::copy_to_user(proc->address_space(), user_curr_value, &out, sizeof(out));
}

int64_t sys_timer_getoverrun(int32_t timerid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const uint64_t now_ns = monotonic_now().nanoseconds();
    proc->tick_timers(now_ns);

    const auto* const slot = proc->posix_timer_at(timerid);
    if (slot == nullptr) {
        return ERR_EINVAL;
    }
    return slot->overrun;
}

int64_t sys_timer_settime(int32_t timerid, uint32_t flags, uintptr_t user_new_value,
                          uintptr_t user_old_value) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~TIMER_ABSTIME) != 0U) {
        return ERR_EINVAL;
    }
    auto* const slot = proc->posix_timer_at(timerid);
    if (slot == nullptr) {
        return ERR_EINVAL;
    }
    if (user_new_value == 0U) {
        return ERR_EFAULT;
    }

    linux_itimerspec new_spec{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &new_spec, user_new_value,
                                   sizeof(new_spec)) < 0) {
        return ERR_EFAULT;
    }
    Kernel::Time::Duration val_dur{};
    Kernel::Time::Duration int_dur{};
    if (!Kernel::Time::Duration::from_linux_timespec(new_spec.it_value, val_dur) ||
        !Kernel::Time::Duration::from_linux_timespec(new_spec.it_interval, int_dur)) {
        return ERR_EINVAL;
    }

    const uint64_t now_ns = monotonic_now().nanoseconds();
    proc->tick_timers(now_ns);

    if (user_old_value != 0U) {
        const uint64_t rem_ns = (slot->deadline_ns > now_ns) ? (slot->deadline_ns - now_ns) : 0ULL;
        const linux_itimerspec old_spec{
            .it_interval =
                Kernel::Time::Duration::from_nanoseconds(slot->interval_ns).to_linux_timespec(),
            .it_value = Kernel::Time::Duration::from_nanoseconds(rem_ns).to_linux_timespec(),
        };
        if (Kernel::MM::copy_to_user(proc->address_space(), user_old_value, &old_spec,
                                     sizeof(old_spec)) < 0) {
            return ERR_EFAULT;
        }
    }

    slot->overrun = 0;
    if (val_dur.nanoseconds() == 0ULL) {
        slot->deadline_ns = 0ULL;
        slot->interval_ns = 0ULL;
    } else {
        slot->interval_ns = int_dur.nanoseconds();
        slot->deadline_ns = ((flags & TIMER_ABSTIME) != 0U) ? val_dur.nanoseconds()
                                                            : (now_ns + val_dur.nanoseconds());
        proc->tick_timers(now_ns);
    }
    return 0;
}

int64_t sys_timer_delete(int32_t timerid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    return proc->free_posix_timer(timerid) ? 0 : ERR_EINVAL;
}

int64_t sys_clock_getres(uint64_t clk_id, uintptr_t user_res) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (!is_valid_posix_clock(clk_id)) {
        return ERR_EINVAL;
    }
    if (user_res == 0U) {
        return 0;
    }

    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    uint64_t res_ns = Kernel::Time::Duration::from_ticks(1ULL, freq).nanoseconds();
    if (res_ns == 0ULL) {
        res_ns = 1ULL;
    }
    const linux_timespec res_spec =
        Kernel::Time::Duration::from_nanoseconds(res_ns).to_linux_timespec();
    return Kernel::MM::copy_to_user(proc->address_space(), user_res, &res_spec, sizeof(res_spec));
}

int64_t sys_clock_nanosleep(uint64_t clk_id, uint32_t flags, uintptr_t user_req,
                            uintptr_t user_rem) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (!is_valid_sleep_clock(clk_id) || (flags & ~TIMER_ABSTIME) != 0U) {
        return ERR_EINVAL;
    }
    if (user_req == 0U) {
        return ERR_EFAULT;
    }

    linux_timespec raw_req{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &raw_req, user_req, sizeof(raw_req)) <
        0) {
        return ERR_EFAULT;
    }
    Kernel::Time::Duration req_dur{};
    if (!Kernel::Time::Duration::from_linux_timespec(raw_req, req_dur)) {
        return ERR_EINVAL;
    }

    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t req_ticks = req_dur.to_timer_ticks(freq);
    const uint64_t target_ticks = ((flags & TIMER_ABSTIME) != 0U)
                                      ? req_ticks
                                      : (HAL::Platform::timer_counter_ticks() + req_ticks);
    const uint64_t deadline_ns =
        (freq > 0ULL) ? Kernel::Time::Duration::from_ticks(target_ticks, freq).nanoseconds() : 0ULL;

    while (true) {
        const uint64_t now_ticks = HAL::Platform::timer_counter_ticks();
        if (now_ticks >= target_ticks) {
            break;
        }
        if (proc->signals().has_unblocked_pending()) {
            if ((flags & TIMER_ABSTIME) == 0U && user_rem != 0U && freq > 0ULL) {
                const uint64_t rem_ticks = target_ticks - now_ticks;
                const linux_timespec rem =
                    Kernel::Time::Duration::from_ticks(rem_ticks, freq).to_linux_timespec();
                if (Kernel::MM::copy_to_user(proc->address_space(), user_rem, &rem, sizeof(rem)) <
                    0) {
                    return ERR_EFAULT;
                }
            }
            return ERR_EINTR;
        }
        Kernel::Scheduler::sleep_until_ns(deadline_ns);
    }
    return 0;
}

} // namespace Kernel::Syscalls
