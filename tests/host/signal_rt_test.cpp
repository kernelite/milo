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
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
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

constexpr uintptr_t kUserDataPage = 0x00400000ULL;
constexpr uintptr_t kNormalStackPage = 0x00500000ULL;
constexpr uintptr_t kAltStackPage = 0x00600000ULL;

void init_signal_test_env() noexcept {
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

struct ScopedSigProc final {
    Process* proc{nullptr};
    explicit ScopedSigProc(uint32_t ppid = 0U) noexcept : proc(Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedSigProc() noexcept {
        Process::set_current(nullptr);
        if (proc != nullptr) {
            Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedSigProc(const ScopedSigProc&) = delete;
    ScopedSigProc& operator=(const ScopedSigProc&) = delete;
    ScopedSigProc(ScopedSigProc&&) = delete;
    ScopedSigProc& operator=(ScopedSigProc&&) = delete;
};

void map_rw_page(Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
}

} // namespace

TEST_CASE("sigaltstack validates bounds, rejects SS_ONSTACK changes, and switches SP_EL0",
          "[signal][sigaltstack]") {
    init_signal_test_env();
    ScopedSigProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    map_rw_page(*sp.proc, kUserDataPage);
    map_rw_page(*sp.proc, kNormalStackPage);
    map_rw_page(*sp.proc, kAltStackPage);

    const uintptr_t normal_sp = kNormalStackPage + 2048U;
    HAL::CpuContext ctx{};
    HAL::get_cpu().set_user_stack_pointer(ctx, normal_sp);
    HAL::get_cpu().set_user_pc(ctx, 0x00400100ULL);
    HAL::get_cpu().set_reg(ctx, 0U, 123ULL);

    const uintptr_t new_ss_uaddr = kUserDataPage;
    const uintptr_t old_ss_uaddr = kUserDataPage + 64U;

    // ss_size < MINSIGSTKSZ -> -ENOMEM
    linux_stack_t small_ss{
        .ss_sp = kAltStackPage,
        .ss_flags = 0,
        .pad = 0,
        .ss_size = MINSIGSTKSZ - 1U,
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), new_ss_uaddr, &small_ss,
                                     sizeof(small_ss)) == 0);
    CHECK(sys_sigaltstack(ctx, new_ss_uaddr, 0U) == ERR_ENOMEM);

    // Unknown ss_flags -> -EINVAL
    linux_stack_t bad_flags_ss{
        .ss_sp = kAltStackPage,
        .ss_flags = 0x100,
        .pad = 0,
        .ss_size = 4096U,
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), new_ss_uaddr, &bad_flags_ss,
                                     sizeof(bad_flags_ss)) == 0);
    CHECK(sys_sigaltstack(ctx, new_ss_uaddr, 0U) == ERR_EINVAL);

    // Valid alternate stack registration
    linux_stack_t valid_ss{
        .ss_sp = kAltStackPage,
        .ss_flags = 0,
        .pad = 0,
        .ss_size = 4096U,
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), new_ss_uaddr, &valid_ss,
                                     sizeof(valid_ss)) == 0);
    REQUIRE(sys_sigaltstack(ctx, new_ss_uaddr, old_ss_uaddr) == 0);

    linux_stack_t got_old{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_old, old_ss_uaddr,
                                       sizeof(got_old)) == 0);
    CHECK(static_cast<uint32_t>(got_old.ss_flags) == SS_DISABLE);

    // Query back registered altstack
    REQUIRE(sys_sigaltstack(ctx, 0U, old_ss_uaddr) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_old, old_ss_uaddr,
                                       sizeof(got_old)) == 0);
    CHECK(got_old.ss_sp == kAltStackPage);
    CHECK(got_old.ss_size == 4096U);
    CHECK(got_old.ss_flags == 0);

    // SA_ONSTACK signal delivery switches SP_EL0 to altstack and sigreturn restores normal_sp
    const SigAction act{
        .handler = 0x00400200ULL,
        .flags = SA_ONSTACK | Kernel::UAPI::SA_FLAG_RESTORER,
        .restorer = 0x00400300ULL,
        .mask = 0ULL,
    };
    REQUIRE(sp.proc->signals().set_action(10U, act));
    send_signal(*sp.proc, 10U);
    deliver_pending_signals(ctx);

    const uintptr_t handler_sp = HAL::get_cpu().get_user_stack_pointer(ctx);
    CHECK(handler_sp >= kAltStackPage);
    CHECK(handler_sp < kAltStackPage + 4096U);
    CHECK(HAL::get_cpu().get_user_pc(ctx) == 0x00400200ULL);

    // Modifying altstack while executing on SS_ONSTACK -> -EPERM; querying with null new_ss reports
    // SS_ONSTACK
    CHECK(sys_sigaltstack(ctx, new_ss_uaddr, old_ss_uaddr) == ERR_EPERM);
    REQUIRE(sys_sigaltstack(ctx, 0U, old_ss_uaddr) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_old, old_ss_uaddr,
                                       sizeof(got_old)) == 0);
    CHECK(static_cast<uint32_t>(got_old.ss_flags) == SS_ONSTACK);

    // rt_sigreturn restores original normal_sp and PC
    CHECK(sys_rt_sigreturn(ctx) == 123);
    CHECK(HAL::get_cpu().get_user_stack_pointer(ctx) == normal_sp);
    CHECK(HAL::get_cpu().get_user_pc(ctx) == 0x00400100ULL);

    // Disable altstack cleanly
    linux_stack_t disable_ss{
        .ss_sp = 0ULL,
        .ss_flags = static_cast<int32_t>(SS_DISABLE),
        .pad = 0,
        .ss_size = 0ULL,
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), new_ss_uaddr, &disable_ss,
                                     sizeof(disable_ss)) == 0);
    REQUIRE(sys_sigaltstack(ctx, new_ss_uaddr, 0U) == 0);
    REQUIRE(sys_sigaltstack(ctx, 0U, old_ss_uaddr) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &got_old, old_ss_uaddr,
                                       sizeof(got_old)) == 0);
    CHECK(static_cast<uint32_t>(got_old.ss_flags) == SS_DISABLE);
}

