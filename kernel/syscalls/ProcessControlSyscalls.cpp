// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/PerCpu.hpp"
#include "hal/cpu.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "time/Duration.hpp"

namespace Kernel::Syscalls {

namespace {

[[nodiscard]] uint64_t online_cpu_mask() noexcept {
    uint64_t mask = 0ULL;
    for (uint32_t cpu = 0U; cpu < Kernel::Core::MAX_CPUS; ++cpu) {
        const auto* const slot = Kernel::Core::PerCpu::by_id(cpu);
        if (slot != nullptr && slot->is_online()) {
            mask |= (1ULL << cpu);
        }
    }
    if (mask == 0ULL) {
        const uint32_t count = Kernel::Core::PerCpu::online_count();
        for (uint32_t cpu = 0U; cpu < count && cpu < 64U; ++cpu) {
            mask |= (1ULL << cpu);
        }
    }
    return (mask != 0ULL) ? mask : 1ULL;
}

[[nodiscard]] Kernel::Process::Process* resolve_sched_target(int32_t pid,
                                                             int64_t& out_err) noexcept {
    if (pid < 0) {
        out_err = ERR_EINVAL;
        return nullptr;
    }
    if (pid == 0) {
        auto* const cur = Kernel::Process::Process::current();
        out_err = (cur != nullptr) ? 0 : ERR_EINVAL;
        return cur;
    }
    auto* const target = Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(pid));
    if (target == nullptr) {
        out_err = ERR_ESRCH;
        return nullptr;
    }
    out_err = 0;
    return target;
}

[[nodiscard]] bool valid_sched_policy_and_prio(uint32_t policy, int32_t prio) noexcept {
    switch (policy) {
    case SCHED_OTHER:
    case SCHED_BATCH:
    case SCHED_IDLE:
        return prio == 0;
    case SCHED_FIFO:
    case SCHED_RR:
        return prio >= 1 && prio <= 99;
    default:
        return false;
    }
}

[[nodiscard]] uint32_t resolve_prio_match_id(const Kernel::Process::Process& proc, uint32_t which,
                                             uint32_t who) noexcept {
    if (who != 0U) {
        return who;
    }
    return (which == PRIO_PGRP) ? proc.pgid() : proc.uid();
}

} // namespace

int64_t sys_capget(uintptr_t user_hdr, uintptr_t user_datap) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_hdr == 0U) {
        return ERR_EFAULT;
    }

    linux_cap_user_header hdr{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &hdr, user_hdr, sizeof(hdr)) < 0) {
        return ERR_EFAULT;
    }
    if (hdr.version != LINUX_CAPABILITY_VERSION_1 && hdr.version != LINUX_CAPABILITY_VERSION_2 &&
        hdr.version != LINUX_CAPABILITY_VERSION_3) {
        hdr.version = LINUX_CAPABILITY_VERSION_3;
        (void)Kernel::MM::copy_to_user(proc->address_space(), user_hdr, &hdr, sizeof(hdr));
        return ERR_EINVAL;
    }
    if (hdr.pid < 0) {
        return ERR_EINVAL;
    }

    const Kernel::Process::Process* const target =
        (hdr.pid == 0) ? proc
                       : Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(hdr.pid));
    if (target == nullptr) {
        return ERR_ESRCH;
    }
    if (user_datap == 0U) {
        return 0;
    }

    linux_cap_user_data data[2]{};
    data[0].effective = target->cap_effective();
    data[0].permitted = target->cap_permitted();
    data[0].inheritable = target->cap_inheritable();
    const size_t n_entries = (hdr.version == LINUX_CAPABILITY_VERSION_1) ? 1U : 2U;
    return Kernel::MM::copy_to_user(proc->address_space(), user_datap, data,
                                    n_entries * sizeof(linux_cap_user_data));
}

int64_t sys_capset(uintptr_t user_hdr, uintptr_t user_datap) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_hdr == 0U) {
        return ERR_EFAULT;
    }

    linux_cap_user_header hdr{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &hdr, user_hdr, sizeof(hdr)) < 0) {
        return ERR_EFAULT;
    }
    if (hdr.version != LINUX_CAPABILITY_VERSION_1 && hdr.version != LINUX_CAPABILITY_VERSION_2 &&
        hdr.version != LINUX_CAPABILITY_VERSION_3) {
        hdr.version = LINUX_CAPABILITY_VERSION_3;
        (void)Kernel::MM::copy_to_user(proc->address_space(), user_hdr, &hdr, sizeof(hdr));
        return ERR_EINVAL;
    }
    if (hdr.pid != 0 && static_cast<uint32_t>(hdr.pid) != proc->pid()) {
        return ERR_EPERM;
    }
    if (user_datap == 0U) {
        return ERR_EFAULT;
    }

    linux_cap_user_data data{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &data, user_datap, sizeof(data)) < 0) {
        return ERR_EFAULT;
    }
    if ((data.effective & ~data.permitted) != 0U) {
        return ERR_EPERM;
    }
    if ((data.permitted & ~proc->cap_permitted()) != 0U && proc->euid() != 0U) {
        return ERR_EPERM;
    }

    proc->set_caps(data.effective, data.permitted, data.inheritable);
    return 0;
}

