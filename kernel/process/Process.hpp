// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/cpu.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "process/FdTable.hpp"
#include "process/Signal.hpp"
#include "process/resource.hpp"
#include "process/stack_builder.hpp"
#include "process/wait_queue.hpp"
#include "sync/SpinLock.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Scheduler {
class Runqueue;
} // namespace Kernel::Scheduler

namespace Kernel::FS {
class Dentry;
} // namespace Kernel::FS

namespace Kernel::Process {

struct PosixTimerSlot {
    bool active{false};
    uint32_t clock_id{0U};
    uint32_t sigev_signo{14U};
    int32_t sigev_notify{0};
    uint64_t sigev_value{0ULL};
    uint64_t deadline_ns{0ULL};
    uint64_t interval_ns{0ULL};
    int32_t overrun{0};
};

constexpr size_t KERNEL_STACK_PAGES = 16U; // 64 KiB per-process kernel stack
constexpr size_t MAX_PATH_LEN = 256U;

enum class ProcessState : uint8_t { Unused = 0, Ready, Running, Blocked, Stopped, Zombie };

struct SharedProcessState {
    std::atomic<uint32_t> refs{1U};
    MM::AddressSpace address_space;
    FdTable fds;
    SignalTable signals;
    Sync::IrqSpinLock vm_lock;
    uintptr_t brk_start{0U};
    uintptr_t brk_current{0U};
    uintptr_t mmap_next_vaddr{0U};
};

class Process {
  public:
    Process() = default;
    ~Process() noexcept = default;

    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    Process(Process&&) = delete;
    Process& operator=(Process&&) = delete;

    // --- Static Lifecycle & Global Process Table ---
    [[nodiscard]] static Process* create(uint32_t ppid = 0U) noexcept;
    [[nodiscard]] static Process* create_thread(Process& parent) noexcept;
    static void reap_zombie_threads() noexcept;
    static void destroy(Process& proc) noexcept;
    [[nodiscard]] static Process* find_by_pid(uint32_t pid) noexcept;
    [[nodiscard]] static Process* list_head() noexcept;
    [[nodiscard]] static size_t active_count() noexcept;
    [[nodiscard]] static bool has_runnable() noexcept;
    [[nodiscard]] static Process* current() noexcept;
    static void set_current(Process* proc) noexcept;

    // --- Identity & Job Control ---
    [[nodiscard]] constexpr uint32_t pid() const noexcept { return m_pid; }
    [[nodiscard]] constexpr uint32_t tgid() const noexcept { return m_tgid; }
    [[nodiscard]] constexpr bool is_thread() const noexcept { return m_is_thread; }
    [[nodiscard]] constexpr uint32_t ppid() const noexcept { return m_ppid; }
    constexpr void set_ppid(uint32_t new_ppid) noexcept { m_ppid = new_ppid; }

    [[nodiscard]] constexpr uint32_t pgid() const noexcept { return m_pgid; }
    constexpr void set_pgid(uint32_t new_pgid) noexcept { m_pgid = new_pgid; }

    [[nodiscard]] constexpr uint32_t sid() const noexcept { return m_sid; }
    constexpr void set_sid(uint32_t new_sid) noexcept { m_sid = new_sid; }
    [[nodiscard]] bool setsid() noexcept;

    [[nodiscard]] constexpr uint32_t umask() const noexcept { return m_umask; }
    uint32_t set_umask(uint32_t new_mask) noexcept;

    static constexpr size_t MAX_COMM_LEN = 16U;
    static constexpr size_t MAX_SUPP_GROUPS = 32U;
    static constexpr size_t MAX_POSIX_TIMERS = 16U;

    // --- Extended Process Metadata, Credentials & Scheduling ---
    [[nodiscard]] constexpr const char* comm() const noexcept { return m_comm; }
    void set_comm(const char* name, size_t len) noexcept {
        size_t i = 0U;
        if (name != nullptr) {
            for (; i + 1U < MAX_COMM_LEN && i < len && name[i] != '\0'; ++i) {
                m_comm[i] = name[i];
            }
        }
        m_comm[i] = '\0';
    }

    [[nodiscard]] constexpr int32_t nice() const noexcept { return m_nice; }
    constexpr void set_nice(int32_t new_nice) noexcept { m_nice = new_nice; }

