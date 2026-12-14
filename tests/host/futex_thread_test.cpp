// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "sync/Futex.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/signal.hpp"
#include "uapi/sys.hpp"
#include "uapi/time.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Process;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPage = 0x00400000ULL;

void init_futex_test_env() noexcept {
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

    Kernel::Sync::futex_reset();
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
        HostTest::set_switch_callback(nullptr);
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

struct FutexSwitchState {
    Process* proc{nullptr};
    uintptr_t uaddr1{0U};
    uintptr_t uaddr2{0U};
    uint32_t expected_val{0U};
    uint32_t mode{0U}; // 0 = bitset wake, 1 = cmp_requeue + wake uaddr2
    uint32_t step{0U};
    int64_t mismatch_wake_rc{-1};
    int64_t requeue_mismatch_rc{-1};
    int64_t requeue_rc{-1};
    int64_t wake1_after_rc{-1};
    int64_t wake2_after_rc{-1};
};

FutexSwitchState* g_futex_sw = nullptr;

void futex_switch_pump() noexcept {
    if (g_futex_sw == nullptr || g_futex_sw->proc == nullptr) {
        return;
    }
    Process::set_current(g_futex_sw->proc);
    if (g_futex_sw->mode == 0U) {
        if (g_futex_sw->step == 0U) {
            g_futex_sw->step = 1U;
            // Non-matching bitset must wake 0 waiters
            g_futex_sw->mismatch_wake_rc = sys_futex(
                g_futex_sw->uaddr1, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1U, 0U, 0U, 0x02U);
            // Matching bitset wakes the waiter
            (void)sys_futex(g_futex_sw->uaddr1, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1U, 0U, 0U,
                            0x04U);
        }
    } else if (g_futex_sw->mode == 1U) {
        if (g_futex_sw->step == 0U) {
            g_futex_sw->step = 1U;
            // Mismatched expected value -> -EAGAIN
            g_futex_sw->requeue_mismatch_rc =
                sys_futex(g_futex_sw->uaddr1, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 0U, 1U,
                          g_futex_sw->uaddr2, g_futex_sw->expected_val + 1U);
            // Matching value requeues waiter from uaddr1 -> uaddr2
            g_futex_sw->requeue_rc =
                sys_futex(g_futex_sw->uaddr1, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 0U, 1U,
                          g_futex_sw->uaddr2, g_futex_sw->expected_val);
            // uaddr1 now has 0 waiters, uaddr2 has 1 waiter
            g_futex_sw->wake1_after_rc =
                sys_futex(g_futex_sw->uaddr1, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1U, 0U, 0U, 0U);
            g_futex_sw->wake2_after_rc =
                sys_futex(g_futex_sw->uaddr2, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1U, 0U, 0U, 0U);
        }
    }
}

} // namespace

