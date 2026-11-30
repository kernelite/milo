// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_ro.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/test_hooks.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace Kernel::Shell::Tests {

void cmd_test_ro() noexcept {
    Kernel::Log::info(kTestTag, "Running Read-Only (.rodata) Protection Test at {:x}",
                      Kernel::Log::hex(HAL::Test::get_ro_target_address()));
    HAL::Test::trigger_ro_fault();
    Kernel::Log::info(kTestTag, "Data Abort trapped and recovered cleanly.");
}

} // namespace Kernel::Shell::Tests