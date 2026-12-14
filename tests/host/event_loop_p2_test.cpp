// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "ipc/EventLoop.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/event.hpp"
#include "uapi/signal.hpp"
#include "uapi/time.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Process;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPage = 0x00400000ULL;

void init_event_p2_env() noexcept {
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

    vfs_reset();
    rootfs_reset();
    devfs_reset();
    tmpfs_reset();
    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);

    Kernel::Scheduler::init();
}

struct ScopedEventProc final {
    Process* proc{nullptr};
    explicit ScopedEventProc(uint32_t ppid = 0U) noexcept : proc(Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedEventProc() noexcept {
        HostTest::set_switch_callback(nullptr);
        Process::set_current(nullptr);
        if (proc != nullptr) {
            Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedEventProc(const ScopedEventProc&) = delete;
    ScopedEventProc& operator=(const ScopedEventProc&) = delete;
    ScopedEventProc(ScopedEventProc&&) = delete;
    ScopedEventProc& operator=(ScopedEventProc&&) = delete;
};

} // namespace

TEST_CASE("signalfd4 and epoll_pwait2 validate arguments, poll, and dequeue siginfo",
          "[ipc][eventloop][signalfd4][epoll_pwait2]") {
    init_event_p2_env();
    ScopedEventProc sp;
    Kernel::Process::Process::set_current(sp.proc);
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t mask_uaddr = kUserPage;
    const uintptr_t ssi_uaddr = kUserPage + 64U;
    const uintptr_t ep_ev_uaddr = kUserPage + 256U;
    const uintptr_t ts_uaddr = kUserPage + 320U;
    const uintptr_t sigmask_uaddr = kUserPage + 384U;

    const uint64_t usr1_bit = 1ULL << (10U - 1U);
    const uint64_t usr2_bit = 1ULL << (12U - 1U);
    const uint64_t kill_bit = 1ULL << (Kernel::UAPI::SIG_KILL - 1U);
    const uint64_t init_mask = usr1_bit | kill_bit;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), mask_uaddr, &init_mask,
                                     sizeof(init_mask)) == 0);

    // Invalid sizemask / flags / non-signalfd existing fd
    CHECK(sys_signalfd4(-1, mask_uaddr, 4U, 0U) == ERR_EINVAL);
    CHECK(sys_signalfd4(-1, mask_uaddr, sizeof(uint64_t), 0x4000U) == ERR_EINVAL);

    const int64_t sfd = sys_signalfd4(-1, mask_uaddr, sizeof(uint64_t), SFD_NONBLOCK | SFD_CLOEXEC);
    REQUIRE(sfd >= 0);
    const auto* const desc = sp.proc->fds().at(static_cast<size_t>(sfd));
    REQUIRE(desc != nullptr);
    CHECK(desc->has_cloexec());
    CHECK((desc->handle()->open_flags() & Kernel::Core::kHandleNonBlock) != 0U);

    auto* const sfd_obj = Kernel::IPC::SignalFd::from_handle(desc->handle());
    REQUIRE(sfd_obj != nullptr);
    CHECK((sfd_obj->mask() & kill_bit) == 0ULL);
    CHECK((sfd_obj->mask() & usr1_bit) == usr1_bit);

    // Small read buffer -> -EINVAL; empty non-blocking read -> -EAGAIN
    CHECK(sys_read(static_cast<uint64_t>(sfd), ssi_uaddr, sizeof(linux_signalfd_siginfo) - 1U) ==
          ERR_EINVAL);
    CHECK(sys_read(static_cast<uint64_t>(sfd), ssi_uaddr, sizeof(linux_signalfd_siginfo)) ==
          ERR_EAGAIN);

    // Update mask in-place to watch SIGUSR2
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), mask_uaddr, &usr2_bit,
                                     sizeof(usr2_bit)) == 0);
    CHECK(sys_signalfd4(static_cast<int32_t>(sfd), mask_uaddr, sizeof(uint64_t), SFD_NONBLOCK) ==
          sfd);
    CHECK(sfd_obj->mask() == usr2_bit);

    // Block SIGUSR2 and queue it
    sp.proc->signals().set_blocked(usr2_bit);
    linux_siginfo_t q_info{};
    q_info.si_code = SI_QUEUE;
    q_info.si_value = 0x12345678ULL;
    send_signal_info(*sp.proc, 12U, q_info);

    // Register signalfd in epoll and test epoll_pwait2
    const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
    REQUIRE(epfd >= 0);
    CHECK(sys_signalfd4(static_cast<int32_t>(epfd), mask_uaddr, sizeof(uint64_t), 0U) ==
          ERR_EINVAL);

    linux_epoll_event ev{.events = EPOLLIN, ._pad = 0U, .data = 0xBEEFULL};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ep_ev_uaddr, &ev, sizeof(ev)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(sfd),
                          ep_ev_uaddr) == 0);

    // Negative timespec -> -EINVAL, bad pointer -> -EFAULT
    linux_timespec bad_ts{.tv_sec = -1, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ts_uaddr, &bad_ts, sizeof(bad_ts)) ==
            0);
    CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ep_ev_uaddr, 4, ts_uaddr, 0U, 0U) ==
          ERR_EINVAL);
    CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), 0U, 4, 0U, 0U, 0U) == ERR_EFAULT);

    // Zero timespec polls ready signalfd immediately
    linux_timespec zero_ts{.tv_sec = 0, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ts_uaddr, &zero_ts,
                                     sizeof(zero_ts)) == 0);
    linux_epoll_event out_ev{};
    REQUIRE(sys_epoll_pwait2(static_cast<int32_t>(epfd), ep_ev_uaddr, 4, ts_uaddr, 0U, 0U) == 1);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &out_ev, ep_ev_uaddr,
                                       sizeof(out_ev)) == 0);
    CHECK(out_ev.data == 0xBEEFULL);
    CHECK((out_ev.events & EPOLLIN) != 0U);

    // Read linux_signalfd_siginfo
    REQUIRE(sys_read(static_cast<uint64_t>(sfd), ssi_uaddr, sizeof(linux_signalfd_siginfo)) ==
            static_cast<int64_t>(sizeof(linux_signalfd_siginfo)));
    linux_signalfd_siginfo got_ssi{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_ssi, ssi_uaddr,
                                       sizeof(got_ssi)) == 0);
    CHECK(got_ssi.ssi_signo == 12U);
    CHECK(got_ssi.ssi_code == SI_QUEUE);
    CHECK(got_ssi.ssi_ptr == 0x12345678ULL);

    // Now empty -> zero-timeout epoll_pwait2 returns 0
    CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ep_ev_uaddr, 4, ts_uaddr, 0U, 0U) == 0);

    // epoll_pwait2 EINTR preserves saved mask when unblocking a pending signal (SIGUSR1, not
    // watched by sfd)
    const SigAction act{
        .handler = 0x00400800ULL,
        .flags = Kernel::UAPI::SA_FLAG_RESTORER,
        .restorer = 0x00400900ULL,
        .mask = 0ULL,
    };
    REQUIRE(sp.proc->signals().set_action(10U, act));
    send_signal(*sp.proc, 10U);
    const uint64_t empty_mask = 0ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), sigmask_uaddr, &empty_mask,
                                     sizeof(empty_mask)) == 0);
    CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ep_ev_uaddr, 4, 0U, sigmask_uaddr,
                           sizeof(uint64_t)) == ERR_EINTR);
    CHECK(sp.proc->signals().consume_saved_or_blocked_mask() == usr2_bit);

    CHECK(sys_close(static_cast<uint64_t>(epfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sfd)) == 0);
}

