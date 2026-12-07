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
constexpr uintptr_t kBufC = kUserPageBase + 0x400U;
constexpr uintptr_t kStructA = kUserPageBase + 0x600U;
constexpr uintptr_t kStructB = kUserPageBase + 0x800U;
constexpr uintptr_t kCtrlA = kUserPageBase + 0xA00U;
constexpr uintptr_t kCtrlB = kUserPageBase + 0xC00U;
constexpr uintptr_t kBadAddr = kUserPageBase + 0x8000U;

void init_wayland_host_env() noexcept {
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

struct ScopedUserProc final {
    Kernel::Process::Process* proc{nullptr};
    Kernel::Process::Process* prev{nullptr};
    uintptr_t scratch_pa{0U};

    ScopedUserProc() noexcept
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

    ~ScopedUserProc() noexcept {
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

    ScopedUserProc(const ScopedUserProc&) = delete;
    ScopedUserProc& operator=(const ScopedUserProc&) = delete;
    ScopedUserProc(ScopedUserProc&&) = delete;
    ScopedUserProc& operator=(ScopedUserProc&&) = delete;

    [[nodiscard]] uintptr_t root() const noexcept { return proc->address_space().root_paddr(); }

    void activate() const noexcept { Kernel::Process::Process::set_current(proc); }

    void write_str(uintptr_t va, const char* str) const noexcept {
        REQUIRE(Kernel::MM::copy_to_user(root(), va, str, std::strlen(str) + 1U) == 0);
    }
};

void send_with_fd(const ScopedUserProc& ctx, int32_t sock_fd, const char* payload,
                  size_t payload_len, int32_t pass_fd, int64_t expected_rc) noexcept {
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kBufA, payload, payload_len) == 0);
    const linux_iovec iov{.iov_base = kBufA, .iov_len = payload_len};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &iov, sizeof(iov)) == 0);

    uint8_t ctrl[32]{};
    const size_t cmsg_len = sizeof(linux_cmsghdr) + sizeof(int32_t);
    const size_t ctrl_len = cmsg_align(cmsg_len);
    const linux_cmsghdr hdr{
        .cmsg_len = cmsg_len,
        .cmsg_level = SOL_SOCKET,
        .cmsg_type = SCM_RIGHTS,
    };
    std::memcpy(ctrl, &hdr, sizeof(hdr));
    std::memcpy(ctrl + sizeof(hdr), &pass_fd, sizeof(pass_fd));
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kCtrlA, ctrl, ctrl_len) == 0);

    const linux_msghdr msg{
        .msg_name = nullptr,
        .msg_namelen = 0U,
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<void*>(kStructA),
        .msg_iovlen = 1U,
        .msg_control = reinterpret_cast<void*>(kCtrlA),
        .msg_controllen = ctrl_len,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructB, &msg, sizeof(msg)) == 0);
    CHECK(sys_sendmsg(static_cast<uint64_t>(sock_fd), kStructB, 0U) == expected_rc);
}

} // namespace