    [[nodiscard]] constexpr uint32_t sched_policy() const noexcept { return m_sched_policy; }
    constexpr void set_sched_policy(uint32_t policy) noexcept { m_sched_policy = policy; }

    [[nodiscard]] constexpr int32_t sched_priority() const noexcept { return m_sched_priority; }
    constexpr void set_sched_priority(int32_t prio) noexcept { m_sched_priority = prio; }

    [[nodiscard]] constexpr uint32_t uid() const noexcept { return m_uid; }
    [[nodiscard]] constexpr uint32_t euid() const noexcept { return m_euid; }
    [[nodiscard]] constexpr uint32_t suid() const noexcept { return m_suid; }
    constexpr void set_resuid(uint32_t new_uid, uint32_t new_euid, uint32_t new_suid) noexcept {
        m_uid = new_uid;
        m_euid = new_euid;
        m_suid = new_suid;
    }

    [[nodiscard]] constexpr uint32_t gid() const noexcept { return m_gid; }
    [[nodiscard]] constexpr uint32_t egid() const noexcept { return m_egid; }
    [[nodiscard]] constexpr uint32_t sgid() const noexcept { return m_sgid; }
    constexpr void set_resgid(uint32_t new_gid, uint32_t new_egid, uint32_t new_sgid) noexcept {
        m_gid = new_gid;
        m_egid = new_egid;
        m_sgid = new_sgid;
    }

    [[nodiscard]] constexpr size_t ngroups() const noexcept { return m_ngroups; }
    [[nodiscard]] constexpr const uint32_t* groups() const noexcept { return m_groups; }
    void set_groups(const uint32_t* src, size_t count) noexcept {
        const size_t n = (count < MAX_SUPP_GROUPS) ? count : MAX_SUPP_GROUPS;
        for (size_t i = 0U; i < n; ++i) {
            m_groups[i] = src[i];
        }
        m_ngroups = n;
    }

    [[nodiscard]] constexpr uint32_t pdeathsig() const noexcept { return m_pdeathsig; }
    constexpr void set_pdeathsig(uint32_t sig) noexcept { m_pdeathsig = sig; }
    [[nodiscard]] constexpr uint32_t ptracer_pid() const noexcept { return m_ptracer_pid; }
    constexpr void set_ptracer_pid(uint32_t tracer_pid) noexcept { m_ptracer_pid = tracer_pid; }
    [[nodiscard]] constexpr bool is_traced() const noexcept { return m_ptracer_pid != 0U; }

    [[nodiscard]] constexpr uint32_t dumpable() const noexcept { return m_dumpable; }
    constexpr void set_dumpable(uint32_t val) noexcept { m_dumpable = val; }

    [[nodiscard]] constexpr bool no_new_privs() const noexcept { return m_no_new_privs; }
    constexpr void set_no_new_privs(bool val) noexcept { m_no_new_privs = val; }

    [[nodiscard]] constexpr uint32_t cap_effective() const noexcept { return m_cap_effective; }
    [[nodiscard]] constexpr uint32_t cap_permitted() const noexcept { return m_cap_permitted; }
    [[nodiscard]] constexpr uint32_t cap_inheritable() const noexcept { return m_cap_inheritable; }
    constexpr void set_caps(uint32_t eff, uint32_t perm, uint32_t inh) noexcept {
        m_cap_effective = eff;
        m_cap_permitted = perm;
        m_cap_inheritable = inh;
    }

    // --- Interval & Per-Process POSIX Timers ---
    [[nodiscard]] constexpr uint64_t itimer_real_deadline_ns() const noexcept {
        return m_itimer_real_deadline_ns;
    }
    [[nodiscard]] constexpr uint64_t itimer_real_interval_ns() const noexcept {
        return m_itimer_real_interval_ns;
    }
    constexpr void set_itimer_real(uint64_t deadline_ns, uint64_t interval_ns) noexcept {
        m_itimer_real_deadline_ns = deadline_ns;
        m_itimer_real_interval_ns = interval_ns;
    }

    [[nodiscard]] PosixTimerSlot* posix_timer_at(int32_t id) noexcept {
        if (id < 0 || static_cast<size_t>(id) >= MAX_POSIX_TIMERS) {
            return nullptr;
        }
        auto& slot = m_posix_timers[static_cast<size_t>(id)];
        return slot.active ? &slot : nullptr;
    }