TEST_CASE(
    "signalfd4 and epoll_pwait2 handle all error paths, sub-ms timeouts, and leak zero frames",
    "[ipc][eventloop][signalfd4][epoll_pwait2]") {
    init_event_p2_env();

    size_t base_free = 0U;
    const size_t base_procs = Process::active_count();

    for (int iter = 0; iter < 5; ++iter) {
        if (iter == 1) {
            base_free = Kernel::MM::pfa_free_pages_count();
        }
        ScopedEventProc sp;
        Kernel::Process::Process::set_current(sp.proc);
        REQUIRE(sp.proc != nullptr);
        Process::set_current(sp.proc);

        const uintptr_t frame = Kernel::MM::alloc_frame();
        REQUIRE(frame != 0U);
        REQUIRE(sp.proc->address_space().map_user_page(
            kUserPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

        const uintptr_t mask_uaddr = kUserPage;
        const uintptr_t ev_uaddr = kUserPage + 64U;
        const uintptr_t ts_uaddr = kUserPage + 128U;
        const uint64_t usr1_bit = 1ULL << (10U - 1U);
        REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), mask_uaddr, &usr1_bit,
                                         sizeof(usr1_bit)) == 0);

        // EFAULT / EBADF / EINVAL checks on signalfd4
        CHECK(sys_signalfd4(-1, 0U, sizeof(uint64_t), 0U) == ERR_EFAULT);
        CHECK(sys_signalfd4(99, mask_uaddr, sizeof(uint64_t), 0U) == ERR_EBADF);
        CHECK(sys_signalfd4(-2, mask_uaddr, sizeof(uint64_t), 0U) == ERR_EBADF);

        const int64_t sfd =
            sys_signalfd4(-1, mask_uaddr, sizeof(uint64_t), SFD_NONBLOCK | SFD_CLOEXEC);
        REQUIRE(sfd >= 0);

        const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
        REQUIRE(epfd >= 0);

        // EBADF / EINVAL / EFAULT checks on epoll_pwait2
        CHECK(sys_epoll_pwait2(-1, ev_uaddr, 1, 0U, 0U, 0U) == ERR_EBADF);
        CHECK(sys_epoll_pwait2(static_cast<int32_t>(sfd), ev_uaddr, 1, 0U, 0U, 0U) == ERR_EINVAL);
        CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ev_uaddr, 0, 0U, 0U, 0U) == ERR_EINVAL);
        CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ev_uaddr, 1, 0x1000ULL, 0U, 0U) ==
              ERR_EFAULT);
        CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ev_uaddr, 1, 0U, mask_uaddr, 4U) ==
              ERR_EINVAL);
        CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ev_uaddr, 1, 0U, 0x1000ULL,
                               sizeof(uint64_t)) == ERR_EFAULT);

        // Sub-millisecond timeout (500 us) expires cleanly with 0 ready events
        HostTest::set_switch_callback([]() noexcept {
            HostTest::advance_timer_ticks(HAL::Platform::timer_frequency_hz() / 1000ULL);
        });
        linux_timespec subms_ts{.tv_sec = 0, .tv_nsec = 500000LL};
        REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ts_uaddr, &subms_ts,
                                         sizeof(subms_ts)) == 0);
        CHECK(sys_epoll_pwait2(static_cast<int32_t>(epfd), ev_uaddr, 4, ts_uaddr, 0U, 0U) == 0);
        HostTest::set_switch_callback(nullptr);
        Process::set_current(sp.proc);

        CHECK(sys_close(static_cast<uint64_t>(epfd)) == 0);
        CHECK(sys_close(static_cast<uint64_t>(sfd)) == 0);
        sp.proc->address_space().unmap_user_page(kUserPage);
        Kernel::MM::free_frame(frame);
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == base_free);
    CHECK(Process::active_count() == base_procs);
}

