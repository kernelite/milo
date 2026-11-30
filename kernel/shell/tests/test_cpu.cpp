// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_cpu.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace Kernel::Shell::Tests {

void cmd_test_cpu() noexcept {
    Kernel::Log::info(kTestTag, "Testing CPU HAL Interrupt Management...");
    const bool initial_state = HAL::get_cpu().interrupts_enabled();

    HAL::get_cpu().disable_interrupts();
    assert_test(!HAL::get_cpu().interrupts_enabled(), "Interrupts disabled via HAL");

    HAL::get_cpu().enable_interrupts();
    assert_test(HAL::get_cpu().interrupts_enabled(), "Interrupts enabled via HAL");

    if (!initial_state) {
        HAL::get_cpu().disable_interrupts();
    }
}

} // namespace Kernel::Shell::Tests