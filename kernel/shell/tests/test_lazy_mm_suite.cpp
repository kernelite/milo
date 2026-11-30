// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_lazy_mm_suite.cpp
// ==========================================================================

#include "core/log.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>

namespace Kernel::Shell::Tests {

void run_lazy_memory_acceptance_suite() noexcept {
    Kernel::Log::info(kTestTag, "=== Lazy Memory Verification & Acceptance Suite ===");

    if (auto* const warmup = Kernel::Process::Process::create(0U); warmup != nullptr) {
        Kernel::Process::Process::destroy(*warmup);
    }

    const size_t suite_baseline_free = Kernel::MM::pfa_free_pages_count();

    cmd_test_concurrent_refcount();
    cmd_test_cow_isolation();
    cmd_test_demand_paging();

    const size_t suite_final_free = Kernel::MM::pfa_free_pages_count();
    assert_test(suite_final_free == suite_baseline_free,
                "ZERO MEMORY LEAKS: Kernel::MM::pfa_free_pages_count() matches pre-test baseline");
}

} // namespace Kernel::Shell::Tests