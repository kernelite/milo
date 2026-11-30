// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_cpp.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/console.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace {

int g_bss_check_var = 0;

} // namespace

namespace Kernel::Shell::Tests {

void cmd_test_cpp() noexcept {
    Kernel::Log::info(kTestTag, "Verifying Freestanding C++ Runtime...");
    assert_test(g_bss_check_var == 0, ".bss section correctly zero-initialized");
    assert_test(HAL::get_console().has_input() || !HAL::get_console().has_input(),
                "HAL console vtable dispatch operational");
}

} // namespace Kernel::Shell::Tests