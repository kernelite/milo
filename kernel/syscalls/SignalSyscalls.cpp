// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/cpu.hpp"
#include "syscalls/SyscallInternal.hpp"

namespace Kernel::Syscalls {

int64_t sys_rt_sigaction(uint64_t sig, uintptr_t user_act, uintptr_t user_oldact,
                         uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (sigsetsize != sizeof(uint64_t) || sig == 0U || sig > Kernel::Process::MAX_SIGNALS) {
        return ERR_EINVAL;
    }

    const auto sig_num = static_cast<uint32_t>(sig);
    if (user_oldact != 0U) {
        const auto& cur = proc->signals().action(sig_num);
        const linux_sigaction out{
            .sa_handler = cur.handler,
            .sa_flags = cur.flags,
            .sa_restorer = cur.restorer,
            .sa_mask = cur.mask,
        };
        if (Kernel::MM::copy_to_user(proc->address_space(), user_oldact, &out, sizeof(out)) < 0) {
            return ERR_EFAULT;
        }
    }

    if (user_act != 0U) {
        linux_sigaction dest{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &dest, user_act, sizeof(dest)) < 0) {
            return ERR_EFAULT;
        }
        const Kernel::Process::SigAction act{
            .handler = dest.sa_handler,
            .flags = dest.sa_flags,
            .restorer = dest.sa_restorer,
            .mask = dest.sa_mask,
        };
        if (!proc->signals().set_action(sig_num, act)) {
            return ERR_EINVAL;
        }
    }

    return 0;
}

int64_t sys_rt_sigprocmask(uint64_t how, uintptr_t user_set, uintptr_t user_oldset,
                           uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || sigsetsize != sizeof(uint64_t)) {
        return ERR_EINVAL;
    }

    if (user_oldset != 0U) {
        const uint64_t old_mask = proc->signals().blocked();
        if (Kernel::MM::copy_to_user(proc->address_space(), user_oldset, &old_mask,
                                     sizeof(old_mask)) < 0) {
            return ERR_EFAULT;
        }
    }

    if (user_set != 0U) {
        uint64_t set_val = 0ULL;
        if (Kernel::MM::copy_from_user(proc->address_space(), &set_val, user_set, sizeof(set_val)) <
            0) {
            return ERR_EFAULT;
        }

        if (how == SIG_BLOCK) {
            proc->signals().block(set_val);
        } else if (how == SIG_UNBLOCK) {
            proc->signals().unblock(set_val);
        } else if (how == SIG_SETMASK) {
            proc->signals().set_blocked(set_val);
        } else {
            return ERR_EINVAL;
        }
    }

    return 0;
}

int64_t sys_rt_sigreturn(HAL::CpuContext& ctx) noexcept {
    return Kernel::Process::restore_signal_frame(ctx);
}

int64_t sys_kill(int32_t pid, uint64_t sig) noexcept {
    auto* const caller = Kernel::Process::Process::current();
    if (caller == nullptr) {
        return ERR_EINVAL;
    }
    if (sig > Kernel::Process::MAX_SIGNALS) {
        return ERR_EINVAL;
    }

    bool delivered_any = false;
    if (pid > 0) {
        auto* const target = Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(pid));
        if (target == nullptr || target->state() == Kernel::Process::ProcessState::Zombie) {
            return ERR_ESRCH;
        }
        if (sig > 0U) {
            Kernel::Process::send_signal(*target, static_cast<uint32_t>(sig));
        }
        return 0;
    }

    const uint32_t target_pgid = (pid == 0) ? caller->pgid() : static_cast<uint32_t>(-pid);
    for (auto* proc = Kernel::Process::Process::list_head(); proc != nullptr;
         proc = proc->next_global()) {
        if (proc->state() == Kernel::Process::ProcessState::Unused ||
            proc->state() == Kernel::Process::ProcessState::Zombie) {
            continue;
        }
        if (pid == -1) {
            if (proc->pid() > 1U && proc != caller) {
                if (sig > 0U) {
                    Kernel::Process::send_signal(*proc, static_cast<uint32_t>(sig));
                }
                delivered_any = true;
            }
        } else if (proc->pgid() == target_pgid) {
            if (sig > 0U) {
                Kernel::Process::send_signal(*proc, static_cast<uint32_t>(sig));
            }
            delivered_any = true;
        }
    }

    return delivered_any ? 0 : ERR_ESRCH;
}

