// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "process/Process.hpp"

#include "core/PerCpu.hpp"
#include "core/log.hpp"
#if defined(HOST_TEST) || MILO_ENABLE_VFS
#include "fs/Dentry.hpp"
#endif
#include "hal/cpu.hpp"
#include "ipc/DeviceGrant.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "ipc/ShmRegion.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/scheduler.hpp"
#include "sync/Futex.hpp"
#include "sync/SpinLock.hpp"
#include "syscalls/SyscallRouter.hpp"

#include <new>

namespace {

constexpr const char* kProcTag = "proc";
constinit Kernel::Sync::IrqSpinLock g_process_lock{};

Kernel::Process::Process* g_process_list_head = nullptr;
Kernel::Process::Process* g_process_list_tail = nullptr;
uint32_t g_next_pid = 1U;
uint32_t g_foreground_pgid = 1U;
Kernel::Process::StdioInitFn g_default_stdio_initializer = nullptr;

// Lightweight circular cache preserving tick telemetry after wait4() reaps & deletes a PCB
constexpr size_t REAPED_TICKS_CACHE_SIZE = 16U;
struct ReapedTickRecord {
    uint32_t pid{0U};
    uint64_t ticks{0ULL};
};
ReapedTickRecord g_reaped_ticks_cache[REAPED_TICKS_CACHE_SIZE]{};
size_t g_reaped_ticks_cursor = 0U;

void record_reaped_ticks(uint32_t pid, uint64_t ticks) noexcept {
    if (pid == 0U) {
        return;
    }
    for (size_t i = 0U; i < REAPED_TICKS_CACHE_SIZE; ++i) {
        if (g_reaped_ticks_cache[i].pid == pid) {
            g_reaped_ticks_cache[i].ticks = ticks;
            return;
        }
    }
    g_reaped_ticks_cache[g_reaped_ticks_cursor] = ReapedTickRecord{.pid = pid, .ticks = ticks};
    g_reaped_ticks_cursor = (g_reaped_ticks_cursor + 1U) % REAPED_TICKS_CACHE_SIZE;
}

void copy_bounded_str(char* dst, const char* src, size_t cap) noexcept {
    if (dst == nullptr || cap == 0U) {
        return;
    }
    size_t idx = 0U;
    if (src != nullptr) {
        for (; idx + 1U < cap && src[idx] != '\0'; ++idx) {
            dst[idx] = src[idx];
        }
    }
    dst[idx] = '\0';
}

bool is_current_on_any_cpu(const Kernel::Process::Process* proc) noexcept {
    if (proc == nullptr) {
        return false;
    }
    for (uint32_t cpu = 0U; cpu < Kernel::Core::MAX_CPUS; ++cpu) {
        const auto* const slot = Kernel::Core::PerCpu::by_id(cpu);
        if (slot != nullptr && slot->current_process() == proc) {
            return true;
        }
    }
    return false;
}

bool has_any_non_zombie_process() noexcept {
    for (const Kernel::Process::Process* proc = Kernel::Process::Process::list_head();
         proc != nullptr; proc = proc->next_global()) {
        const auto st = proc->state();
        if (st == Kernel::Process::ProcessState::Ready ||
            st == Kernel::Process::ProcessState::Running ||
            st == Kernel::Process::ProcessState::Blocked ||
            st == Kernel::Process::ProcessState::Stopped) {
            return true;
        }
    }
    return false;
}

} // namespace

