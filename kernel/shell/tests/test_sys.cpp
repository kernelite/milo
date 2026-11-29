// ==========================================================================
// File: kernel/shell/tests/test_sys.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/test_hooks.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace Kernel::Shell::Tests {

void cmd_test_sys() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 Privileged System Register Access Test...");
    HAL::Test::trigger_privileged_sysreg_fault();
    Kernel::Log::info(kTestTag, "EL0 System Register Trap handled.");
}

} // namespace Kernel::Shell::Tests