int64_t sys_waitid(uint32_t idtype, uint64_t id, uintptr_t user_infop, uint64_t options,
                   uintptr_t user_rusage) noexcept {
    auto* const parent = Kernel::Process::Process::current();
    if (parent == nullptr) {
        return ERR_EINVAL;
    }

    if (idtype != P_ALL && idtype != P_PID && idtype != P_PGID) {
        return ERR_EINVAL;
    }
    constexpr uint64_t kAllowedWaitidOpts =
        WEXITED | WSTOPPED | WCONTINUED | WNOWAIT | WAIT_WNOHANG;
    if ((options & ~kAllowedWaitidOpts) != 0ULL ||
        (options & (WEXITED | WSTOPPED | WCONTINUED)) == 0ULL) {
        return ERR_EINVAL;
    }

    auto& cpu = HAL::get_cpu();
    const bool irq_was_enabled = cpu.interrupts_enabled();

    Kernel::Process::Process* ready_child = nullptr;
    int32_t si_code_val = 0;
    int32_t si_status_val = 0;
    bool reap_child = false;

    while (true) {
        cpu.disable_interrupts();

        bool has_matching_child = false;
        for (auto* candidate = Kernel::Process::Process::list_head(); candidate != nullptr;
             candidate = candidate->next_global()) {
            if (candidate->state() == Kernel::Process::ProcessState::Unused ||
                candidate->is_thread() || candidate->ppid() != parent->tgid()) {
                continue;
            }
            if (idtype == P_PID && candidate->pid() != static_cast<uint32_t>(id)) {
                continue;
            }
            if (idtype == P_PGID && candidate->pgid() != static_cast<uint32_t>(id)) {
                continue;
            }

            has_matching_child = true;
            if ((options & WEXITED) != 0ULL &&
                candidate->state() == Kernel::Process::ProcessState::Zombie) {
                ready_child = candidate;
                const int64_t ex = candidate->exit_status();
                if (ex >= 128) {
                    si_code_val = CLD_KILLED;
                    si_status_val = static_cast<int32_t>(ex - 128);
                } else {
                    si_code_val = CLD_EXITED;
                    si_status_val = static_cast<int32_t>(static_cast<uint64_t>(ex) & 0xFFULL);
                }
                reap_child = ((options & WNOWAIT) == 0ULL);
                break;
            }
            if ((options & WSTOPPED) != 0ULL) {
                uint32_t stopped_sig = 0U;
                const bool has_stop = ((options & WNOWAIT) != 0ULL)
                                          ? candidate->is_stop_reported()
                                          : candidate->consume_stop_report(stopped_sig);
                if (has_stop) {
                    ready_child = candidate;
                    si_code_val = CLD_STOPPED;
                    si_status_val = static_cast<int32_t>(
                        ((options & WNOWAIT) != 0ULL) ? candidate->stop_signal() : stopped_sig);
                    reap_child = false;
                    break;
                }
            }
            if ((options & WCONTINUED) != 0ULL) {
                const bool has_cont = ((options & WNOWAIT) != 0ULL)
                                          ? candidate->is_continued()
                                          : candidate->consume_continued();
                if (has_cont) {
                    ready_child = candidate;
                    si_code_val = CLD_CONTINUED;
                    si_status_val = static_cast<int32_t>(Kernel::UAPI::SIG_CONT);
                    reap_child = false;
                    break;
                }
            }
        }

        if (!has_matching_child) {
            if (irq_was_enabled) {
                cpu.enable_interrupts();
            }
            return ERR_ECHILD;
        }
        if (ready_child != nullptr) {
            break;
        }
        if ((options & WAIT_WNOHANG) != 0ULL) {
            if (irq_was_enabled) {
                cpu.enable_interrupts();
            }
            if (user_infop != 0U) {
                linux_siginfo_t empty_info{};
                if (Kernel::MM::copy_to_user(parent->address_space(), user_infop, &empty_info,
                                             sizeof(empty_info)) < 0) {
                    return ERR_EFAULT;
                }
            }
            return 0;
        }
        if (parent->signals().has_unblocked_pending()) {
            if (irq_was_enabled) {
                cpu.enable_interrupts();
            }
            return ERR_EINTR;
        }
        parent->child_wait_queue().sleep();
    }

    if (irq_was_enabled) {
        cpu.enable_interrupts();
    }

    if (user_infop != 0U) {
        linux_siginfo_t info{};
        info.si_signo = static_cast<int32_t>(Kernel::UAPI::SIG_CHLD);
        info.si_code = si_code_val;
        info.si_pid = static_cast<int32_t>(ready_child->pid());
        info.si_uid = ready_child->uid();
        info.si_value = static_cast<uint64_t>(static_cast<uint32_t>(si_status_val));
        if (Kernel::MM::copy_to_user(parent->address_space(), user_infop, &info, sizeof(info)) <
            0) {
            return ERR_EFAULT;
        }
    }

    if (user_rusage != 0U) {
        linux_rusage rusage{};
        const uint64_t child_user_usec =
            static_cast<uint64_t>(ready_child->utime() + ready_child->cutime()) * 10000ULL;
        const uint64_t child_sys_usec =
            static_cast<uint64_t>(ready_child->stime() + ready_child->cstime()) * 10000ULL;
        rusage.ru_utime =
            Kernel::Time::Duration::from_microseconds(child_user_usec).to_linux_timeval();
        rusage.ru_stime =
            Kernel::Time::Duration::from_microseconds(child_sys_usec).to_linux_timeval();
        if (Kernel::MM::copy_to_user(parent->address_space(), user_rusage, &rusage,
                                     sizeof(rusage)) < 0) {
            return ERR_EFAULT;
        }
    }

    if (reap_child) {
        parent->accumulate_child_ticks(*ready_child);
        Kernel::Process::Process::destroy(*ready_child);
    }
    return 0;
}

