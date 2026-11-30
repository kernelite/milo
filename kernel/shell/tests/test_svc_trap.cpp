// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_svc_trap.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/test_hooks.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace Kernel::Shell::Tests {

void cmd_test_svc_trap() noexcept {
    Kernel::Log::info(kTestTag, "Triggering 'svc #0' syscall trap via ARCH assembly helper...");
    HAL::Test::trigger_user_syscall_test();
    Kernel::Log::info(kTestTag, "SVC trap handled and returned to EL1 successfully.");
}

} // namespace Kernel::Shell::Tests