TEST_CASE("rt_sigsuspend, rt_sigpending, rt_sigtimedwait, and rt_sigqueueinfo work per POSIX",
          "[signal][rt]") {
    init_signal_test_env();
    ScopedSigProc sp;
    ScopedSigProc other;
    REQUIRE(sp.proc != nullptr);
    REQUIRE(other.proc != nullptr);
    Process::set_current(sp.proc);

    map_rw_page(*sp.proc, kUserDataPage);
    map_rw_page(*sp.proc, kNormalStackPage);

    const uintptr_t mask_uaddr = kUserDataPage;
    const uintptr_t info_uaddr = kUserDataPage + 64U;
    const uintptr_t ts_uaddr = kUserDataPage + 256U;

    // Block SIGUSR1 (10)
    const uint64_t sigusr1_bit = 1ULL << (10U - 1U);
    sp.proc->signals().set_blocked(sigusr1_bit);

    // rt_sigqueueinfo: spoofing SI_USER on another process -> -EPERM
    linux_siginfo_t spoof_info{};
    spoof_info.si_code = SI_USER;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), info_uaddr, &spoof_info,
                                     sizeof(spoof_info)) == 0);
    CHECK(sys_rt_sigqueueinfo(static_cast<int32_t>(other.proc->tgid()), 10ULL, info_uaddr) ==
          ERR_EPERM);

    // Queue SIGUSR1 to self with SI_QUEUE payload
    linux_siginfo_t q_info{};
    q_info.si_code = SI_QUEUE;
    q_info.si_value = 0xCAFEBABEULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), info_uaddr, &q_info,
                                     sizeof(q_info)) == 0);
    REQUIRE(sys_rt_sigqueueinfo(static_cast<int32_t>(sp.proc->tgid()), 10ULL, info_uaddr) == 0);

    // rt_sigpending reports pending blocked signal without consuming it
    CHECK(sys_rt_sigpending(mask_uaddr, 4U) == ERR_EINVAL);
    REQUIRE(sys_rt_sigpending(mask_uaddr, sizeof(uint64_t)) == 0);
    uint64_t pending_out = 0ULL;
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &pending_out, mask_uaddr,
                                       sizeof(pending_out)) == 0);
    CHECK((pending_out & sigusr1_bit) == sigusr1_bit);

    // rt_sigtimedwait synchronously dequeues SIGUSR1 and copies siginfo_t
    linux_siginfo_t out_info{};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), mask_uaddr, &sigusr1_bit,
                                     sizeof(sigusr1_bit)) == 0);
    CHECK(sys_rt_sigtimedwait(mask_uaddr, info_uaddr, 0U, sizeof(uint64_t)) == 10);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &out_info, info_uaddr,
                                       sizeof(out_info)) == 0);
    CHECK(out_info.si_signo == 10);
    CHECK(out_info.si_code == SI_QUEUE);
    CHECK(out_info.si_value == 0xCAFEBABEULL);

    // rt_sigtimedwait with negative timespec -> -EINVAL, expired timespec -> -EAGAIN
    linux_timespec neg_ts{.tv_sec = -1, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ts_uaddr, &neg_ts, sizeof(neg_ts)) ==
            0);
    CHECK(sys_rt_sigtimedwait(mask_uaddr, 0U, ts_uaddr, sizeof(uint64_t)) == ERR_EINVAL);

    linux_timespec zero_ts{.tv_sec = 0, .tv_nsec = 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ts_uaddr, &zero_ts,
                                     sizeof(zero_ts)) == 0);
    CHECK(sys_rt_sigtimedwait(mask_uaddr, 0U, ts_uaddr, sizeof(uint64_t)) == ERR_EAGAIN);

    // rt_sigsuspend swaps mask, wakes on pending signal, returns -EINTR, and restores mask
    const SigAction act{
        .handler = 0x00400200ULL,
        .flags = Kernel::UAPI::SA_FLAG_RESTORER,
        .restorer = 0x00400300ULL,
        .mask = 0ULL,
    };
    REQUIRE(sp.proc->signals().set_action(10U, act));
    send_signal(*sp.proc, 10U);

    const uint64_t empty_mask = 0ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), mask_uaddr, &empty_mask,
                                     sizeof(empty_mask)) == 0);
    CHECK(sys_rt_sigsuspend(mask_uaddr, sizeof(uint64_t)) == ERR_EINTR);

    HAL::CpuContext ctx{};
    HAL::get_cpu().set_user_stack_pointer(ctx, kNormalStackPage + 2048U);
    HAL::get_cpu().set_user_pc(ctx, 0x00400100ULL);
    deliver_pending_signals(ctx);
    CHECK(HAL::get_cpu().get_user_pc(ctx) == 0x00400200ULL);
    CHECK(sys_rt_sigreturn(ctx) == 0);
    CHECK(sp.proc->signals().blocked() == sigusr1_bit);
}

