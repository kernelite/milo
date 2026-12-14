// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/uart/pl011.hpp"
#include "mm/AddressSpace.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <snitch/snitch.hpp>
#include <string_view>

namespace {

using namespace Kernel::Drivers::UART;

struct SimulatedPl011Regs {
    alignas(16) std::array<uint32_t, PL011_MMIO_SIZE / sizeof(uint32_t)> words{};

    [[nodiscard]] uintptr_t base_addr() noexcept {
        return reinterpret_cast<uintptr_t>(words.data());
    }

    [[nodiscard]] uint32_t read(uintptr_t offset) const noexcept {
        return words[offset / sizeof(uint32_t)];
    }

    void write(uintptr_t offset, uint32_t val) noexcept { words[offset / sizeof(uint32_t)] = val; }
};

} // namespace

TEST_CASE("Pl011Uart initializes registers and manages pre-MMU / post-MMU addressing",
          "[uart][pl011][hal]") {
    HostTest::reset_host_hal();
    SimulatedPl011Regs regs{};

    // Seed stale control/interrupt bits before init()
    regs.write(UARTCR_OFF, 0xFFFFU);
    regs.write(UARTIMSC_OFF, UARTINT_ALL);
    regs.write(UARTFR_OFF, UARTFR_RXFE | UARTFR_TXFE);

    constexpr uintptr_t TEST_UART_PHYS_BASE = 0x09000000ULL;
    Pl011Uart uart{TEST_UART_PHYS_BASE};
    CHECK(uart.phys_base() == TEST_UART_PHYS_BASE);
    CHECK(uart.mmio_base() == TEST_UART_PHYS_BASE);
    CHECK_FALSE(uart.is_higher_half_active());

    // Rebase to higher-half virtual address on MMU activation
    uart.on_mmu_enabled();
    CHECK(uart.is_higher_half_active());
    CHECK(uart.mmio_base() == Kernel::MM::phys_to_virt(TEST_UART_PHYS_BASE));

    // Point to simulated MMIO block and initialize controller
    uart.set_mmio_base(regs.base_addr());
    uart.init();

    CHECK(regs.read(UARTIMSC_OFF) == 0U);
    CHECK(regs.read(UARTICR_OFF) == UARTINT_ALL);
    CHECK(regs.read(UARTLCR_H_OFF) == (UARTLCR_H_WLEN_8 | UARTLCR_H_FEN));
    CHECK(regs.read(UARTCR_OFF) == (UARTCR_UARTEN | UARTCR_TXE | UARTCR_RXE));
    CHECK(uart.read_control() == (UARTCR_UARTEN | UARTCR_TXE | UARTCR_RXE));
    CHECK(uart.read_flags() == (UARTFR_RXFE | UARTFR_TXFE));
}

TEST_CASE("Pl011Uart TX/RX FIFO helpers handle full/empty states, write(), and error flags",
          "[uart][pl011][fifo]") {
    SimulatedPl011Regs regs{};
    Pl011Uart uart{0U};
    uart.set_mmio_base(regs.base_addr());
    uart.init();

    SECTION("TX FIFO full blocks try_putc until TXFF clears and write() emits all bytes") {
        regs.write(UARTFR_OFF, UARTFR_TXFF | UARTFR_RXFE);
        CHECK(uart.is_tx_full());
        CHECK_FALSE(uart.try_putc('X'));

        regs.write(UARTFR_OFF, UARTFR_RXFE);
        CHECK_FALSE(uart.is_tx_full());
        CHECK(uart.try_putc('A'));
        CHECK((regs.read(UARTDR_OFF) & UARTDR_DATA_MASK) == static_cast<uint32_t>('A'));

        constexpr std::string_view kMsg = "milo";
        uart.write(kMsg.data(), kMsg.size());
        CHECK((regs.read(UARTDR_OFF) & UARTDR_DATA_MASK) == static_cast<uint32_t>('o'));
    }

    SECTION("RX FIFO empty rejects try_getc and clears sticky error bits on read") {
        regs.write(UARTFR_OFF, UARTFR_RXFE);
        CHECK(uart.is_rx_empty());
        CHECK_FALSE(uart.has_input());

        uint8_t byte_out = 0xFFU;
        CHECK_FALSE(uart.try_getc(byte_out));
        CHECK(byte_out == 0xFFU);

        // Stage a received byte with a framing error bit set
        regs.write(UARTRSR_OFF, 0xFU);
        regs.write(UARTDR_OFF, static_cast<uint32_t>('Z') | UARTDR_FE);
        regs.write(UARTFR_OFF, 0U);

        CHECK(uart.has_input());
        CHECK(uart.try_getc(byte_out));
        CHECK(byte_out == static_cast<uint8_t>('Z'));
        CHECK(regs.read(UARTRSR_OFF) == 0U);

        // Blocking getc() reads immediately when RXFE is clear
        regs.write(UARTDR_OFF, static_cast<uint32_t>('!'));
        CHECK(uart.getc() == static_cast<uint8_t>('!'));

        // Blocking getc() clears error bits when UARTDR_ERROR_MASK is set
        regs.write(UARTRSR_OFF, 0xFU);
        regs.write(UARTDR_OFF, static_cast<uint32_t>('E') | UARTDR_FE);
        CHECK(uart.getc() == static_cast<uint8_t>('E'));
        CHECK(regs.read(UARTRSR_OFF) == 0U);

        // is_busy() and flush_tx()
        regs.write(UARTFR_OFF, UARTFR_BUSY);
        CHECK(uart.is_busy());
        regs.write(UARTFR_OFF, 0U);
        CHECK_FALSE(uart.is_busy());
        uart.flush_tx();
    }

    SECTION("uninitialized and set_phys_base guards") {
        Pl011Uart uninit;
        uninit.init();
        uninit.putc('X');
        CHECK(uninit.getc() == 0U);
        uninit.flush_tx();
        CHECK(uninit.read_flags() == 0U);
        CHECK(uninit.read_control() == 0U);

        uninit.set_phys_base(0x09000000ULL);
        uninit.on_mmu_enabled();
    }
}