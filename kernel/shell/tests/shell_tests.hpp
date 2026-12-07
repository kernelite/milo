// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

namespace Kernel::Shell::Tests {

void cmd_test_virtio() noexcept;
void cmd_test_gpu() noexcept;
void cmd_test_fb() noexcept;
void cmd_test_net() noexcept;
void cmd_test_input(bool interactive = true) noexcept;
void cmd_test_blk() noexcept;
void cmd_test_vmm() noexcept;
void cmd_test_vma_mmap() noexcept;
void cmd_test_file_vma() noexcept;
void cmd_test_page_cache() noexcept;
void cmd_test_loader_pipeline() noexcept;
void cmd_test_elf_interp() noexcept;
void cmd_test_dyn_exec() noexcept;
void cmd_test_user_isolation() noexcept;
void cmd_test_elf() noexcept;
void cmd_test_cpu() noexcept;
void cmd_test_mmu() noexcept;
void cmd_test_el0() noexcept;
void cmd_test_cpp() noexcept;
void cmd_test_svc_trap() noexcept;
void cmd_test_dynamic_io() noexcept;
void cmd_test_data_abort() noexcept;
void cmd_test_pfa() noexcept;
void cmd_test_ro() noexcept;
void cmd_test_nx() noexcept;
void cmd_test_sys() noexcept;
void cmd_test_cpio() noexcept;
void cmd_test_stack_and_abi() noexcept;
void cmd_test_user_echo() noexcept;
void cmd_test_uxn_fault() noexcept;
void cmd_test_syscall() noexcept;
void cmd_test_tty_echo() noexcept;
void cmd_test_user_mm() noexcept;
void cmd_test_proc_exit() noexcept;
void cmd_test_fork_exec() noexcept;
void cmd_test_musl() noexcept;
void cmd_test_sched() noexcept;
void cmd_test_heap() noexcept;
void cmd_test_concurrent_refcount() noexcept;
void cmd_test_cow_isolation() noexcept;
void cmd_test_demand_paging() noexcept;
void run_lazy_memory_acceptance_suite() noexcept;
void cmd_test_ipc() noexcept;
void cmd_test_shm() noexcept;
void cmd_test_dev() noexcept;
void cmd_test_svc_mgr() noexcept;
void cmd_test_sys_route() noexcept;
void cmd_test_af_unix() noexcept;
void cmd_test_unix_socket() noexcept;
void cmd_test_wayland() noexcept;
void cmd_test_distro_abi() noexcept;
void cmd_test_ddk() noexcept;

} // namespace Kernel::Shell::Tests