int64_t sys_sched_setparam(int32_t pid, uintptr_t user_param) noexcept {
    int64_t err = 0;
    auto* const target = resolve_sched_target(pid, err);
    if (target == nullptr) {
        return err;
    }
    if (user_param == 0U) {
        return ERR_EINVAL;
    }
    auto* const proc = Kernel::Process::Process::current();
    linux_sched_param param{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &param, user_param, sizeof(param)) < 0) {
        return ERR_EFAULT;
    }
    if (!valid_sched_policy_and_prio(target->sched_policy(), param.sched_priority)) {
        return ERR_EINVAL;
    }
    target->set_sched_priority(param.sched_priority);
    return 0;
}

int64_t sys_sched_setscheduler(int32_t pid, uint32_t policy, uintptr_t user_param) noexcept {
    int64_t err = 0;
    auto* const target = resolve_sched_target(pid, err);
    if (target == nullptr) {
        return err;
    }
    if (user_param == 0U) {
        return ERR_EINVAL;
    }
    auto* const proc = Kernel::Process::Process::current();
    linux_sched_param param{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &param, user_param, sizeof(param)) < 0) {
        return ERR_EFAULT;
    }
    if (!valid_sched_policy_and_prio(policy, param.sched_priority)) {
        return ERR_EINVAL;
    }
    target->set_sched_policy(policy);
    target->set_sched_priority(param.sched_priority);
    return 0;
}

int64_t sys_sched_getscheduler(int32_t pid) noexcept {
    int64_t err = 0;
    const auto* const target = resolve_sched_target(pid, err);
    if (target == nullptr) {
        return err;
    }
    return static_cast<int64_t>(target->sched_policy());
}

int64_t sys_sched_getparam(int32_t pid, uintptr_t user_param) noexcept {
    int64_t err = 0;
    const auto* const target = resolve_sched_target(pid, err);
    if (target == nullptr) {
        return err;
    }
    if (user_param == 0U) {
        return ERR_EINVAL;
    }
    auto* const proc = Kernel::Process::Process::current();
    const linux_sched_param param{.sched_priority = target->sched_priority()};
    return Kernel::MM::copy_to_user(proc->address_space(), user_param, &param, sizeof(param));
}

