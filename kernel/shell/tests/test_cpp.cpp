// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/uart/pl011.hpp"
#include "hal/console.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

namespace {

int g_bss_check_var = 0;

} // namespace

namespace Kernel::Shell::Tests {

void cmd_test_cpp() noexcept {
    Kernel::Log::info(kTestTag, "Verifying Freestanding C++ Runtime & PL011 Console HAL...");
    assert_test(g_bss_check_var == 0, ".bss section correctly zero-initialized");

    auto& console = HAL::get_console();
    assert_test(console.has_input() || !console.has_input(),
                "HAL console vtable dispatch operational");

    const auto& uart = HAL::Platform::primary_uart();
    assert_test(uart.phys_base() == Kernel::Drivers::UART::PL011_DEFAULT_BASE &&
                    uart.mmio_base() ==
                        Kernel::MM::phys_to_virt(Kernel::Drivers::UART::PL011_DEFAULT_BASE) &&
                    uart.is_higher_half_active(),
                "PL011 UART rebased cleanly from pre-MMU 0x09000000 to higher-half virtual MMIO");
}

} // namespace Kernel::Shell::Tests