TEST_CASE("SA_SIGINFO frame exposes AArch64 ucontext and rt_sigreturn restores FP/SIMD and TLS",
          "[signal][rt_siginfo]") {
    init_signal_test_env();
    ScopedSigProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    map_rw_page(*sp.proc, kUserDataPage);
    map_rw_page(*sp.proc, kNormalStackPage);
    map_rw_page(*sp.proc, kAltStackPage);

    auto& cpu = HAL::get_cpu();
    HAL::CpuContext ctx{};
    const uintptr_t orig_sp = kNormalStackPage + 2048U;
    const uintptr_t orig_pc = 0x00400500ULL;
    const uintptr_t orig_tls = 0x00778899AABBCCDDULL;
    cpu.set_user_stack_pointer(ctx, orig_sp);
    cpu.set_user_pc(ctx, orig_pc);
    cpu.set_user_tls_pointer(ctx, orig_tls);

    const uintptr_t sa_uaddr = kUserDataPage;
    const uintptr_t ss_uaddr = kUserDataPage + 64U;
    const uintptr_t info_uaddr = kUserDataPage + 128U;

    const linux_stack_t alt_ss{
        .ss_sp = kAltStackPage,
        .ss_flags = 0,
        .pad = 0,
        .ss_size = 4096U,
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), ss_uaddr, &alt_ss, sizeof(alt_ss)) ==
            0);
    REQUIRE(sys_sigaltstack(ctx, ss_uaddr, 0U) == 0);

    const uint64_t initial_mask = (1ULL << (12U - 1U)); // SIGUSR2
    sp.proc->signals().set_blocked(initial_mask);

    const linux_sigaction sa{
        .sa_handler = 0x00400880ULL,
        .sa_flags =
            Kernel::UAPI::SA_SIGINFO | Kernel::UAPI::SA_ONSTACK | Kernel::UAPI::SA_FLAG_RESTORER,
        .sa_restorer = 0x00400990ULL,
        .sa_mask = (1ULL << (10U - 1U)),
    };
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), sa_uaddr, &sa, sizeof(sa)) == 0);
    REQUIRE(sys_rt_sigaction(10ULL, sa_uaddr, 0U, sizeof(uint64_t)) == 0);

    linux_siginfo_t q_info{};
    q_info.si_code = SI_QUEUE;
    q_info.si_value = 0xDEADBEEFCAFE1234ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), info_uaddr, &q_info,
                                     sizeof(q_info)) == 0);
    REQUIRE(sys_rt_sigqueueinfo(static_cast<int32_t>(sp.proc->tgid()), 10ULL, info_uaddr) == 0);

    cpu.set_reg(ctx, 8U, 0x1122334455667788ULL);
    cpu.set_reg(ctx, 19U, 0x99AABBCCDDEEFF00ULL);

    uint64_t orig_q[64]{};
    for (size_t i = 0; i < 64U; ++i) {
        orig_q[i] = 0x1000000000000000ULL + static_cast<uint64_t>(i);
    }
    cpu.restore_fp_state(ctx, 0x01020304ULL, 0x0000001FULL, orig_q);

    deliver_pending_signals(ctx);
    CHECK(cpu.get_user_pc(ctx) == 0x00400880ULL);
    CHECK(cpu.get_reg(ctx, 0U) == 10ULL);
    CHECK(cpu.get_reg(ctx, 30U) == 0x00400990ULL);

    const uintptr_t frame_siginfo = static_cast<uintptr_t>(cpu.get_reg(ctx, 1U));
    const uintptr_t frame_uc = static_cast<uintptr_t>(cpu.get_reg(ctx, 2U));
    REQUIRE(frame_siginfo != 0U);
    REQUIRE(frame_uc == frame_siginfo + sizeof(linux_siginfo_t));
    CHECK(cpu.get_user_stack_pointer(ctx) < kAltStackPage + 4096U);
    CHECK(cpu.get_user_stack_pointer(ctx) >= kAltStackPage);

    linux_siginfo_t delivered_info{};
    linux_ucontext_frame delivered_uc{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &delivered_info, frame_siginfo,
                                       sizeof(delivered_info)) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &delivered_uc, frame_uc,
                                       sizeof(delivered_uc)) == 0);
    CHECK(delivered_info.si_signo == 10);
    CHECK(delivered_info.si_code == SI_QUEUE);
    CHECK(delivered_info.si_value == 0xDEADBEEFCAFE1234ULL);
    CHECK(delivered_uc.uc_sigmask == initial_mask);
    CHECK(delivered_uc.uc_mcontext.sp == orig_sp);
    CHECK(delivered_uc.uc_mcontext.pc == orig_pc);
    CHECK(delivered_uc.uc_mcontext.regs[8] == 0x1122334455667788ULL);
    CHECK(delivered_uc.uc_mcontext.regs[19] == 0x99AABBCCDDEEFF00ULL);
    CHECK(delivered_uc.uc_mcontext.fpsimd.magic == AARCH64_FPSIMD_MAGIC);
    CHECK(delivered_uc.uc_mcontext.fpsimd.fpcr == 0x01020304U);
    CHECK(delivered_uc.uc_mcontext.fpsimd.fpsr == 0x0000001FU);
    CHECK(delivered_uc.uc_mcontext.fpsimd.vregs[16] == orig_q[16]);

    // Clobber GPRs, SP, PC, TLS, and FP/SIMD inside handler before rt_sigreturn
    cpu.set_reg(ctx, 8U, 0ULL);
    cpu.set_reg(ctx, 19U, 0ULL);
    cpu.set_user_tls_pointer(ctx, 0x1234ULL);
    const uint64_t zero_q[64]{};
    cpu.restore_fp_state(ctx, 0ULL, 0ULL, zero_q);

    REQUIRE(sys_rt_sigreturn(ctx) == 0);
    CHECK(sp.proc->signals().blocked() == initial_mask);
    CHECK(cpu.get_user_stack_pointer(ctx) == orig_sp);
    CHECK(cpu.get_user_pc(ctx) == orig_pc);
    CHECK(cpu.get_user_tls_pointer(ctx) == orig_tls);
    CHECK(cpu.get_reg(ctx, 8U) == 0x1122334455667788ULL);
    CHECK(cpu.get_reg(ctx, 19U) == 0x99AABBCCDDEEFF00ULL);

    uint64_t out_fpcr = 0ULL;
    uint64_t out_fpsr = 0ULL;
    uint64_t out_q[64]{};
    cpu.save_fp_state(ctx, out_fpcr, out_fpsr, out_q);
    CHECK(out_fpcr == 0x01020304ULL);
    CHECK(out_fpsr == 0x0000001FULL);
    for (size_t i = 0; i < 64U; ++i) {
        CHECK(out_q[i] == orig_q[i]);
    }
}