int64_t sys_sched_setaffinity(int32_t pid, uint64_t cpusetsize, uintptr_t user_mask) noexcept {
    int64_t err = 0;
    const auto* const target = resolve_sched_target(pid, err);
    if (target == nullptr) {
        return (err == ERR_EINVAL) ? ERR_ESRCH : err;
    }
    if (cpusetsize < sizeof(uint64_t) || (cpusetsize % sizeof(uint64_t)) != 0U) {
        return ERR_EINVAL;
    }
    if (user_mask == 0U) {
        return ERR_EFAULT;
    }
    auto* const proc = Kernel::Process::Process::current();
    uint64_t mask = 0ULL;
    if (Kernel::MM::copy_from_user(proc->address_space(), &mask, user_mask, sizeof(mask)) < 0) {
        return ERR_EFAULT;
    }
    if ((mask & online_cpu_mask()) == 0ULL) {
        return ERR_EINVAL;
    }
    return 0;
}

int64_t sys_sched_getaffinity(int32_t pid, uint64_t cpusetsize, uintptr_t user_mask) noexcept {
    int64_t err = 0;
    const auto* const target = resolve_sched_target(pid, err);
    if (target == nullptr) {
        return (err == ERR_EINVAL) ? ERR_ESRCH : err;
    }
    if (cpusetsize < sizeof(uint64_t) || (cpusetsize % sizeof(uint64_t)) != 0U) {
        return ERR_EINVAL;
    }
    if (user_mask == 0U) {
        return ERR_EFAULT;
    }
    auto* const proc = Kernel::Process::Process::current();
    const uint64_t mask = online_cpu_mask();
    if (Kernel::MM::copy_to_user(proc->address_space(), user_mask, &mask, sizeof(mask)) < 0) {
        return ERR_EFAULT;
    }
    const uint64_t zero = 0ULL;
    for (size_t off = sizeof(uint64_t); off < cpusetsize; off += sizeof(uint64_t)) {
        if (Kernel::MM::copy_to_user(proc->address_space(), user_mask + off, &zero, sizeof(zero)) <
            0) {
            return ERR_EFAULT;
        }
    }
    return static_cast<int64_t>(sizeof(uint64_t));
}

int64_t sys_setpriority(uint32_t which, uint32_t who, int32_t niceval) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (which != PRIO_PROCESS && which != PRIO_PGRP && which != PRIO_USER) {
        return ERR_EINVAL;
    }
    int32_t clamped = niceval;
    if (clamped < -20) {
        clamped = -20;
    } else if (clamped > 19) {
        clamped = 19;
    }

    if (which == PRIO_PROCESS) {
        auto* const target = (who == 0U) ? proc : Kernel::Process::Process::find_by_pid(who);
        if (target == nullptr) {
            return ERR_ESRCH;
        }
        target->set_nice(clamped);
        return 0;
    }

    bool found = false;
    const uint32_t match_id = resolve_prio_match_id(*proc, which, who);
    for (auto* candidate = Kernel::Process::Process::list_head(); candidate != nullptr;
         candidate = candidate->next_global()) {
        if (candidate->state() == Kernel::Process::ProcessState::Unused) {
            continue;
        }
        const uint32_t cand_id = (which == PRIO_PGRP) ? candidate->pgid() : candidate->uid();
        if (cand_id == match_id) {
            candidate->set_nice(clamped);
            found = true;
        }
    }
    return found ? 0 : ERR_ESRCH;
}

int64_t sys_getpriority(uint32_t which, uint32_t who) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (which != PRIO_PROCESS && which != PRIO_PGRP && which != PRIO_USER) {
        return ERR_EINVAL;
    }

    if (which == PRIO_PROCESS) {
        const auto* const target = (who == 0U) ? proc : Kernel::Process::Process::find_by_pid(who);
        if (target == nullptr) {
            return ERR_ESRCH;
        }
        return static_cast<int64_t>(20 - target->nice());
    }

    bool found = false;
    int32_t best_nice = 20;
    const uint32_t match_id = resolve_prio_match_id(*proc, which, who);
    for (const auto* candidate = Kernel::Process::Process::list_head(); candidate != nullptr;
         candidate = candidate->next_global()) {
        if (candidate->state() == Kernel::Process::ProcessState::Unused) {
            continue;
        }
        const uint32_t cand_id = (which == PRIO_PGRP) ? candidate->pgid() : candidate->uid();
        if (cand_id == match_id) {
            if (!found || candidate->nice() < best_nice) {
                best_nice = candidate->nice();
            }
            found = true;
        }
    }
    return found ? static_cast<int64_t>(20 - best_nice) : ERR_ESRCH;
}

