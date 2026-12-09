// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "ipc/Inotify.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/event.hpp"
#include "uapi/fs.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;

void init_inotify_test_env() noexcept {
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
    vfs_reset();
    rootfs_reset();
    tmpfs_reset();
    Kernel::IPC::InotifyInstance::reset_registry();
    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);
    Kernel::Scheduler::init();
}

struct ScopedProc final {
    Kernel::Process::Process* proc{nullptr};
    explicit ScopedProc(uint32_t ppid = 0U) noexcept
        : proc(Kernel::Process::Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedProc() noexcept {
        Kernel::Process::Process::set_current(nullptr);
        if (proc != nullptr) {
            Kernel::Process::Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedProc(const ScopedProc&) = delete;
    ScopedProc& operator=(const ScopedProc&) = delete;
    ScopedProc(ScopedProc&&) = delete;
    ScopedProc& operator=(ScopedProc&&) = delete;
};

uintptr_t map_rw_page(Kernel::Process::Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    return vaddr;
}

uintptr_t write_u_str(Kernel::Process::Process& proc, uintptr_t addr, const char* s) noexcept {
    const size_t len = std::strlen(s) + 1U;
    REQUIRE(Kernel::MM::copy_to_user(proc.address_space().root_paddr(), addr, s, len) >= 0);
    return addr;
}

} // namespace

TEST_CASE("inotify UAPI struct matches Linux AArch64 LP64 ABI", "[inotify][uapi]") {
    CHECK(sizeof(linux_inotify_event) == 16U);
    CHECK(offsetof(linux_inotify_event, wd) == 0U);
    CHECK(offsetof(linux_inotify_event, mask) == 4U);
    CHECK(offsetof(linux_inotify_event, cookie) == 8U);
    CHECK(offsetof(linux_inotify_event, len) == 12U);
}

TEST_CASE("inotify_init1, add_watch, rm_watch, and VFS directory events work cleanly",
          "[inotify][vfs][epoll]") {
    init_inotify_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    // Invalid flags rejected with -EINVAL
    CHECK(Kernel::Syscalls::sys_inotify_init1(0x1U) == Kernel::UAPI::ERR_EINVAL);

    const int64_t in_fd =
        Kernel::Syscalls::sys_inotify_init1(Kernel::UAPI::IN_NONBLOCK | Kernel::UAPI::IN_CLOEXEC);
    REQUIRE(in_fd >= 0);

    // Empty non-blocking read returns -EAGAIN
    const uintptr_t u_buf = user_page + 512U;
    CHECK(Kernel::Syscalls::sys_read(static_cast<uint64_t>(in_fd), u_buf, 256U) ==
          Kernel::UAPI::ERR_EAGAIN);

    REQUIRE(vfs_mkdir("/tmp/watchdir", 0755U) == kOk);
    const VfsStats stats_before = vfs_stats();

    const uintptr_t u_dir = write_u_str(*proc, user_page, "/tmp/watchdir");
    const int64_t wd = Kernel::Syscalls::sys_inotify_add_watch(
        static_cast<int32_t>(in_fd), u_dir,
        Kernel::UAPI::IN_CREATE | Kernel::UAPI::IN_MODIFY | Kernel::UAPI::IN_DELETE |
            Kernel::UAPI::IN_MOVED_FROM | Kernel::UAPI::IN_MOVED_TO);
    REQUIRE(wd >= 1);

    // Duplicate add_watch returns same wd and updates mask
    CHECK(Kernel::Syscalls::sys_inotify_add_watch(
              static_cast<int32_t>(in_fd), u_dir,
              Kernel::UAPI::IN_CREATE | Kernel::UAPI::IN_MODIFY | Kernel::UAPI::IN_DELETE |
                  Kernel::UAPI::IN_MOVED_FROM | Kernel::UAPI::IN_MOVED_TO) == wd);

    // Attach to epoll and verify readiness on file creation + write + rename + unlink
    const int64_t ep_fd = Kernel::Syscalls::sys_epoll_create1(Kernel::UAPI::EPOLL_CLOEXEC);
    REQUIRE(ep_fd >= 0);
    linux_epoll_event ev_req{};
    ev_req.events = Kernel::UAPI::EPOLLIN;
    ev_req.data = 0x1234ULL;
    const uintptr_t u_ep_ev = user_page + 256U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_ep_ev, &ev_req,
                                     sizeof(ev_req)) >= 0);
    CHECK(Kernel::Syscalls::sys_epoll_ctl(static_cast<int32_t>(ep_fd), Kernel::UAPI::EPOLL_CTL_ADD,
                                          static_cast<int32_t>(in_fd), u_ep_ev) == 0);