TEST_CASE("Wayland ABI: SCM_RIGHTS over AF_UNIX stream/dgram, CLOEXEC, CTRUNC, and framing",
          "[wayland][scm_rights][af_unix]") {
    init_wayland_host_env();

    // Verify UAPI struct ABI constants
    CHECK(sizeof(linux_epoll_event) == 16U);
    CHECK(offsetof(linux_epoll_event, data) == 8U);
    CHECK(sizeof(linux_itimerspec) == 32U);
    CHECK(sizeof(linux_cmsghdr) == 16U);

    {
        ScopedUserProc ctx;

        // Create SOCK_STREAM socketpair
        constexpr auto kStreamNb = static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) |
                                                        static_cast<uint32_t>(SOCK_NONBLOCK));
        REQUIRE(sys_socketpair(AF_UNIX, kStreamNb, 0, kStructA) == 0);
        int32_t sp[2]{-1, -1};
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), sp, kStructA, sizeof(sp)) == 0);
        REQUIRE(sp[0] >= 0);
        REQUIRE(sp[1] >= 0);

        // Create a memfd and write known data into it
        ctx.write_str(kBufC, "wl_shm_test");
        const int64_t mfd = sys_memfd_create(kBufC, MFD_CLOEXEC);
        REQUIRE(mfd >= 0);
        REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kBufB, "PIXELDATA", 9U) == 0);
        REQUIRE(sys_write(static_cast<uint64_t>(mfd), kBufB, 9U) == 9);

        // Send two back-to-back messages with SCM_RIGHTS to verify stream boundary framing
        send_with_fd(ctx, sp[0], "A1", 2U, static_cast<int32_t>(mfd), 2);
        send_with_fd(ctx, sp[0], "B2", 2U, static_cast<int32_t>(mfd), 2);

        // First recvmsg with MSG_CMSG_CLOEXEC must NOT coalesce past the second rights batch
        const linux_iovec riov{.iov_base = kBufB, .iov_len = 16U};
        REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &riov, sizeof(riov)) == 0);
        const size_t ctrl_cap = cmsg_align(sizeof(linux_cmsghdr) + sizeof(int32_t));
        linux_msghdr rmsg{
            .msg_name = nullptr,
            .msg_namelen = 0U,
            ._pad0 = 0U,
            .msg_iov = reinterpret_cast<void*>(kStructA),
            .msg_iovlen = 1U,
            .msg_control = reinterpret_cast<void*>(kCtrlB),
            .msg_controllen = ctrl_cap,
            .msg_flags = 0,
            ._pad1 = 0U,
        };
        REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructB, &rmsg, sizeof(rmsg)) == 0);
        REQUIRE(sys_recvmsg(static_cast<uint64_t>(sp[1]), kStructB, MSG_CMSG_CLOEXEC) == 2);

        char got[8]{};
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), got, kBufB, 2U) == 0);
        CHECK(std::memcmp(got, "A1", 2U) == 0);

        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &rmsg, kStructB, sizeof(rmsg)) == 0);
        CHECK((static_cast<uint32_t>(rmsg.msg_flags) & static_cast<uint32_t>(MSG_CTRUNC)) == 0U);
        CHECK(rmsg.msg_controllen == ctrl_cap);

        uint8_t rctrl[32]{};
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), rctrl, kCtrlB, ctrl_cap) == 0);
        linux_cmsghdr rcmsg{};
        int32_t recvd_fd = -1;
        std::memcpy(&rcmsg, rctrl, sizeof(rcmsg));
        std::memcpy(&recvd_fd, rctrl + sizeof(rcmsg), sizeof(recvd_fd));
        CHECK(rcmsg.cmsg_level == SOL_SOCKET);
        CHECK(rcmsg.cmsg_type == SCM_RIGHTS);
        REQUIRE(recvd_fd >= 0);
        CHECK(recvd_fd != mfd);

        // MSG_CMSG_CLOEXEC must set FD_CLOEXEC on received FD
        CHECK(sys_fcntl(static_cast<uint64_t>(recvd_fd), F_GETFD, 0U) == 1);

        // Verify received FD points to the exact same memfd file content
        REQUIRE(sys_lseek(static_cast<uint64_t>(recvd_fd), 0, SEEK_SET) == 0);
        REQUIRE(sys_read(static_cast<uint64_t>(recvd_fd), kBufC, 9U) == 9);
        char read_back[16]{};
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), read_back, kBufC, 9U) == 0);
        CHECK(std::memcmp(read_back, "PIXELDATA", 9U) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(recvd_fd)) == 0);

        // Second recvmsg with too-small msg_controllen must set MSG_CTRUNC without leaking FDs
        rmsg.msg_control = reinterpret_cast<void*>(kCtrlB);
        rmsg.msg_controllen = 8U; // smaller than sizeof(linux_cmsghdr) + sizeof(int32_t)
        rmsg.msg_flags = 0;
        REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructB, &rmsg, sizeof(rmsg)) == 0);
        REQUIRE(sys_recvmsg(static_cast<uint64_t>(sp[1]), kStructB, 0U) == 2);
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &rmsg, kStructB, sizeof(rmsg)) == 0);
        CHECK((static_cast<uint32_t>(rmsg.msg_flags) & static_cast<uint32_t>(MSG_CTRUNC)) != 0U);
        CHECK(rmsg.msg_controllen == 0U);

        // Invalid FD in SCM_RIGHTS returns ERR_EBADF
        send_with_fd(ctx, sp[0], "X", 1U, 99, ERR_EBADF);

        // Leave an unread FD queued in socket and close both ends: must clean up cleanly
        send_with_fd(ctx, sp[0], "U", 1U, static_cast<int32_t>(mfd), 1);
        REQUIRE(sys_close(static_cast<uint64_t>(mfd)) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(sp[0])) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(sp[1])) == 0);

        // Also test SOCK_DGRAM SCM_RIGHTS
        constexpr auto kDgramNb = static_cast<int32_t>(static_cast<uint32_t>(SOCK_DGRAM) |
                                                       static_cast<uint32_t>(SOCK_NONBLOCK));
        REQUIRE(sys_socketpair(AF_UNIX, kDgramNb, 0, kStructA) == 0);
        int32_t dg[2]{-1, -1};
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), dg, kStructA, sizeof(dg)) == 0);
        const int64_t efd = sys_eventfd2(7U, EFD_NONBLOCK | EFD_CLOEXEC);
        REQUIRE(efd >= 0);
        send_with_fd(ctx, dg[0], "DG", 2U, static_cast<int32_t>(efd), 2);
        REQUIRE(sys_close(static_cast<uint64_t>(efd)) == 0);

        REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &riov, sizeof(riov)) == 0);
        rmsg.msg_control = reinterpret_cast<void*>(kCtrlB);
        rmsg.msg_controllen = ctrl_cap;
        rmsg.msg_flags = 0;
        REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructB, &rmsg, sizeof(rmsg)) == 0);
        REQUIRE(sys_recvmsg(static_cast<uint64_t>(dg[1]), kStructB, 0U) == 2);
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), rctrl, kCtrlB, ctrl_cap) == 0);
        int32_t dg_efd = -1;
        std::memcpy(&dg_efd, rctrl + sizeof(linux_cmsghdr), sizeof(dg_efd));
        REQUIRE(dg_efd >= 0);
        CHECK(sys_fcntl(static_cast<uint64_t>(dg_efd), F_GETFD, 0U) == 0); // no MSG_CMSG_CLOEXEC
        REQUIRE(sys_read(static_cast<uint64_t>(dg_efd), kBufC, 8U) == 8);
        uint64_t counter = 0ULL;
        REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &counter, kBufC, sizeof(counter)) == 0);
        CHECK(counter == 7ULL);
        REQUIRE(sys_close(static_cast<uint64_t>(dg_efd)) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(dg[0])) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(dg[1])) == 0);
    }
}

