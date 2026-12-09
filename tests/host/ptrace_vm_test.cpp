// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/sys.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using Kernel::Process::Process;
using Kernel::Process::ProcessState;

void init_ptrace_test_env() noexcept {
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

uintptr_t map_rw_page(Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    return vaddr;
}

} // namespace

TEST_CASE("ptrace UAPI struct user_pt_regs matches Linux AArch64 ABI", "[ptrace][uapi]") {
    CHECK(sizeof(linux_user_pt_regs) == 272U);
    CHECK(offsetof(linux_user_pt_regs, regs) == 0U);
    CHECK(offsetof(linux_user_pt_regs, sp) == 248U);
    CHECK(offsetof(linux_user_pt_regs, pc) == 256U);
    CHECK(offsetof(linux_user_pt_regs, pstate) == 264U);
    CHECK(Kernel::UAPI::NT_PRSTATUS == 1ULL);
}

TEST_CASE("process_vm_readv and process_vm_writev transfer vectored data and enforce errors",
          "[process_vm][syscalls]") {
    init_ptrace_test_env();
    ScopedProc tracer_scope;
    ScopedProc target_scope;
    REQUIRE(tracer_scope.proc != nullptr);
    REQUIRE(target_scope.proc != nullptr);

    const uintptr_t tracer_page = map_rw_page(*tracer_scope.proc, 0x0000000010000000ULL);
    const uintptr_t target_page = map_rw_page(*target_scope.proc, 0x0000000020000000ULL);

    Process::set_current(tracer_scope.proc);

    // Error handling: -ESRCH, -EINVAL, -EFAULT
    CHECK(Kernel::Syscalls::sys_process_vm_readv(99999, tracer_page, 1ULL, target_page, 1ULL,
                                                 0ULL) == Kernel::UAPI::ERR_ESRCH);
    CHECK(Kernel::Syscalls::sys_process_vm_readv(static_cast<int32_t>(target_scope.proc->pid()),
                                                 tracer_page, 1ULL, target_page, 1ULL,
                                                 1ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_process_vm_writev(static_cast<int32_t>(target_scope.proc->pid()),
                                                  0U, 1ULL, target_page, 1ULL,
                                                  0ULL) == Kernel::UAPI::ERR_EFAULT);

    // Populate remote target memory in two parts
    const char part1[] = "Hello, ";
    const char part2[] = "MiloVM!";
    REQUIRE(Kernel::MM::copy_to_user(target_scope.proc->address_space(), target_page, part1, 7U) >=
            0);
    REQUIRE(Kernel::MM::copy_to_user(target_scope.proc->address_space(), target_page + 64U, part2,
                                     8U) >= 0);

    linux_iovec lvec[1]{};
    lvec[0].iov_base = tracer_page + 256U;
    lvec[0].iov_len = 15U;

    linux_iovec rvec[2]{};
    rvec[0].iov_base = target_page;
    rvec[0].iov_len = 7U;
    rvec[1].iov_base = target_page + 64U;
    rvec[1].iov_len = 8U;

    const uintptr_t u_lvec = tracer_page;
    const uintptr_t u_rvec = tracer_page + 64U;
    REQUIRE(Kernel::MM::copy_to_user(tracer_scope.proc->address_space(), u_lvec, lvec,
                                     sizeof(lvec)) >= 0);
    REQUIRE(Kernel::MM::copy_to_user(tracer_scope.proc->address_space(), u_rvec, rvec,
                                     sizeof(rvec)) >= 0);

    CHECK(Kernel::Syscalls::sys_process_vm_readv(static_cast<int32_t>(target_scope.proc->pid()),
                                                 u_lvec, 1ULL, u_rvec, 2ULL, 0ULL) == 15);

    char read_back[16]{};
    REQUIRE(Kernel::MM::copy_from_user(tracer_scope.proc->address_space(), read_back,
                                       tracer_page + 256U, 15U) >= 0);
    CHECK(std::memcmp(read_back, "Hello, MiloVM!", 15U) == 0);

    // Write new bytes back into target
    const char patch[] = "UpdatedRemote!!";
    REQUIRE(Kernel::MM::copy_to_user(tracer_scope.proc->address_space(), tracer_page + 256U, patch,
                                     15U) >= 0);
    CHECK(Kernel::Syscalls::sys_process_vm_writev(static_cast<int32_t>(target_scope.proc->pid()),
                                                  u_lvec, 1ULL, u_rvec, 2ULL, 0ULL) == 15);

    char verify_part1[8]{};
    char verify_part2[9]{};
    REQUIRE(Kernel::MM::copy_from_user(target_scope.proc->address_space(), verify_part1,
                                       target_page, 7U) >= 0);
    REQUIRE(Kernel::MM::copy_from_user(target_scope.proc->address_space(), verify_part2,
                                       target_page + 64U, 8U) >= 0);
    CHECK(std::memcmp(verify_part1, "Updated", 7U) == 0);
    CHECK(std::memcmp(verify_part2, "Remote!!", 8U) == 0);
}

TEST_CASE("ptrace supports TRACEME, PEEK/POKE, GET/SETREGSET, SINGLESTEP, CONT, and DETACH",
          "[ptrace][syscalls]") {
    init_ptrace_test_env();
    ScopedProc tracer_scope;
    REQUIRE(tracer_scope.proc != nullptr);
    ScopedProc tracee_scope(tracer_scope.proc->pid());
    REQUIRE(tracee_scope.proc != nullptr);

    const uintptr_t tracer_page = map_rw_page(*tracer_scope.proc, 0x0000000010000000ULL);
    const uintptr_t tracee_page = map_rw_page(*tracee_scope.proc, 0x0000000020000000ULL);

    // Child calls PTRACE_TRACEME
    Process::set_current(tracee_scope.proc);
    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_TRACEME, 0, 0U, 0U) == 0);
    CHECK(tracee_scope.proc->ptracer_pid() == tracer_scope.proc->pid());
    tracee_scope.proc->mark_stopped(Kernel::Process::SIG_TRAP);

    // Tracer inspects and manipulates tracee
    Process::set_current(tracer_scope.proc);
    const auto tpid = static_cast<int32_t>(tracee_scope.proc->pid());

    // PEEKDATA / POKEDATA
    const uint64_t magic = 0x1122334455667788ULL;
    REQUIRE(Kernel::MM::copy_to_user(tracee_scope.proc->address_space(), tracee_page, &magic,
                                     sizeof(magic)) >= 0);
    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_PEEKDATA, tpid, tracee_page,
                                       tracer_page) == 0);
    uint64_t peeked = 0ULL;
    REQUIRE(Kernel::MM::copy_from_user(tracer_scope.proc->address_space(), &peeked, tracer_page,
                                       sizeof(peeked)) >= 0);
    CHECK(peeked == magic);

    const uint64_t patched = 0xAABBCCDDEEFF0011ULL;
    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_POKEDATA, tpid, tracee_page, patched) ==
          0);
    uint64_t verify_poke = 0ULL;
    REQUIRE(Kernel::MM::copy_from_user(tracee_scope.proc->address_space(), &verify_poke,
                                       tracee_page, sizeof(verify_poke)) >= 0);
    CHECK(verify_poke == patched);

    // GETREGSET / SETREGSET
    linux_user_pt_regs regs{};
    linux_iovec iov{};
    iov.iov_base = tracer_page + 128U;
    iov.iov_len = sizeof(regs);
    const uintptr_t u_iov = tracer_page + 64U;
    REQUIRE(Kernel::MM::copy_to_user(tracer_scope.proc->address_space(), u_iov, &iov,
                                     sizeof(iov)) >= 0);

    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_GETREGSET, tpid,
                                       Kernel::UAPI::NT_PRSTATUS, u_iov) == 0);
    REQUIRE(Kernel::MM::copy_from_user(tracer_scope.proc->address_space(), &regs,
                                       tracer_page + 128U, sizeof(regs)) >= 0);
    regs.regs[0] = 0xDEAD0000BEEFULL;
    regs.pc = 0x00401000ULL;
    REQUIRE(Kernel::MM::copy_to_user(tracer_scope.proc->address_space(), tracer_page + 128U, &regs,
                                     sizeof(regs)) >= 0);
    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_SETREGSET, tpid,
                                       Kernel::UAPI::NT_PRSTATUS, u_iov) == 0);
    CHECK(HAL::get_cpu().get_reg(tracee_scope.proc->context(), 0U) == 0xDEAD0000BEEFULL);
    CHECK(HAL::get_cpu().get_user_pc(tracee_scope.proc->context()) == 0x00401000ULL);

    // PTRACE_SINGLESTEP sets SPSR_EL1.SS (bit 21) and resumes tracee
    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_SINGLESTEP, tpid, 0U, 0U) == 0);
    CHECK((HAL::get_cpu().get_user_pstate(tracee_scope.proc->context()) & (1ULL << 21U)) != 0ULL);
    CHECK(tracee_scope.proc->state() == ProcessState::Ready);

    // PTRACE_CONT clears SS, PTRACE_DETACH clears tracer PID
    tracee_scope.proc->mark_stopped(Kernel::Process::SIG_TRAP);
    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_CONT, tpid, 0U, 0U) == 0);
    CHECK((HAL::get_cpu().get_user_pstate(tracee_scope.proc->context()) & (1ULL << 21U)) == 0ULL);

    CHECK(Kernel::Syscalls::sys_ptrace(Kernel::UAPI::PTRACE_DETACH, tpid, 0U, 0U) == 0);
    CHECK(!tracee_scope.proc->is_traced());
}