    [[nodiscard]] const PosixTimerSlot* posix_timer_at(int32_t id) const noexcept {
        if (id < 0 || static_cast<size_t>(id) >= MAX_POSIX_TIMERS) {
            return nullptr;
        }
        const auto& slot = m_posix_timers[static_cast<size_t>(id)];
        return slot.active ? &slot : nullptr;
    }

    [[nodiscard]] int32_t alloc_posix_timer(uint32_t clock_id, int32_t notify, uint32_t signo,
                                            uint64_t value) noexcept {
        for (size_t i = 0U; i < MAX_POSIX_TIMERS; ++i) {
            if (!m_posix_timers[i].active) {
                m_posix_timers[i] = PosixTimerSlot{
                    .active = true,
                    .clock_id = clock_id,
                    .sigev_signo = signo,
                    .sigev_notify = notify,
                    .sigev_value = value,
                    .deadline_ns = 0ULL,
                    .interval_ns = 0ULL,
                    .overrun = 0,
                };
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    }

    [[nodiscard]] bool free_posix_timer(int32_t id) noexcept {
        if (id < 0 || static_cast<size_t>(id) >= MAX_POSIX_TIMERS) {
            return false;
        }
        auto& slot = m_posix_timers[static_cast<size_t>(id)];
        if (!slot.active) {
            return false;
        }
        slot = PosixTimerSlot{};
        return true;
    }

    void reset_timers() noexcept {
        m_itimer_real_deadline_ns = 0ULL;
        m_itimer_real_interval_ns = 0ULL;
        for (auto& slot : m_posix_timers) {
            slot = PosixTimerSlot{};
        }
    }

    void tick_timers(uint64_t now_ns) noexcept;
    static void process_timers_on_tick(uint64_t now_ns) noexcept;

    void copy_attributes_from(const Process& parent) noexcept {
        set_comm(parent.m_comm, MAX_COMM_LEN);
        m_nice = parent.m_nice;
        m_sched_policy = parent.m_sched_policy;
        m_sched_priority = parent.m_sched_priority;
        m_uid = parent.m_uid;
        m_euid = parent.m_euid;
        m_suid = parent.m_suid;
        m_gid = parent.m_gid;
        m_egid = parent.m_egid;
        m_sgid = parent.m_sgid;
        set_groups(parent.m_groups, parent.m_ngroups);
        m_pdeathsig = 0U;
        m_dumpable = parent.m_dumpable;
        m_no_new_privs = parent.m_no_new_privs;
        m_cap_effective = parent.m_cap_effective;
        m_cap_permitted = parent.m_cap_permitted;
        m_cap_inheritable = parent.m_cap_inheritable;
    }

    // --- Lifecycle State & Scheduling ---
    [[nodiscard]] constexpr ProcessState state() const noexcept { return m_state; }
    constexpr void set_state(ProcessState new_state) noexcept { m_state = new_state; }

    [[nodiscard]] constexpr int64_t exit_status() const noexcept { return m_exit_status; }
    constexpr void set_exit_status(int64_t status) noexcept { m_exit_status = status; }

    void mark_stopped(uint32_t sig) noexcept;
    [[nodiscard]] uint32_t stop_signal() const noexcept { return m_stop_signal; }
    [[nodiscard]] bool is_stop_reported() const noexcept { return m_stop_reported; }
    [[nodiscard]] bool consume_stop_report(uint32_t& out_sig) noexcept;

    void mark_continued() noexcept;
    [[nodiscard]] bool is_continued() const noexcept { return m_continued; }
    [[nodiscard]] bool consume_continued() noexcept;

    [[nodiscard]] constexpr uint32_t timeslice() const noexcept { return m_timeslice; }
    constexpr void reset_timeslice(uint32_t ticks) noexcept { m_timeslice = ticks; }
    [[nodiscard]] bool tick_timeslice() noexcept;

    void record_cpu_tick(bool from_user) noexcept;
    void accumulate_child_ticks(const Process& child) noexcept;
    [[nodiscard]] constexpr size_t utime() const noexcept { return m_utime; }
    [[nodiscard]] constexpr size_t stime() const noexcept { return m_stime; }
    [[nodiscard]] constexpr size_t cutime() const noexcept { return m_cutime; }
    [[nodiscard]] constexpr size_t cstime() const noexcept { return m_cstime; }

    // --- Memory, Stack, Resource Limits & Paths ---
    [[nodiscard]] MM::AddressSpace& address_space() noexcept { return m_shared->address_space; }
    [[nodiscard]] const MM::AddressSpace& address_space() const noexcept {
        return m_shared->address_space;
    }
    [[nodiscard]] Sync::IrqSpinLock& vm_lock() noexcept { return m_shared->vm_lock; }

    [[nodiscard]] uintptr_t brk_start() const noexcept { return m_shared->brk_start; }
    void set_brk_start(uintptr_t addr) noexcept { m_shared->brk_start = addr; }
    [[nodiscard]] uintptr_t brk_current() const noexcept { return m_shared->brk_current; }
    void set_brk_current(uintptr_t addr) noexcept { m_shared->brk_current = addr; }

    [[nodiscard]] uintptr_t mmap_next_vaddr() const noexcept { return m_shared->mmap_next_vaddr; }
    void set_mmap_next_vaddr(uintptr_t addr) noexcept { m_shared->mmap_next_vaddr = addr; }

    [[nodiscard]] constexpr uintptr_t entry_point() const noexcept { return m_entry_point; }
    constexpr void set_entry_point(uintptr_t addr) noexcept { m_entry_point = addr; }

    [[nodiscard]] UserStack& user_stack() noexcept { return m_user_stack; }
    [[nodiscard]] const UserStack& user_stack() const noexcept { return m_user_stack; }
    void set_user_stack(const UserStack& stack) noexcept { m_user_stack = stack; }

    void attach_elf(Loader::LoadedElf&& loaded) noexcept;

    [[nodiscard]] const char* cwd() const noexcept { return m_cwd; }
    [[nodiscard]] char* mutable_cwd() noexcept { return m_cwd; }
    void set_cwd(const char* path) noexcept;

    [[nodiscard]] Kernel::FS::Dentry* root_dentry() const noexcept { return m_root_dentry; }
    void set_root_dentry(Kernel::FS::Dentry* dentry) noexcept;

    [[nodiscard]] const char* exe_path() const noexcept { return m_exe_path; }
    void set_exe_path(const char* path) noexcept;

    [[nodiscard]] constexpr RLimit64 rlim_nofile() const noexcept {
        return RLimit64{.rlim_cur = m_rlim_nofile_cur, .rlim_max = m_rlim_nofile_max};
    }
    constexpr void set_rlim_nofile(const RLimit64& lim) noexcept {
        m_rlim_nofile_cur = lim.rlim_cur;
        m_rlim_nofile_max = lim.rlim_max;
    }

    [[nodiscard]] constexpr RLimit64 rlim_nproc() const noexcept {
        return RLimit64{.rlim_cur = m_rlim_nproc_cur, .rlim_max = m_rlim_nproc_max};
    }
    constexpr void set_rlim_nproc(const RLimit64& lim) noexcept {
        m_rlim_nproc_cur = lim.rlim_cur;
        m_rlim_nproc_max = lim.rlim_max;
    }

    [[nodiscard]] constexpr uintptr_t clear_child_tid() const noexcept { return m_clear_child_tid; }
    constexpr void set_clear_child_tid(uintptr_t tidptr) noexcept { m_clear_child_tid = tidptr; }

    [[nodiscard]] constexpr uint64_t sleep_deadline_ns() const noexcept {
        return m_sleep_deadline_ns;
    }
    constexpr void set_sleep_deadline_ns(uint64_t deadline_ns) noexcept {
        m_sleep_deadline_ns = deadline_ns;
    }

    [[nodiscard]] constexpr uintptr_t robust_list_head() const noexcept {
        return m_robust_list_head;
    }
    [[nodiscard]] constexpr size_t robust_list_len() const noexcept { return m_robust_list_len; }
    constexpr void set_robust_list(uintptr_t head, size_t len) noexcept {
        m_robust_list_head = head;
        m_robust_list_len = len;
    }

    // --- Subsystem Accessors & Execution ---
    [[nodiscard]] FdTable& fds() noexcept { return m_shared->fds; }
    [[nodiscard]] const FdTable& fds() const noexcept { return m_shared->fds; }

    [[nodiscard]] SignalTable& signals() noexcept { return m_shared->signals; }
    [[nodiscard]] const SignalTable& signals() const noexcept { return m_shared->signals; }

    [[nodiscard]] WaitQueue& child_wait_queue() noexcept { return m_child_wait_queue; }
    [[nodiscard]] const WaitQueue& child_wait_queue() const noexcept { return m_child_wait_queue; }

    [[nodiscard]] HAL::CpuContext& context() noexcept { return m_context; }
    [[nodiscard]] const HAL::CpuContext& context() const noexcept { return m_context; }

    [[nodiscard]] HAL::KernelContext& kctx() noexcept { return m_kctx; }
    [[nodiscard]] const HAL::KernelContext& kctx() const noexcept { return m_kctx; }

    [[nodiscard]] constexpr uintptr_t kstack_top() const noexcept { return m_kstack_top; }
    [[nodiscard]] constexpr bool is_kctx_initialized() const noexcept { return m_kctx_initialized; }
    constexpr void set_kctx_initialized(bool initialized) noexcept {
        m_kctx_initialized = initialized;
    }

    void prepare_kstack() noexcept;
    int64_t execute() noexcept;

    [[nodiscard]] Process* next_global() const noexcept { return m_global_next; }

    [[nodiscard]] bool is_on_cpu() const noexcept {
        return __atomic_load_n(&m_on_cpu, __ATOMIC_ACQUIRE);
    }
    void set_on_cpu(bool on_cpu) noexcept { __atomic_store_n(&m_on_cpu, on_cpu, __ATOMIC_RELEASE); }

    [[nodiscard]] constexpr bool is_on_runqueue() const noexcept { return m_on_runqueue; }
    constexpr void set_on_runqueue(bool on_rq) noexcept { m_on_runqueue = on_rq; }
    [[nodiscard]] constexpr Process* rq_next() const noexcept { return m_rq_next; }
    [[nodiscard]] constexpr Process* rq_prev() const noexcept { return m_rq_prev; }
    constexpr void set_rq_links(Process* prev_proc, Process* next_proc) noexcept {
        m_rq_prev = prev_proc;
        m_rq_next = next_proc;
    }
    constexpr void clear_rq_links() noexcept {
        m_rq_prev = nullptr;
        m_rq_next = nullptr;
        m_on_runqueue = false;
    }

    [[nodiscard]] constexpr WaitQueue* active_wait_queue() const noexcept { return m_active_wq; }
    constexpr void set_active_wait_queue(WaitQueue* wq) noexcept { m_active_wq = wq; }
    [[nodiscard]] constexpr const void* poll_wait_ep() const noexcept { return m_poll_wait_ep; }
    constexpr void set_poll_wait_ep(const void* ep) noexcept { m_poll_wait_ep = ep; }
    [[nodiscard]] constexpr Process* wq_next() const noexcept { return m_wq_next; }
    [[nodiscard]] constexpr Process* wq_prev() const noexcept { return m_wq_prev; }
    constexpr void set_wq_links(Process* prev_proc, Process* next_proc) noexcept {
        m_wq_prev = prev_proc;
        m_wq_next = next_proc;
    }
    constexpr void clear_wq_links() noexcept {
        m_wq_prev = nullptr;
        m_wq_next = nullptr;
        m_active_wq = nullptr;
    }

    void set_vfork_pending(bool pending) noexcept {
        m_vfork_pending.store(pending, std::memory_order_release);
    }
    [[nodiscard]] bool vfork_pending() const noexcept {
        return m_vfork_pending.load(std::memory_order_acquire);
    }
    void wait_vfork_done() noexcept {
        m_vfork_wq.sleep_if(
            [](void* ctx) noexcept -> bool {
                return static_cast<const Process*>(ctx)->vfork_pending();
            },
            this);
    }
    void complete_vfork() noexcept {
        if (m_vfork_pending.exchange(false, std::memory_order_acq_rel)) {
            m_vfork_wq.wake_all();
        }
    }

  private:
    HAL::KernelContext m_kctx{};
    HAL::CpuContext m_context{};
    int64_t m_exit_status{0};

    // Integrated CPU accounting counters (in timer ticks)
    size_t m_utime{0U};
    size_t m_stime{0U};
    size_t m_cutime{0U};
    size_t m_cstime{0U};

    uint64_t m_rlim_nofile_cur{DEFAULT_RLIMIT_NOFILE_CUR};
    uint64_t m_rlim_nofile_max{DEFAULT_RLIMIT_NOFILE_MAX};
    uint64_t m_rlim_nproc_cur{0ULL};
    uint64_t m_rlim_nproc_max{0ULL};
    SharedProcessState* m_shared{nullptr};
    uintptr_t m_kstack_paddr{0U};
    uintptr_t m_kstack_top{0U};
    uintptr_t m_entry_point{0U};
    uintptr_t m_clear_child_tid{0U};
    uintptr_t m_robust_list_head{0U};
    size_t m_robust_list_len{0U};
    UserStack m_user_stack{};
    WaitQueue m_child_wait_queue;
    uint32_t m_pid{0U};
    uint32_t m_tgid{0U};
    uint32_t m_ppid{0U};
    uint32_t m_pgid{0U};
    uint32_t m_sid{0U};
    uint32_t m_umask{0022U};
    uint32_t m_timeslice{0U};
    uint32_t m_stop_signal{0U};
    ProcessState m_state{ProcessState::Unused};
    bool m_is_thread{false};
    bool m_stop_reported{false};
    bool m_continued{false};
    bool m_kctx_initialized{false};
    int32_t m_nice{0};
    uint32_t m_sched_policy{0U};
    int32_t m_sched_priority{0};
    uint32_t m_uid{0U};
    uint32_t m_euid{0U};
    uint32_t m_suid{0U};
    uint32_t m_gid{0U};
    uint32_t m_egid{0U};
    uint32_t m_sgid{0U};
    uint32_t m_groups[MAX_SUPP_GROUPS]{};
    size_t m_ngroups{0U};
    uint32_t m_pdeathsig{0U};
    uint32_t m_ptracer_pid{0U};
    uint32_t m_dumpable{1U};
    bool m_no_new_privs{false};
    uint32_t m_cap_effective{0xFFFFFFFFU};
    uint32_t m_cap_permitted{0xFFFFFFFFU};
    uint32_t m_cap_inheritable{0U};
    uint64_t m_itimer_real_deadline_ns{0ULL};
    uint64_t m_itimer_real_interval_ns{0ULL};
    PosixTimerSlot m_posix_timers[MAX_POSIX_TIMERS]{};
    char m_comm[MAX_COMM_LEN]{"milo"};
    char m_cwd[MAX_PATH_LEN]{};
    char m_exe_path[MAX_PATH_LEN]{};
    Kernel::FS::Dentry* m_root_dentry{nullptr};

    // Intrusive global process list links
    Process* m_global_next{nullptr};
    Process* m_global_prev{nullptr};

    // Intrusive CPU runqueue links
    Process* m_rq_next{nullptr};
    Process* m_rq_prev{nullptr};
    bool m_on_runqueue{false};
    bool m_on_cpu{false};
    std::atomic<bool> m_vfork_pending{false};

    // Intrusive waitqueue links
    Process* m_wq_next{nullptr};
    Process* m_wq_prev{nullptr};
    WaitQueue* m_active_wq{nullptr};
    uint64_t m_sleep_deadline_ns{0ULL};
    const void* m_poll_wait_ep{nullptr};
    WaitQueue m_vfork_wq;
};

uint64_t last_cpu_ticks_for_pid(uint32_t pid) noexcept;

// Pluggable stdio initializer for newly created root processes (registered by devfs when present)
using StdioInitFn = bool (*)(FdTable& fds) noexcept;
void set_default_stdio_initializer(StdioInitFn fn) noexcept;
[[nodiscard]] StdioInitFn default_stdio_initializer() noexcept;

// Foreground job-control group helpers (decoupled from devfs)
void set_foreground_pgid(uint32_t pgid) noexcept;
[[nodiscard]] uint32_t get_foreground_pgid() noexcept;

void init_user_cpu_context(HAL::CpuContext& ctx, uintptr_t entry_point, uintptr_t sp_el0,
                           uint64_t argc, uintptr_t argv_vaddr) noexcept;

inline int64_t enter_user_context(const HAL::CpuContext* ctx) noexcept {
    if (ctx == nullptr) {
        return -1;
    }
    return HAL::get_cpu().enter_user_context(*ctx);
}

[[noreturn]] void exit_current_thread(int64_t exit_code) noexcept;
[[noreturn]] void exit_current_process(int64_t exit_code) noexcept;
void cleanup_robust_list(Process& proc) noexcept;

} // namespace Kernel::Process
