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
constexpr uintptr_t kStructA = kUserPageBase + 0x400U;
constexpr uintptr_t kStructB = kUserPageBase + 0x600U;
constexpr uintptr_t kCtrlA = kUserPageBase + 0x800U;
constexpr uintptr_t kCtrlB = kUserPageBase + 0xA00U;
constexpr uintptr_t kPairBuf = kUserPageBase + 0xC00U;
constexpr uintptr_t kEventBuf = kUserPageBase + 0xD00U;

void init_browser_scale_env() noexcept {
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

    Superblock* shm_sb = nullptr;
    REQUIRE(tmpfs_create_sb(&shm_sb) == kOk);
    REQUIRE(shm_sb != nullptr);
    REQUIRE(vfs_mount("/dev/shm", shm_sb) == kOk);
}

struct ScaleUserProc final {
    Kernel::Process::Process* proc{nullptr};
    Kernel::Process::Process* prev{nullptr};
    uintptr_t scratch_pa{0U};

    ScaleUserProc() noexcept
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

    ~ScaleUserProc() noexcept {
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

    ScaleUserProc(const ScaleUserProc&) = delete;
    ScaleUserProc& operator=(const ScaleUserProc&) = delete;
    ScaleUserProc(ScaleUserProc&&) = delete;
    ScaleUserProc& operator=(ScaleUserProc&&) = delete;

    [[nodiscard]] uintptr_t root() const noexcept { return proc->address_space().root_paddr(); }
    void activate() const noexcept { Kernel::Process::Process::set_current(proc); }

    void write_str(uintptr_t va, const char* str) const noexcept {
        REQUIRE(Kernel::MM::copy_to_user(root(), va, str, std::strlen(str) + 1U) == 0);
    }
};

void send_fd_msg(const ScaleUserProc& ctx, int32_t sock_fd, uint32_t cookie,
                 int32_t pass_fd) noexcept {
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kBufA, &cookie, sizeof(cookie)) == 0);
    const linux_iovec iov{.iov_base = kBufA, .iov_len = sizeof(cookie)};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &iov, sizeof(iov)) == 0);

    alignas(8) uint8_t ctrl[64]{};
    const linux_cmsghdr cmsg{
        .cmsg_len = sizeof(linux_cmsghdr) + sizeof(int32_t),
        .cmsg_level = SOL_SOCKET,
        .cmsg_type = SCM_RIGHTS,
    };
    std::memcpy(ctrl, &cmsg, sizeof(cmsg));
    std::memcpy(ctrl + sizeof(cmsg), &pass_fd, sizeof(pass_fd));
    const size_t ctrl_len = cmsg_align(cmsg.cmsg_len);
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kCtrlA, ctrl, ctrl_len) == 0);

    const linux_msghdr msg{
        .msg_name = nullptr,
        .msg_namelen = 0U,
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<linux_iovec*>(kStructA),
        .msg_iovlen = 1U,
        .msg_control = reinterpret_cast<void*>(kCtrlA),
        .msg_controllen = ctrl_len,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructB, &msg, sizeof(msg)) == 0);
    REQUIRE(sys_sendmsg(static_cast<uint64_t>(sock_fd), kStructB, 0) ==
            static_cast<int64_t>(sizeof(cookie)));
}

int32_t recv_fd_msg(const ScaleUserProc& ctx, int32_t sock_fd, uint32_t& out_cookie) noexcept {
    const linux_iovec iov{.iov_base = kBufB, .iov_len = sizeof(out_cookie)};
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructA, &iov, sizeof(iov)) == 0);

    const linux_msghdr msg{
        .msg_name = nullptr,
        .msg_namelen = 0U,
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<linux_iovec*>(kStructA),
        .msg_iovlen = 1U,
        .msg_control = reinterpret_cast<void*>(kCtrlB),
        .msg_controllen = 64U,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(ctx.root(), kStructB, &msg, sizeof(msg)) == 0);
    REQUIRE(sys_recvmsg(static_cast<uint64_t>(sock_fd), kStructB, 0) ==
            static_cast<int64_t>(sizeof(out_cookie)));
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &out_cookie, kBufB, sizeof(out_cookie)) == 0);

    linux_msghdr out_msg{};
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &out_msg, kStructB, sizeof(out_msg)) == 0);
    REQUIRE(out_msg.msg_controllen >= sizeof(linux_cmsghdr) + sizeof(int32_t));

    linux_cmsghdr rcmsg{};
    int32_t rfd = -1;
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &rcmsg, kCtrlB, sizeof(rcmsg)) == 0);
    REQUIRE(rcmsg.cmsg_level == SOL_SOCKET);
    REQUIRE(rcmsg.cmsg_type == SCM_RIGHTS);
    REQUIRE(Kernel::MM::copy_from_user(ctx.root(), &rfd, kCtrlB + sizeof(rcmsg), sizeof(rfd)) == 0);
    return rfd;
}

