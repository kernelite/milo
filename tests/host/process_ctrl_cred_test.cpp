// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/signal.hpp"
#include "uapi/sys.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::Process;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPage0 = 0x00400000ULL;

void init_proc_ctrl_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();
    HAL::get_cpu().enable_interrupts();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
    Kernel::MM::heap_init();

    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::devfs_reset();
    Kernel::FS::tmpfs_reset();
    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);

    Kernel::Scheduler::init();
}

struct ScopedProc final {
    Process* proc{nullptr};
    explicit ScopedProc(uint32_t ppid = 0U) noexcept : proc(Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedProc() noexcept {
        Process::set_current(nullptr);
        if (proc != nullptr) {
            Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedProc(const ScopedProc&) = delete;
    ScopedProc& operator=(const ScopedProc&) = delete;
    ScopedProc(ScopedProc&&) = delete;
    ScopedProc& operator=(ScopedProc&&) = delete;
};

uintptr_t map_rw_page(Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    return vaddr;
}

} // namespace

TEST_CASE("waitid reports CLD_EXITED CLD_KILLED and supports WNOHANG and WNOWAIT",
          "[process][syscalls][waitid]") {
    init_proc_ctrl_env();
    ScopedProc parent;
    REQUIRE(parent.proc != nullptr);
    Process::set_current(parent.proc);

    const uintptr_t p0 = map_rw_page(*parent.proc, kUserPage0);
    const uintptr_t u_info = p0;

    // No children -> -ECHILD; invalid options -> -EINVAL
    CHECK(sys_waitid(P_ALL, 0ULL, u_info, WEXITED, 0U) == ERR_ECHILD);
    CHECK(sys_waitid(P_ALL, 0ULL, u_info, 0ULL, 0U) == ERR_EINVAL);
    CHECK(sys_waitid(99U, 0ULL, u_info, WEXITED, 0U) == ERR_EINVAL);

    // Running child with WNOHANG -> returns 0 and zeroed siginfo
    Process* const running_child = Process::create(parent.proc->tgid());
    REQUIRE(running_child != nullptr);
    running_child->set_state(ProcessState::Ready);
    CHECK(sys_waitid(P_PID, running_child->pid(), u_info, WEXITED | WAIT_WNOHANG, 0U) == 0);
    linux_siginfo_t info{};
    REQUIRE(Kernel::MM::copy_from_user(parent.proc->address_space(), &info, u_info, sizeof(info)) ==
            0);
    CHECK(info.si_signo == 0);

    // Exited zombie child: WNOWAIT leaves zombie intact, second waitid reaps it
    running_child->set_exit_status(42);
    running_child->set_state(ProcessState::Zombie);
    const uint32_t rpid = running_child->pid();

    CHECK(sys_waitid(P_PID, rpid, u_info, WEXITED | WNOWAIT, 0U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(parent.proc->address_space(), &info, u_info, sizeof(info)) ==
            0);
    CHECK(info.si_signo == static_cast<int32_t>(Kernel::UAPI::SIG_CHLD));
    CHECK(info.si_code == CLD_EXITED);
    CHECK(info.si_pid == static_cast<int32_t>(rpid));
    CHECK(static_cast<int32_t>(info.si_value) == 42);
    CHECK(Process::find_by_pid(rpid) != nullptr);

    CHECK(sys_waitid(P_ALL, 0ULL, u_info, WEXITED, 0U) == 0);
    CHECK(Process::find_by_pid(rpid) == nullptr);

    // Killed zombie child -> CLD_KILLED with signal status
    Process* const killed_child = Process::create(parent.proc->tgid());
    REQUIRE(killed_child != nullptr);
    const uint32_t kpid = killed_child->pid();
    killed_child->set_exit_status(128 + static_cast<int64_t>(Kernel::UAPI::SIG_KILL));
    killed_child->set_state(ProcessState::Zombie);

    CHECK(sys_waitid(P_PID, kpid, u_info, WEXITED, 0U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(parent.proc->address_space(), &info, u_info, sizeof(info)) ==
            0);
    CHECK(info.si_code == CLD_KILLED);
    CHECK(static_cast<uint32_t>(info.si_value) == Kernel::UAPI::SIG_KILL);
    CHECK(Process::find_by_pid(kpid) == nullptr);
}

TEST_CASE("prctl manages comm pdeathsig dumpable and no_new_privs", "[process][syscalls][prctl]") {
    init_proc_ctrl_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_page(*sp.proc, kUserPage0);
    const uintptr_t u_name = p0;
    const uintptr_t u_sig = p0 + 64U;

    const char new_name[] = "worker_thread_01_long";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_name, new_name,
                                     sizeof(new_name)) == 0);
    CHECK(sys_prctl(PR_SET_NAME, u_name, 0U, 0U, 0U) == 0);

    std::array<char, 16> got_name{};
    CHECK(sys_prctl(PR_GET_NAME, u_name + 32U, 0U, 0U, 0U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), got_name.data(), u_name + 32U,
                                       16U) == 0);
    CHECK(got_name[15] == '\0');
    CHECK(std::strcmp(got_name.data(), "worker_thread_0") == 0);

    // PR_SET_PDEATHSIG / PR_GET_PDEATHSIG
    CHECK(sys_prctl(PR_SET_PDEATHSIG, Kernel::UAPI::SIG_TERM, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_PDEATHSIG, u_sig, 0U, 0U, 0U) == 0);
    int32_t out_sig = 0;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &out_sig, u_sig,
                                       sizeof(out_sig)) == 0);
    CHECK(out_sig == static_cast<int32_t>(Kernel::UAPI::SIG_TERM));
    CHECK(sys_prctl(PR_SET_PDEATHSIG, 999U, 0U, 0U, 0U) == ERR_EINVAL);

    // PR_SET_DUMPABLE / PR_GET_DUMPABLE
    CHECK(sys_prctl(PR_GET_DUMPABLE, 0U, 0U, 0U, 0U) == 1);
    CHECK(sys_prctl(PR_SET_DUMPABLE, 0U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_DUMPABLE, 0U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_SET_DUMPABLE, 5U, 0U, 0U, 0U) == ERR_EINVAL);

    // PR_SET_NO_NEW_PRIVS / PR_GET_NO_NEW_PRIVS
    CHECK(sys_prctl(PR_GET_NO_NEW_PRIVS, 0U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_SET_NO_NEW_PRIVS, 2U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(PR_SET_NO_NEW_PRIVS, 1U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_NO_NEW_PRIVS, 0U, 0U, 0U, 0U) == 1);

    CHECK(sys_prctl(9999U, 0U, 0U, 0U, 0U) == ERR_EINVAL);
}

