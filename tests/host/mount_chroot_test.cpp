// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;

void init_mount_test_env() noexcept {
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

TEST_CASE("mount and umount2 manage tmpfs lifecycle, EBUSY, and MNT_DETACH", "[vfs][mount]") {
    init_mount_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    REQUIRE(vfs_mkdir("/tmp/mnt_a", 0755U) == kOk);
    const VfsStats before = vfs_stats();

    const uintptr_t u_src = write_u_str(*proc, user_page, "tmpfs");
    const uintptr_t u_tgt = write_u_str(*proc, user_page + 64U, "/tmp/mnt_a");
    const uintptr_t u_fs = write_u_str(*proc, user_page + 128U, "tmpfs");
    const uintptr_t u_file = write_u_str(*proc, user_page + 192U, "/tmp/mnt_a/hello.txt");

    // Non-mountpoint umount2 returns -EINVAL
    CHECK(Kernel::Syscalls::sys_umount2(u_tgt, 0) == Kernel::UAPI::ERR_EINVAL);

    // Mount new tmpfs
    CHECK(Kernel::Syscalls::sys_mount(u_src, u_tgt, u_fs, 0ULL, 0U) == 0);

    // Remount with MS_RDONLY updates superblock flags and rejects O_CREAT/O_RDWR with -EROFS
    CHECK(Kernel::Syscalls::sys_mount(u_src, u_tgt, u_fs,
                                      Kernel::UAPI::MS_REMOUNT | Kernel::UAPI::MS_RDONLY, 0U) == 0);
    CHECK(Kernel::Syscalls::sys_openat(Kernel::UAPI::AT_FDCWD, u_file,
                                       Kernel::UAPI::O_CREAT | Kernel::UAPI::O_RDWR,
                                       0644U) == Kernel::UAPI::ERR_EROFS);

    // Remount read-write and open file inside mount -> umount2 returns -EBUSY
    CHECK(Kernel::Syscalls::sys_mount(u_src, u_tgt, u_fs, Kernel::UAPI::MS_REMOUNT, 0U) == 0);
    const int64_t fd = Kernel::Syscalls::sys_openat(
        Kernel::UAPI::AT_FDCWD, u_file, Kernel::UAPI::O_CREAT | Kernel::UAPI::O_RDWR, 0644U);
    REQUIRE(fd >= 0);
    CHECK(Kernel::Syscalls::sys_umount2(u_tgt, 0) == Kernel::UAPI::ERR_EBUSY);

    // Close file -> umount2 succeeds and reclaims superblock
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(fd)) == 0);
    CHECK(Kernel::Syscalls::sys_umount2(u_tgt, 0) == 0);
    const VfsStats after = vfs_stats();
    CHECK(after.active_superblocks == before.active_superblocks);

    // Remount again and test MNT_DETACH while a file is open
    CHECK(Kernel::Syscalls::sys_mount(u_src, u_tgt, u_fs, 0ULL, 0U) == 0);
    const int64_t fd2 = Kernel::Syscalls::sys_openat(
        Kernel::UAPI::AT_FDCWD, u_file, Kernel::UAPI::O_CREAT | Kernel::UAPI::O_RDWR, 0644U);
    REQUIRE(fd2 >= 0);
    CHECK(Kernel::Syscalls::sys_umount2(u_tgt, static_cast<int32_t>(Kernel::UAPI::MNT_DETACH)) ==
          0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(fd2)) == 0);
}

TEST_CASE("chroot isolates absolute paths and clamps .. at the chroot boundary", "[vfs][chroot]") {
    init_mount_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    REQUIRE(vfs_mkdir("/tmp/jail", 0755U) == kOk);
    REQUIRE(vfs_mkdir("/tmp/jail/inner", 0755U) == kOk);
    REQUIRE(vfs_mkdir("/tmp/outside", 0755U) == kOk);

    const uintptr_t u_jail = write_u_str(*proc, user_page, "/tmp/jail");
    CHECK(Kernel::Syscalls::sys_chroot(u_jail) == 0);

    // /inner resolves inside jail, /.. clamps at jail root, /outside is unreachable
    Dentry* d = nullptr;
    CHECK(vfs_namei("/inner", nullptr, &d, true) == kOk);
    if (d != nullptr) {
        d->release();
        d = nullptr;
    }
    CHECK(vfs_namei("/../inner", nullptr, &d, true) == kOk);
    if (d != nullptr) {
        d->release();
        d = nullptr;
    }
    CHECK(vfs_namei("/../../outside", nullptr, &d, true) == kEnoent);
}

TEST_CASE("pivot_root swaps root and put_old mounts cleanly", "[vfs][pivot_root]") {
    init_mount_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    REQUIRE(vfs_mkdir("/tmp/newroot", 0755U) == kOk);

    const uintptr_t u_src = write_u_str(*proc, user_page, "tmpfs");
    const uintptr_t u_newroot = write_u_str(*proc, user_page + 64U, "/tmp/newroot");
    const uintptr_t u_fs = write_u_str(*proc, user_page + 128U, "tmpfs");
    CHECK(Kernel::Syscalls::sys_mount(u_src, u_newroot, u_fs, 0ULL, 0U) == 0);

    REQUIRE(vfs_mkdir("/tmp/newroot/oldroot", 0755U) == kOk);
    REQUIRE(vfs_mkdir("/tmp/newroot/in_new", 0755U) == kOk);

    const uintptr_t u_putold = write_u_str(*proc, user_page + 192U, "/tmp/newroot/oldroot");
    CHECK(Kernel::Syscalls::sys_pivot_root(u_newroot, u_putold) == 0);

    Dentry* d = nullptr;
    CHECK(vfs_namei("/in_new", nullptr, &d, true) == kOk);
    if (d != nullptr) {
        d->release();
        d = nullptr;
    }
    CHECK(vfs_namei("/oldroot/tmp", nullptr, &d, true) == kOk);
    if (d != nullptr) {
        d->release();
        d = nullptr;
    }
}