int64_t sys_setresuid(uint32_t ruid, uint32_t euid, uint32_t suid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kUnchanged = 0xFFFFFFFFU;
    const uint32_t new_r = (ruid == kUnchanged) ? proc->uid() : ruid;
    const uint32_t new_e = (euid == kUnchanged) ? proc->euid() : euid;
    const uint32_t new_s = (suid == kUnchanged) ? proc->suid() : suid;

    if (proc->euid() != 0U) {
        auto allowed = [proc](uint32_t val) noexcept {
            return val == proc->uid() || val == proc->euid() || val == proc->suid();
        };
        if (!allowed(new_r) || !allowed(new_e) || !allowed(new_s)) {
            return ERR_EPERM;
        }
    }
    proc->set_resuid(new_r, new_e, new_s);
    if (new_e != 0U) {
        proc->set_caps(0U, proc->cap_permitted(), proc->cap_inheritable());
    }
    return 0;
}

int64_t sys_getresuid(uintptr_t user_ruid, uintptr_t user_euid, uintptr_t user_suid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const uint32_t r = proc->uid();
    const uint32_t e = proc->euid();
    const uint32_t s = proc->suid();
    if (user_ruid != 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_ruid, &r, sizeof(r)) < 0) {
        return ERR_EFAULT;
    }
    if (user_euid != 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_euid, &e, sizeof(e)) < 0) {
        return ERR_EFAULT;
    }
    if (user_suid != 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_suid, &s, sizeof(s)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_setresgid(uint32_t rgid, uint32_t egid, uint32_t sgid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kUnchanged = 0xFFFFFFFFU;
    const uint32_t new_r = (rgid == kUnchanged) ? proc->gid() : rgid;
    const uint32_t new_e = (egid == kUnchanged) ? proc->egid() : egid;
    const uint32_t new_s = (sgid == kUnchanged) ? proc->sgid() : sgid;

    if (proc->euid() != 0U) {
        auto allowed = [proc](uint32_t val) noexcept {
            return val == proc->gid() || val == proc->egid() || val == proc->sgid();
        };
        if (!allowed(new_r) || !allowed(new_e) || !allowed(new_s)) {
            return ERR_EPERM;
        }
    }
    proc->set_resgid(new_r, new_e, new_s);
    return 0;
}

int64_t sys_getresgid(uintptr_t user_rgid, uintptr_t user_egid, uintptr_t user_sgid) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    const uint32_t r = proc->gid();
    const uint32_t e = proc->egid();
    const uint32_t s = proc->sgid();
    if (user_rgid != 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_rgid, &r, sizeof(r)) < 0) {
        return ERR_EFAULT;
    }
    if (user_egid != 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_egid, &e, sizeof(e)) < 0) {
        return ERR_EFAULT;
    }
    if (user_sgid != 0U &&
        Kernel::MM::copy_to_user(proc->address_space(), user_sgid, &s, sizeof(s)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_getgroups(int32_t size, uintptr_t user_list) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || size < 0) {
        return ERR_EINVAL;
    }
    const size_t ng = proc->ngroups();
    if (size == 0) {
        return static_cast<int64_t>(ng);
    }
    if (static_cast<size_t>(size) < ng) {
        return ERR_EINVAL;
    }
    if (ng > 0U) {
        if (user_list == 0U ||
            Kernel::MM::copy_to_user(proc->address_space(), user_list, proc->groups(),
                                     ng * sizeof(uint32_t)) < 0) {
            return ERR_EFAULT;
        }
    }
    return static_cast<int64_t>(ng);
}

int64_t sys_setgroups(int32_t size, uintptr_t user_list) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr || size < 0 ||
        static_cast<size_t>(size) > Kernel::Process::Process::MAX_SUPP_GROUPS) {
        return ERR_EINVAL;
    }
    if (proc->euid() != 0U) {
        return ERR_EPERM;
    }
    uint32_t buf[Kernel::Process::Process::MAX_SUPP_GROUPS]{};
    const auto count = static_cast<size_t>(size);
    if (count > 0U) {
        if (user_list == 0U || Kernel::MM::copy_from_user(proc->address_space(), buf, user_list,
                                                          count * sizeof(uint32_t)) < 0) {
            return ERR_EFAULT;
        }
    }
    proc->set_groups(buf, count);
    return 0;
}

