// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "process/scheduler.hpp"

#include "core/log.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "ipc/EventLoop.hpp"
#include "mm/AddressSpace.hpp"
#if !defined(MILO_ENABLE_AF_UNIX) || MILO_ENABLE_AF_UNIX
#include "net/InetSocket.hpp"
#endif
#include "process/Process.hpp"
#include "sync/IrqGuard.hpp"
#include "time/Duration.hpp"

namespace {

constinit Kernel::Scheduler::Runqueue g_runqueue{};
constinit Kernel::Process::WaitQueue g_timer_wq{};
constinit Kernel::Process::WaitQueue g_poll_wq{};
HAL::KernelContext g_idle_kctx{};
uint64_t g_timer_ticks = 0ULL;
bool g_in_schedule = false;

[[noreturn]] void scheduler_atomic_panic(const char* msg) noexcept {
    size_t len = 0U;
    while (msg[len] != '\0') {
        len++;
    }
    HAL::get_console().write(msg, len);
    while (true) {
        HAL::get_cpu().halt();
    }
}

bool has_any_active_process() noexcept {
    for (const Kernel::Process::Process* proc = Kernel::Process::Process::list_head();
         proc != nullptr; proc = proc->next_global()) {
        const auto st = proc->state();
        if (st == Kernel::Process::ProcessState::Ready ||
            st == Kernel::Process::ProcessState::Running ||
            st == Kernel::Process::ProcessState::Blocked) {
            return true;
        }
    }
    return false;
}

} // namespace