TEST_CASE("Futex bitset and requeue operations validate arguments and wake/requeue atomically",
          "[sync][futex]") {
    init_futex_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t uaddr1 = kUserPage;
    const uintptr_t uaddr2 = kUserPage + 64U;
    const uintptr_t user_timeout = kUserPage + 128U;
    const uint32_t init_val = 42U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), uaddr1, &init_val,
                                     sizeof(init_val)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), uaddr2, &init_val,
                                     sizeof(init_val)) == 0);

    // Zero bitset rejected with -EINVAL
    CHECK(sys_futex(uaddr1, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, init_val, 0U, 0U, 0U) ==
          ERR_EINVAL);
    CHECK(sys_futex(uaddr1, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1U, 0U, 0U, 0U) == ERR_EINVAL);

    // Value mismatch -> -EAGAIN
    CHECK(sys_futex(uaddr1, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, init_val + 1U, 0U, 0U,
                    FUTEX_BITSET_MATCH_ANY) == ERR_EAGAIN);

    // Invalid timespec -> -EINVAL
    linux_timespec bad_ts{.tv_sec = 0, .tv_nsec = 1000000000LL};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), user_timeout, &bad_ts,
                                     sizeof(bad_ts)) == 0);
    CHECK(sys_futex(uaddr1, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME, init_val, user_timeout, 0U,
                    0x01U) == ERR_EINVAL);

    // Expired absolute CLOCK_REALTIME timeout -> -ETIMEDOUT
    linux_timespec expired_ts{.tv_sec = 0, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), user_timeout, &expired_ts,
                                     sizeof(expired_ts)) == 0);
    CHECK(sys_futex(uaddr1, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME, init_val, user_timeout, 0U,
                    0x01U) == ERR_ETIMEDOUT);

    // Selective bitset wakeup
    FutexSwitchState sw{};
    sw.proc = sp.proc;
    sw.uaddr1 = uaddr1;
    sw.uaddr2 = uaddr2;
    sw.expected_val = init_val;
    sw.mode = 0U;
    g_futex_sw = &sw;
    HostTest::set_switch_callback(futex_switch_pump);

    CHECK(sys_futex(uaddr1, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, init_val, 0U, 0U, 0x05U) == 0);
    CHECK(sw.mismatch_wake_rc == 0);

    // FUTEX_CMP_REQUEUE: mismatch returns -EAGAIN, match atomically moves waiter to uaddr2
    sw.mode = 1U;
    sw.step = 0U;
    CHECK(sys_futex(uaddr1, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, init_val, 0U, 0U, 0U) == 0);
    CHECK(sw.requeue_mismatch_rc == ERR_EAGAIN);
    CHECK(sw.requeue_rc == 1);
    CHECK(sw.wake1_after_rc == 0);
    CHECK(sw.wake2_after_rc == 1);

    // Non-cmp FUTEX_REQUEUE with 0 waiters returns 0
    CHECK(sys_futex(uaddr1, FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG, 1U, 1U, uaddr2, 0U) == 0);

    g_futex_sw = nullptr;
}

TEST_CASE("Robust futex list registration, readback, and thread-exit cleanup", "[sync][robust]") {
    init_futex_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t head_uaddr = kUserPage;
    const uintptr_t node1_uaddr = kUserPage + 64U;
    const uintptr_t futex1_uaddr = node1_uaddr + 8U; // futex_offset = +8
    const uintptr_t node2_uaddr = kUserPage + 128U;
    const uintptr_t futex2_uaddr = node2_uaddr + 8U;
    const uintptr_t out_head_uaddr = kUserPage + 256U;
    const uintptr_t out_len_uaddr = kUserPage + 264U;

    // Validation: wrong length -> -EINVAL, unmapped head -> -EFAULT
    CHECK(sys_set_robust_list(head_uaddr, 16U) == ERR_EINVAL);
    CHECK(sys_set_robust_list(Kernel::MM::user_addr_space_limit(),
                              sizeof(linux_robust_list_head)) == ERR_EFAULT);
    CHECK(sys_set_robust_list(head_uaddr, sizeof(linux_robust_list_head)) == 0);

    // get_robust_list readback & error checks
    CHECK(sys_get_robust_list(-1, out_head_uaddr, out_len_uaddr) == ERR_EINVAL);
    CHECK(sys_get_robust_list(99999, out_head_uaddr, out_len_uaddr) == ERR_ESRCH);
    CHECK(sys_get_robust_list(0, 0U, out_len_uaddr) == ERR_EFAULT);
    CHECK(sys_get_robust_list(0, out_head_uaddr, 0U) == ERR_EFAULT);
    REQUIRE(sys_get_robust_list(0, out_head_uaddr, out_len_uaddr) == 0);

    uint64_t got_head = 0ULL;
    uint64_t got_len = 0ULL;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_head, out_head_uaddr,
                                       sizeof(got_head)) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_len, out_len_uaddr,
                                       sizeof(got_len)) == 0);
    CHECK(got_head == head_uaddr);
    CHECK(got_len == sizeof(linux_robust_list_head));

    // Build 2-node robust list: node1 owned by proc->pid() with FUTEX_WAITERS; node2 owned by 777
    linux_robust_list_head head{
        .list = {.next = node1_uaddr},
        .futex_offset = 8,
        .list_op_pending = 0ULL,
    };
    linux_robust_list node1{.next = node2_uaddr};
    linux_robust_list node2{.next = head_uaddr};
    const uint32_t owned_word = sp.proc->pid() | FUTEX_WAITERS;
    const uint32_t other_word = 777U;

    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), head_uaddr, &head, sizeof(head)) ==
            0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), node1_uaddr, &node1,
                                     sizeof(node1)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), node2_uaddr, &node2,
                                     sizeof(node2)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), futex1_uaddr, &owned_word,
                                     sizeof(owned_word)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), futex2_uaddr, &other_word,
                                     sizeof(other_word)) == 0);

    cleanup_robust_list(*sp.proc);

    uint32_t after1 = 0U;
    uint32_t after2 = 0U;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &after1, futex1_uaddr,
                                       sizeof(after1)) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &after2, futex2_uaddr,
                                       sizeof(after2)) == 0);
    CHECK(after1 == (FUTEX_OWNER_DIED | FUTEX_WAITERS));
    CHECK(after2 == other_word);
    CHECK(sp.proc->robust_list_head() == 0U);
    CHECK(sp.proc->robust_list_len() == 0U);

    // sys_rseq returns documented -ENOSYS
    CHECK(sys_rseq(0U, 32U, 0, 0U) == ERR_ENOSYS);
}