int64_t sys_prctl(uint64_t option, uint64_t arg2, uint64_t arg3, uint64_t arg4,
                  uint64_t arg5) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    switch (option) {
    case PR_SET_NAME: {
        char buf[Kernel::Process::Process::MAX_COMM_LEN]{};
        for (size_t i = 0U; i < Kernel::Process::Process::MAX_COMM_LEN; ++i) {
            if (Kernel::MM::copy_from_user(proc->address_space(), &buf[i],
                                           static_cast<uintptr_t>(arg2) + i, 1U) < 0) {
                return ERR_EFAULT;
            }
            if (buf[i] == '\0') {
                break;
            }
        }
        proc->set_comm(buf, Kernel::Process::Process::MAX_COMM_LEN);
        return 0;
    }
    case PR_GET_NAME: {
        if (arg2 == 0U) {
            return ERR_EFAULT;
        }
        return Kernel::MM::copy_to_user(proc->address_space(), static_cast<uintptr_t>(arg2),
                                        proc->comm(), Kernel::Process::Process::MAX_COMM_LEN);
    }
    case PR_SET_PDEATHSIG:
        if (arg2 > Kernel::UAPI::MAX_SIGNALS) {
            return ERR_EINVAL;
        }
        proc->set_pdeathsig(static_cast<uint32_t>(arg2));
        return 0;
    case PR_GET_PDEATHSIG: {
        if (arg2 == 0U) {
            return ERR_EFAULT;
        }
        const auto sig = static_cast<int32_t>(proc->pdeathsig());
        return Kernel::MM::copy_to_user(proc->address_space(), static_cast<uintptr_t>(arg2), &sig,
                                        sizeof(sig));
    }
    case PR_SET_DUMPABLE:
        if (arg2 > 2ULL) {
            return ERR_EINVAL;
        }
        proc->set_dumpable(static_cast<uint32_t>(arg2));
        return 0;
    case PR_GET_DUMPABLE:
        return static_cast<int64_t>(proc->dumpable());
    case PR_SET_NO_NEW_PRIVS:
        if (arg2 != 1ULL || arg3 != 0ULL || arg4 != 0ULL || arg5 != 0ULL) {
            return ERR_EINVAL;
        }
        proc->set_no_new_privs(true);
        return 0;
    case PR_GET_NO_NEW_PRIVS:
        return proc->no_new_privs() ? 1 : 0;
    case 7ULL: // PR_GET_KEEPCAPS
        return 0;
    case 8ULL: // PR_SET_KEEPCAPS
        if (arg2 > 1ULL) {
            return ERR_EINVAL;
        }
        return 0;
    case 23ULL: // PR_CAPBSET_READ
        return (arg2 <= 63ULL) ? 1 : ERR_EINVAL;
    case 24ULL: // PR_CAPBSET_DROP
        return (arg2 <= 63ULL) ? 0 : ERR_EINVAL;
    case 47ULL:             // PR_CAP_AMBIENT
        if (arg2 == 4ULL) { // PR_CAP_AMBIENT_CLEAR_ALL
            return 0;
        }
        return ERR_EINVAL;
    default:
        return ERR_EINVAL;
    }
}

namespace {

int64_t process_vm_transfer(int32_t pid, uintptr_t user_lvec, uint64_t liovcnt, uintptr_t user_rvec,
                            uint64_t riovcnt, uint64_t flags, bool is_write) noexcept {
    auto* const caller = Kernel::Process::Process::current();
    if (caller == nullptr) {
        return ERR_EINVAL;
    }
    if (flags != 0ULL || liovcnt > Kernel::UAPI::UIO_MAXIOV || riovcnt > Kernel::UAPI::UIO_MAXIOV) {
        return ERR_EINVAL;
    }
    if (pid <= 0) {
        return ERR_ESRCH;
    }

    auto* const target = Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(pid));
    if (target == nullptr || target->state() == Kernel::Process::ProcessState::Unused ||
        target->state() == Kernel::Process::ProcessState::Zombie) {
        return ERR_ESRCH;
    }
    if (caller->euid() != 0U && caller->euid() != target->uid() && caller->uid() != target->uid()) {
        return ERR_EPERM;
    }
    if (liovcnt == 0ULL || riovcnt == 0ULL) {
        return 0;
    }
    if (user_lvec == 0U || user_rvec == 0U) {
        return ERR_EFAULT;
    }

    uint64_t l_idx = 0ULL;
    uint64_t r_idx = 0ULL;
    size_t l_off = 0U;
    size_t r_off = 0U;
    linux_iovec l_cur{};
    linux_iovec r_cur{};
    bool have_l = false;
    bool have_r = false;

    uint8_t kbuf[1024]{};
    size_t total_bytes = 0U;

