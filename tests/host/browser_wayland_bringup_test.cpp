// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "net/af_unix.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "sync/Futex.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/event.hpp"
#include "uapi/fs.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPageBase = 0x00400000ULL;
constexpr uintptr_t kBufA = kUserPageBase + 0x000U;
constexpr uintptr_t kBufB = kUserPageBase + 0x200U;
constexpr uintptr_t kPairBuf = kUserPageBase + 0x400U;
constexpr uintptr_t kOptBuf = kUserPageBase + 0x500U;

void init_bringup_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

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
    Kernel::Sync::futex_reset();

    vfs_reset();
    rootfs_reset();
    devfs_reset();
    tmpfs_reset();
    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);
}

struct BringupUserProc final {
    Kernel::Process::Process* proc{nullptr};
    Kernel::Process::Process* prev{nullptr};
    uintptr_t scratch_pa{0U};

    BringupUserProc() noexcept
        : proc(Kernel::Process::Process::create(0U)), prev(Kernel::Process::Process::current()) {
        REQUIRE(proc != nullptr);
        auto as_res = Kernel::MM::AddressSpace::create();
        REQUIRE(as_res.is_ok());
        proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
        scratch_pa = Kernel::MM::alloc_frame();
        REQUIRE(scratch_pa != 0U);
        REQUIRE(proc->address_space().map_user_page(kUserPageBase, scratch_pa,
                                                    HAL::PageFlags::User | HAL::PageFlags::Read |
                                                        HAL::PageFlags::Write));
        Kernel::Process::Process::set_current(proc);
    }

    ~BringupUserProc() noexcept {
        Kernel::Process::Process::set_current(prev);
        if (proc != nullptr) {
            proc->address_space().unmap_user_page(kUserPageBase);
            proc->address_space().destroy();
            Kernel::Process::Process::destroy(*proc);
        }
        if (scratch_pa != 0U) {
            Kernel::MM::free_frame(scratch_pa);
        }
    }

    BringupUserProc(const BringupUserProc&) = delete;
    BringupUserProc& operator=(const BringupUserProc&) = delete;
    BringupUserProc(BringupUserProc&&) = delete;
    BringupUserProc& operator=(BringupUserProc&&) = delete;

    [[nodiscard]] uintptr_t root() const noexcept { return proc->address_space().root_paddr(); }
};

TEST_CASE("Browser bring-up: 32 GiB PartitionAlloc PROT_NONE reservation, mprotect, and munmap",
          "[browser][vm][wayland]") {
    init_bringup_env();
    BringupUserProc p;

    // Warm up slab/heap allocations before recording PFA baseline.
    constexpr uint64_t kReserveSize = 32ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kTrimPrefix = 4ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kTrimSuffix = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kCommitLen = 64ULL * 1024ULL;

    const int64_t warm_va = sys_mmap(0U, kReserveSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1), 0U);
    REQUIRE(warm_va > 0);
    REQUIRE(sys_munmap(static_cast<uintptr_t>(warm_va), kReserveSize) == 0);

    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    // Reserve a 32 GiB PROT_NONE virtual span (Chromium PartitionAlloc GigaCage pattern).
    const int64_t base_va = sys_mmap(0U, kReserveSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1), 0U);
    REQUIRE(base_va > 0);
    const auto va = static_cast<uintptr_t>(base_va);
    REQUIRE(va >= 0x0000000080000000ULL);
    REQUIRE(va + kReserveSize <= Kernel::MM::user_addr_space_limit());

    // Trim prefix (4 MiB) and suffix (16 GiB) via munmap, leaving 16 GiB active.
    REQUIRE(sys_munmap(va, kTrimPrefix) == 0);
    REQUIRE(sys_munmap(va + kReserveSize - kTrimSuffix, kTrimSuffix) == 0);

    // Commit a 64 KiB sub-window via mprotect(PROT_READ | PROT_WRITE) and unmap the rest.
    const uintptr_t active_va = va + kTrimPrefix;
    REQUIRE(sys_mprotect(active_va, kCommitLen, PROT_READ | PROT_WRITE) == 0);

    const uint64_t remaining = kReserveSize - kTrimPrefix - kTrimSuffix;
    REQUIRE(sys_munmap(active_va, remaining) == 0);
    REQUIRE(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("Browser bring-up: AF_UNIX SOCK_SEQPACKET socketpair and SO_PASSCRED",
          "[browser][ipc][wayland]") {
    init_bringup_env();
    BringupUserProc p;

    constexpr int32_t kSolSocket = 1;
    constexpr int32_t kSoPassCred = 16;
    constexpr int32_t kSoReuseAddr = 2;
    constexpr int32_t kSoKeepAlive = 9;

    REQUIRE(sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, kPairBuf) ==
            0);
    int32_t sv[2]{-1, -1};
    REQUIRE(Kernel::MM::copy_from_user(p.root(), sv, kPairBuf, sizeof(sv)) == 0);
    REQUIRE(sv[0] >= 3);
    REQUIRE(sv[1] >= 3);

    const int32_t one = 1;
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kOptBuf, &one, sizeof(one)) == 0);
    REQUIRE(sys_setsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoPassCred, kOptBuf,
                           sizeof(one)) == 0);
    REQUIRE(sys_setsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoReuseAddr, kOptBuf,
                           sizeof(one)) == 0);
    REQUIRE(sys_setsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoKeepAlive, kOptBuf,
                           sizeof(one)) == 0);

    // Verify discrete packet-boundary preservation on SOCK_SEQPACKET.
    const uint8_t pkt1[4]{0x11U, 0x22U, 0x33U, 0x44U};
    const uint8_t pkt2[3]{0xAAU, 0xBBU, 0xCCU};
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, pkt1, sizeof(pkt1)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(sv[0]), kBufA, sizeof(pkt1)) == sizeof(pkt1));
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, pkt2, sizeof(pkt2)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(sv[0]), kBufA, sizeof(pkt2)) == sizeof(pkt2));

    uint8_t rx[16]{};
    REQUIRE(sys_read(static_cast<uint64_t>(sv[1]), kBufB, sizeof(rx)) == sizeof(pkt1));
    REQUIRE(Kernel::MM::copy_from_user(p.root(), rx, kBufB, sizeof(pkt1)) == 0);
    REQUIRE(std::memcmp(rx, pkt1, sizeof(pkt1)) == 0);

    REQUIRE(sys_read(static_cast<uint64_t>(sv[1]), kBufB, sizeof(rx)) == sizeof(pkt2));
    REQUIRE(Kernel::MM::copy_from_user(p.root(), rx, kBufB, sizeof(pkt2)) == 0);
    REQUIRE(std::memcmp(rx, pkt2, sizeof(pkt2)) == 0);

    REQUIRE(sys_close(static_cast<uint64_t>(sv[0])) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(sv[1])) == 0);
}

