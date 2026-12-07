// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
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