TEST_CASE("scheduling affinity policy priority credentials and capabilities work",
          "[process][syscalls][sched][creds][caps]") {
    init_proc_ctrl_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_page(*sp.proc, kUserPage0);

    // sched_getaffinity / sched_setaffinity
    const uintptr_t u_mask = p0;
    CHECK(sys_sched_getaffinity(0, sizeof(uint64_t), u_mask) ==
          static_cast<int64_t>(sizeof(uint64_t)));
    uint64_t mask = 0ULL;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &mask, u_mask, sizeof(mask)) == 0);
    CHECK(mask == 1ULL);
    CHECK(sys_sched_getaffinity(0, 4U, u_mask) == ERR_EINVAL);

    CHECK(sys_sched_setaffinity(0, sizeof(uint64_t), u_mask) == 0);
    const uint64_t bad_mask = 2ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_mask, &bad_mask,
                                     sizeof(bad_mask)) == 0);
    CHECK(sys_sched_setaffinity(0, sizeof(uint64_t), u_mask) == ERR_EINVAL);

    // sched_setscheduler / sched_getscheduler / sched_setparam / sched_getparam
    const uintptr_t u_param = p0 + 32U;
    linux_sched_param param{.sched_priority = 10};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_param, &param, sizeof(param)) ==
            0);
    CHECK(sys_sched_setscheduler(0, SCHED_FIFO, u_param) == 0);
    CHECK(sys_sched_getscheduler(0) == static_cast<int64_t>(SCHED_FIFO));

    linux_sched_param got_param{};
    CHECK(sys_sched_getparam(0, u_param + 16U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_param, u_param + 16U,
                                       sizeof(got_param)) == 0);
    CHECK(got_param.sched_priority == 10);

    param.sched_priority = 20;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_param, &param, sizeof(param)) ==
            0);
    CHECK(sys_sched_setparam(0, u_param) == 0);
    CHECK(sys_sched_setscheduler(0, SCHED_OTHER, u_param) == ERR_EINVAL);

    // setpriority / getpriority (returns 20 - nice: 1..40)
    CHECK(sys_getpriority(PRIO_PROCESS, 0U) == 20);
    CHECK(sys_setpriority(PRIO_PROCESS, 0U, -5) == 0);
    CHECK(sys_getpriority(PRIO_PROCESS, 0U) == 25);
    CHECK(sys_setpriority(PRIO_PROCESS, 0U, 50) == 0);
    CHECK(sys_getpriority(PRIO_PROCESS, 0U) == 1);
    CHECK(sys_getpriority(99U, 0U) == ERR_EINVAL);

    // setgroups / getgroups
    const uintptr_t u_groups = p0 + 64U;
    const std::array<uint32_t, 3> grps{100U, 200U, 300U};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_groups, grps.data(),
                                     sizeof(grps)) == 0);
    CHECK(sys_setgroups(3, u_groups) == 0);
    CHECK(sys_getgroups(0, 0U) == 3);
    CHECK(sys_getgroups(2, u_groups + 32U) == ERR_EINVAL);
    CHECK(sys_getgroups(3, u_groups + 32U) == 3);
    std::array<uint32_t, 3> got_grps{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), got_grps.data(), u_groups + 32U,
                                       sizeof(got_grps)) == 0);
    CHECK(got_grps == grps);

    // capget / capset
    const uintptr_t u_chdr = p0 + 128U;
    const uintptr_t u_cdata = p0 + 160U;
    linux_cap_user_header chdr{.version = 0x12345678U, .pid = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_chdr, &chdr, sizeof(chdr)) == 0);
    CHECK(sys_capget(u_chdr, u_cdata) == ERR_EINVAL);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &chdr, u_chdr, sizeof(chdr)) == 0);
    CHECK(chdr.version == LINUX_CAPABILITY_VERSION_3);
    CHECK(sys_capget(u_chdr, u_cdata) == 0);

    // setresuid / getresuid / setresgid / getresgid (-1 unchanged semantics + EPERM)
    const uintptr_t u_ids = p0 + 256U;
    CHECK(sys_setresgid(500U, 501U, 0xFFFFFFFFU) == 0);
    CHECK(sys_getresgid(u_ids, u_ids + 4U, u_ids + 8U) == 0);
    std::array<uint32_t, 3> gids{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), gids.data(), u_ids,
                                       sizeof(gids)) == 0);
    CHECK(gids[0] == 500U);
    CHECK(gids[1] == 501U);
    CHECK(gids[2] == 0U);

    // Drop root UID -> unprivileged setresuid to 0 fails with -EPERM
    CHECK(sys_setresuid(1000U, 1000U, 1000U) == 0);
    CHECK(sys_getresuid(u_ids, u_ids + 4U, u_ids + 8U) == 0);
    std::array<uint32_t, 3> uids{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), uids.data(), u_ids,
                                       sizeof(uids)) == 0);
    CHECK(uids[0] == 1000U);
    CHECK(uids[1] == 1000U);
    CHECK(uids[2] == 1000U);
    CHECK(sys_setresuid(0U, 0xFFFFFFFFU, 0xFFFFFFFFU) == ERR_EPERM);
    CHECK(sys_setgroups(0, 0U) == ERR_EPERM);
}