TEST_CASE("Wayland ABI: memfd_create and cross-process MAP_SHARED zero-copy pages on tmpfs",
          "[wayland][memfd][tmpfs][mmap]") {
    init_wayland_host_env();

    // Warm up slab caches for Process / SharedProcessState / FdTable
    { ScopedUserProc warmup; }
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    {
        ScopedUserProc proc_a;
        ScopedUserProc proc_b;

        proc_a.activate();
        CHECK(sys_memfd_create(kBadAddr, 0U) == ERR_EFAULT);
        proc_a.write_str(kBufA, "wl_pool");
        CHECK(sys_memfd_create(kBufA, 0xFFFFU) == ERR_EINVAL);

        const int64_t mfd_a = sys_memfd_create(kBufA, MFD_CLOEXEC);
        REQUIRE(mfd_a >= 0);
        CHECK(sys_fcntl(static_cast<uint64_t>(mfd_a), F_GETFD, 0U) == 1);

        // Size > 32 pages (36 pages = 144 KiB) to also exercise TmpfsNode::m_indirect
        constexpr uint64_t kLargeSize = 36ULL * 4096ULL;
        REQUIRE(sys_ftruncate(static_cast<uint64_t>(mfd_a), static_cast<int64_t>(kLargeSize)) == 0);

        // Map MAP_SHARED in Process A
        const int64_t map_a = sys_mmap(0U, kLargeSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                                       static_cast<uint64_t>(mfd_a), 0ULL);
        REQUIRE(map_a > 0);

        // Share the exact same KernelHandle* into Process B (simulating SCM_RIGHTS handoff)
        auto* const file_a = proc_a.proc->fds().at(static_cast<size_t>(mfd_a))->handle();
        REQUIRE(file_a != nullptr);
        file_a->retain();
        proc_b.activate();
        const int mfd_b = proc_b.proc->fds().allocate(proc_b.proc->rlim_nofile().rlim_cur);
        REQUIRE(mfd_b >= 0);
        REQUIRE(proc_b.proc->fds().install(static_cast<size_t>(mfd_b), file_a, 0U));

        const int64_t map_b = sys_mmap(0U, kLargeSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                                       static_cast<uint64_t>(mfd_b), 0ULL);
        REQUIRE(map_b > 0);

        // Close both FDs before faulting pages — MAP_SHARED VMAs must retain the inode!
        proc_a.activate();
        REQUIRE(sys_close(static_cast<uint64_t>(mfd_a)) == 0);
        proc_b.activate();
        REQUIRE(sys_close(static_cast<uint64_t>(mfd_b)) == 0);

        // Fault both page 0 (direct) and page 34 (indirect) in Process A and Process B
        for (const uint64_t off : {0ULL, 34ULL * 4096ULL}) {
            uintptr_t pa_a = 0U;
            uintptr_t pa_b = 0U;
            REQUIRE(Kernel::MM::AddressSpace::resolve_file_backed_page(
                proc_a.root(), static_cast<uintptr_t>(map_a) + static_cast<uintptr_t>(off), true,
                false, pa_a));
            REQUIRE(Kernel::MM::AddressSpace::resolve_file_backed_page(
                proc_b.root(), static_cast<uintptr_t>(map_b) + static_cast<uintptr_t>(off), true,
                false, pa_b));
            CHECK(pa_a != 0U);
            CHECK(pa_a == pa_b); // Exact same physical frame shared zero-copy!

            // Write via Process A, read via Process B
            const uint32_t magic = 0xCAFE0000U | static_cast<uint32_t>(off >> 12U);
            REQUIRE(Kernel::MM::copy_to_user(
                        proc_a.root(), static_cast<uintptr_t>(map_a) + static_cast<uintptr_t>(off),
                        &magic, sizeof(magic)) == 0);
            uint32_t observed = 0U;
            REQUIRE(Kernel::MM::copy_from_user(proc_b.root(), &observed,
                                               static_cast<uintptr_t>(map_b) +
                                                   static_cast<uintptr_t>(off),
                                               sizeof(observed)) == 0);
            CHECK(observed == magic);
        }
    }
    // After both processes tear down, every tmpfs page + indirect table must be freed
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("Wayland ABI: eventfd2, timerfd, and epoll_create1/ctl/pwait semantics",
          "[wayland][epoll][eventfd][timerfd]") {
    init_wayland_host_env();
    ScopedUserProc ctx;

    // 1. eventfd2 (normal counter + EFD_SEMAPHORE + EFD_NONBLOCK + EFD_CLOEXEC)
    CHECK(sys_eventfd2(0U, 0xFFFFU) == ERR_EINVAL);
    const int64_t efd = sys_eventfd2(2U, EFD_NONBLOCK | EFD_CLOEXEC);
    REQUIRE(efd >= 0);
    CHECK(sys_fcntl(static_cast<uint64_t>(efd), F_GETFD, 0U) == 1);

    uint64_t val = 5ULL;
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kBufA, &val, sizeof(val)) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(efd), kBufA, sizeof(val)) == 8);
    // Overflow write (UINT64_MAX) rejected with EINVAL
    const uint64_t max_u64 = UINT64_MAX;
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kBufA, &max_u64, sizeof(max_u64)) == 0);
    CHECK(sys_write(static_cast<uint64_t>(efd), kBufA, sizeof(max_u64)) == ERR_EINVAL);

    val = 0ULL;
    REQUIRE(sys_read(static_cast<uint64_t>(efd), kBufB, sizeof(val)) == 8);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &val, kBufB, sizeof(val)) == 0);
    CHECK(val == 7ULL);
    // Now empty -> EAGAIN
    CHECK(sys_read(static_cast<uint64_t>(efd), kBufB, sizeof(val)) == ERR_EAGAIN);

    // Semaphore mode decrements by 1 per read
    const int64_t sem_efd = sys_eventfd2(2U, EFD_SEMAPHORE | EFD_NONBLOCK);
    REQUIRE(sem_efd >= 0);
    REQUIRE(sys_read(static_cast<uint64_t>(sem_efd), kBufB, 8U) == 8);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &val, kBufB, 8U) == 0);
    CHECK(val == 1ULL);
    REQUIRE(sys_read(static_cast<uint64_t>(sem_efd), kBufB, 8U) == 8);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &val, kBufB, 8U) == 0);
    CHECK(val == 1ULL);
    CHECK(sys_read(static_cast<uint64_t>(sem_efd), kBufB, 8U) == ERR_EAGAIN);

    // 2. timerfd_create / timerfd_settime / timerfd_gettime
    CHECK(sys_timerfd_create(99, 0U) == ERR_EINVAL);
    CHECK(sys_timerfd_create(1, 0xFFFFU) == ERR_EINVAL);
    const int64_t tfd = sys_timerfd_create(1 /*CLOCK_MONOTONIC*/, TFD_NONBLOCK | TFD_CLOEXEC);
    REQUIRE(tfd >= 0);
    CHECK(sys_fcntl(static_cast<uint64_t>(tfd), F_GETFD, 0U) == 1);
    // Disarmed read -> EAGAIN
    CHECK(sys_read(static_cast<uint64_t>(tfd), kBufB, 8U) == ERR_EAGAIN);

    // Arm periodic 100ms timer (freq = 62.5 MHz => 6,250,000 ticks per 100ms)
    const linux_itimerspec spec{
        .it_interval = {.tv_sec = 0, .tv_nsec = 100'000'000},
        .it_value = {.tv_sec = 0, .tv_nsec = 100'000'000},
    };
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &spec, sizeof(spec)) == 0);
    REQUIRE(sys_timerfd_settime(static_cast<int32_t>(tfd), 0U, kStructA, kStructB) == 0);

    // Before expiry: gettime shows remaining ~100ms, read returns EAGAIN
    linux_itimerspec cur{};
    REQUIRE(sys_timerfd_gettime(static_cast<int32_t>(tfd), kStructB) == 0);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &cur, kStructB, sizeof(cur)) == 0);
    CHECK(cur.it_value.tv_nsec > 0);
    CHECK(cur.it_interval.tv_nsec == 100'000'000);
    CHECK(sys_read(static_cast<uint64_t>(tfd), kBufB, 8U) == ERR_EAGAIN);

    // Advance mock clock by 250ms (2 expirations: at 100ms and 200ms)
    const uint64_t ticks_per_100ms = HAL::Platform::timer_frequency_hz() / 10ULL;
    HostTest::advance_timer_ticks((ticks_per_100ms * 2ULL) + (ticks_per_100ms / 2ULL));

    // 3. epoll_create1 / epoll_ctl / epoll_pwait
    CHECK(sys_epoll_create1(0xFFFFU) == ERR_EINVAL);
    const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
    REQUIRE(epfd >= 0);
    CHECK(sys_fcntl(static_cast<uint64_t>(epfd), F_GETFD, 0U) == 1);

    // Self-watch rejected with EINVAL
    linux_epoll_event ev{.events = EPOLLIN, ._pad = 0U, .data = 42ULL};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &ev, sizeof(ev)) == 0);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(epfd),
                        kStructA) == ERR_EINVAL);

    // Add timerfd + eventfd (with EPOLLET)
    ev = linux_epoll_event{.events = EPOLLIN, ._pad = 0U, .data = 0x1111ULL};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &ev, sizeof(ev)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(tfd),
                          kStructA) == 0);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(tfd),
                        kStructA) == ERR_EEXIST);

    ev = linux_epoll_event{.events = EPOLLIN | EPOLLET, ._pad = 0U, .data = 0x2222ULL};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &ev, sizeof(ev)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(efd),
                          kStructA) == 0);

    // epoll_pwait(timeout=0) must return timerfd ready (eventfd is currently 0)
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 1);
    linux_epoll_event out_evs[4]{};
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), out_evs, kStructB, sizeof(linux_epoll_event)) ==
            0);
    CHECK((out_evs[0].events & EPOLLIN) != 0U);
    CHECK(out_evs[0].data == 0x1111ULL);

    // Reading timerfd returns 2 expirations and clears readiness
    REQUIRE(sys_read(static_cast<uint64_t>(tfd), kBufB, 8U) == 8);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &val, kBufB, 8U) == 0);
    CHECK(val == 2ULL);
    CHECK(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 0);

    // Signal eventfd -> EPOLLET fires once, then suppresses until drained and re-signaled
    val = 1ULL;
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kBufA, &val, 8U) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(efd), kBufA, 8U) == 8);
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 1);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), out_evs, kStructB, sizeof(linux_epoll_event)) ==
            0);
    CHECK(out_evs[0].data == 0x2222ULL);
    CHECK(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 0);

    // Test EPOLLONESHOT via EPOLL_CTL_MOD
    ev = linux_epoll_event{.events = EPOLLIN | EPOLLONESHOT, ._pad = 0U, .data = 0x3333ULL};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &ev, sizeof(ev)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_MOD, static_cast<int32_t>(efd),
                          kStructA) == 0);
    REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 1);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), out_evs, kStructB, sizeof(linux_epoll_event)) ==
            0);
    CHECK(out_evs[0].data == 0x3333ULL);
    // Disarmed by EPOLLONESHOT even though eventfd still has count == 1
    CHECK(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 0);

    // Delete & missing FD errors
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_DEL, static_cast<int32_t>(tfd),
                          0U) == 0);
    CHECK(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_DEL, static_cast<int32_t>(tfd), 0U) ==
          ERR_ENOENT);

    // Close watched efd without DEL -> epoll auto-evicts without crashing
    REQUIRE(sys_close(static_cast<uint64_t>(efd)) == 0);
    CHECK(sys_epoll_pwait(static_cast<int32_t>(epfd), kStructB, 4, 0, 0U, 0U) == 0);

    REQUIRE(sys_close(static_cast<uint64_t>(sem_efd)) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(tfd)) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(epfd)) == 0);
}

