// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_nx.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/test_hooks.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace Kernel::Shell::Tests {

void cmd_test_nx() noexcept {
    Kernel::Log::info(kTestTag, "Running Execute-Never (NX) Protection Test at {:x}",
                      Kernel::Log::hex(HAL::Test::get_nx_target_address()));
    HAL::Test::trigger_nx_fault();
    Kernel::Log::info(kTestTag, "Instruction Abort trapped and recovered cleanly.");
}

} // namespace Kernel::Shell::Tests