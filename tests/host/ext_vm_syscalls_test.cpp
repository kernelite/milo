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
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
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

constexpr uintptr_t kUserScratch = 0x00400000ULL;

void init_vm_test_env() noexcept {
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

void map_anon_rw_page(Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(frame)), 0, 4096U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
}

void run_vm_leak_cycle() noexcept {
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const int64_t r = sys_mmap(0U, 8192U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                               static_cast<uint64_t>(-1), 0U);
    REQUIRE(r > 0);
    auto addr = static_cast<uintptr_t>(r);

    const char msg[] = "vm_leak_check";
    map_anon_rw_page(*sp.proc, addr);
    map_anon_rw_page(*sp.proc, addr + 4096U);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), addr, msg, sizeof(msg)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), addr + 4096U, msg, sizeof(msg)) ==
            0);

    const int64_t r2 = sys_mremap(addr, 8192U, 12288U, MREMAP_MAYMOVE, 0U);
    REQUIRE(r2 > 0);
    addr = static_cast<uintptr_t>(r2);

    CHECK(sys_madvise(addr, 12288U, MADV_DONTNEED) == 0);
    CHECK(sys_munmap(addr, 12288U) == 0);
}

} // namespace

TEST_CASE("mremap supports in-place shrink grow and MREMAP_MAYMOVE relocation",
          "[mm][syscalls][mremap]") {
    init_vm_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    // Allocate 2 pages, then map a 1-page blocker directly above an earlier mapping
    const int64_t a_res = sys_mmap(0U, 8192U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                                   static_cast<uint64_t>(-1), 0U);
    REQUIRE(a_res > 0);
    const auto a_addr = static_cast<uintptr_t>(a_res);

    const char tag0[] = "PAGE_ZERO_DATA";
    const char tag1[] = "PAGE_ONE_DATA!";
    map_anon_rw_page(*sp.proc, a_addr);
    map_anon_rw_page(*sp.proc, a_addr + 4096U);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), a_addr, tag0, sizeof(tag0)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), a_addr + 4096U, tag1,
                                     sizeof(tag1)) == 0);

    // Shrink in-place 8192 -> 4096 reclaims tail PFA page
    const uint64_t free_before_shrink = Kernel::MM::pfa_free_pages_count();
    CHECK(sys_mremap(a_addr, 8192U, 4096U, 0U, 0U) == static_cast<int64_t>(a_addr));
    CHECK(Kernel::MM::pfa_free_pages_count() == free_before_shrink + 1ULL);

    // Grow back in-place 4096 -> 8192 since [a_addr + 4096, a_addr + 8192) is now free
    CHECK(sys_mremap(a_addr, 4096U, 8192U, 0U, 0U) == static_cast<int64_t>(a_addr));

    // Map a blocker directly above a_addr so growing a_addr in-place without
    // MREMAP_MAYMOVE fails with -ENOMEM.
    const uintptr_t blocker_addr = a_addr + 8192U;
    const int64_t b_res =
        sys_mmap(blocker_addr, 4096U, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, static_cast<uint64_t>(-1), 0U);
    REQUIRE(b_res == static_cast<int64_t>(blocker_addr));

    CHECK(sys_mremap(a_addr, 8192U, 12288U, 0U, 0U) == ERR_ENOMEM);

    // With MREMAP_MAYMOVE, a_addr relocates and preserves exact page contents
    const int64_t moved_res = sys_mremap(a_addr, 8192U, 12288U, MREMAP_MAYMOVE, 0U);
    REQUIRE(moved_res > 0);
    const auto moved_addr = static_cast<uintptr_t>(moved_res);
    CHECK(moved_addr != a_addr);

    std::array<char, 32> got{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), got.data(), moved_addr,
                                       sizeof(tag0)) == 0);
    CHECK(std::memcmp(got.data(), tag0, sizeof(tag0)) == 0);

    // MREMAP_FIXED without MREMAP_MAYMOVE -> -EINVAL
    CHECK(sys_mremap(moved_addr, 12288U, 12288U, MREMAP_FIXED, a_addr) == ERR_EINVAL);

    // MREMAP_FIXED | MREMAP_MAYMOVE to explicit aligned address
    const uintptr_t fixed_target = 0x0000000090000000ULL;
    CHECK(sys_mremap(moved_addr, 12288U, 12288U, MREMAP_MAYMOVE | MREMAP_FIXED, fixed_target) ==
          static_cast<int64_t>(fixed_target));
    std::array<char, 32> got_fixed{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), got_fixed.data(), fixed_target,
                                       sizeof(tag0)) == 0);
    CHECK(std::memcmp(got_fixed.data(), tag0, sizeof(tag0)) == 0);

    CHECK(sys_munmap(fixed_target, 12288U) == 0);
    CHECK(sys_munmap(blocker_addr, 4096U) == 0);
}

