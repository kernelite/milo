// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_dynamic_io.cpp
// ==========================================================================

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "ipc/Pipe.hpp"
#include "mm/pfa.hpp"
#include "process/FdTable.hpp"
#include "process/Process.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>

namespace Kernel::Shell::Tests {

void cmd_test_dynamic_io() noexcept {
    Kernel::Log::info(kTestTag, "Running Dynamic I/O Scalability & Zero-Leak Suite...");

    const size_t pages_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr && proc->fds().capacity() == Kernel::Process::INITIAL_FD_CAPACITY,
                "PCB initialized dynamic fd_table with 16 slots");
    if (proc == nullptr) {
        return;
    }

    assert_test(proc->rlim_nofile().rlim_cur == 1024ULL && proc->rlim_nofile().rlim_max == 4096ULL,
                "RLIMIT_NOFILE defaults set to 1024 soft / 4096 hard");
    assert_test(proc->rlim_nproc().rlim_cur >= 64ULL,
                "RLIMIT_NPROC dynamically computed from platform RAM size");

    constexpr size_t PIPE_COUNT = 100U;
    int read_fds[PIPE_COUNT]{};
    int write_fds[PIPE_COUNT]{};
    bool pipes_ok = true;

    for (size_t i = 0U; i < PIPE_COUNT; ++i) {
        const int rfd = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
        if (rfd < 0) {
            pipes_ok = false;
            break;
        }

        Kernel::Core::KernelHandle* read_handle = nullptr;
        Kernel::Core::KernelHandle* write_handle = nullptr;
        if (Kernel::IPC::create_pipe_handles(&read_handle, &write_handle) != 0) {
            pipes_ok = false;
            break;
        }

        (void)proc->fds().install(static_cast<size_t>(rfd), read_handle, 0U);

        const int wfd =
            proc->fds().allocate(proc->rlim_nofile().rlim_cur, static_cast<size_t>(rfd) + 1U);
        if (wfd < 0) {
            proc->fds().close(static_cast<size_t>(rfd));
            write_handle->release();
            pipes_ok = false;
            break;
        }

        (void)proc->fds().install(static_cast<size_t>(wfd), write_handle, 0U);
        read_fds[i] = rfd;
        write_fds[i] = wfd;
    }

    assert_test(pipes_ok && proc->fds().capacity() == 256U,
                "Allocated 100 concurrent heap pipes and geometrically grew fd_table to 256 slots");

    const bool grew_512 = proc->fds().ensure_capacity(520U, proc->rlim_nofile().rlim_cur);
    assert_test(grew_512 && proc->fds().capacity() == 1024U,
                "Geometric krealloc expanded fd_table cleanly to 1024 slots");

    for (size_t i = 0U; i < PIPE_COUNT; ++i) {
        proc->fds().close(static_cast<size_t>(read_fds[i]));
        proc->fds().close(static_cast<size_t>(write_fds[i]));
    }
    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "Process table count returned to baseline");
    assert_test(Kernel::MM::pfa_free_pages_count() == pages_before,
                "Zero physical frame leaks after tearing down 100 pipes and dynamic fd_table");
}

} // namespace Kernel::Shell::Tests