TEST_CASE("epoll_ctl evicts stale watches when a closed FD number is reused",
          "[ipc][eventloop][epoll]") {
    init_event_p2_env();
    ScopedEventProc sp;
    Kernel::Process::Process::set_current(sp.proc);
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t mask_uaddr = kUserPage;
    const uintptr_t ev_uaddr = kUserPage + 64U;
    const uint64_t usr1_bit = 1ULL << (10U - 1U);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), mask_uaddr, &usr1_bit,
                                     sizeof(usr1_bit)) == 0);

    const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
    REQUIRE(epfd >= 0);

    const int64_t sfd1 = sys_signalfd4(-1, mask_uaddr, sizeof(uint64_t), SFD_NONBLOCK);
    REQUIRE(sfd1 >= 0);

    linux_epoll_event ev{.events = EPOLLIN, ._pad = 0U, .data = 0x1111ULL};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ev_uaddr, &ev, sizeof(ev)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(sfd1),
                          ev_uaddr) == 0);
    // Duplicate ADD on live FD -> -EEXIST
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(sfd1),
                        ev_uaddr) == ERR_EEXIST);

    // Close sfd1 without EPOLL_CTL_DEL, then allocate a new handle at the same FD slot
    REQUIRE(sys_close(static_cast<uint64_t>(sfd1)) == 0);
    const int64_t sfd2 = sys_signalfd4(-1, mask_uaddr, sizeof(uint64_t), SFD_NONBLOCK);
    REQUIRE(sfd2 == sfd1);

    ev.data = 0x2222ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ev_uaddr, &ev, sizeof(ev)) == 0);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(sfd2),
                        ev_uaddr) == 0);

    CHECK(sys_close(static_cast<uint64_t>(sfd2)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(epfd)) == 0);
    sp.proc->address_space().unmap_user_page(kUserPage);
    Kernel::MM::free_frame(frame);
}