    // Create + write + close + rename + unlink
    const uintptr_t u_f1 = write_u_str(*proc, user_page + 64U, "/tmp/watchdir/alpha.txt");
    const uintptr_t u_f2 = write_u_str(*proc, user_page + 128U, "/tmp/watchdir/beta.txt");
    const int64_t f_fd = Kernel::Syscalls::sys_openat(
        Kernel::UAPI::AT_FDCWD, u_f1, Kernel::UAPI::O_CREAT | Kernel::UAPI::O_RDWR, 0644U);
    REQUIRE(f_fd >= 0);

    const uintptr_t u_data = write_u_str(*proc, user_page + 192U, "hello");
    CHECK(Kernel::Syscalls::sys_write(static_cast<uint64_t>(f_fd), u_data, 5U) == 5);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(f_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_renameat2(Kernel::UAPI::AT_FDCWD, u_f1, Kernel::UAPI::AT_FDCWD,
                                          u_f2, 0U) == 0);
    CHECK(Kernel::Syscalls::sys_unlinkat(Kernel::UAPI::AT_FDCWD, u_f2, 0) == 0);

    linux_epoll_event ep_out{};
    CHECK(Kernel::Syscalls::sys_epoll_pwait(static_cast<int32_t>(ep_fd), u_ep_ev, 1, 0, 0U, 0U) ==
          1);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &ep_out, u_ep_ev,
                                       sizeof(ep_out)) >= 0);
    CHECK((ep_out.events & Kernel::UAPI::EPOLLIN) != 0U);

    // Too-small read buffer returns -EINVAL
    CHECK(Kernel::Syscalls::sys_read(static_cast<uint64_t>(in_fd), u_buf, 8U) ==
          Kernel::UAPI::ERR_EINVAL);

    // Read all queued events
    const int64_t nread = Kernel::Syscalls::sys_read(static_cast<uint64_t>(in_fd), u_buf, 1024U);
    REQUIRE(nread > 0);

    uint8_t ev_buf[1024]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), ev_buf, u_buf,
                                       static_cast<size_t>(nread)) >= 0);

    uint32_t seen_masks = 0U;
    uint32_t moved_from_cookie = 0U;
    uint32_t moved_to_cookie = 0U;
    size_t off = 0U;
    while (off + sizeof(linux_inotify_event) <= static_cast<size_t>(nread)) {
        linux_inotify_event hdr{};
        std::memcpy(&hdr, ev_buf + off, sizeof(hdr));
        CHECK(hdr.wd == static_cast<int32_t>(wd));
        seen_masks |= hdr.mask;
        if ((hdr.mask & Kernel::UAPI::IN_MOVED_FROM) != 0U) {
            moved_from_cookie = hdr.cookie;
        }
        if ((hdr.mask & Kernel::UAPI::IN_MOVED_TO) != 0U) {
            moved_to_cookie = hdr.cookie;
        }
        off += sizeof(linux_inotify_event) + hdr.len;
    }
    CHECK((seen_masks & Kernel::UAPI::IN_CREATE) != 0U);
    CHECK((seen_masks & Kernel::UAPI::IN_MODIFY) != 0U);
    CHECK((seen_masks & Kernel::UAPI::IN_MOVED_FROM) != 0U);
    CHECK((seen_masks & Kernel::UAPI::IN_MOVED_TO) != 0U);
    CHECK((seen_masks & Kernel::UAPI::IN_DELETE) != 0U);
    CHECK(moved_from_cookie != 0U);
    CHECK(moved_from_cookie == moved_to_cookie);

    // rm_watch emits IN_IGNORED
    CHECK(Kernel::Syscalls::sys_inotify_rm_watch(static_cast<int32_t>(in_fd),
                                                 static_cast<int32_t>(wd)) == 0);
    const int64_t ign_n = Kernel::Syscalls::sys_read(static_cast<uint64_t>(in_fd), u_buf, 64U);
    REQUIRE(ign_n == static_cast<int64_t>(sizeof(linux_inotify_event)));
    linux_inotify_event ign{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &ign, u_buf,
                                       sizeof(ign)) >= 0);
    CHECK(ign.wd == static_cast<int32_t>(wd));
    CHECK(ign.mask == Kernel::UAPI::IN_IGNORED);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(ep_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(in_fd)) == 0);

    // Zero inode/dentry leaks after closing inotify FD and deleting test files
    const VfsStats stats_after = vfs_stats();
    CHECK(stats_after.active_inodes == stats_before.active_inodes);
    CHECK(stats_after.active_dentries == stats_before.active_dentries);
}

