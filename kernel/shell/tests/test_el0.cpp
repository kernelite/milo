// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_el0.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/test_hooks.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_el0() noexcept {
    Kernel::Log::info(kTestTag, "Testing EL0 User-Mode Transition & SVC Trap...");
    const int64_t res = HAL::Test::run_user_mode_test();
    Kernel::Log::info(kTestTag, "Returned from EL0 to EL1 with exit status={}", res);
}

} // namespace Kernel::Shell::Tests