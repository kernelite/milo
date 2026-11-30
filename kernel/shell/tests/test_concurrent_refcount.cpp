// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_concurrent_refcount.cpp
// ==========================================================================

#include "core/log.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>

namespace Kernel::Shell::Tests {

void cmd_test_concurrent_refcount() noexcept {
    Kernel::Log::info(kTestTag, "Running Concurrent PFA Refcount Validation (1,000,000 ops)...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    const bool refcount_ok = Kernel::MM::run_concurrent_refcount_test();
    assert_test(refcount_ok, "1,000,000 parallel Kernel::MM::page_get()/Kernel::MM::page_put() ops "
                             "reclaimed frame without double-free");

    const size_t free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    free_after == free_before,
                "PFA free page count returned strictly to pre-test baseline");
}

} // namespace Kernel::Shell::Tests