TEST_CASE("SignalSyscalls sigaction, sigprocmask, kill, sigtimedwait, and sigqueueinfo edge cases",
          "[signal][syscalls]") {
    init_signal_test_env();

    // Null current process guards
    auto* const saved_cur = Process::current();
    Process::set_current(nullptr);
    CHECK(sys_rt_sigaction(10U, 0U, 0U, sizeof(uint64_t)) == ERR_EINVAL);
    CHECK(sys_rt_sigprocmask(SIG_BLOCK, 0U, 0U, sizeof(uint64_t)) == ERR_EINVAL);
    CHECK(sys_kill(1, 10U) == ERR_EINVAL);
    CHECK(sys_rt_sigtimedwait(0U, 0U, 0U, sizeof(uint64_t)) == ERR_EINVAL);
    CHECK(sys_rt_sigqueueinfo(1, 10U, 0U) == ERR_EINVAL);
    Process::set_current(saved_cur);

    ScopedSigProc sp;
    Process::set_current(sp.proc);
    constexpr uintptr_t kPage = 0x20000000ULL;
    const uintptr_t paddr = Kernel::MM::alloc_frame();
    REQUIRE(paddr != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kPage, paddr, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    // sigaction validation and EFAULT
    CHECK(sys_rt_sigaction(0U, 0U, 0U, sizeof(uint64_t)) == ERR_EINVAL);
    CHECK(sys_rt_sigaction(999U, 0U, 0U, sizeof(uint64_t)) == ERR_EINVAL);
    CHECK(sys_rt_sigaction(10U, 0U, 0U, 4U) == ERR_EINVAL);
    CHECK(sys_rt_sigaction(10U, 0U, 0x1000U, sizeof(uint64_t)) == ERR_EFAULT);
    CHECK(sys_rt_sigaction(10U, 0x1000U, 0U, sizeof(uint64_t)) == ERR_EFAULT);

    linux_sigaction act{};
    act.sa_handler = 0x400000ULL;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage, &act, sizeof(act)) == 0);
    // SIGKILL (9) cannot be caught
    CHECK(sys_rt_sigaction(9U, kPage, 0U, sizeof(uint64_t)) == ERR_EINVAL);
    CHECK(sys_rt_sigaction(10U, kPage, kPage + 64U, sizeof(uint64_t)) == 0);

    // sigprocmask validation, EFAULT, BLOCK/UNBLOCK/SETMASK
    CHECK(sys_rt_sigprocmask(SIG_BLOCK, 0U, 0U, 4U) == ERR_EINVAL);
    CHECK(sys_rt_sigprocmask(SIG_BLOCK, 0U, 0x1000U, sizeof(uint64_t)) == ERR_EFAULT);
    CHECK(sys_rt_sigprocmask(SIG_BLOCK, 0x1000U, 0U, sizeof(uint64_t)) == ERR_EFAULT);
    uint64_t mask_val = 1ULL << 9U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage, &mask_val,
                                     sizeof(mask_val)) == 0);
    CHECK(sys_rt_sigprocmask(SIG_BLOCK, kPage, kPage + 8U, sizeof(uint64_t)) == 0);
    CHECK(sys_rt_sigprocmask(SIG_UNBLOCK, kPage, 0U, sizeof(uint64_t)) == 0);
    CHECK(sys_rt_sigprocmask(SIG_SETMASK, kPage, 0U, sizeof(uint64_t)) == 0);
    CHECK(sys_rt_sigprocmask(99U, kPage, 0U, sizeof(uint64_t)) == ERR_EINVAL);

    // kill: bad sig, missing pid, pid==0, pid==-1, pid==-pgid
    CHECK(sys_kill(static_cast<int32_t>(sp.proc->pid()), 999U) == ERR_EINVAL);
    CHECK(sys_kill(99999, 10U) == ERR_ESRCH);
    CHECK(sys_kill(static_cast<int32_t>(sp.proc->pid()), 0U) == 0);
    CHECK(sys_kill(0, 0U) == 0);
    CHECK(sys_kill(-static_cast<int32_t>(sp.proc->pgid()), 0U) == 0);
    CHECK(sys_kill(-1, 0U) == ERR_ESRCH);

    // rt_sigtimedwait: bad sigsetsize, EFAULT, bad timespec, timeout EAGAIN, queued dequeue
    CHECK(sys_rt_sigtimedwait(kPage, 0U, 0U, 4U) == ERR_EINVAL);
    CHECK(sys_rt_sigtimedwait(0x1000U, 0U, 0U, sizeof(uint64_t)) == ERR_EFAULT);
    CHECK(sys_rt_sigtimedwait(kPage, 0U, 0x1000U, sizeof(uint64_t)) == ERR_EFAULT);

    linux_timespec bad_ts{-1, 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage + 128U, &bad_ts,
                                     sizeof(bad_ts)) == 0);
    CHECK(sys_rt_sigtimedwait(kPage, 0U, kPage + 128U, sizeof(uint64_t)) == ERR_EINVAL);

    linux_timespec zero_ts{0, 0};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), kPage + 128U, &zero_ts,
                                     sizeof(zero_ts)) == 0);
    CHECK(sys_rt_sigtimedwait(kPage, 0U, kPage + 128U, sizeof(uint64_t)) == ERR_EAGAIN);

    // Queue signal 10 (already blocked in mask_val) and dequeue via rt_sigtimedwait
    CHECK(sys_kill(static_cast<int32_t>(sp.proc->pid()), 10U) == 0);
    CHECK(sys_rt_sigtimedwait(kPage, kPage + 256U, kPage + 128U, sizeof(uint64_t)) == 10);

    // rt_sigqueueinfo validation and EFAULT
    CHECK(sys_rt_sigqueueinfo(static_cast<int32_t>(sp.proc->pid()), 999U, kPage) == ERR_EINVAL);
    CHECK(sys_rt_sigqueueinfo(0, 10U, kPage) == ERR_ESRCH);
    CHECK(sys_rt_sigqueueinfo(99999, 10U, kPage) == ERR_ESRCH);
    CHECK(sys_rt_sigqueueinfo(static_cast<int32_t>(sp.proc->pid()), 10U, 0x1000U) == ERR_EFAULT);
}