TEST_CASE("inotify emits IN_Q_OVERFLOW when event queue saturates", "[inotify][overflow]") {
    init_inotify_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    const int64_t in_fd = Kernel::Syscalls::sys_inotify_init1(Kernel::UAPI::IN_NONBLOCK);
    REQUIRE(in_fd >= 0);

    REQUIRE(vfs_mkdir("/tmp/ovf", 0755U) == kOk);
    const uintptr_t u_dir = write_u_str(*proc, user_page, "/tmp/ovf");
    const int64_t wd = Kernel::Syscalls::sys_inotify_add_watch(static_cast<int32_t>(in_fd), u_dir,
                                                               Kernel::UAPI::IN_OPEN);
    REQUIRE(wd >= 1);

    Dentry* dir_d = nullptr;
    REQUIRE(vfs_namei("/tmp/ovf", nullptr, &dir_d, true) == kOk);
    REQUIRE(dir_d != nullptr);
    const Inode* const dir_ino = dir_d->get_inode();

    for (size_t i = 0U; i < Kernel::IPC::kInotifyMaxEvents + 8U; ++i) {
        Kernel::IPC::InotifyInstance::notify(dir_ino, dir_ino, Kernel::UAPI::IN_OPEN, 0U, "f");
    }
    dir_d->release();

    const uintptr_t u_buf = user_page + 256U;
    uint8_t ev_buf[2048]{};
    bool saw_overflow = false;
    for (;;) {
        const int64_t n =
            Kernel::Syscalls::sys_read(static_cast<uint64_t>(in_fd), u_buf, sizeof(ev_buf));
        if (n == Kernel::UAPI::ERR_EAGAIN) {
            break;
        }
        REQUIRE(n > 0);
        REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), ev_buf, u_buf,
                                           static_cast<size_t>(n)) >= 0);
        size_t off = 0U;
        while (off + sizeof(linux_inotify_event) <= static_cast<size_t>(n)) {
            linux_inotify_event hdr{};
            std::memcpy(&hdr, ev_buf + off, sizeof(hdr));
            if ((hdr.mask & Kernel::UAPI::IN_Q_OVERFLOW) != 0U) {
                saw_overflow = true;
                CHECK(hdr.wd == -1);
            }
            off += sizeof(linux_inotify_event) + hdr.len;
        }
    }
    CHECK(saw_overflow);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(in_fd)) == 0);
}