TEST_CASE("ProcessControlSyscalls capset, waitid, sched, priority, prctl, and ptrace",
          "[process][syscalls][edge]") {
    init_proc_ctrl_env();
    ScopedProc sp;
    Process::set_current(sp.proc);

    constexpr uintptr_t p0 = 0x22000000ULL;
    const uintptr_t f0 = Kernel::MM::alloc_frame();
    REQUIRE(f0 != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        p0, f0, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    // capget / capset
    linux_cap_user_header hdr{.version = 0x20080522U, .pid = 0};
    linux_cap_user_data data[2]{};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, &hdr, sizeof(hdr)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0 + 16U, data, sizeof(data)) == 0);
    CHECK(sys_capget(p0, p0 + 16U) == 0);
    CHECK(sys_capset(p0, p0 + 16U) == 0);
    // Bad cap version
    linux_cap_user_header bad_hdr{.version = 0x1234U, .pid = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, &bad_hdr, sizeof(bad_hdr)) == 0);
    CHECK(sys_capset(p0, p0 + 16U) == ERR_EINVAL);

    // sched_* syscalls
    uint32_t sched_param = 0U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, &sched_param,
                                     sizeof(sched_param)) == 0);
    CHECK(sys_sched_setparam(0, p0) == 0);
    CHECK(sys_sched_getparam(0, p0) == 0);
    CHECK(sys_sched_setscheduler(0, 0U, p0) == 0);
    CHECK(sys_sched_getscheduler(0) == 0);
    CHECK(sys_sched_setscheduler(0, 99U, p0) == ERR_EINVAL);
    uint64_t cpu_mask = 1ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, &cpu_mask, sizeof(cpu_mask)) ==
            0);
    CHECK(sys_sched_setaffinity(0, sizeof(cpu_mask), p0) == 0);
    CHECK(sys_sched_getaffinity(0, sizeof(cpu_mask), p0) == static_cast<int64_t>(sizeof(cpu_mask)));
    CHECK(sys_sched_getaffinity(0, 0U, p0) == ERR_EINVAL);

    // setpriority / getpriority
    CHECK(sys_setpriority(0U, 0U, 5) == 0);
    CHECK(sys_getpriority(0U, 0U) >= 0);
    CHECK(sys_setpriority(1U, 0U, 0) == 0);
    CHECK(sys_setpriority(2U, 0U, 0) == 0);
    CHECK(sys_setpriority(99U, 0U, 0) == ERR_EINVAL);
    CHECK(sys_getpriority(99U, 0U) == ERR_EINVAL);

    // prctl: PR_SET_NAME, PR_GET_NAME, PR_SET_PDEATHSIG, PR_GET_PDEATHSIG, PR_SET_DUMPABLE,
    // PR_GET_DUMPABLE, PR_SET_NO_NEW_PRIVS, PR_GET_NO_NEW_PRIVS, unknown
    const char name[16] = "milo-worker";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, name, sizeof(name)) == 0);
    CHECK(sys_prctl(PR_SET_NAME, p0, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_NAME, p0 + 32U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_SET_PDEATHSIG, 15U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_PDEATHSIG, p0 + 64U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_SET_DUMPABLE, 1U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_DUMPABLE, 0U, 0U, 0U, 0U) == 1);
    CHECK(sys_prctl(PR_SET_NO_NEW_PRIVS, 1U, 0U, 0U, 0U) == 0);
    CHECK(sys_prctl(PR_GET_NO_NEW_PRIVS, 0U, 0U, 0U, 0U) == 1);
    CHECK(sys_prctl(7U, 0U, 0U, 0U, 0U) == 0); // PR_GET_KEEPCAPS
    CHECK(sys_prctl(8U, 1U, 0U, 0U, 0U) == 0); // PR_SET_KEEPCAPS
    CHECK(sys_prctl(8U, 2U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(23U, 0U, 0U, 0U, 0U) == 1); // PR_CAPBSET_READ
    CHECK(sys_prctl(23U, 64U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(24U, 0U, 0U, 0U, 0U) == 0); // PR_CAPBSET_DROP
    CHECK(sys_prctl(24U, 64U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(47U, 4U, 0U, 0U, 0U) == 0); // PR_CAP_AMBIENT_CLEAR_ALL
    CHECK(sys_prctl(47U, 2U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(7U, 0U, 0U, 0U, 0U) == 0); // PR_GET_KEEPCAPS
    CHECK(sys_prctl(8U, 1U, 0U, 0U, 0U) == 0); // PR_SET_KEEPCAPS
    CHECK(sys_prctl(8U, 2U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(23U, 0U, 0U, 0U, 0U) == 1); // PR_CAPBSET_READ
    CHECK(sys_prctl(23U, 64U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(24U, 0U, 0U, 0U, 0U) == 0); // PR_CAPBSET_DROP
    CHECK(sys_prctl(24U, 64U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(47U, 4U, 0U, 0U, 0U) == 0); // PR_CAP_AMBIENT_CLEAR_ALL
    CHECK(sys_prctl(47U, 2U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_prctl(0x9999U, 0U, 0U, 0U, 0U) == ERR_EINVAL);

    // waitid error paths & WNOHANG with no children
    CHECK(sys_waitid(99U, 0U, p0, WEXITED | 1U, 0U) == ERR_EINVAL);
    CHECK(sys_waitid(P_ALL, 0U, p0, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_waitid(P_ALL, 0U, p0, WEXITED | 1U, 0U) == ERR_ECHILD);

    // ptrace basic validation
    CHECK(sys_ptrace(PTRACE_TRACEME, 0, 0U, 0U) == ERR_EPERM);
    CHECK(sys_ptrace(9999U, 99999, 0U, 0U) == ERR_ESRCH);
}