TEST_CASE("Browser bring-up: anonymous VMA coalescing and O(mapped) multi-GiB madvise",
          "[browser][vma][madvise]") {
    init_bringup_env();
    BringupUserProc p;

    constexpr uint64_t kCageSize = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kStep = 16ULL * 1024ULL;

    // GWP-ASan passes fd=0 with MAP_ANONYMOUS; Linux ignores fd for anonymous mappings.
    const int64_t raw = sys_mmap(0U, kCageSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, 0ULL, 0ULL);
    REQUIRE(raw > 0);
    const auto base = static_cast<uintptr_t>(raw);
    REQUIRE(p.proc->address_space().vma_count() == 1U);

    // Repeated adjacent mprotect commits must coalesce into a single RW VMA + single PROT_NONE
    // tail.
    for (uint64_t i = 0U; i < 64U; ++i) {
        REQUIRE(sys_mprotect(base + (i * kStep), kStep, PROT_READ | PROT_WRITE) == 0);
    }
    REQUIRE(p.proc->address_space().vma_count() == 2U);

    // Repeating an identical mprotect must be a no-op without splitting VMAs.
    REQUIRE(sys_mprotect(base + kStep, kStep, PROT_READ | PROT_WRITE) == 0);
    REQUIRE(p.proc->address_space().vma_count() == 2U);

    // MADV_DONTNEED across the entire 16 GiB sparse reservation must finish in O(mapped) time.
    REQUIRE(sys_madvise(base, kCageSize, MADV_DONTNEED) == 0);
    REQUIRE(sys_munmap(base, kCageSize) == 0);
    REQUIRE(p.proc->address_space().vma_count() == 0U);
}