TEST_CASE("EventSyscalls null-current guards, invalid flags, epoll_ctl errors, and timerfd",
          "[event][syscalls][edge]") {
    init_event_p2_env();
    Kernel::Process::Process::set_current(nullptr);

    // Null current process guards
    CHECK(sys_epoll_create1(0U) == ERR_EINVAL);
    CHECK(sys_epoll_ctl(3, EPOLL_CTL_ADD, 4, 0U) == ERR_EINVAL);
    CHECK(sys_epoll_pwait(3, 0U, 1, 0, 0U, 8U) == ERR_EINVAL);
    CHECK(sys_eventfd2(0U, 0U) == ERR_EINVAL);
    CHECK(sys_timerfd_create(CLOCK_MONOTONIC, 0U) == ERR_EINVAL);
    CHECK(sys_timerfd_settime(3, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_timerfd_gettime(3, 0U) == ERR_EINVAL);
    CHECK(sys_signalfd4(-1, 0U, 8U, 0U) == ERR_EINVAL);

    ScopedEventProc sp;
    Kernel::Process::Process::set_current(sp.proc);
    constexpr uintptr_t kEdgePage = 0x20000000ULL;
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kEdgePage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    // Invalid flags
    CHECK(sys_epoll_create1(0x9999U) == ERR_EINVAL);
    CHECK(sys_eventfd2(0U, 0x9999U) == ERR_EINVAL);
    CHECK(sys_timerfd_create(999, 0U) == ERR_EINVAL);
    CHECK(sys_timerfd_create(CLOCK_MONOTONIC, 0x9999U) == ERR_EINVAL);
    CHECK(sys_signalfd4(-1, kEdgePage, 4U, 0U) == ERR_EINVAL);
    CHECK(sys_signalfd4(-1, kEdgePage, sizeof(uint64_t), 0x9999U) == ERR_EINVAL);

    // epoll_ctl / epoll_pwait validation
    const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
    REQUIRE(epfd >= 0);
    const int64_t efd = sys_eventfd2(1U, EFD_NONBLOCK);
    REQUIRE(efd >= 0);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_DEL, static_cast<int32_t>(efd), 0U) ==
          ERR_ENOENT);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_MOD, static_cast<int32_t>(efd),
                        0x1000U) == ERR_EFAULT);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), 99U, static_cast<int32_t>(efd), kEdgePage) ==
          ERR_EINVAL);
    CHECK(sys_epoll_pwait(static_cast<int32_t>(epfd), kEdgePage, 0, 0, 0U, sizeof(uint64_t)) ==
          ERR_EINVAL);
    CHECK(sys_epoll_pwait(static_cast<int32_t>(epfd), 0x1000U, 1, 0, 0U, sizeof(uint64_t)) ==
          ERR_EFAULT);

    // timerfd_settime / timerfd_gettime error paths
    const int64_t tfd = sys_timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    REQUIRE(tfd >= 0);
    CHECK(sys_timerfd_gettime(999, kEdgePage) == ERR_EBADF);
    CHECK(sys_timerfd_gettime(static_cast<int32_t>(tfd), 0x1000U) == ERR_EFAULT);
    CHECK(sys_timerfd_settime(static_cast<int32_t>(tfd), 0U, 0x1000U, 0U) == ERR_EFAULT);
    linux_itimerspec bad_its{};
    bad_its.it_value.tv_nsec = 1000000000LL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kEdgePage, &bad_its,
                                     sizeof(bad_its)) == 0);
    CHECK(sys_timerfd_settime(static_cast<int32_t>(tfd), 0U, kEdgePage, 0U) == ERR_EINVAL);

    CHECK(sys_close(static_cast<uint64_t>(tfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(efd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(epfd)) == 0);
    sp.proc->address_space().unmap_user_page(kEdgePage);
    Kernel::MM::free_frame(frame);
}

TEST_CASE("EventLoop eventfd semaphore/overflow, timerfd disarm, and signalfd EAGAIN",
          "[ipc][eventloop][edge]") {
    init_event_p2_env();
    ScopedEventProc sp;
    Kernel::Process::Process::set_current(sp.proc);
    constexpr uintptr_t kPage = 0x20000000ULL;
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    // EventFd semaphore mode, short read/write, overflow, and EAGAIN
    const int64_t efd = sys_eventfd2(2U, EFD_NONBLOCK | EFD_SEMAPHORE);
    REQUIRE(efd >= 0);
    CHECK(sys_read(static_cast<uint64_t>(efd), kPage, 4U) == ERR_EINVAL);
    CHECK(sys_write(static_cast<uint64_t>(efd), kPage, 4U) == ERR_EINVAL);

    uint64_t val = 0xFFFFFFFFFFFFFFFFULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage, &val, sizeof(val)) == 0);
    CHECK(sys_write(static_cast<uint64_t>(efd), kPage, sizeof(val)) == ERR_EINVAL);

    val = 0xFFFFFFFFFFFFFFFEULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage, &val, sizeof(val)) == 0);
    CHECK(sys_write(static_cast<uint64_t>(efd), kPage, sizeof(val)) == ERR_EAGAIN);

    // Semaphore read decrements by 1 twice then returns EAGAIN
    CHECK(sys_read(static_cast<uint64_t>(efd), kPage, sizeof(val)) == 8);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &val, kPage, sizeof(val)) == 0);
    CHECK(val == 1ULL);
    CHECK(sys_read(static_cast<uint64_t>(efd), kPage, sizeof(val)) == 8);
    CHECK(sys_read(static_cast<uint64_t>(efd), kPage, sizeof(val)) == ERR_EAGAIN);
    CHECK(sys_close(static_cast<uint64_t>(efd)) == 0);

    // TimerFd short read, EAGAIN, and disarm
    const int64_t tfd = sys_timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    REQUIRE(tfd >= 0);
    CHECK(sys_read(static_cast<uint64_t>(tfd), kPage, 4U) == ERR_EINVAL);
    CHECK(sys_read(static_cast<uint64_t>(tfd), kPage, 8U) == ERR_EAGAIN);
    linux_itimerspec disarm{};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage, &disarm, sizeof(disarm)) ==
            0);
    CHECK(sys_timerfd_settime(static_cast<int32_t>(tfd), 0U, kPage, kPage + 64U) == 0);
    CHECK(sys_timerfd_gettime(static_cast<int32_t>(tfd), kPage + 64U) == 0);
    CHECK(sys_close(static_cast<uint64_t>(tfd)) == 0);

    // SignalFd short read and EAGAIN
    uint64_t mask = 1ULL << (Kernel::Process::SIG_TERM - 1U);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage, &mask, sizeof(mask)) == 0);
    const int64_t sfd = sys_signalfd4(-1, kPage, sizeof(mask), SFD_NONBLOCK);
    REQUIRE(sfd >= 0);
    CHECK(sys_read(static_cast<uint64_t>(sfd), kPage + 64U, 4U) == ERR_EINVAL);
    CHECK(sys_read(static_cast<uint64_t>(sfd), kPage + 64U, 128U) == ERR_EAGAIN);
    CHECK(sys_close(static_cast<uint64_t>(sfd)) == 0);

    sp.proc->address_space().unmap_user_page(kPage);
    Kernel::MM::free_frame(frame);
}
