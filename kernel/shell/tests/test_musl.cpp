// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_musl.cpp
// ==========================================================================

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "fs/cpio.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

void cmd_test_musl() noexcept {
    Kernel::Log::info(kTestTag, "Executing Static musl-libc Binary (/bin/hello_musl)...");

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kTestTag, "No valid initrd loaded.");
        return;
    }

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
        g_initrd_loc.size, "/bin/hello_musl", entry);
    assert_test(cpio_st == Kernel::FS::CpioStatus::Success && entry.is_regular_file,
                "Located /bin/hello_musl in rootfs.cpio");
    if (cpio_st != Kernel::FS::CpioStatus::Success) {
        return;
    }

    auto load_res = Kernel::Loader::load_elf(entry.data, entry.size);
    assert_test(load_res.is_ok(), "Loaded static musl ELF64 binary into isolated AddressSpace");
    if (!load_res.is_ok()) {
        return;
    }

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for /bin/hello_musl");
    if (proc == nullptr) {
        load_res->address_space.destroy();
        return;
    }

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::STANDARD_AUXV_COUNT);

    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"/bin/hello_musl", nullptr};
    const char* const envp[] = {"PATH=/bin", "TERM=vt100", nullptr};
    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv,
                                                                       envp, auxv, auxv_count);
    assert_test(abi_res.is_ok(), "Built System V ABI stack with AT_PHDR/AT_RANDOM auxv");

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0 && proc->state() == Kernel::Process::ProcessState::Zombie,
                "/bin/hello_musl printed via musl stdio and exited with status 0");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB count returned to baseline");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "Physical frame count returned to baseline");
}

} // namespace Kernel::Shell::Tests