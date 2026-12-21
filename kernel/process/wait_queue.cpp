// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "process/wait_queue.hpp"

#include "hal/cpu.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"
#include "sync/SpinLock.hpp"

namespace Kernel::Process {

void WaitQueue::enqueue(Process* proc) noexcept {
    if (proc == nullptr || proc->active_wait_queue() != nullptr) {
        return;
    }

    proc->set_wq_links(m_tail, nullptr);
    if (m_tail != nullptr) {
        m_tail->set_wq_links(m_tail->wq_prev(), proc);
    } else {
        m_head = proc;
    }
    m_tail = proc;
    proc->set_active_wait_queue(this);
    m_count++;
}

Process* WaitQueue::dequeue() noexcept {
    if (m_head == nullptr) {
        return nullptr;
    }

    Process* const proc = m_head;
    m_head = proc->wq_next();
    if (m_head != nullptr) {
        m_head->set_wq_links(nullptr, m_head->wq_next());
    } else {
        m_tail = nullptr;
    }

    proc->clear_wq_links();
    m_count--;
    return proc;
}

void WaitQueue::remove(Process* proc) noexcept {
    if (proc == nullptr || proc->active_wait_queue() != this) {
        return;
    }

    Process* const prev_proc = proc->wq_prev();
    Process* const next_proc = proc->wq_next();

    if (prev_proc != nullptr) {
        prev_proc->set_wq_links(prev_proc->wq_prev(), next_proc);
    } else {
        m_head = next_proc;
    }

    if (next_proc != nullptr) {
        next_proc->set_wq_links(prev_proc, next_proc->wq_next());
    } else {
        m_tail = prev_proc;
    }

    proc->clear_wq_links();
    m_count--;
}

void WaitQueue::sleep() noexcept {
    sleep_if(nullptr, nullptr);
}

void WaitQueue::sleep_if(bool (*should_sleep)(void* ctx) noexcept, void* ctx) noexcept {
    const Sync::IrqGuard irq_guard;
    bool should_schedule = false;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        if (should_sleep != nullptr && !should_sleep(ctx)) {
            return;
        }
        auto* const current = Process::current();
        if (current != nullptr) {
            enqueue(current);
            current->set_state(ProcessState::Blocked);
            should_schedule = true;
        }
    }
    if (should_schedule) {
        Scheduler::schedule();
    }
}

void WaitQueue::park(Process* proc) noexcept {
    const Sync::IrqSpinLockGuard guard(m_lock);
    if (proc != nullptr) {
        enqueue(proc);
        proc->set_state(ProcessState::Blocked);
    }
}

void WaitQueue::wake_one() noexcept {
    Process* proc = nullptr;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        proc = dequeue();
    }
    if (proc != nullptr) {
        Scheduler::enqueue(proc);
    }
}

void WaitQueue::wake_all() noexcept {
    while (true) {
        Process* proc = nullptr;
        {
            const Sync::IrqSpinLockGuard guard(m_lock);
            proc = dequeue();
        }
        if (proc == nullptr) {
            break;
        }
        Scheduler::enqueue(proc);
    }
}

void WaitQueue::wake_if(bool (*predicate)(const Process&, uint64_t) noexcept,
                        uint64_t ctx) noexcept {
    if (predicate == nullptr) {
        return;
    }
    Process* to_wake[32]{};
    size_t wake_count = 0U;
    {
        const Sync::IrqSpinLockGuard guard(m_lock);
        Process* proc = m_head;
        while (proc != nullptr) {
            Process* const next = proc->wq_next();
            if (predicate(*proc, ctx)) {
                remove(proc);
                if (wake_count < 32U) {
                    to_wake[wake_count++] = proc;
                } else {
                    Scheduler::enqueue(proc);
                }
            }
            proc = next;
        }
    }
    for (size_t i = 0U; i < wake_count; ++i) {
        Scheduler::enqueue(to_wake[i]);
    }
}

} // namespace Kernel::Process