TEST_CASE("madvise MADV_DONTNEED reclaims anonymous pages and mincore tracks residency",
          "[mm][syscalls][madvise][mincore]") {
    init_vm_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t scratch_frame = Kernel::MM::alloc_frame();
    REQUIRE(scratch_frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(kUserScratch, scratch_frame,
                                                   HAL::PageFlags::User | HAL::PageFlags::Read |
                                                       HAL::PageFlags::Write));

    const int64_t r = sys_mmap(0U, 8192U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                               static_cast<uint64_t>(-1), 0U);
    REQUIRE(r > 0);
    const auto addr = static_cast<uintptr_t>(r);

    // Initially demand-zero: mincore reports {0, 0}
    std::array<uint8_t, 2> vec{9U, 9U};
    CHECK(sys_mincore(addr, 8192U, kUserScratch) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), vec.data(), kUserScratch, 2U) ==
            0);
    CHECK(vec[0] == 0U);
    CHECK(vec[1] == 0U);

    // Touch page 1 only -> mincore reports {0, 1}
    const char nonzero[] = "NONZERO_BYTES";
    map_anon_rw_page(*sp.proc, addr + 4096U);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), addr + 4096U, nonzero,
                                     sizeof(nonzero)) == 0);
    CHECK(sys_mincore(addr, 8192U, kUserScratch) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), vec.data(), kUserScratch, 2U) ==
            0);
    CHECK(vec[0] == 0U);
    CHECK(vec[1] == 1U);

    // MADV_DONTNEED reclaims page 1's PFA frame and restores zero-fill
    const uint64_t free_before = Kernel::MM::pfa_free_pages_count();
    CHECK(sys_madvise(addr, 8192U, MADV_DONTNEED) == 0);
    CHECK(Kernel::MM::pfa_free_pages_count() == free_before + 1ULL);

    CHECK(sys_mincore(addr, 8192U, kUserScratch) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), vec.data(), kUserScratch, 2U) ==
            0);
    CHECK(vec[0] == 0U);
    CHECK(vec[1] == 0U);

    HAL::PageFlags dz_flags = HAL::PageFlags::None;
    CHECK(sp.proc->address_space().query_demand_zero_page(addr + 4096U, dz_flags));

    // Benign madvise hints succeed
    CHECK(sys_madvise(addr, 8192U, MADV_NORMAL) == 0);
    CHECK(sys_madvise(addr, 8192U, MADV_WILLNEED) == 0);
    CHECK(sys_madvise(addr, 8192U, MADV_SEQUENTIAL) == 0);
    CHECK(sys_madvise(addr, 8192U, MADV_RANDOM) == 0);
    CHECK(sys_madvise(addr, 8192U, MADV_HUGEPAGE) == 0);
    CHECK(sys_madvise(addr, 8192U, MADV_NOHUGEPAGE) == 0);
    CHECK(sys_madvise(addr, 8192U, 999U) == ERR_EINVAL);

    // Unmapped range checks
    CHECK(sys_mincore(0x0000000012340000ULL, 4096U, kUserScratch) == ERR_ENOMEM);
    CHECK(sys_madvise(0x0000000012340000ULL, 4096U, MADV_DONTNEED) == ERR_ENOMEM);
    CHECK(sys_mincore(addr + 1U, 4096U, kUserScratch) == ERR_EINVAL);

    CHECK(sys_munmap(addr, 8192U) == 0);
    (void)sp.proc->address_space().unmap_user_page(kUserScratch);
    Kernel::MM::free_frame(scratch_frame);
}

TEST_CASE("msync mlock munlock mlockall munlockall validate arguments and mapped ranges",
          "[mm][syscalls][msync][mlock]") {
    init_vm_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const int64_t r = sys_mmap(0U, 8192U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                               static_cast<uint64_t>(-1), 0U);
    REQUIRE(r > 0);
    const auto addr = static_cast<uintptr_t>(r);

    CHECK(sys_msync(addr, 8192U, MS_SYNC) == 0);
    CHECK(sys_msync(addr, 8192U, MS_ASYNC | MS_INVALIDATE) == 0);
    CHECK(sys_msync(addr, 8192U, MS_ASYNC | MS_SYNC) == ERR_EINVAL);
    CHECK(sys_msync(addr + 1U, 4096U, MS_SYNC) == ERR_EINVAL);
    CHECK(sys_msync(0x0000000012340000ULL, 4096U, MS_SYNC) == ERR_ENOMEM);

    CHECK(sys_mlock(addr, 8192U) == 0);
    CHECK(sys_munlock(addr, 8192U) == 0);
    CHECK(sys_mlock(0x0000000012340000ULL, 4096U) == ERR_ENOMEM);
    CHECK(sys_munlock(0x0000000012340000ULL, 4096U) == ERR_ENOMEM);

    CHECK(sys_mlockall(MCL_CURRENT | MCL_FUTURE) == 0);
    CHECK(sys_munlockall() == 0);
    CHECK(sys_mlockall(0U) == ERR_EINVAL);
    CHECK(sys_mlockall(0x100U) == ERR_EINVAL);

    CHECK(sys_munmap(addr, 8192U) == 0);
}

TEST_CASE("extended VM syscalls teardown leaks zero physical frames", "[mm][syscalls][leaks]") {
    init_vm_test_env();

    run_vm_leak_cycle();
    const uint64_t base_free = Kernel::MM::pfa_free_pages_count();

    for (size_t i = 0U; i < 3U; ++i) {
        run_vm_leak_cycle();
        CHECK(Kernel::MM::pfa_free_pages_count() == base_free);
    }
}
