// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/uart/pl011.hpp"
#include "hal/console.hpp"
#include "hal/platform.hpp"

namespace {

constexpr uintptr_t QEMU_VIRT_UART0_BASE = Kernel::Drivers::UART::PL011_DEFAULT_BASE;

// Use constinit (C++20) to guarantee zero runtime constructor overhead
constinit Kernel::Drivers::UART::Pl011Uart global_uart_driver{QEMU_VIRT_UART0_BASE};

} // namespace

namespace HAL {

Console& get_console() noexcept {
    return global_uart_driver;
}

void console_on_mmu_enabled() noexcept {
    global_uart_driver.on_mmu_enabled();
}

} // namespace HAL

namespace HAL::Platform {

Kernel::Drivers::UART::Pl011Uart& primary_uart() noexcept {
    return global_uart_driver;
}

} // namespace HAL::Platform