TEST_CASE("Browser shm: /dev/shm permissions, statfs sizing, and >4 MiB memfd MAP_SHARED",
          "[browser][shm][memfd]") {
    init_browser_scale_env();

    ScaleUserProc proc_a;
    ScaleUserProc proc_b;

    proc_a.activate();
    proc_a.write_str(kBufA, "/dev/shm");
    linux_stat st{};
    REQUIRE(sys_newfstatat(AT_FDCWD, kBufA, kStructA, 0ULL) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc_a.root(), &st, kStructA, sizeof(st)) == 0);
    CHECK((st.st_mode & 07777U) == 01777U);

    linux_statfs sfs{};
    REQUIRE(sys_statfs(kBufA, kStructA) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc_a.root(), &sfs, kStructA, sizeof(sfs)) == 0);
    CHECK(sfs.f_type == TMPFS_MAGIC);
    CHECK(sfs.f_bsize == 4096);
    CHECK(sfs.f_blocks > 0);

    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    // Allocate an 8 MiB + 4 KiB memfd (exceeds legacy 4 MiB tmpfs file cap, e.g. 1080p wl_shm)
    constexpr size_t kLargeShmSize = (8U * 1024U * 1024U) + 4096U;
    proc_a.write_str(kBufB, "chromium-large-shm");
    const int64_t mfd = sys_memfd_create(kBufB, MFD_CLOEXEC);
    REQUIRE(mfd >= 3);
    REQUIRE(sys_ftruncate(static_cast<uint64_t>(mfd), static_cast<int64_t>(kLargeShmSize)) == 0);

    const int64_t map_a = sys_mmap(0U, kLargeShmSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                                   static_cast<uint64_t>(mfd), 0U);
    REQUIRE(map_a > 0);

    constexpr uint64_t kHeadVal = 0xCAFEBABE12345678ULL;
    constexpr uint64_t kTailVal = 0xDEADBEEF87654321ULL;
    const auto va_a = static_cast<uintptr_t>(map_a);
    REQUIRE(Kernel::MM::copy_to_user(proc_a.root(), va_a, &kHeadVal, sizeof(kHeadVal)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(proc_a.root(), va_a + kLargeShmSize - sizeof(kTailVal),
                                     &kTailVal, sizeof(kTailVal)) == 0);

    // Transfer memfd handle to proc_b (simulating SCM_RIGHTS) and verify zero-copy sharing
    auto* const h_a = proc_a.proc->fds().at(static_cast<size_t>(mfd));
    REQUIRE(h_a != nullptr);
    auto* const kh = h_a->handle();
    REQUIRE(kh != nullptr);
    kh->retain();
    proc_b.activate();
    const int fd_b = proc_b.proc->fds().allocate(proc_b.proc->rlim_nofile().rlim_cur);
    REQUIRE(fd_b >= 3);
    REQUIRE(proc_b.proc->fds().install(static_cast<size_t>(fd_b), kh,
                                       Kernel::Process::FD_FLAG_CLOEXEC));

    const int64_t map_b = sys_mmap(0U, kLargeShmSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                                   static_cast<uint64_t>(fd_b), 0U);
    REQUIRE(map_b > 0);
    const auto va_b = static_cast<uintptr_t>(map_b);
    uint64_t got_head = 0U;
    uint64_t got_tail = 0U;
    REQUIRE(Kernel::MM::copy_from_user(proc_b.root(), &got_head, va_b, sizeof(got_head)) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc_b.root(), &got_tail,
                                       va_b + kLargeShmSize - sizeof(got_tail),
                                       sizeof(got_tail)) == 0);
    CHECK(got_head == kHeadVal);
    CHECK(got_tail == kTailVal);

    REQUIRE(sys_munmap(va_b, kLargeShmSize) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(fd_b)) == 0);

    proc_a.activate();
    REQUIRE(sys_munmap(va_a, kLargeShmSize) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(mfd)) == 0);

    // Note: VMA table pages are lazily allocated on first mmap and freed on
    // AddressSpace::destroy(). Verify the 8 MiB+ backing pages and PTEs were returned to the PFA.
    const size_t after_free = Kernel::MM::pfa_free_pages_count();
    CHECK(after_free + (2U * Kernel::MM::AddressSpace::VMA_TABLE_PAGES) >= baseline_free);
}

