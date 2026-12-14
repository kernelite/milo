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
#include "time/Duration.hpp"
#include "uapi/errno.hpp"
#include "uapi/event.hpp"
#include "uapi/signal.hpp"
#include "uapi/time.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::Process;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPage0 = 0x00400000ULL;

void init_timer_test_env() noexcept {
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

TEST_CASE("clock_getres and clock_nanosleep handle resolution abstime and EINTR",
          "[time][syscalls][clock_getres][clock_nanosleep]") {
    init_timer_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_page(*sp.proc, kUserPage0);
    const uintptr_t u_res = p0;
    const uintptr_t u_req = p0 + 64U;
    const uintptr_t u_rem = p0 + 128U;

    CHECK(sys_clock_getres(CLOCK_REALTIME, 0U) == 0);
    CHECK(sys_clock_getres(CLOCK_MONOTONIC, u_res) == 0);
    linux_timespec res{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &res, u_res, sizeof(res)) == 0);
    const uint64_t expected_res_ns =
        Kernel::Time::Duration::from_ticks(1ULL, HAL::Platform::timer_frequency_hz()).nanoseconds();
    CHECK(res.tv_sec == 0);
    CHECK(res.tv_nsec == static_cast<int64_t>((expected_res_ns > 0ULL) ? expected_res_ns : 1ULL));
    CHECK(sys_clock_getres(999ULL, u_res) == ERR_EINVAL);

    // Zero relative sleep & elapsed TIMER_ABSTIME sleep succeed immediately
    const linux_timespec zero_req{.tv_sec = 0, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_req, &zero_req,
                                     sizeof(zero_req)) == 0);
    CHECK(sys_clock_nanosleep(CLOCK_MONOTONIC, 0U, u_req, u_rem) == 0);
    CHECK(sys_clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, u_req, 0U) == 0);

    // Unblocked signal interrupts relative sleep with -EINTR and writes remaining time
    const linux_timespec future_req{.tv_sec = 1, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_req, &future_req,
                                     sizeof(future_req)) == 0);
    send_signal(*sp.proc, 10U);
    CHECK(sys_clock_nanosleep(CLOCK_MONOTONIC, 0U, u_req, u_rem) == ERR_EINTR);
    linux_timespec rem{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &rem, u_rem, sizeof(rem)) == 0);
    CHECK((rem.tv_sec > 0 || rem.tv_nsec > 0));

    // TIMER_ABSTIME does not overwrite user_rem on EINTR
    const linux_timespec sentinel{.tv_sec = 77, .tv_nsec = 88};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_rem, &sentinel,
                                     sizeof(sentinel)) == 0);
    const linux_timespec abs_future{.tv_sec = 100, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_req, &abs_future,
                                     sizeof(abs_future)) == 0);
    CHECK(sys_clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, u_req, u_rem) == ERR_EINTR);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &rem, u_rem, sizeof(rem)) == 0);
    CHECK(rem.tv_sec == 77);
    CHECK(rem.tv_nsec == 88);

    CHECK(sys_clock_nanosleep(CLOCK_THREAD_CPUTIME_ID, 0U, u_req, 0U) == ERR_EINVAL);
    CHECK(sys_clock_nanosleep(CLOCK_MONOTONIC, 99U, u_req, 0U) == ERR_EINVAL);
}

TEST_CASE("setitimer ITIMER_REAL delivers SIGALRM reloads periodically and disarms cleanly",
          "[time][syscalls][itimer]") {
    init_timer_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_page(*sp.proc, kUserPage0);
    const uintptr_t u_new = p0;
    const uintptr_t u_old = p0 + 64U;

    // Arm 50ms (5 ticks at 100 Hz) periodic ITIMER_REAL
    const linux_itimerval arm{
        .it_interval = {.tv_sec = 0, .tv_usec = 50000},
        .it_value = {.tv_sec = 0, .tv_usec = 50000},
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_new, &arm, sizeof(arm)) == 0);
    CHECK(sys_setitimer(ITIMER_REAL, u_new, u_old) == 0);

    linux_itimerval cur{};
    CHECK(sys_getitimer(ITIMER_REAL, u_old) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &cur, u_old, sizeof(cur)) == 0);
    CHECK(cur.it_value.tv_usec == 50000);

    // Advance 50ms and trigger tick -> SIGALRM pending and periodic reload active
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    HostTest::advance_timer_ticks(
        Kernel::Time::Duration::from_microseconds(50000ULL).to_timer_ticks(freq));
    Kernel::Scheduler::on_timer_tick(false);
    const uint64_t alrm_bit = 1ULL << (Kernel::Process::SIG_ALRM - 1U);
    CHECK((sp.proc->signals().pending() & alrm_bit) != 0ULL);

    CHECK(sys_getitimer(ITIMER_REAL, u_old) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &cur, u_old, sizeof(cur)) == 0);
    CHECK(cur.it_value.tv_usec > 0);
    CHECK(cur.it_value.tv_usec <= 50000);

    // Disarm with {0, 0}
    const linux_itimerval disarm{};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_new, &disarm, sizeof(disarm)) ==
            0);
    CHECK(sys_setitimer(ITIMER_REAL, u_new, u_old) == 0);
    CHECK(sys_getitimer(ITIMER_REAL, u_old) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &cur, u_old, sizeof(cur)) == 0);
    CHECK(cur.it_value.tv_sec == 0);
    CHECK(cur.it_value.tv_usec == 0);
    CHECK(sys_getitimer(99, u_old) == ERR_EINVAL);
}

