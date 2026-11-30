// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_data_abort.cpp
// ==========================================================================

#include "core/log.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_data_abort() noexcept {
    Kernel::Log::info(kTestTag, "Triggering Data Abort at invalid address 0x00000000DEADBEE0...");
    auto* const bad_ptr = reinterpret_cast<volatile uint32_t*>(0x00000000DEADBEE0ULL);
    *bad_ptr = 0x42U;
    Kernel::Log::info(kTestTag, "Data Abort trapped and execution safely resumed.");
}

} // namespace Kernel::Shell::Tests