int64_t sys_sigaltstack(HAL::CpuContext& ctx, uintptr_t user_ss, uintptr_t user_old_ss) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    auto& sigs = proc->signals();
    const uintptr_t cur_sp = HAL::get_cpu().get_user_stack_pointer(ctx);
    const linux_stack_t old_ss{
        .ss_sp = sigs.altstack_sp(),
        .ss_flags = static_cast<int32_t>(sigs.altstack_flags_for_sp(cur_sp)),
        .pad = 0,
        .ss_size = sigs.altstack_size(),
    };

    if (user_ss != 0U) {
        linux_stack_t new_ss{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &new_ss, user_ss, sizeof(new_ss)) <
            0) {
            return ERR_EFAULT;
        }
        if (sigs.on_altstack(cur_sp)) {
            return ERR_EPERM;
        }
        const uint32_t raw_flags = static_cast<uint32_t>(new_ss.ss_flags);
        if ((raw_flags & ~(SS_DISABLE | SS_ONSTACK)) != 0U) {
            return ERR_EINVAL;
        }
        if ((raw_flags & SS_DISABLE) != 0U) {
            sigs.set_altstack(0U, 0U, SS_DISABLE);
        } else {
            if (new_ss.ss_size < MINSIGSTKSZ) {
                return ERR_ENOMEM;
            }
            if (new_ss.ss_sp == 0U || new_ss.ss_sp >= Kernel::MM::user_addr_space_limit() ||
                new_ss.ss_size > Kernel::MM::user_addr_space_limit() - new_ss.ss_sp) {
                return ERR_EFAULT;
            }
            sigs.set_altstack(static_cast<uintptr_t>(new_ss.ss_sp),
                              static_cast<size_t>(new_ss.ss_size), 0U);
        }
    }

    if (user_old_ss != 0U) {
        if (Kernel::MM::copy_to_user(proc->address_space(), user_old_ss, &old_ss, sizeof(old_ss)) <
            0) {
            return ERR_EFAULT;
        }
    }

    return 0;
}

int64_t sys_rt_sigsuspend(uintptr_t user_mask, uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || sigsetsize != sizeof(uint64_t)) {
        return ERR_EINVAL;
    }

    uint64_t temp_mask = 0ULL;
    if (Kernel::MM::copy_from_user(proc->address_space(), &temp_mask, user_mask,
                                   sizeof(temp_mask)) < 0) {
        return ERR_EFAULT;
    }

    const uint64_t saved_mask = proc->signals().swap_temp_mask(temp_mask);
    while (!Kernel::Process::has_unblocked_pending_signal(*proc)) {
        wait_for_event_or_tick();
    }
    proc->signals().preserve_saved_mask_for_eintr(saved_mask);
    return ERR_EINTR;
}

int64_t sys_rt_sigpending(uintptr_t user_set, uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || sigsetsize != sizeof(uint64_t)) {
        return ERR_EINVAL;
    }

    const uint64_t pending_blocked = proc->signals().pending() & proc->signals().blocked();
    return Kernel::MM::copy_to_user(proc->address_space(), user_set, &pending_blocked,
                                    sizeof(pending_blocked));
}

int64_t sys_rt_sigtimedwait(uintptr_t user_uthese, uintptr_t user_uinfo, uintptr_t user_uts,
                            uint64_t sigsetsize) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || sigsetsize != sizeof(uint64_t)) {
        return ERR_EINVAL;
    }

    uint64_t wait_mask = 0ULL;
    if (Kernel::MM::copy_from_user(proc->address_space(), &wait_mask, user_uthese,
                                   sizeof(wait_mask)) < 0) {
        return ERR_EFAULT;
    }
    wait_mask &= ~Kernel::Process::SignalTable::UNMASKABLE_MASK;

    bool has_timeout = false;
    uint64_t deadline_ns = 0ULL;
    if (user_uts != 0U) {
        linux_timespec ts{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &ts, user_uts, sizeof(ts)) < 0) {
            return ERR_EFAULT;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
            return ERR_EINVAL;
        }
        has_timeout = true;
        deadline_ns = monotonic_now_ns() + (static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL) +
                      static_cast<uint64_t>(ts.tv_nsec);
    }

    while (true) {
        uint32_t got_sig = 0U;
        linux_siginfo_t got_info{};
        if (proc->signals().dequeue_matching(wait_mask, got_sig, got_info)) {
            if (user_uinfo != 0U) {
                if (Kernel::MM::copy_to_user(proc->address_space(), user_uinfo, &got_info,
                                             sizeof(got_info)) < 0) {
                    return ERR_EFAULT;
                }
            }
            return static_cast<int64_t>(got_sig);
        }

        if (has_timeout && monotonic_now_ns() >= deadline_ns) {
            return ERR_EAGAIN;
        }
        if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
            return ERR_EINTR;
        }
        wait_for_event_or_tick();
    }
}

int64_t sys_rt_sigqueueinfo(int32_t tgid, uint64_t sig, uintptr_t user_uinfo) noexcept {
    auto* const caller = Kernel::Process::Process::current();
    if (caller == nullptr || sig > Kernel::Process::MAX_SIGNALS) {
        return ERR_EINVAL;
    }
    if (tgid <= 0) {
        return ERR_ESRCH;
    }

    auto* const target = Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(tgid));
    if (target == nullptr || target->state() == Kernel::Process::ProcessState::Unused ||
        target->state() == Kernel::Process::ProcessState::Zombie) {
        return ERR_ESRCH;
    }

    linux_siginfo_t info{};
    if (Kernel::MM::copy_from_user(caller->address_space(), &info, user_uinfo, sizeof(info)) < 0) {
        return ERR_EFAULT;
    }

    if (target->tgid() != caller->tgid() && (info.si_code >= 0 || info.si_code == SI_TKILL)) {
        return ERR_EPERM;
    }

    if (sig > 0U) {
        info.si_signo = static_cast<int32_t>(sig);
        Kernel::Process::send_signal_info(*target, static_cast<uint32_t>(sig), info);
    }
    return 0;
}

} // namespace Kernel::Syscalls