TEST_CASE("POSIX timer_create settime gettime getoverrun delete and teardown",
          "[time][syscalls][posix_timers]") {
    init_timer_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_page(*sp.proc, kUserPage0);
    const uintptr_t u_sevp = p0;
    const uintptr_t u_tid = p0 + 64U;
    const uintptr_t u_spec = p0 + 128U;
    const uintptr_t u_old = p0 + 192U;

    linux_sigevent sevp{};
    sevp.sigev_notify = SIGEV_SIGNAL;
    sevp.sigev_signo = 12;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_sevp, &sevp, sizeof(sevp)) == 0);

    CHECK(sys_timer_create(CLOCK_MONOTONIC, u_sevp, u_tid) == 0);
    int32_t tid = -1;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &tid, u_tid, sizeof(tid)) == 0);
    REQUIRE(tid >= 0);

    // Arm 20ms (2 ticks) periodic timer
    const linux_itimerspec spec{
        .it_interval = {.tv_sec = 0, .tv_nsec = 20000000},
        .it_value = {.tv_sec = 0, .tv_nsec = 20000000},
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_spec, &spec, sizeof(spec)) == 0);
    CHECK(sys_timer_settime(tid, 0U, u_spec, u_old) == 0);

    // Advance 60ms (3 expirations -> 2 overruns + SIGUSR2 pending)
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    HostTest::advance_timer_ticks(
        Kernel::Time::Duration::from_microseconds(60000ULL).to_timer_ticks(freq));
    Kernel::Scheduler::on_timer_tick(false);
    const uint64_t usr2_bit = 1ULL << (12U - 1U);
    CHECK((sp.proc->signals().pending() & usr2_bit) != 0ULL);
    CHECK(sys_timer_getoverrun(tid) == 2);

    linux_itimerspec cur{};
    CHECK(sys_timer_gettime(tid, u_old) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &cur, u_old, sizeof(cur)) == 0);
    CHECK(cur.it_interval.tv_nsec == 20000000);
    CHECK(cur.it_value.tv_nsec > 0);
    CHECK(cur.it_value.tv_nsec <= 20000000);

    CHECK(sys_timer_delete(tid) == 0);
    CHECK(sys_timer_delete(tid) == ERR_EINVAL);
    CHECK(sys_timer_create(999ULL, u_sevp, u_tid) == ERR_EINVAL);
}

TEST_CASE("PosixTimerSyscalls null-current guards, EFAULT, bad timespec, and SIGEV_NONE",
          "[timer][posix][edge]") {
    init_timer_test_env();

    // Null current process guards
    Process::set_current(nullptr);
    CHECK(sys_timer_create(CLOCK_MONOTONIC, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_timer_settime(0, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_timer_gettime(0, 0U) == ERR_EINVAL);
    CHECK(sys_timer_getoverrun(0) == ERR_EINVAL);
    CHECK(sys_timer_delete(0) == ERR_EINVAL);

    ScopedProc sp;
    Process::set_current(sp.proc);
    constexpr uintptr_t kPage = 0x20000000ULL;
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t u_tid = kPage;
    const uintptr_t u_sevp = kPage + 64U;
    const uintptr_t u_its = kPage + 128U;
    const uintptr_t u_old = kPage + 192U;

    // EFAULT and invalid SIGEV
    CHECK(sys_timer_create(CLOCK_MONOTONIC, 0x1000U, u_tid) == ERR_EFAULT);
    CHECK(sys_timer_create(CLOCK_MONOTONIC, 0U, 0x1000U) == ERR_EFAULT);
    linux_sigevent sevp{};
    sevp.sigev_notify = SIGEV_NONE;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_sevp, &sevp, sizeof(sevp)) == 0);
    REQUIRE(sys_timer_create(CLOCK_MONOTONIC, u_sevp, u_tid) == 0);
    int32_t timerid = -1;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &timerid, u_tid,
                                       sizeof(timerid)) == 0);

    // Invalid timer id and EFAULT/EINVAL on settime/gettime/getoverrun
    CHECK(sys_timer_gettime(999, u_old) == ERR_EINVAL);
    CHECK(sys_timer_getoverrun(999) == ERR_EINVAL);
    CHECK(sys_timer_gettime(timerid, 0x1000U) == ERR_EFAULT);
    CHECK(sys_timer_settime(timerid, 0U, 0x1000U, 0U) == ERR_EFAULT);

    linux_itimerspec bad_its{};
    bad_its.it_value.tv_nsec = 1000000000LL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_its, &bad_its, sizeof(bad_its)) ==
            0);
    CHECK(sys_timer_settime(timerid, 0U, u_its, 0U) == ERR_EINVAL);

    // Valid TIMER_ABSTIME settime
    linux_itimerspec abs_its{};
    abs_its.it_value.tv_sec = 10;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_its, &abs_its, sizeof(abs_its)) ==
            0);
    CHECK(sys_timer_settime(timerid, TIMER_ABSTIME, u_its, u_old) == 0);
    CHECK(sys_timer_delete(timerid) == 0);
}