TEST_CASE("Browser IPC scale: sustained SCM_RIGHTS + epoll + eventfd + /dev/shm zero-leak",
          "[browser][ipc][shm][scale]") {
    init_browser_scale_env();

    ScaleUserProc proc_a;
    ScaleUserProc proc_b;

    // Create AF_UNIX socketpair in proc_a and hand one end to proc_b
    proc_a.activate();
    const auto sock_type = static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) |
                                                static_cast<uint32_t>(SOCK_CLOEXEC));
    REQUIRE(sys_socketpair(AF_UNIX, sock_type, 0, kPairBuf) == 0);
    int32_t pair[2]{-1, -1};
    REQUIRE(Kernel::MM::copy_from_user(proc_a.root(), pair, kPairBuf, sizeof(pair)) == 0);
    const int32_t sock_a = pair[0];
    const int32_t sock_b_in_a = pair[1];

    auto* const sock_b_entry = proc_a.proc->fds().at(static_cast<size_t>(sock_b_in_a));
    REQUIRE(sock_b_entry != nullptr);
    auto* const sock_b_kh = sock_b_entry->handle();
    REQUIRE(sock_b_kh != nullptr);
    sock_b_kh->retain();
    REQUIRE(sys_close(static_cast<uint64_t>(sock_b_in_a)) == 0);

    proc_b.activate();
    const int32_t sock_b = proc_b.proc->fds().allocate(proc_b.proc->rlim_nofile().rlim_cur);
    REQUIRE(sock_b >= 3);
    REQUIRE(proc_b.proc->fds().install(static_cast<size_t>(sock_b), sock_b_kh,
                                       Kernel::Process::FD_FLAG_CLOEXEC));

    const int64_t epfd = sys_epoll_create1(EPOLL_CLOEXEC);
    REQUIRE(epfd >= 3);
    const int64_t evfd = sys_eventfd2(0U, EFD_NONBLOCK | EFD_CLOEXEC);
    REQUIRE(evfd >= 3);

    linux_epoll_event ev_reg{.events = EPOLLIN, ._pad = 0U, .data = static_cast<uint64_t>(evfd)};
    REQUIRE(Kernel::MM::copy_to_user(proc_b.root(), kEventBuf, &ev_reg, sizeof(ev_reg)) == 0);
    REQUIRE(sys_epoll_ctl(static_cast<int32_t>(epfd), EPOLL_CTL_ADD, static_cast<int32_t>(evfd),
                          kEventBuf) == 0);

    // Warm up one iteration so both AddressSpaces have their VMA tables allocated before baseline
    constexpr size_t kShmBytes = 16384U;
    proc_a.activate();
    proc_a.write_str(kBufB, "warmup-shm");
    const int64_t warm_fd = sys_memfd_create(kBufB, MFD_CLOEXEC);
    REQUIRE(warm_fd >= 3);
    REQUIRE(sys_ftruncate(static_cast<uint64_t>(warm_fd), static_cast<int64_t>(kShmBytes)) == 0);
    const int64_t warm_va = sys_mmap(0U, kShmBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                                     static_cast<uint64_t>(warm_fd), 0U);
    REQUIRE(warm_va > 0);
    send_fd_msg(proc_a, sock_a, 0xABCDU, static_cast<int32_t>(warm_fd));
    REQUIRE(sys_munmap(static_cast<uintptr_t>(warm_va), kShmBytes) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(warm_fd)) == 0);

    proc_b.activate();
    uint32_t warm_cookie = 0U;
    const int32_t warm_rfd = recv_fd_msg(proc_b, sock_b, warm_cookie);
    REQUIRE(warm_rfd >= 3);
    REQUIRE(warm_cookie == 0xABCDU);
    const int64_t warm_rva = sys_mmap(0U, kShmBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                                      static_cast<uint64_t>(warm_rfd), 0U);
    REQUIRE(warm_rva > 0);
    REQUIRE(sys_munmap(static_cast<uintptr_t>(warm_rva), kShmBytes) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(warm_rfd)) == 0);

    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    constexpr uint32_t kStressIters = 150U;
    for (uint32_t iter = 0U; iter < kStressIters; ++iter) {
        proc_a.activate();
        proc_a.write_str(kBufB, "ipc-shm-buf");
        const int64_t mfd = sys_memfd_create(kBufB, MFD_CLOEXEC);
        REQUIRE(mfd >= 3);
        REQUIRE(sys_ftruncate(static_cast<uint64_t>(mfd), static_cast<int64_t>(kShmBytes)) == 0);

        const int64_t va_a = sys_mmap(0U, kShmBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                                      static_cast<uint64_t>(mfd), 0U);
        REQUIRE(va_a > 0);
        const uint64_t pattern = 0xA5A50000ULL | iter;
        REQUIRE(Kernel::MM::copy_to_user(proc_a.root(), static_cast<uintptr_t>(va_a), &pattern,
                                         sizeof(pattern)) == 0);

        send_fd_msg(proc_a, sock_a, iter, static_cast<int32_t>(mfd));
        REQUIRE(sys_munmap(static_cast<uintptr_t>(va_a), kShmBytes) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(mfd)) == 0);

        proc_b.activate();
        const uint64_t kick = 1ULL;
        REQUIRE(Kernel::MM::copy_to_user(proc_b.root(), kBufA, &kick, sizeof(kick)) == 0);
        REQUIRE(sys_write(static_cast<uint64_t>(evfd), kBufA, sizeof(kick)) == sizeof(kick));
        REQUIRE(sys_epoll_pwait(static_cast<int32_t>(epfd), kEventBuf, 1, 0, 0U, 0U) == 1);
        uint64_t drained = 0U;
        REQUIRE(sys_read(static_cast<uint64_t>(evfd), kBufB, sizeof(drained)) == sizeof(drained));

        uint32_t got_cookie = 0U;
        const int32_t rfd = recv_fd_msg(proc_b, sock_b, got_cookie);
        REQUIRE(rfd >= 3);
        REQUIRE(got_cookie == iter);

        const int64_t va_b =
            sys_mmap(0U, kShmBytes, PROT_READ, MAP_SHARED, static_cast<uint64_t>(rfd), 0U);
        REQUIRE(va_b > 0);
        uint64_t got_pattern = 0U;
        REQUIRE(Kernel::MM::copy_from_user(proc_b.root(), &got_pattern,
                                           static_cast<uintptr_t>(va_b), sizeof(got_pattern)) == 0);
        REQUIRE(got_pattern == pattern);

        REQUIRE(sys_munmap(static_cast<uintptr_t>(va_b), kShmBytes) == 0);
        REQUIRE(sys_close(static_cast<uint64_t>(rfd)) == 0);
    }

    // Verify queued-but-unreceived SCM_RIGHTS FDs are released cleanly on socket close
    proc_a.activate();
    proc_a.write_str(kBufB, "queued-unrecv");
    const int64_t qfd = sys_memfd_create(kBufB, MFD_CLOEXEC);
    REQUIRE(qfd >= 3);
    REQUIRE(sys_ftruncate(static_cast<uint64_t>(qfd), 4096) == 0);
    send_fd_msg(proc_a, sock_a, 0xDEADU, static_cast<int32_t>(qfd));
    REQUIRE(sys_close(static_cast<uint64_t>(qfd)) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(sock_a)) == 0);

    proc_b.activate();
    REQUIRE(sys_close(static_cast<uint64_t>(sock_b)) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(evfd)) == 0);
    REQUIRE(sys_close(static_cast<uint64_t>(epfd)) == 0);

    // Zero leaked PFA frames after 150 concurrent shm + SCM_RIGHTS + epoll/eventfd cycles
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

    // Verify FD slot reuse (no leaked FD slots in proc_a or proc_b)
    proc_a.activate();
    proc_a.write_str(kBufB, "fd-reuse-check");
    const int64_t reuse_fd = sys_memfd_create(kBufB, MFD_CLOEXEC);
    CHECK(reuse_fd == 3);
    REQUIRE(sys_close(static_cast<uint64_t>(reuse_fd)) == 0);
}

} // namespace