    while (l_idx < liovcnt && r_idx < riovcnt) {
        if (!have_l) {
            if (Kernel::MM::copy_from_user(caller->address_space(), &l_cur,
                                           user_lvec + (l_idx * sizeof(linux_iovec)),
                                           sizeof(l_cur)) < 0) {
                return (total_bytes > 0U) ? static_cast<int64_t>(total_bytes) : ERR_EFAULT;
            }
            l_off = 0U;
            have_l = true;
            if (l_cur.iov_len == 0ULL) {
                ++l_idx;
                have_l = false;
                continue;
            }
        }
        if (!have_r) {
            if (Kernel::MM::copy_from_user(caller->address_space(), &r_cur,
                                           user_rvec + (r_idx * sizeof(linux_iovec)),
                                           sizeof(r_cur)) < 0) {
                return (total_bytes > 0U) ? static_cast<int64_t>(total_bytes) : ERR_EFAULT;
            }
            r_off = 0U;
            have_r = true;
            if (r_cur.iov_len == 0ULL) {
                ++r_idx;
                have_r = false;
                continue;
            }
        }

        const size_t l_rem = static_cast<size_t>(l_cur.iov_len) - l_off;
        const size_t r_rem = static_cast<size_t>(r_cur.iov_len) - r_off;
        size_t chunk = (l_rem < r_rem) ? l_rem : r_rem;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }

        const uintptr_t l_addr = static_cast<uintptr_t>(l_cur.iov_base) + l_off;
        const uintptr_t r_addr = static_cast<uintptr_t>(r_cur.iov_base) + r_off;

        if (is_write) {
            if (Kernel::MM::copy_from_user(caller->address_space(), kbuf, l_addr, chunk) < 0 ||
                Kernel::MM::copy_to_user(target->address_space(), r_addr, kbuf, chunk) < 0) {
                return (total_bytes > 0U) ? static_cast<int64_t>(total_bytes) : ERR_EFAULT;
            }
        } else {
            if (Kernel::MM::copy_from_user(target->address_space(), kbuf, r_addr, chunk) < 0 ||
                Kernel::MM::copy_to_user(caller->address_space(), l_addr, kbuf, chunk) < 0) {
                return (total_bytes > 0U) ? static_cast<int64_t>(total_bytes) : ERR_EFAULT;
            }
        }

        total_bytes += chunk;
        l_off += chunk;
        r_off += chunk;
        if (l_off >= static_cast<size_t>(l_cur.iov_len)) {
            ++l_idx;
            have_l = false;
        }
        if (r_off >= static_cast<size_t>(r_cur.iov_len)) {
            ++r_idx;
            have_r = false;
        }
    }

    return static_cast<int64_t>(total_bytes);
}

} // namespace

int64_t sys_process_vm_readv(int32_t pid, uintptr_t user_lvec, uint64_t liovcnt,
                             uintptr_t user_rvec, uint64_t riovcnt, uint64_t flags) noexcept {
    return process_vm_transfer(pid, user_lvec, liovcnt, user_rvec, riovcnt, flags, false);
}

int64_t sys_process_vm_writev(int32_t pid, uintptr_t user_lvec, uint64_t liovcnt,
                              uintptr_t user_rvec, uint64_t riovcnt, uint64_t flags) noexcept {
    return process_vm_transfer(pid, user_lvec, liovcnt, user_rvec, riovcnt, flags, true);
}