TEST_CASE("Browser bring-up: EPOLLET re-triggers on rapid drain-and-refill and scales >64 watches",
          "[browser][epoll][ipc]") {
    init_bringup_env();
    BringupUserProc p;

    const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
    REQUIRE(epfd >= 0);

    // AF_UNIX socketpair watched with EPOLLET | EPOLLIN | EPOLLOUT
    REQUIRE(sys_socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, kPairBuf) == 0);
    int32_t sv[2]{-1, -1};
    REQUIRE(Kernel::MM::copy_from_user(p.root(), sv, kPairBuf, sizeof(sv)) == 0);

    linux_epoll_event ev{.events = EPOLLIN | EPOLLOUT | EPOLLET, ._pad = 0U, .data = 0x1111ULL};
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, &ev, sizeof(ev)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, sv[1], kBufA) == 0);

    // Initial EPOLLOUT edge fires once, then suppresses on second poll.
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 1);
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 0);

    // Message 1 arrives -> EPOLLET fires EPOLLIN once, suppresses while unread.
    const uint8_t msg1[4]{'M', 'O', 'J', '1'};
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, msg1, sizeof(msg1)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(sv[0]), kBufA, sizeof(msg1)) == sizeof(msg1));
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 1);
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 0);

    // Drain message 1 AND immediately send message 2 before the next epoll_pwait (Mojo pattern).
    REQUIRE(sys_read(static_cast<uint64_t>(sv[1]), kBufA, sizeof(msg1)) == sizeof(msg1));
    const uint8_t msg2[4]{'M', 'O', 'J', '2'};
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, msg2, sizeof(msg2)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(sv[0]), kBufA, sizeof(msg2)) == sizeof(msg2));
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 1);
    REQUIRE(sys_read(static_cast<uint64_t>(sv[1]), kBufA, sizeof(msg2)) == sizeof(msg2));

    // Verify >64 concurrent epoll watches (browser IO thread scales past the old 64-watch limit).
    int32_t efds[72]{};
    for (int i = 0; i < 72; ++i) {
        const int64_t efd = sys_eventfd2(0U, EFD_NONBLOCK | EFD_CLOEXEC);
        REQUIRE(efd >= 0);
        efds[i] = static_cast<int32_t>(efd);
        linux_epoll_event eev{
            .events = EPOLLIN | EPOLLET,
            ._pad = 0U,
            .data = static_cast<uint64_t>(0x2000 + i),
        };
        REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, &eev, sizeof(eev)) == 0);
        REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, efds[i], kBufA) == 0);
    }

    // Signal the 72nd eventfd, drain it, and immediately re-signal it before next epoll_pwait.
    const uint64_t one = 1ULL;
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, &one, sizeof(one)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(efds[71]), kBufA, sizeof(one)) == sizeof(one));
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 1);
    REQUIRE(sys_read(static_cast<uint64_t>(efds[71]), kBufA, sizeof(one)) == sizeof(one));
    REQUIRE(Kernel::MM::copy_to_user(p.root(), kBufA, &one, sizeof(one)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(efds[71]), kBufA, sizeof(one)) == sizeof(one));
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kBufB, 4, 0, 0U, 0U) == 1);

    for (int i = 0; i < 72; ++i) {
        REQUIRE(sys_close(static_cast<uint64_t>(efds[i])) == 0);
    }
    REQUIRE(sys_close(static_cast<uint64_t>(sv[0])) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(sv[1])) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(epfd)) == 0);
}

TEST_CASE("Browser bring-up: scheduler timer and poll sleep queues wake cleanly",
          "[browser][sched][sleep]") {
    init_bringup_env();
    Kernel::Scheduler::init();

    auto* const p_timer = Kernel::Process::Process::create(0U);
    auto* const p_early = Kernel::Process::Process::create(0U);
    auto* const p_poll = Kernel::Process::Process::create(0U);
    REQUIRE(p_timer != nullptr);
    REQUIRE(p_early != nullptr);
    REQUIRE(p_poll != nullptr);

    // Park two timer waiters with distinct deadlines and one poll waiter.
    Kernel::Scheduler::park_timer_waiter(p_timer, 5000ULL);
    Kernel::Scheduler::park_timer_waiter(p_early, 10000ULL);
    Kernel::Scheduler::park_poll_waiter(p_poll);

    REQUIRE(p_timer->state() == Kernel::Process::ProcessState::Blocked);
    REQUIRE(p_early->state() == Kernel::Process::ProcessState::Blocked);
    REQUIRE(p_poll->state() == Kernel::Process::ProcessState::Blocked);
    REQUIRE_FALSE(Kernel::Scheduler::has_ready_processes());

    // Before 5000ns, neither timer waiter wakes.
    Kernel::Scheduler::wake_expired_timer_waiters(4999ULL);
    REQUIRE(p_timer->state() == Kernel::Process::ProcessState::Blocked);
    REQUIRE(p_early->state() == Kernel::Process::ProcessState::Blocked);

    // At 5000ns, only p_timer wakes to Ready.
    Kernel::Scheduler::wake_expired_timer_waiters(5000ULL);
    REQUIRE(p_timer->state() == Kernel::Process::ProcessState::Ready);
    REQUIRE(p_early->state() == Kernel::Process::ProcessState::Blocked);
    REQUIRE(Kernel::Scheduler::has_ready_processes());

    // Early wakeup (e.g. futex_wake) immediately removes p_early from g_timer_wq.
    Kernel::Scheduler::enqueue(p_early);
    REQUIRE(p_early->state() == Kernel::Process::ProcessState::Ready);
    REQUIRE(p_early->active_wait_queue() == nullptr);

    // Instant IPC wakeup wakes p_poll from g_poll_wq.
    Kernel::Scheduler::wake_poll_waiters();
    REQUIRE(p_poll->state() == Kernel::Process::ProcessState::Ready);
    REQUIRE(p_poll->active_wait_queue() == nullptr);

    Kernel::Scheduler::remove(p_timer);
    Kernel::Scheduler::remove(p_early);
    Kernel::Scheduler::remove(p_poll);
    Kernel::Process::Process::destroy(*p_timer);
    Kernel::Process::Process::destroy(*p_early);
    Kernel::Process::Process::destroy(*p_poll);
}

} // namespace