TEST_CASE("clone3 argument decoding validates sizes, flags, stacks, and leaks zero frames",
          "[process][clone3]") {
    init_futex_test_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const size_t base_free = Kernel::MM::pfa_free_pages_count();
    uint64_t legacy_flags = 0ULL;
    uintptr_t child_stack = 0U;
    uintptr_t parent_tid = 0U;
    uint64_t tls = 0ULL;
    uintptr_t child_tid = 0U;

    // Invalid sizes & null/unmapped pointers
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage, 63U, legacy_flags,
                                          child_stack, parent_tid, tls, child_tid) == ERR_EINVAL);
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage,
                                          HAL::get_platform_info().page_size + 1U, legacy_flags,
                                          child_stack, parent_tid, tls, child_tid) == ERR_EINVAL);
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), 0U, sizeof(linux_clone_args),
                                          legacy_flags, child_stack, parent_tid, tls,
                                          child_tid) == ERR_EFAULT);

    // Invalid CSIGNAL inside flags, unknown flag, and invalid exit_signal
    linux_clone_args bad_args{};
    bad_args.flags = SIGCHLD_NUM;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kUserPage, &bad_args,
                                     sizeof(bad_args)) == 0);
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage,
                                          sizeof(linux_clone_args), legacy_flags, child_stack,
                                          parent_tid, tls, child_tid) == ERR_EINVAL);

    bad_args = linux_clone_args{};
    bad_args.exit_signal = 9ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kUserPage, &bad_args,
                                     sizeof(bad_args)) == 0);
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage,
                                          sizeof(linux_clone_args), legacy_flags, child_stack,
                                          parent_tid, tls, child_tid) == ERR_EINVAL);

    bad_args = linux_clone_args{};
    bad_args.flags = 0x800000000ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kUserPage, &bad_args,
                                     sizeof(bad_args)) == 0);
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage,
                                          sizeof(linux_clone_args), legacy_flags, child_stack,
                                          parent_tid, tls, child_tid) == ERR_EINVAL);

    // Valid thread clone3 args
    linux_clone_args thread_args{};
    thread_args.flags = CLONE_VM | CLONE_THREAD | CLONE_FILES | CLONE_SIGHAND | CLONE_SETTLS;
    thread_args.stack = 0x00500000ULL;
    thread_args.stack_size = 0x4000ULL;
    thread_args.tls = 0x00600000ULL;
    thread_args.parent_tid = kUserPage + 256U;
    thread_args.child_tid = kUserPage + 264U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kUserPage, &thread_args,
                                     sizeof(thread_args)) == 0);
    REQUIRE(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage,
                                            sizeof(linux_clone_args), legacy_flags, child_stack,
                                            parent_tid, tls, child_tid) == 0);
    CHECK(child_stack == 0x00504000ULL);
    CHECK(tls == 0x00600000ULL);
    CHECK(parent_tid == kUserPage + 256U);
    CHECK(child_tid == kUserPage + 264U);

    // Extended size with non-zero trailing bytes -> -E2BIG
    const uint8_t nonzero = 1U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kUserPage + sizeof(linux_clone_args),
                                     &nonzero, 1U) == 0);
    CHECK(validate_and_decode_clone3_args(sp.proc->address_space(), kUserPage,
                                          sizeof(linux_clone_args) + 8U, legacy_flags, child_stack,
                                          parent_tid, tls, child_tid) == ERR_E2BIG);

    // Exited Zombie threads are reaped automatically on create_thread() so sequential waves do not
    // exhaust rlim_nproc or leak kernel stack frames.
    const size_t baseline_procs = Process::active_count();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    Process* t1 = Process::create_thread(*sp.proc);
    REQUIRE(t1 != nullptr);
    t1->set_state(ProcessState::Zombie);
    Process* t2 = Process::create_thread(*sp.proc);
    REQUIRE(t2 != nullptr);
    CHECK(Process::active_count() == baseline_procs + 1U);
    t2->set_state(ProcessState::Zombie);
    Process::reap_zombie_threads();
    CHECK(Process::active_count() == baseline_procs);
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

    // Futex validation, EFAULT, ETIMEDOUT, and requeue paths
    CHECK(Kernel::Sync::futex_wake_bitset_in_as(sp.proc->address_space(), kUserPage + 1U, 1U, 1U) ==
          ERR_EINVAL);
    CHECK(Kernel::Sync::futex_wake_bitset_in_as(sp.proc->address_space(), kUserPage, 1U, 0U) ==
          ERR_EINVAL);
    CHECK(Kernel::Sync::futex_wake_bitset_in_as(
              sp.proc->address_space(), Kernel::MM::user_addr_space_limit(), 1U, 1U) == ERR_EFAULT);
    CHECK(Kernel::Sync::futex_wake_bitset_in_as(sp.proc->address_space(), kUserPage, 0U, 1U) == 0);
    CHECK(Kernel::Sync::futex_wake_bitset_in_as(sp.proc->address_space(), 0x30000000ULL, 1U, 1U) ==
          ERR_EFAULT);

    Process::set_current(sp.proc);
    const uint32_t word_val = 42U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kUserPage, &word_val,
                                     sizeof(word_val)) == 0);
    CHECK(Kernel::Sync::futex_wait(kUserPage, 99U, false, 0ULL, false) == ERR_EAGAIN);
    CHECK(Kernel::Sync::futex_wait(kUserPage, 42U, true, 0ULL, false) == ERR_ETIMEDOUT);

    CHECK(Kernel::Sync::futex_requeue(kUserPage + 1U, kUserPage, 1U, 1U, false, 0U) == ERR_EINVAL);
    CHECK(Kernel::Sync::futex_requeue(Kernel::MM::user_addr_space_limit(), kUserPage, 1U, 1U, false,
                                      0U) == ERR_EFAULT);
    CHECK(Kernel::Sync::futex_requeue(0x30000000ULL, kUserPage, 1U, 1U, false, 0U) == ERR_EFAULT);
    CHECK(Kernel::Sync::futex_requeue(kUserPage, kUserPage + 4U, 1U, 1U, true, 99U) == ERR_EAGAIN);
    CHECK(Kernel::Sync::futex_requeue(kUserPage, kUserPage + 4U, 1U, 1U, true, 42U) == 0);
    Kernel::Sync::futex_reset();

    CHECK(Kernel::MM::pfa_free_pages_count() == base_free);
}
