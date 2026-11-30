// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_mmu.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/mmu.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace Kernel::Shell::Tests {

void cmd_test_mmu() noexcept {
    const HAL::MmuStatus status = HAL::get_mmu().status();
    Kernel::Log::info(kTestTag, "MMU status sctlr={:x} mmu={} dcache={} icache={}",
                      Kernel::Log::hex(status.raw_control_reg), status.mmu_enabled,
                      status.dcache_enabled, status.icache_enabled);
}

} // namespace Kernel::Shell::Tests