TEST_CASE("Wayland ABI: CLONE_THREAD SharedProcessState and sys_futex semantics",
          "[wayland][threads][futex]") {
    init_wayland_host_env();

    // Warm up slab caches for Process / SharedProcessState / EventFd
    {
        ScopedUserProc warmup;
        const int64_t tmp_efd = sys_eventfd2(0U, EFD_NONBLOCK);
        REQUIRE(tmp_efd >= 0);
        REQUIRE(sys_close(static_cast<uint64_t>(tmp_efd)) == 0);
    }
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    {
        ScopedUserProc leader;
        auto* const sibling = Kernel::Process::Process::create_thread(*leader.proc);
        REQUIRE(sibling != nullptr);

        // Thread group invariants
        CHECK(sibling->is_thread());
        CHECK(!leader.proc->is_thread());
        CHECK(sibling->tgid() == leader.proc->pid());
        CHECK(sibling->pid() != leader.proc->pid());
        CHECK(sibling->address_space().root_paddr() == leader.proc->address_space().root_paddr());
        CHECK(&sibling->fds() == &leader.proc->fds());
        CHECK(&sibling->signals() == &leader.proc->signals());

        // FD opened by sibling is immediately visible to leader
        Kernel::Process::Process::set_current(sibling);
        const int64_t efd = sys_eventfd2(42U, EFD_NONBLOCK);
        REQUIRE(efd >= 0);

        leader.activate();
        REQUIRE(sys_read(static_cast<uint64_t>(efd), kBufA, 8U) == 8);
        uint64_t got = 0ULL;
        REQUIRE(Kernel::MM::copy_from_user(leader.root(), &got, kBufA, sizeof(got)) == 0);
        CHECK(got == 42ULL);
        REQUIRE(sys_close(static_cast<uint64_t>(efd)) == 0);

        // Futex error paths & immediate returns
        CHECK(sys_futex(kBufA + 1U, FUTEX_WAIT, 0U, 0U, 0U, 0U) == ERR_EINVAL); // unaligned
        CHECK(sys_futex(kBufA, 99U, 0U, 0U, 0U, 0U) == ERR_ENOSYS);             // unknown op

        const uint32_t word = 123U;
        REQUIRE(Kernel::MM::copy_to_user(leader.root(), kBufA, &word, sizeof(word)) == 0);
        // Mismatch returns ERR_EAGAIN immediately
        CHECK(sys_futex(kBufA, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 999U, 0U, 0U, 0U) == ERR_EAGAIN);
        // Zero timeout on matching value returns ERR_ETIMEDOUT immediately
        const linux_timespec zero_ts{.tv_sec = 0, .tv_nsec = 0};
        REQUIRE(Kernel::MM::copy_to_user(leader.root(), kStructA, &zero_ts, sizeof(zero_ts)) == 0);
        CHECK(sys_futex(kBufA, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 123U, kStructA, 0U, 0U) ==
              ERR_ETIMEDOUT);
        // FUTEX_WAKE with no waiters returns 0
        CHECK(sys_futex(kBufA, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1U, 0U, 0U, 0U) == 0);

        // Destroy sibling first, then leader via RAII destructor
        Kernel::Process::Process::destroy(*sibling);
    }
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("Wayland ABI: Root session leader teardown reaps zombie session children",
          "[wayland][process][session]") {
    init_wayland_host_env();

    { ScopedUserProc warmup; }
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_procs = Kernel::Process::Process::active_count();

    {
        ScopedUserProc leader;
        REQUIRE(leader.proc->ppid() == 0U);
        REQUIRE(leader.proc->sid() == leader.proc->pid());

        // Spawn a background child in the same session and transition it to Zombie
        auto* const bg_child = Kernel::Process::Process::create(leader.proc->pid());
        REQUIRE(bg_child != nullptr);
        bg_child->set_sid(leader.proc->sid());
        bg_child->set_pgid(bg_child->pid());
        auto bg_as = Kernel::MM::AddressSpace::create();
        REQUIRE(bg_as.is_ok());
        bg_child->address_space() = static_cast<Kernel::MM::AddressSpace&&>(bg_as.value());
        bg_child->set_state(Kernel::Process::ProcessState::Zombie);

        CHECK(Kernel::Process::Process::active_count() == baseline_procs + 2U);
        // leader destructor calls Process::destroy(*leader.proc), which must reap bg_child too
    }

    CHECK(Kernel::Process::Process::active_count() == baseline_procs);
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}