namespace Kernel::Process {

bool Process::setsid() noexcept {
    if (m_pgid == m_pid) {
        return false;
    }
    m_sid = m_pid;
    m_pgid = m_pid;
    return true;
}

uint32_t Process::set_umask(uint32_t new_mask) noexcept {
    const uint32_t old_mask = m_umask;
    m_umask = new_mask & 0777U;
    return old_mask;
}

void Process::mark_stopped(uint32_t sig) noexcept {
    m_state = ProcessState::Stopped;
    m_stop_signal = sig;
    m_stop_reported = false;
}

bool Process::consume_stop_report(uint32_t& out_sig) noexcept {
    if (m_state != ProcessState::Stopped || m_stop_reported) {
        return false;
    }
    out_sig = m_stop_signal;
    m_stop_reported = true;
    return true;
}

void Process::mark_continued() noexcept {
    m_stop_signal = 0U;
    m_stop_reported = false;
    m_continued = true;
}

bool Process::consume_continued() noexcept {
    if (!m_continued) {
        return false;
    }
    m_continued = false;
    return true;
}

bool Process::tick_timeslice() noexcept {
    if (m_timeslice > 0U) {
        m_timeslice--;
    }
    return m_timeslice == 0U;
}

void Process::record_cpu_tick(bool from_user) noexcept {
    if (from_user) {
        m_utime++;
    } else {
        m_stime++;
    }
}

void Process::accumulate_child_ticks(const Process& child) noexcept {
    m_cutime += child.m_utime + child.m_cutime;
    m_cstime += child.m_stime + child.m_cstime;
}

// NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
void Process::attach_elf(Loader::LoadedElf&& loaded) noexcept {
    m_shared->address_space = static_cast<MM::AddressSpace&&>(loaded.address_space);
    m_entry_point = loaded.entry_point;
    if (loaded.max_vaddr != 0U) {
        m_shared->brk_start = loaded.max_vaddr;
        m_shared->brk_current = loaded.max_vaddr;
    }
    if (m_shared->mmap_next_vaddr == 0U) {
        m_shared->mmap_next_vaddr = HAL::get_platform_info().user_mmap_base;
    }
}

void Process::set_cwd(const char* path) noexcept {
    copy_bounded_str(m_cwd, path, sizeof(m_cwd));
}

void Process::set_exe_path(const char* path) noexcept {
    copy_bounded_str(m_exe_path, path, sizeof(m_exe_path));
}

void Process::set_root_dentry(Kernel::FS::Dentry* dentry) noexcept {
#if defined(HOST_TEST) || MILO_ENABLE_VFS
    if (m_root_dentry == dentry) {
        return;
    }
    if (dentry != nullptr) {
        dentry->retain();
    }
    if (m_root_dentry != nullptr) {
        m_root_dentry->release();
    }
    m_root_dentry = dentry;
#else
    (void)dentry;
#endif
}

void Process::prepare_kstack() noexcept {
    if (m_kstack_top == 0U) {
        return;
    }
    HAL::get_cpu().init_user_kstack(m_kctx, m_kstack_top, m_context);
    m_kctx_initialized = true;
}

int64_t Process::execute() noexcept {
    if (m_shared == nullptr || !m_shared->address_space.is_valid()) {
        Kernel::Log::warn(kProcTag, "execute rejected invalid address space pid={}", m_pid);
        return -1;
    }

    const uintptr_t orig_root = MM::AddressSpace::current_root_paddr();
    Process* const prev_proc = Process::current();

    Kernel::Log::debug(kProcTag, "execute enqueue pid={} ppid={} entry={:x}", m_pid, m_ppid,
                       Kernel::Log::hex(m_entry_point));

    m_kctx_initialized = false;
    Scheduler::enqueue(this);

    while (m_state != ProcessState::Zombie && has_any_non_zombie_process()) {
        Scheduler::run_until_idle();
    }

    MM::AddressSpace::activate_root(orig_root);
    Process::set_current(prev_proc);

    Kernel::Log::debug(kProcTag, "execute complete pid={} status={}", m_pid, m_exit_status);
    return m_exit_status;
}

Process* Process::create(uint32_t ppid) noexcept {
    reap_zombie_threads();
    const Sync::IrqSpinLockGuard irq_guard(g_process_lock);

    if (active_count() >= default_rlimit_nproc()) {
        return nullptr;
    }

    void* const raw_proc = MM::kzalloc(sizeof(Process), alignof(Process));
    if (raw_proc == nullptr) {
        return nullptr;
    }
    auto* const proc = new (raw_proc) Process{};

    void* const raw_shared = MM::kzalloc(sizeof(SharedProcessState), alignof(SharedProcessState));
    if (raw_shared == nullptr) {
        proc->~Process();
        MM::kfree(proc);
        return nullptr;
    }
    proc->m_shared = new (raw_shared) SharedProcessState{};

    const uintptr_t kstack_pa = Kernel::MM::alloc_frames(KERNEL_STACK_PAGES);
    if (kstack_pa == 0U) {
        proc->m_shared->~SharedProcessState();
        MM::kfree(proc->m_shared);
        proc->m_shared = nullptr;
        proc->~Process();
        MM::kfree(proc);
        return nullptr;
    }

    if (!proc->m_shared->fds.init(INITIAL_FD_CAPACITY)) {
        Kernel::MM::free_frames(kstack_pa, KERNEL_STACK_PAGES);
        proc->m_shared->~SharedProcessState();
        MM::kfree(proc->m_shared);
        proc->m_shared = nullptr;
        proc->~Process();
        MM::kfree(proc);
        return nullptr;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    proc->m_kstack_paddr = kstack_pa;
    proc->m_kstack_top = MM::phys_to_virt(kstack_pa) + (KERNEL_STACK_PAGES * page_size);

    if (g_next_pid == 0U) {
        g_next_pid = 1U;
    }
    proc->m_pid = g_next_pid++;
    proc->m_tgid = proc->m_pid;
    proc->m_is_thread = false;
    proc->m_ppid = ppid;
    proc->m_pgid = (ppid == 0U) ? proc->m_pid : 0U;
    proc->m_sid = (ppid == 0U) ? proc->m_pid : 0U;
    proc->m_state = ProcessState::Ready;
    proc->m_cwd[0] = '/';
    proc->m_cwd[1] = '\0';

    proc->m_rlim_nofile_cur = DEFAULT_RLIMIT_NOFILE_CUR;
    proc->m_rlim_nofile_max = DEFAULT_RLIMIT_NOFILE_MAX;
    proc->m_rlim_nproc_cur = default_rlimit_nproc();
    proc->m_rlim_nproc_max = default_rlimit_nproc();

    if (g_default_stdio_initializer != nullptr &&
        !g_default_stdio_initializer(proc->m_shared->fds)) {
        proc->m_shared->fds.destroy();
        Kernel::MM::free_frames(kstack_pa, KERNEL_STACK_PAGES);
        proc->m_shared->~SharedProcessState();
        MM::kfree(proc->m_shared);
        proc->m_shared = nullptr;
        proc->~Process();
        MM::kfree(proc);
        return nullptr;
    }

    proc->m_global_prev = g_process_list_tail;
    proc->m_global_next = nullptr;
    if (g_process_list_tail != nullptr) {
        g_process_list_tail->m_global_next = proc;
    } else {
        g_process_list_head = proc;
    }
    g_process_list_tail = proc;

    return proc;
}

Process* Process::create_thread(Process& parent) noexcept {
    reap_zombie_threads();
    const Sync::IrqSpinLockGuard irq_guard(g_process_lock);

    if (parent.m_shared == nullptr || active_count() >= default_rlimit_nproc()) {
        return nullptr;
    }

    void* const raw_proc = MM::kzalloc(sizeof(Process), alignof(Process));
    if (raw_proc == nullptr) {
        return nullptr;
    }
    auto* const thread = new (raw_proc) Process{};

    const uintptr_t kstack_pa = Kernel::MM::alloc_frames(KERNEL_STACK_PAGES);
    if (kstack_pa == 0U) {
        thread->~Process();
        MM::kfree(thread);
        return nullptr;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    thread->m_kstack_paddr = kstack_pa;
    thread->m_kstack_top = MM::phys_to_virt(kstack_pa) + (KERNEL_STACK_PAGES * page_size);

    parent.m_shared->refs.fetch_add(1U, std::memory_order_acq_rel);
    thread->m_shared = parent.m_shared;

    if (g_next_pid == 0U) {
        g_next_pid = 1U;
    }
    thread->m_pid = g_next_pid++;
    thread->m_tgid = parent.m_tgid;
    thread->m_is_thread = true;
    thread->m_ppid = parent.m_ppid;
    thread->m_pgid = parent.m_pgid;
    thread->m_sid = parent.m_sid;
    thread->m_umask = parent.m_umask;
    thread->m_rlim_nofile_cur = parent.m_rlim_nofile_cur;
    thread->m_rlim_nofile_max = parent.m_rlim_nofile_max;
    thread->m_rlim_nproc_cur = parent.m_rlim_nproc_cur;
    thread->m_rlim_nproc_max = parent.m_rlim_nproc_max;
    thread->m_entry_point = parent.m_entry_point;
    thread->m_state = ProcessState::Ready;
    thread->set_cwd(parent.cwd());
    thread->set_exe_path(parent.exe_path());
    thread->set_root_dentry(parent.root_dentry());
    thread->copy_attributes_from(parent);

    thread->m_global_prev = g_process_list_tail;
    thread->m_global_next = nullptr;
    if (g_process_list_tail != nullptr) {
        g_process_list_tail->m_global_next = thread;
    } else {
        g_process_list_head = thread;
    }
    g_process_list_tail = thread;

    return thread;
}

void Process::reap_zombie_threads() noexcept {
    while (true) {
        Process* victim = nullptr;
        {
            const Sync::IrqSpinLockGuard irq_guard(g_process_lock);
            for (Process* proc = g_process_list_head; proc != nullptr; proc = proc->m_global_next) {
                if (!proc->is_on_cpu() && !is_current_on_any_cpu(proc) && proc->m_is_thread &&
                    proc->m_state == ProcessState::Zombie) {
                    victim = proc;
                    break;
                }
            }
        }
        if (victim == nullptr) {
            break;
        }
        destroy(*victim);
    }
}

void Process::destroy(Process& proc) noexcept {
    while (proc.is_on_cpu()) {
        HAL::get_cpu().cpu_relax();
    }
    const bool is_root_session_leader =
        !proc.m_is_thread && proc.m_ppid == 0U && proc.m_sid != 0U && proc.m_sid == proc.m_pid;
    const uint32_t session_id = proc.m_sid;

    // When destroying a thread-group leader, reap any remaining sibling threads in that group
    // first.
    proc.set_root_dentry(nullptr);

    if (!proc.m_is_thread && proc.m_tgid != 0U) {
        Process* sibling = g_process_list_head;
        while (sibling != nullptr) {
            Process* const next = sibling->m_global_next;
            if (sibling != &proc && sibling->m_is_thread && sibling->m_tgid == proc.m_tgid) {
                destroy(*sibling);
            }
            sibling = next;
        }
    }

    SharedProcessState* shared_to_free = nullptr;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_process_lock);

        Scheduler::remove(&proc);
        if (proc.m_active_wq != nullptr) {
            proc.m_active_wq->remove(&proc);
        }

        if (proc.m_global_prev != nullptr) {
            proc.m_global_prev->m_global_next = proc.m_global_next;
        } else if (g_process_list_head == &proc) {
            g_process_list_head = proc.m_global_next;
        }

        if (proc.m_global_next != nullptr) {
            proc.m_global_next->m_global_prev = proc.m_global_prev;
        } else if (g_process_list_tail == &proc) {
            g_process_list_tail = proc.m_global_prev;
        }

        proc.m_global_next = nullptr;
        proc.m_global_prev = nullptr;

        for (uint32_t cpu = 0U; cpu < Core::MAX_CPUS; ++cpu) {
            auto* const slot = Core::PerCpu::by_id(cpu);
            if (slot != nullptr && slot->current_process() == &proc) {
                slot->set_current_process(nullptr);
            }
        }

        record_reaped_ticks(proc.m_pid, proc.m_utime + proc.m_stime);

        SharedProcessState* const shared = proc.m_shared;
        proc.m_shared = nullptr;
        const bool is_last_owner =
            (shared != nullptr) && (shared->refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U);

        if (is_last_owner) {
            shared->fds.destroy();
            IPC::Endpoint::on_process_exit(proc.m_tgid);
            IPC::ShmRegion::on_process_exit(proc.m_tgid);
            IPC::DeviceGrant::on_process_exit(proc.m_tgid);
            IPC::ServiceRegistry::on_process_exit(proc.m_tgid);
            if (!shared->address_space.is_valid() && proc.m_user_stack.phys_base != 0U &&
                proc.m_user_stack.num_pages > 0U) {
                Kernel::MM::free_frames(proc.m_user_stack.phys_base, proc.m_user_stack.num_pages);
            }
            shared->address_space.destroy();
            shared_to_free = shared;
        } else {
            IPC::Endpoint::on_thread_exit(proc.m_pid);
        }
        proc.m_user_stack = UserStack{};

        if (proc.m_kstack_paddr != 0U) {
            Kernel::MM::free_frames(proc.m_kstack_paddr, KERNEL_STACK_PAGES);
            proc.m_kstack_paddr = 0U;
            proc.m_kstack_top = 0U;
        }
    }

    if (shared_to_free != nullptr) {
        shared_to_free->~SharedProcessState();
        MM::kfree(shared_to_free);
    }
    proc.~Process();
    MM::kfree(&proc);

    // When destroying a root session leader (e.g., interactive shell launched from kernel shell),
    // reap any remaining zombie session children so background jobs never leak PCBs or frames.
    if (is_root_session_leader) {
        bool reaped = true;
        while (reaped) {
            reaped = false;
            for (Process* other = g_process_list_head; other != nullptr;
                 other = other->m_global_next) {
                if (!other->m_is_thread && other->m_sid == session_id &&
                    other->m_state == ProcessState::Zombie) {
                    destroy(*other);
                    reaped = true;
                    break;
                }
            }
        }
    }
}

Process* Process::find_by_pid(uint32_t pid) noexcept {
    if (pid == 0U) {
        return nullptr;
    }
    for (Process* proc = g_process_list_head; proc != nullptr; proc = proc->m_global_next) {
        if (proc->m_pid == pid) {
            return proc;
        }
    }
    return nullptr;
}

Process* Process::list_head() noexcept {
    return g_process_list_head;
}

size_t Process::active_count() noexcept {
    size_t count = 0U;
    for (const Process* proc = g_process_list_head; proc != nullptr; proc = proc->m_global_next) {
        if (proc->m_state != ProcessState::Unused) {
            count++;
        }
    }
    return count;
}

bool Process::has_runnable() noexcept {
    for (const Process* proc = g_process_list_head; proc != nullptr; proc = proc->m_global_next) {
        const auto cur_state = proc->m_state;
        if (cur_state == ProcessState::Ready || cur_state == ProcessState::Running) {
            return true;
        }
    }
    return false;
}

Process* Process::current() noexcept {
    return Core::PerCpu::current().current_process();
}

void Process::set_current(Process* proc) noexcept {
    Core::PerCpu::current().set_current_process(proc);
}

void init_user_cpu_context(HAL::CpuContext& ctx, uintptr_t entry_point, uintptr_t sp_el0,
                           uint64_t argc, uintptr_t argv_vaddr) noexcept {
    HAL::get_cpu().init_user_context(ctx, entry_point, sp_el0, argc, argv_vaddr);
}

void handle_robust_futex_death(Process& proc, uint64_t entry_addr, int64_t futex_offset) noexcept {
    const uint64_t clean_entry = entry_addr & ~1ULL;
    if (clean_entry == 0ULL) {
        return;
    }
    const int64_t signed_uaddr = static_cast<int64_t>(clean_entry) + futex_offset;
    if (signed_uaddr < 0) {
        return;
    }
    const auto uaddr = static_cast<uintptr_t>(signed_uaddr);
    if ((uaddr & 3U) != 0U || uaddr >= MM::user_addr_space_limit()) {
        return;
    }

    uint32_t uval = 0U;
    if (MM::copy_from_user(proc.address_space(), &uval, uaddr, sizeof(uval)) < 0) {
        return;
    }
    if ((uval & UAPI::FUTEX_TID_MASK) == proc.pid()) {
        const uint32_t new_val = (uval & UAPI::FUTEX_WAITERS) | UAPI::FUTEX_OWNER_DIED;
        (void)MM::copy_to_user(proc.address_space(), uaddr, &new_val, sizeof(new_val));
        if ((uval & UAPI::FUTEX_WAITERS) != 0U) {
            (void)Sync::futex_wake_in_as(proc.address_space(), uaddr, 1U);
        }
    }
}

void cleanup_robust_list(Process& proc) noexcept {
    const uintptr_t head_uaddr = proc.robust_list_head();
    const size_t head_len = proc.robust_list_len();
    proc.set_robust_list(0U, 0U);
    if (head_uaddr == 0U || head_len != sizeof(linux_robust_list_head)) {
        return;
    }

    linux_robust_list_head head{};
    if (MM::copy_from_user(proc.address_space(), &head, head_uaddr, sizeof(head)) < 0) {
        return;
    }

    constexpr size_t kRobustListLimit = 2048U;
    uint64_t entry = head.list.next;
    const uint64_t pending_clean = head.list_op_pending & ~1ULL;
    for (size_t count = 0U; count < kRobustListLimit; ++count) {
        const uint64_t clean_entry = entry & ~1ULL;
        if (clean_entry == 0ULL || clean_entry == head_uaddr ||
            clean_entry >= MM::user_addr_space_limit()) {
            break;
        }
        linux_robust_list node{};
        if (MM::copy_from_user(proc.address_space(), &node, static_cast<uintptr_t>(clean_entry),
                               sizeof(node)) < 0) {
            break;
        }
        if (clean_entry != pending_clean) {
            handle_robust_futex_death(proc, entry, head.futex_offset);
        }
        entry = node.next;
    }

    if (pending_clean != 0ULL) {
        handle_robust_futex_death(proc, head.list_op_pending, head.futex_offset);
    }
}

[[noreturn]] void exit_current_thread(int64_t exit_code) noexcept {
    auto& cpu = HAL::get_cpu();
    cpu.disable_interrupts();

    auto* const proc = Process::current();
    if (proc == nullptr) {
        while (true) {
            cpu.halt();
        }
    }

    cleanup_robust_list(*proc);

    if (proc->clear_child_tid() != 0U) {
        const uintptr_t tid_ptr = proc->clear_child_tid();
        const uint32_t zero_tid = 0U;
        (void)MM::copy_to_user(proc->address_space(), tid_ptr, &zero_tid, sizeof(zero_tid));
        (void)Sync::futex_wake_in_as(proc->address_space(), tid_ptr, 1U);
        proc->set_clear_child_tid(0U);
    }

    bool has_live_sibling = false;
    for (Process* p = Process::list_head(); p != nullptr; p = p->next_global()) {
        if (p != proc && p->tgid() == proc->tgid() && p->state() != ProcessState::Unused &&
            p->state() != ProcessState::Zombie) {
            has_live_sibling = true;
            break;
        }
    }

    if (has_live_sibling) {
        IPC::Endpoint::on_thread_exit(proc->pid());
        proc->set_exit_status(exit_code);
        proc->set_state(ProcessState::Zombie);
        proc->complete_vfork();
        record_reaped_ticks(proc->pid(), proc->utime() + proc->stime());
        Scheduler::remove(proc);
        Scheduler::schedule();
        while (true) {
            cpu.halt();
        }
    }

    exit_current_process(exit_code);
}

[[noreturn]] void exit_current_process(int64_t exit_code) noexcept {
    auto& cpu = HAL::get_cpu();
    cpu.disable_interrupts();

    auto* const proc = Process::current();
    if (proc == nullptr) {
        Kernel::Log::warn(kProcTag, "exit_current_process with null current code={}", exit_code);
        while (true) {
            cpu.halt();
        }
    }

    if (proc->state() == ProcessState::Zombie) {
        Process::set_current(nullptr);
        while (true) {
            cpu.halt();
        }
    }

    Kernel::Log::debug(kProcTag, "exit_current_process pid={} tgid={} ppid={} code={}", proc->pid(),
                       proc->tgid(), proc->ppid(), exit_code);
    proc->reset_timers();
    proc->set_root_dentry(nullptr);

    // Terminate all sibling threads in the same thread group
    const uint32_t group_tgid = proc->tgid();
    for (Process* sibling = Process::list_head(); sibling != nullptr;
         sibling = sibling->next_global()) {
        if (sibling != proc && sibling->tgid() == group_tgid &&
            sibling->state() != ProcessState::Unused) {
            if (!sibling->is_thread()) {
                sibling->set_exit_status(exit_code);
            }
            sibling->set_state(ProcessState::Zombie);
            Scheduler::remove(sibling);
            if (sibling->active_wait_queue() != nullptr) {
                sibling->active_wait_queue()->remove(sibling);
            }
        }
    }

    proc->set_exit_status(exit_code);
    proc->set_state(ProcessState::Zombie);
    proc->complete_vfork();
    record_reaped_ticks(proc->pid(), proc->utime() + proc->stime());

    cleanup_robust_list(*proc);

    if (proc->clear_child_tid() != 0U) {
        const uintptr_t tid_ptr = proc->clear_child_tid();
        const uint32_t zero_tid = 0U;
        (void)MM::copy_to_user(proc->address_space(), tid_ptr, &zero_tid, sizeof(zero_tid));
        (void)Sync::futex_wake_in_as(proc->address_space(), tid_ptr, 1U);
        proc->set_clear_child_tid(0U);
    }

    // Close all open descriptors & free fd_table immediately so downstream
    // pipe readers receive EOF before the parent calls wait4()
    proc->fds().destroy();
    IPC::Endpoint::on_process_exit(group_tgid);
    IPC::ShmRegion::on_process_exit(group_tgid);
    IPC::DeviceGrant::on_process_exit(group_tgid);
    IPC::ServiceRegistry::on_process_exit(group_tgid);
    Syscalls::SyscallRouter::on_process_exit(group_tgid);

    // Reparent any orphaned children to PID 1
    auto* const init_proc = (group_tgid != 1U) ? Process::find_by_pid(1U) : nullptr;
    const uint32_t adopt_pid = (init_proc != nullptr) ? 1U : 0U;
    bool adopted_zombie = false;

    for (auto* child = Process::list_head(); child != nullptr; child = child->next_global()) {
        if (child != proc && !child->is_thread() && child->state() != ProcessState::Unused &&
            child->ptracer_pid() == group_tgid) {
            child->set_ptracer_pid(0U);
            if (child->state() == ProcessState::Stopped) {
                child->mark_continued();
                Scheduler::enqueue(child);
            }
        }
        if (child != proc && !child->is_thread() && child->state() != ProcessState::Unused &&
            child->ppid() == group_tgid) {
            child->set_ppid(adopt_pid);
            if (child->pdeathsig() != 0U && child->state() != ProcessState::Zombie) {
                send_signal(*child, child->pdeathsig());
            }
            if (child->state() == ProcessState::Zombie) {
                adopted_zombie = true;
            }
        }
    }

    // If a root session leader exits with no PID 1 init daemon to adopt background jobs,
    // hang up remaining session members so interactive shells return cleanly to the kernel shell.
    if (!proc->is_thread() && proc->ppid() == 0U && proc->sid() == group_tgid &&
        init_proc == nullptr) {
        const uint64_t hup_bit = 1ULL << (SIG_HUP - 1U);
        for (auto* member = Process::list_head(); member != nullptr;
             member = member->next_global()) {
            if (member != proc && member->tgid() != group_tgid && member->sid() == group_tgid &&
                member->state() != ProcessState::Unused &&
                member->state() != ProcessState::Zombie) {
                if (member->state() == ProcessState::Stopped) {
                    send_signal(*member, SIG_CONT);
                }
                const bool hup_ignored =
                    (member->signals().action(SIG_HUP).handler == KERNEL_SIG_IGN);
                const bool hup_blocked = (member->signals().blocked() & hup_bit) != 0ULL;
                send_signal(*member, (hup_ignored || hup_blocked) ? SIG_KILL : SIG_HUP);
            }
        }
    }

    if (adopted_zombie && init_proc != nullptr) {
        send_signal(*init_proc, SIG_CHLD);
        init_proc->child_wait_queue().wake_all();
    }

    if (proc->ppid() != 0U) {
        auto* const parent = Process::find_by_pid(proc->ppid());
        if (parent != nullptr && parent->state() != ProcessState::Unused &&
            parent->state() != ProcessState::Zombie) {
            send_signal(*parent, SIG_CHLD);
            parent->child_wait_queue().wake_all();
        }
    }

    Scheduler::remove(proc);
    Scheduler::schedule();

    while (true) {
        cpu.halt();
    }
}

uint64_t last_cpu_ticks_for_pid(uint32_t pid) noexcept {
    if (pid == 0U) {
        return 0ULL;
    }
    const Process* const active = Process::find_by_pid(pid);
    if (active != nullptr) {
        return static_cast<uint64_t>(active->utime() + active->stime());
    }
    for (size_t i = 0U; i < REAPED_TICKS_CACHE_SIZE; ++i) {
        if (g_reaped_ticks_cache[i].pid == pid) {
            return g_reaped_ticks_cache[i].ticks;
        }
    }
    return 0ULL;
}

void set_default_stdio_initializer(StdioInitFn fn) noexcept {
    g_default_stdio_initializer = fn;
}

StdioInitFn default_stdio_initializer() noexcept {
    return g_default_stdio_initializer;
}

void set_foreground_pgid(uint32_t pgid) noexcept {
    if (pgid != 0U) {
        g_foreground_pgid = pgid;
    }
}

uint32_t get_foreground_pgid() noexcept {
    return g_foreground_pgid;
}

void Process::tick_timers(uint64_t now_ns) noexcept {
    if (m_state == ProcessState::Unused || m_state == ProcessState::Zombie || m_is_thread) {
        return;
    }

    if (m_itimer_real_deadline_ns != 0ULL && now_ns >= m_itimer_real_deadline_ns) {
        send_signal(*this, SIG_ALRM);
        if (m_itimer_real_interval_ns != 0ULL) {
            const uint64_t elapsed = now_ns - m_itimer_real_deadline_ns;
            const uint64_t steps = (elapsed / m_itimer_real_interval_ns) + 1ULL;
            m_itimer_real_deadline_ns += steps * m_itimer_real_interval_ns;
        } else {
            m_itimer_real_deadline_ns = 0ULL;
        }
    }

    for (auto& slot : m_posix_timers) {
        if (!slot.active || slot.deadline_ns == 0ULL || now_ns < slot.deadline_ns) {
            continue;
        }
        const uint64_t elapsed = now_ns - slot.deadline_ns;
        uint64_t expirations = 1ULL;
        if (slot.interval_ns != 0ULL) {
            const uint64_t extra = elapsed / slot.interval_ns;
            expirations += extra;
            slot.deadline_ns += expirations * slot.interval_ns;
        } else {
            slot.deadline_ns = 0ULL;
        }
        if (expirations > 1ULL) {
            const uint64_t add = expirations - 1ULL;
            const uint64_t cur = static_cast<uint64_t>(slot.overrun);
            slot.overrun =
                (cur + add > 0x7FFFFFFFULL) ? 0x7FFFFFFF : static_cast<int32_t>(cur + add);
        }
        if (slot.sigev_notify == 0 && slot.sigev_signo != 0U) {
            send_signal(*this, slot.sigev_signo);
        }
    }
}

void Process::process_timers_on_tick(uint64_t now_ns) noexcept {
    for (auto* proc = Process::list_head(); proc != nullptr; proc = proc->next_global()) {
        if (proc->state() != ProcessState::Unused && proc->state() != ProcessState::Zombie &&
            !proc->is_thread()) {
            proc->tick_timers(now_ns);
        }
    }
}

} // namespace Kernel::Process