namespace Kernel::Scheduler {

void Runqueue::enqueue(Process::Process* proc) noexcept {
    if (proc == nullptr || proc->is_on_runqueue()) {
        return;
    }

    proc->set_rq_links(m_tail, nullptr);
    if (m_tail != nullptr) {
        m_tail->set_rq_links(m_tail->rq_prev(), proc);
    } else {
        m_head = proc;
    }
    m_tail = proc;
    proc->set_on_runqueue(true);
    m_count++;
}

Process::Process* Runqueue::dequeue() noexcept {
    if (m_head == nullptr) {
        return nullptr;
    }

    Process::Process* const proc = m_head;
    m_head = proc->rq_next();
    if (m_head != nullptr) {
        m_head->set_rq_links(nullptr, m_head->rq_next());
    } else {
        m_tail = nullptr;
    }

    proc->clear_rq_links();
    m_count--;
    return proc;
}

void Runqueue::remove(Process::Process* proc) noexcept {
    if (proc == nullptr || !proc->is_on_runqueue()) {
        return;
    }

    Process::Process* const prev_proc = proc->rq_prev();
    Process::Process* const next_proc = proc->rq_next();

    if (prev_proc != nullptr) {
        prev_proc->set_rq_links(prev_proc->rq_prev(), next_proc);
    } else {
        m_head = next_proc;
    }

    if (next_proc != nullptr) {
        next_proc->set_rq_links(prev_proc, next_proc->rq_next());
    } else {
        m_tail = prev_proc;
    }

    proc->clear_rq_links();
    m_count--;
}

void init() noexcept {
    const Sync::IrqGuard irq_guard;
    g_runqueue = Runqueue{};
    g_timer_wq = Process::WaitQueue{};
    g_poll_wq = Process::WaitQueue{};
    g_timer_ticks = 0ULL;
    g_in_schedule = false;
}

void enqueue(Process::Process* proc) noexcept {
    if (proc == nullptr) {
        return;
    }

    const Sync::IrqGuard irq_guard;
    if (proc->state() != Process::ProcessState::Zombie &&
        proc->state() != Process::ProcessState::Unused) {
        if (proc->active_wait_queue() != nullptr) {
            proc->active_wait_queue()->remove(proc);
        }
        proc->set_state(Process::ProcessState::Ready);
        if (proc->timeslice() == 0U) {
            proc->reset_timeslice(DEFAULT_TIMESLICE_TICKS);
        }
        g_runqueue.enqueue(proc);
    }
}

void remove(Process::Process* proc) noexcept {
    if (proc == nullptr) {
        return;
    }

    const Sync::IrqGuard irq_guard;
    g_runqueue.remove(proc);
}

void yield() noexcept {
    const Sync::IrqGuard irq_guard;
    schedule();
}

void sleep_until_ns(uint64_t deadline_ns) noexcept {
    const Sync::IrqGuard irq_guard;
    auto* const current = Process::Process::current();
    if (current == nullptr) {
        return;
    }
    current->set_sleep_deadline_ns(deadline_ns);
    g_timer_wq.sleep();
    current->set_sleep_deadline_ns(0ULL);
}

void sleep_for_poll(const void* poll_ep) noexcept {
    const Sync::IrqGuard irq_guard;
    auto* const current = Process::Process::current();
    if (current == nullptr) {
        return;
    }
    current->set_poll_wait_ep(poll_ep);
    g_poll_wq.sleep();
    current->set_poll_wait_ep(nullptr);
}

void wake_poll_waiters() noexcept {
    g_poll_wq.wake_all();
}

void wake_poll_waiters_for(const void* poll_key) noexcept {
    if (poll_key == nullptr) {
        g_poll_wq.wake_all();
        return;
    }
    g_poll_wq.wake_if(
        [](const Process::Process& proc, uint64_t key_bits) noexcept -> bool {
            const auto* const ep = static_cast<const IPC::EpollInstance*>(proc.poll_wait_ep());
            if (ep == nullptr) {
                return true;
            }
            return ep->watches_poll_key(reinterpret_cast<const void*>(key_bits));
        },
        reinterpret_cast<uint64_t>(poll_key));
}

void wake_expired_timer_waiters(uint64_t now_ns) noexcept {
    g_timer_wq.wake_if(
        [](const Process::Process& proc, uint64_t cur_ns) noexcept -> bool {
            return proc.sleep_deadline_ns() <= cur_ns;
        },
        now_ns);
}

void park_timer_waiter(Process::Process* proc, uint64_t deadline_ns) noexcept {
    if (proc == nullptr) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    g_runqueue.remove(proc);
    proc->set_sleep_deadline_ns(deadline_ns);
    g_timer_wq.park(proc);
}

void park_poll_waiter(Process::Process* proc) noexcept {
    if (proc == nullptr) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    g_runqueue.remove(proc);
    g_poll_wq.park(proc);
}

bool has_ready_processes() noexcept {
    const Sync::IrqGuard irq_guard;
    return !g_runqueue.empty();
}

bool is_in_atomic_context() noexcept {
    return g_in_schedule || !HAL::get_cpu().interrupts_enabled();
}

void schedule() noexcept {
    auto& cpu = HAL::get_cpu();

    // Debug assertion: schedule() must execute strictly inside an IRQ-disabled atomic boundary
    if (cpu.interrupts_enabled()) {
        scheduler_atomic_panic("\r\n[PANIC] Scheduler::schedule() entered with IRQs enabled!\r\n");
    }
    if (g_in_schedule) {
        scheduler_atomic_panic("\r\n[PANIC] Recursive Scheduler::schedule() re-entry!\r\n");
    }

    g_in_schedule = true;

    Process::Process* const prev = Process::Process::current();
    if (prev != nullptr && prev->state() == Process::ProcessState::Running) {
        if (g_runqueue.empty()) {
            prev->reset_timeslice(DEFAULT_TIMESLICE_TICKS);
            g_in_schedule = false;
            return;
        }
        prev->set_state(Process::ProcessState::Ready);
        g_runqueue.enqueue(prev);
    }

    Process::Process* next = g_runqueue.dequeue();
    while (next != nullptr && next->state() != Process::ProcessState::Ready) {
        next = g_runqueue.dequeue();
    }

    if (next == nullptr) {
        Process::Process::set_current(nullptr);
        g_in_schedule = false;
        if (prev != nullptr) {
            HAL::KernelContext* const prev_kctx =
                (prev->state() == Process::ProcessState::Zombie) ? nullptr : &prev->kctx();
            cpu.switch_kernel_context(prev_kctx, &g_idle_kctx);
        }
        return;
    }

    if (!next->is_kctx_initialized()) {
        next->prepare_kstack();
    }

    next->set_state(Process::ProcessState::Running);
    if (next->timeslice() == 0U) {
        next->reset_timeslice(DEFAULT_TIMESLICE_TICKS);
    }
    Process::Process::set_current(next);

    if (next->address_space().is_valid()) {
        next->address_space().activate();
    }

    g_in_schedule = false;

    if (prev == next) {
        return;
    }

    HAL::KernelContext* prev_kctx = nullptr;
    if (prev == nullptr) {
        prev_kctx = &g_idle_kctx;
    } else if (prev->state() != Process::ProcessState::Zombie) {
        prev_kctx = &prev->kctx();
    }

    cpu.switch_kernel_context(prev_kctx, &next->kctx());
}

void on_timer_tick(bool from_user) noexcept {
    const Sync::IrqGuard irq_guard;
    g_timer_ticks++;

    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    if (freq > 0ULL) {
        const uint64_t now_ns =
            Time::Duration::from_ticks(HAL::Platform::timer_counter_ticks(), freq).nanoseconds();
        wake_expired_timer_waiters(now_ns);
        Process::Process::process_timers_on_tick(now_ns);
#if !defined(MILO_ENABLE_AF_UNIX) || MILO_ENABLE_AF_UNIX
        Net::InetSocket::tick_timers(now_ns);
#endif
    }
    g_poll_wq.wake_all();

    auto* const current = Process::Process::current();
    if (current != nullptr && current->state() == Process::ProcessState::Running) {
        current->record_cpu_tick(from_user);

        if (current->tick_timeslice()) {
            current->reset_timeslice(DEFAULT_TIMESLICE_TICKS);
            schedule();
        }
    }
}

uint64_t timer_ticks() noexcept {
    return g_timer_ticks;
}

void run_until_idle() noexcept {
    auto& cpu = HAL::get_cpu();
    const Sync::IrqGuard irq_guard;

    while (has_any_active_process()) {
        if (!g_runqueue.empty()) {
            schedule();
        } else {
            if (!g_runqueue.empty()) {
                continue;
            }
            cpu.enable_interrupts();
            cpu.halt();
            cpu.disable_interrupts();
        }
    }
    Kernel::Log::trace("sched", "run_until_idle done ticks={}", g_timer_ticks);
}

void run_until_quiescent() noexcept {
    const Sync::IrqGuard irq_guard;
    while (!g_runqueue.empty()) {
        schedule();
    }
    Kernel::Log::trace("sched", "run_until_quiescent done ticks={}", g_timer_ticks);
}

HAL::KernelContext* idle_context() noexcept {
    return &g_idle_kctx;
}

} // namespace Kernel::Scheduler