int64_t sys_ptrace(uint64_t request, int32_t pid, uintptr_t addr, uintptr_t data) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    if (request == PTRACE_TRACEME) {
        if (proc->ppid() == 0U || proc->is_traced()) {
            return ERR_EPERM;
        }
        proc->set_ptracer_pid(proc->ppid());
        return 0;
    }

    if (pid <= 0) {
        return ERR_ESRCH;
    }
    auto* const target = Kernel::Process::Process::find_by_pid(static_cast<uint32_t>(pid));
    if (target == nullptr || target == proc ||
        target->state() == Kernel::Process::ProcessState::Unused ||
        target->state() == Kernel::Process::ProcessState::Zombie) {
        return ERR_ESRCH;
    }

    if (request == PTRACE_ATTACH) {
        if (target->is_traced()) {
            return ERR_EPERM;
        }
        if (proc->euid() != 0U && proc->euid() != target->uid() && proc->uid() != target->uid()) {
            return ERR_EPERM;
        }
        target->set_ptracer_pid(proc->pid());
        Kernel::Process::send_signal(*target, Kernel::Process::SIG_STOP);
        return 0;
    }

    if (target->ptracer_pid() != proc->pid()) {
        return ERR_ESRCH;
    }

    auto& cpu = HAL::get_cpu();
    switch (request) {
    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA: {
        if (addr == 0U || data == 0U) {
            return ERR_EFAULT;
        }
        uint64_t word = 0ULL;
        if (Kernel::MM::copy_from_user(target->address_space(), &word, addr, sizeof(word)) < 0) {
            return ERR_EIO;
        }
        if (Kernel::MM::copy_to_user(proc->address_space(), data, &word, sizeof(word)) < 0) {
            return ERR_EFAULT;
        }
        return 0;
    }
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA: {
        if (addr == 0U) {
            return ERR_EFAULT;
        }
        const uint64_t word = static_cast<uint64_t>(data);
        if (Kernel::MM::copy_to_user(target->address_space(), addr, &word, sizeof(word)) < 0) {
            return ERR_EIO;
        }
        return 0;
    }
    case PTRACE_GETREGSET: {
        if (addr != NT_PRSTATUS) {
            return ERR_EINVAL;
        }
        if (data == 0U) {
            return ERR_EFAULT;
        }
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &iov, data, sizeof(iov)) < 0) {
            return ERR_EFAULT;
        }
        if (iov.iov_len < sizeof(linux_user_pt_regs)) {
            return ERR_EINVAL;
        }
        linux_user_pt_regs regs{};
        const auto& tctx = target->context();
        for (size_t i = 0U; i < 31U; ++i) {
            regs.regs[i] = cpu.get_reg(tctx, i);
        }
        regs.sp = cpu.get_user_stack_pointer(tctx);
        regs.pc = cpu.get_user_pc(tctx);
        regs.pstate = cpu.get_user_pstate(tctx);
        if (Kernel::MM::copy_to_user(proc->address_space(), static_cast<uintptr_t>(iov.iov_base),
                                     &regs, sizeof(regs)) < 0) {
            return ERR_EFAULT;
        }
        iov.iov_len = sizeof(regs);
        if (Kernel::MM::copy_to_user(proc->address_space(), data, &iov, sizeof(iov)) < 0) {
            return ERR_EFAULT;
        }
        return 0;
    }
    case PTRACE_SETREGSET: {
        if (addr != NT_PRSTATUS) {
            return ERR_EINVAL;
        }
        if (data == 0U) {
            return ERR_EFAULT;
        }
        linux_iovec iov{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &iov, data, sizeof(iov)) < 0) {
            return ERR_EFAULT;
        }
        if (iov.iov_len < sizeof(linux_user_pt_regs)) {
            return ERR_EINVAL;
        }
        linux_user_pt_regs regs{};
        if (Kernel::MM::copy_from_user(proc->address_space(), &regs,
                                       static_cast<uintptr_t>(iov.iov_base), sizeof(regs)) < 0) {
            return ERR_EFAULT;
        }
        auto& tctx = target->context();
        for (size_t i = 0U; i < 31U; ++i) {
            cpu.set_reg(tctx, i, regs.regs[i]);
        }
        cpu.set_user_stack_pointer(tctx, regs.sp);
        cpu.set_user_pc(tctx, regs.pc);
        cpu.set_user_pstate(tctx, cpu.sanitize_user_pstate(regs.pstate));
        return 0;
    }
    case PTRACE_CONT:
        cpu.set_single_step(target->context(), false);
        if (data != 0U && data <= Kernel::UAPI::MAX_SIGNALS) {
            Kernel::Process::send_signal(*target, static_cast<uint32_t>(data));
        }
        if (target->state() == Kernel::Process::ProcessState::Stopped) {
            target->mark_continued();
            Kernel::Scheduler::enqueue(target);
        }
        return 0;
    case PTRACE_SINGLESTEP:
        cpu.set_single_step(target->context(), true);
        if (target->state() == Kernel::Process::ProcessState::Stopped) {
            target->mark_continued();
            Kernel::Scheduler::enqueue(target);
        }
        return 0;
    case PTRACE_DETACH:
        cpu.set_single_step(target->context(), false);
        target->set_ptracer_pid(0U);
        if (target->state() == Kernel::Process::ProcessState::Stopped) {
            target->mark_continued();
            Kernel::Scheduler::enqueue(target);
        }
        return 0;
    case PTRACE_KILL:
        Kernel::Process::send_signal(*target, Kernel::Process::SIG_KILL);
        return 0;
    default:
        return ERR_EIO;
    }
}

} // namespace Kernel::Syscalls
