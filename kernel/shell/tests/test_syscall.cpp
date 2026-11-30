// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_syscall.cpp
// ==========================================================================

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "fs/devfs/devfs.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/test_hooks.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/FdTable.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_syscall() noexcept {
    Kernel::Log::info(kTestTag, "Running PCB, User-Pointer Validation & Syscall ABI Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB slot from static process table");
    if (proc == nullptr) {
        return;
    }
    assert_test(proc->pid() > 0U && proc->state() == Kernel::Process::ProcessState::Ready,
                "PCB initialized with valid PID and Ready state");
    assert_test(proc->fds().is_initialized() && proc->fds().at(0U) != nullptr &&
                    proc->fds().at(0U)->is_tty() && proc->fds().at(1U) != nullptr &&
                    proc->fds().at(1U)->is_tty() && proc->fds().at(2U) != nullptr &&
                    proc->fds().at(2U)->is_tty(),
                "PCB initialized FDs 0, 1, and 2 as ConsoleTty descriptors");

    auto as_res = Kernel::MM::AddressSpace::create();
    assert_test(as_res.is_ok(), "Created isolated AddressSpace for PCB");
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t DATA_PAGE0_VADDR = 0x0000000000500000ULL;
    constexpr uintptr_t DATA_PAGE1_VADDR = 0x0000000000501000ULL;
    constexpr uintptr_t RO_PAGE_VADDR = 0x0000000000510000ULL;

    const uintptr_t data_paddr0 = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr1 = Kernel::MM::alloc_frame();
    const uintptr_t ro_paddr = Kernel::MM::alloc_frame();

    const HAL::PageFlags user_rw =
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write;
    const HAL::PageFlags user_ro = HAL::PageFlags::User | HAL::PageFlags::Read;

    proc->address_space().map_user_page(DATA_PAGE0_VADDR, data_paddr0, user_rw);
    proc->address_space().map_user_page(DATA_PAGE1_VADDR, data_paddr1, user_rw);
    proc->address_space().map_user_page(RO_PAGE_VADDR, ro_paddr, user_ro);

    constexpr uintptr_t STRADDLE_VADDR = DATA_PAGE1_VADDR - 8U;
    constexpr uintptr_t CROSSING_VADDR = DATA_PAGE1_VADDR + 0xFF8ULL;
    constexpr size_t CROSSING_LEN = 16U;

    const uintptr_t mmio_probe_vaddr = HAL::Test::get_privileged_mmio_probe_address();
    const uintptr_t kernel_probe_vaddr = HAL::Test::get_kernel_code_probe_address();

    const char test_msg[16] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H',
                               '1', '2', '3', '4', '5', '6', '7', '\0'};
    char readback_msg[16]{};

    assert_test(Kernel::MM::copy_to_user(proc->address_space(), STRADDLE_VADDR, test_msg, 16U) == 0,
                "copy_to_user succeeded across page boundary");
    assert_test(
        Kernel::MM::copy_from_user(proc->address_space(), readback_msg, STRADDLE_VADDR, 16U) == 0 &&
            str_equal(readback_msg, test_msg),
        "copy_from_user reconstructed page-straddling buffer accurately");
    assert_test(Kernel::MM::copy_to_user(proc->address_space(), RO_PAGE_VADDR, test_msg, 4U) == -14,
                "copy_to_user rejected write to read-only user page with -EFAULT (-14)");
    assert_test(Kernel::MM::copy_from_user(proc->address_space(), readback_msg, CROSSING_VADDR,
                                           CROSSING_LEN) == -14,
                "copy_from_user rejected buffer crossing into unmapped page with -EFAULT (-14)");
    assert_test(Kernel::MM::copy_from_user(proc->address_space(), readback_msg, mmio_probe_vaddr,
                                           4U) == -14,
                "copy_from_user rejected privileged MMIO address with -EFAULT (-14)");
    assert_test(Kernel::MM::copy_from_user(proc->address_space(), readback_msg, kernel_probe_vaddr,
                                           4U) == -14,
                "copy_from_user rejected kernel address >= user_va_limit with -EFAULT (-14)");

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    proc->address_space().map_user_page(CODE_VADDR, code_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Execute);

    const char uart_msg[] = "  [EL0] Valid SYS_WRITE payload!\r\n";
    constexpr size_t UART_MSG_LEN = sizeof(uart_msg) - 1U;
    Kernel::MM::copy_to_user(proc->address_space(), DATA_PAGE0_VADDR, uart_msg, UART_MSG_LEN);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_syscall_suite_program(
        k_code, DATA_PAGE0_VADDR, UART_MSG_LEN, CROSSING_VADDR, CROSSING_LEN, kernel_probe_vaddr);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    assert_test(stack_res.is_ok(), "Allocated and mapped user stack for PCB");
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"syscall_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);

    const int64_t exit_status = proc->execute();

    assert_test(exit_status == 0,
                "EL0 syscalls verified (-EFAULT, -EBADF, -ENOSYS, valid SYS_WRITE & SYS_EXIT)");
    assert_test(proc->state() == Kernel::Process::ProcessState::Zombie &&
                    proc->exit_status() == exit_status,
                "PCB transitioned to Zombie state and recorded exit_status");

    assert_test(proc->fds().init(Kernel::Process::INITIAL_FD_CAPACITY),
                "Re-initialized dynamic fd_table for TTY ioctl verification suite");
    Kernel::FS::File* tty_in = nullptr;
    Kernel::FS::File* tty_out = nullptr;
    Kernel::FS::File* tty_err = nullptr;
    (void)Kernel::FS::devfs_open_console(Kernel::FS::kOpenReadOnly, &tty_in);
    (void)Kernel::FS::devfs_open_console(Kernel::FS::kOpenWriteOnly, &tty_out);
    (void)Kernel::FS::devfs_open_console(Kernel::FS::kOpenWriteOnly, &tty_err);
    (void)proc->fds().install(0U, tty_in, 0U);
    (void)proc->fds().install(1U, tty_out, 0U);
    (void)proc->fds().install(2U, tty_err, 0U);

    constexpr uint64_t NON_TTY_FD = 3ULL;
    Kernel::FS::File* non_tty_file = nullptr;
    (void)Kernel::FS::vfs_open("/init.txt", Kernel::FS::kOpenReadOnly, 0U, &non_tty_file);
    if (non_tty_file == nullptr) {
        Kernel::FS::Inode* const dummy_ino = Kernel::FS::vfs_alloc_inode(nullptr);
        if (dummy_ino != nullptr) {
            dummy_ino->set_mode(Kernel::FS::kModeReg | 0444U);
            non_tty_file = Kernel::FS::vfs_alloc_file();
            if (non_tty_file != nullptr) {
                non_tty_file->set_inode(dummy_ino);
                non_tty_file->set_flags(Kernel::FS::kOpenReadOnly);
            } else {
                dummy_ino->release();
            }
        }
    }
    (void)proc->fds().install(static_cast<size_t>(NON_TTY_FD), non_tty_file, 0U);

    constexpr uintptr_t IOCTL_ARGS_VADDR = DATA_PAGE0_VADDR + 0x100ULL;
    const HAL::Test::TtyIoctlSuiteArgs ioctl_args{
        .rw_buf_vaddr = DATA_PAGE0_VADDR,
        .ro_buf_vaddr = RO_PAGE_VADDR,
        .crossing_buf_vaddr = CROSSING_VADDR,
        .crossing_buf_len = CROSSING_LEN,
        .non_tty_fd = NON_TTY_FD,
    };
    Kernel::MM::copy_to_user(proc->address_space(), IOCTL_ARGS_VADDR, &ioctl_args,
                             sizeof(ioctl_args));

    const size_t tty_code_bytes = HAL::Test::write_user_tty_ioctl_suite_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), tty_code_bytes);
    HAL::get_cpu().invalidate_icache();

    proc->set_state(Kernel::Process::ProcessState::Ready);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, IOCTL_ARGS_VADDR, 0ULL);

    const int64_t tty_exit_status = proc->execute();
    assert_test(tty_exit_status == 0,
                "EL0 TTY ioctl (TCGETS/TCSETS/TIOCGWINSZ/-ENOTTY/-EINVAL/-EBADF) & sys_read "
                "validation verified");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB slot released cleanly back to static process table");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All process page tables, stack, and data frames freed cleanly");
}

} // namespace Kernel::Shell::Tests