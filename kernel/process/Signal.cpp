// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "process/Signal.hpp"

#include "hal/cpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "sync/SpinLock.hpp"
#include "uapi/signal.hpp"

namespace Kernel::Process {

namespace {

bool is_stop_signal(uint32_t sig) noexcept {
    return sig == SIG_STOP || sig == SIG_TSTP || sig == SIG_TTIN || sig == SIG_TTOU;
}

} // namespace

void SignalTable::pend(uint32_t sig) noexcept {
    if (is_valid_signal(sig)) {
        m_pending |= sig_bit(sig);
    }
}

void SignalTable::pend_info(uint32_t sig, const linux_siginfo_t& info) noexcept {
    if (is_valid_signal(sig)) {
        m_pending_info[sig - 1U] = info;
        m_has_pending_info[sig - 1U] = true;
        m_pending |= sig_bit(sig);
    }
}

void SignalTable::clear_stop_signals() noexcept {
    m_pending &= ~STOP_SIGNALS_MASK;
}

bool SignalTable::dequeue_next(uint32_t& out_sig) noexcept {
    linux_siginfo_t unused_info{};
    return dequeue_next_info(out_sig, unused_info);
}

bool SignalTable::dequeue_next_info(uint32_t& out_sig, linux_siginfo_t& out_info) noexcept {
    out_sig = 0U;
    out_info = linux_siginfo_t{};
    if (m_pending == 0ULL) {
        return false;
    }

    const uint64_t deliverable = m_pending & (~m_blocked | UNMASKABLE_MASK);
    if (deliverable == 0ULL) {
        return false;
    }

    for (uint32_t sig_num = 1U; sig_num <= MAX_SIGNALS; ++sig_num) {
        if ((deliverable & sig_bit(sig_num)) != 0ULL) {
            m_pending &= ~sig_bit(sig_num);
            if (m_has_pending_info[sig_num - 1U]) {
                out_info = m_pending_info[sig_num - 1U];
                m_has_pending_info[sig_num - 1U] = false;
            } else {
                out_info.si_signo = static_cast<int32_t>(sig_num);
                out_info.si_code = Kernel::UAPI::SI_USER;
            }
            out_sig = sig_num;
            return true;
        }
    }
    return false;
}

bool SignalTable::dequeue_matching(uint64_t mask, uint32_t& out_sig,
                                   linux_siginfo_t& out_info) noexcept {
    out_sig = 0U;
    out_info = linux_siginfo_t{};
    const uint64_t matching = m_pending & mask;
    if (matching == 0ULL) {
        return false;
    }
    for (uint32_t sig_num = 1U; sig_num <= MAX_SIGNALS; ++sig_num) {
        if ((matching & sig_bit(sig_num)) != 0ULL) {
            m_pending &= ~sig_bit(sig_num);
            if (m_has_pending_info[sig_num - 1U]) {
                out_info = m_pending_info[sig_num - 1U];
                m_has_pending_info[sig_num - 1U] = false;
            } else {
                out_info.si_signo = static_cast<int32_t>(sig_num);
                out_info.si_code = Kernel::UAPI::SI_USER;
            }
            out_sig = sig_num;
            return true;
        }
    }
    return false;
}

bool SignalTable::has_unblocked_pending() const noexcept {
    const uint64_t deliverable = m_pending & (~m_blocked | UNMASKABLE_MASK);
    if (deliverable == 0ULL) {
        return false;
    }

    for (uint32_t sig = 1U; sig <= MAX_SIGNALS; ++sig) {
        if ((deliverable & sig_bit(sig)) == 0ULL) {
            continue;
        }
        if (sig == SIG_KILL || sig == SIG_STOP) {
            return true;
        }
        const uint64_t handler = m_actions[sig - 1U].handler;
        if (handler == KERNEL_SIG_IGN) {
            continue;
        }
        if (handler == KERNEL_SIG_DFL && (sig == SIG_CHLD || sig == SIG_CONT)) {
            continue;
        }
        return true;
    }
    return false;
}

bool SignalTable::is_deliverable_for_wakeup(uint32_t sig) const noexcept {
    if (!is_valid_signal(sig)) {
        return false;
    }
    const bool is_unmaskable = (sig == SIG_KILL || sig == SIG_STOP);
    if (is_unmaskable) {
        return true;
    }
    const bool is_blocked = (m_blocked & sig_bit(sig)) != 0ULL;
    const uint64_t handler = m_actions[sig - 1U].handler;
    const bool is_ignored = (handler == KERNEL_SIG_IGN) ||
                            (handler == KERNEL_SIG_DFL && (sig == SIG_CHLD || sig == SIG_CONT));
    return !is_blocked && !is_ignored;
}

void SignalTable::block(uint64_t mask) noexcept {
    m_blocked |= (mask & ~UNMASKABLE_MASK);
}

void SignalTable::unblock(uint64_t mask) noexcept {
    m_blocked &= ~(mask & ~UNMASKABLE_MASK);
}

void SignalTable::set_blocked(uint64_t mask) noexcept {
    m_blocked = mask & ~UNMASKABLE_MASK;
}

uint64_t SignalTable::swap_temp_mask(uint64_t temp_mask) noexcept {
    const uint64_t prev_mask = m_blocked;
    m_blocked = temp_mask & ~UNMASKABLE_MASK;
    return prev_mask;
}

void SignalTable::restore_saved_mask_if_any() noexcept {
    if (m_has_saved_mask) {
        m_blocked = m_saved_mask & ~UNMASKABLE_MASK;
        m_has_saved_mask = false;
    }
}

void SignalTable::preserve_saved_mask_for_eintr(uint64_t saved) noexcept {
    m_saved_mask = saved & ~UNMASKABLE_MASK;
    m_has_saved_mask = true;
}

uint64_t SignalTable::consume_saved_or_blocked_mask() noexcept {
    const uint64_t mask = m_has_saved_mask ? m_saved_mask : m_blocked;
    m_has_saved_mask = false;
    return mask;
}

const SigAction& SignalTable::action(uint32_t sig) const noexcept {
    static constexpr SigAction kDefaultAction{};
    if (!is_valid_signal(sig)) {
        return kDefaultAction;
    }
    return m_actions[sig - 1U];
}

bool SignalTable::set_action(uint32_t sig, const SigAction& act) noexcept {
    if (!is_valid_signal(sig) || sig == SIG_KILL || sig == SIG_STOP) {
        return false;
    }
    m_actions[sig - 1U] = act;
    return true;
}

void SignalTable::reset_caught_for_exec() noexcept {
    for (auto& act : m_actions) {
        if (act.handler != KERNEL_SIG_IGN) {
            act = SigAction{};
        }
    }
    m_altstack_sp = 0U;
    m_altstack_size = 0U;
    m_altstack_flags = Kernel::UAPI::SS_DISABLE;
}

void SignalTable::clone_from(const SignalTable& src) noexcept {
    m_pending = 0ULL;
    m_blocked = src.m_blocked & ~UNMASKABLE_MASK;
    m_saved_mask = 0ULL;
    m_has_saved_mask = false;
    m_altstack_sp = src.m_altstack_sp;
    m_altstack_size = src.m_altstack_size;
    m_altstack_flags = src.m_altstack_flags;
    for (size_t idx = 0U; idx < MAX_SIGNALS; ++idx) {
        m_actions[idx] = src.m_actions[idx];
        m_has_pending_info[idx] = false;
    }
}

constinit Sync::IrqSpinLock g_signal_lock{};

void send_signal(Process& target, uint32_t sig) noexcept {
    linux_siginfo_t info{};
    info.si_signo = static_cast<int32_t>(sig);
    info.si_code = Kernel::UAPI::SI_USER;
    send_signal_info(target, sig, info);
}

void send_signal_info(Process& target, uint32_t sig, const linux_siginfo_t& info) noexcept {
    if (sig == 0U || sig > MAX_SIGNALS || target.state() == ProcessState::Unused ||
        target.state() == ProcessState::Zombie) {
        return;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_signal_lock);

    if (sig == SIG_CONT) {
        target.signals().clear_stop_signals();
        if (target.state() == ProcessState::Stopped) {
            target.mark_continued();
            Scheduler::enqueue(&target);
            if (target.ppid() != 0U) {
                auto* const parent = Process::find_by_pid(target.ppid());
                if (parent != nullptr) {
                    parent->child_wait_queue().wake_all();
                }
            }
        }
    }

    target.signals().pend_info(sig, info);

    if (target.state() == ProcessState::Blocked &&
        target.signals().is_deliverable_for_wakeup(sig)) {
        if (target.active_wait_queue() != nullptr) {
            target.active_wait_queue()->remove(&target);
        }
        Scheduler::enqueue(&target);
    }
}

void signal_process_group(uint32_t pgid, uint32_t sig) noexcept {
    if (pgid == 0U || sig == 0U || sig > MAX_SIGNALS) {
        return;
    }
    for (Process* proc = Process::list_head(); proc != nullptr; proc = proc->next_global()) {
        if (proc->state() != ProcessState::Unused && proc->state() != ProcessState::Zombie &&
            proc->pgid() == pgid) {
            send_signal(*proc, sig);
        }
    }
}

bool has_unblocked_pending_signal(const Process& proc) noexcept {
    return proc.signals().has_unblocked_pending();
}

void deliver_pending_signals(HAL::CpuContext& ctx) noexcept {
    auto* const proc = Process::current();
    if (proc == nullptr) {
        return;
    }

    uint32_t sig = 0U;
    linux_siginfo_t pending_info{};
    if (!proc->signals().dequeue_next_info(sig, pending_info)) {
        proc->signals().restore_saved_mask_if_any();
        return;
    }

    if (sig == SIG_KILL) {
        exit_current_process(128 + static_cast<int64_t>(sig));
    }

    const SigAction act = proc->signals().action(sig);
    if (act.handler == KERNEL_SIG_IGN) {
        proc->signals().restore_saved_mask_if_any();
        return;
    }

    if (act.handler == KERNEL_SIG_DFL) {
        if (sig == SIG_CHLD || sig == SIG_CONT) {
            proc->signals().restore_saved_mask_if_any();
            return;
        }
        if (is_stop_signal(sig)) {
            proc->signals().restore_saved_mask_if_any();
            HAL::get_cpu().disable_interrupts();
            proc->mark_stopped(sig);
            if (proc->ppid() != 0U) {
                auto* const parent = Process::find_by_pid(proc->ppid());
                if (parent != nullptr) {
                    send_signal(*parent, SIG_CHLD);
                    parent->child_wait_queue().wake_all();
                }
            }
            Scheduler::schedule();
            return;
        }
        // Default termination action
        exit_current_process(128 + static_cast<int64_t>(sig));
    }

    // Custom EL0 signal handler: build linux_rt_sigframe on user stack
    if (act.handler >= MM::user_addr_space_limit()) {
        exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
    }

    auto& cpu = HAL::get_cpu();
    const uintptr_t old_sp = cpu.get_user_stack_pointer(ctx);
    uintptr_t sig_sp_top = old_sp;
    if ((act.flags & Kernel::UAPI::SA_ONSTACK) != 0ULL &&
        proc->signals().altstack_flags_for_sp(old_sp) == 0U) {
        sig_sp_top = proc->signals().altstack_sp() + proc->signals().altstack_size();
    }
    if (sig_sp_top <= sizeof(linux_rt_sigframe) + 64U) {
        exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
    }

    const uintptr_t frame_vaddr = (sig_sp_top - sizeof(linux_rt_sigframe)) & ~0xFULL;
    linux_rt_sigframe frame{};
    frame.magic = Kernel::UAPI::RT_SIGFRAME_MAGIC;
    frame.info = pending_info;
    frame.info.si_signo = static_cast<int32_t>(sig);
    frame.uc.uc_flags = 0ULL;
    frame.uc.uc_link = 0ULL;
    frame.uc.uc_stack = linux_stack_t{
        .ss_sp = proc->signals().altstack_sp(),
        .ss_flags = static_cast<int32_t>(proc->signals().altstack_flags_for_sp(old_sp)),
        .pad = 0,
        .ss_size = proc->signals().altstack_size(),
    };
    frame.uc.uc_sigmask = proc->signals().consume_saved_or_blocked_mask();

    for (size_t i = 0U; i < 31U; ++i) {
        frame.uc.uc_mcontext.regs[i] = cpu.get_reg(ctx, i);
    }
    frame.uc.uc_mcontext.sp = old_sp;
    frame.uc.uc_mcontext.pc = cpu.get_user_pc(ctx);
    frame.uc.uc_mcontext.pstate = cpu.get_user_pstate(ctx);

    uint64_t fpcr_val = 0ULL;
    uint64_t fpsr_val = 0ULL;
    frame.uc.uc_mcontext.fpsimd.magic = Kernel::UAPI::AARCH64_FPSIMD_MAGIC;
    frame.uc.uc_mcontext.fpsimd.size = sizeof(linux_fpsimd_context);
    cpu.save_fp_state(ctx, fpcr_val, fpsr_val, frame.uc.uc_mcontext.fpsimd.vregs);
    frame.uc.uc_mcontext.fpsimd.fpcr = static_cast<uint32_t>(fpcr_val);
    frame.uc.uc_mcontext.fpsimd.fpsr = static_cast<uint32_t>(fpsr_val);

    frame.tpidr_el0 = cpu.get_user_tls_pointer(ctx);
    cpu.write_sigreturn_trampoline(frame.trampoline,
                                   sizeof(frame.trampoline) / sizeof(frame.trampoline[0]));

    if (MM::copy_to_user(proc->address_space(), frame_vaddr, &frame, sizeof(frame)) < 0) {
        exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
    }

    // Ensure a W^X-compliant R+X sigreturn trampoline page when SA_RESTORER is not provided
    uintptr_t restorer_lr = 0U;
    if ((act.flags & SA_FLAG_RESTORER) != 0ULL && act.restorer != 0ULL) {
        restorer_lr = static_cast<uintptr_t>(act.restorer);
    } else {
        const auto platform = HAL::get_platform_info();
        const uintptr_t tramp_page_vaddr = platform.user_stack_top;
        uintptr_t existing_paddr = 0U;
        HAL::PageFlags existing_flags = HAL::PageFlags::None;
        if (!proc->address_space().query_user_page(tramp_page_vaddr, existing_paddr,
                                                   existing_flags)) {
            const uintptr_t tramp_frame = MM::alloc_frame();
            if (tramp_frame == 0U) {
                exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
            }
            auto* const tramp_kva = reinterpret_cast<uint8_t*>(MM::phys_to_virt(tramp_frame));
            for (size_t idx = 0U; idx < platform.page_size; ++idx) {
                tramp_kva[idx] = 0U;
            }
            cpu.write_sigreturn_trampoline(reinterpret_cast<uint32_t*>(tramp_kva),
                                           platform.page_size / sizeof(uint32_t));
            cpu.flush_dcache_range(reinterpret_cast<uintptr_t>(tramp_kva), platform.page_size);
            if (!proc->address_space().map_user_page(tramp_page_vaddr, tramp_frame,
                                                     HAL::PageFlags::User | HAL::PageFlags::Read |
                                                         HAL::PageFlags::Execute)) {
                MM::free_frame(tramp_frame);
                exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
            }
            cpu.invalidate_icache();
        }
        restorer_lr = tramp_page_vaddr;
    }

    const uint64_t block_self =
        ((act.flags & Kernel::UAPI::SA_NODEFER) != 0ULL) ? 0ULL : (1ULL << (sig - 1U));
    proc->signals().block(act.mask | block_self);
    if ((act.flags & Kernel::UAPI::SA_RESETHAND) != 0ULL) {
        (void)proc->signals().set_action(sig, SigAction{});
    }

    cpu.set_user_stack_pointer(ctx, frame_vaddr);
    cpu.set_user_pc(ctx, static_cast<uintptr_t>(act.handler));
    cpu.set_reg(ctx, 0U, sig);
    cpu.set_reg(ctx, 1U,
                ((act.flags & Kernel::UAPI::SA_SIGINFO) != 0ULL)
                    ? (frame_vaddr + offsetof(linux_rt_sigframe, info))
                    : 0ULL);
    cpu.set_reg(ctx, 2U, frame_vaddr + offsetof(linux_rt_sigframe, uc));
    cpu.set_reg(ctx, 30U, restorer_lr);
}

int64_t restore_signal_frame(HAL::CpuContext& ctx) noexcept {
    auto* const proc = Process::current();
    if (proc == nullptr) {
        return -1;
    }

    auto& cpu = HAL::get_cpu();
    const uintptr_t frame_vaddr = cpu.get_user_stack_pointer(ctx);
    if ((frame_vaddr & 0xFULL) != 0U) {
        exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
    }
    linux_rt_sigframe frame{};
    if (MM::copy_from_user(proc->address_space(), &frame, frame_vaddr, sizeof(frame)) < 0) {
        exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
    }

    if (frame.magic != Kernel::UAPI::RT_SIGFRAME_MAGIC ||
        frame.uc.uc_mcontext.pc >= MM::user_addr_space_limit()) {
        exit_current_process(128 + static_cast<int64_t>(SIG_KILL));
    }

    proc->signals().set_blocked(frame.uc.uc_sigmask);

    for (size_t i = 0U; i < 31U; ++i) {
        cpu.set_reg(ctx, i, frame.uc.uc_mcontext.regs[i]);
    }
    cpu.set_user_stack_pointer(ctx, static_cast<uintptr_t>(frame.uc.uc_mcontext.sp));
    cpu.set_user_pc(ctx, static_cast<uintptr_t>(frame.uc.uc_mcontext.pc));
    cpu.set_user_pstate(ctx, cpu.sanitize_user_pstate(frame.uc.uc_mcontext.pstate));
    if (frame.uc.uc_mcontext.fpsimd.magic == Kernel::UAPI::AARCH64_FPSIMD_MAGIC &&
        frame.uc.uc_mcontext.fpsimd.size == sizeof(linux_fpsimd_context)) {
        cpu.restore_fp_state(ctx, frame.uc.uc_mcontext.fpsimd.fpcr,
                             frame.uc.uc_mcontext.fpsimd.fpsr, frame.uc.uc_mcontext.fpsimd.vregs);
    }
    cpu.set_user_tls_pointer(ctx, static_cast<uintptr_t>(frame.tpidr_el0));

    return static_cast<int64_t>(frame.uc.uc_mcontext.regs[0]);
}

} // namespace Kernel::Process
