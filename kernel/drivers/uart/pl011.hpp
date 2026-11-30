// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/console.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::UART {

// QEMU virt default PL011 UART0 physical MMIO base address
inline constexpr uintptr_t PL011_DEFAULT_BASE = 0x09000000ULL;
inline constexpr size_t PL011_MMIO_SIZE = 0x1000U;

// ARM PrimeCell PL011 Register Offsets
inline constexpr uintptr_t UARTDR_OFF = 0x000U;    // Data Register
inline constexpr uintptr_t UARTRSR_OFF = 0x004U;   // Receive Status / Error Clear Register
inline constexpr uintptr_t UARTFR_OFF = 0x018U;    // Flag Register
inline constexpr uintptr_t UARTILPR_OFF = 0x020U;  // IrDA Low-Power Counter Register
inline constexpr uintptr_t UARTIBRD_OFF = 0x024U;  // Integer Baud Rate Register
inline constexpr uintptr_t UARTFBRD_OFF = 0x028U;  // Fractional Baud Rate Register
inline constexpr uintptr_t UARTLCR_H_OFF = 0x02CU; // Line Control Register
inline constexpr uintptr_t UARTCR_OFF = 0x030U;    // Control Register
inline constexpr uintptr_t UARTIFLS_OFF = 0x034U;  // Interrupt FIFO Level Select Register
inline constexpr uintptr_t UARTIMSC_OFF = 0x038U;  // Interrupt Mask Set/Clear Register
inline constexpr uintptr_t UARTRIS_OFF = 0x03CU;   // Raw Interrupt Status Register
inline constexpr uintptr_t UARTMIS_OFF = 0x040U;   // Masked Interrupt Status Register
inline constexpr uintptr_t UARTICR_OFF = 0x044U;   // Interrupt Clear Register

// Flag Register (UARTFR) bitmasks
inline constexpr uint32_t UARTFR_CTS = 1U << 0U;  // Clear to send
inline constexpr uint32_t UARTFR_DSR = 1U << 1U;  // Data set ready
inline constexpr uint32_t UARTFR_DCD = 1U << 2U;  // Data carrier detect
inline constexpr uint32_t UARTFR_BUSY = 1U << 3U; // UART busy transmitting
inline constexpr uint32_t UARTFR_RXFE = 1U << 4U; // Receive FIFO empty
inline constexpr uint32_t UARTFR_TXFF = 1U << 5U; // Transmit FIFO full
inline constexpr uint32_t UARTFR_RXFF = 1U << 6U; // Receive FIFO full
inline constexpr uint32_t UARTFR_TXFE = 1U << 7U; // Transmit FIFO empty

// Data Register (UARTDR) masks
inline constexpr uint32_t UARTDR_DATA_MASK = 0xFFU;
inline constexpr uint32_t UARTDR_FE = 1U << 8U;  // Framing error
inline constexpr uint32_t UARTDR_PE = 1U << 9U;  // Parity error
inline constexpr uint32_t UARTDR_BE = 1U << 10U; // Break error
inline constexpr uint32_t UARTDR_OE = 1U << 11U; // Overrun error
inline constexpr uint32_t UARTDR_ERROR_MASK = UARTDR_FE | UARTDR_PE | UARTDR_BE | UARTDR_OE;

// Line Control Register (UARTLCR_H) bitmasks
inline constexpr uint32_t UARTLCR_H_BRK = 1U << 0U;    // Send break
inline constexpr uint32_t UARTLCR_H_PEN = 1U << 1U;    // Parity enable
inline constexpr uint32_t UARTLCR_H_EPS = 1U << 2U;    // Even parity select
inline constexpr uint32_t UARTLCR_H_STP2 = 1U << 3U;   // Two stop bits select
inline constexpr uint32_t UARTLCR_H_FEN = 1U << 4U;    // Enable FIFOs
inline constexpr uint32_t UARTLCR_H_WLEN_8 = 3U << 5U; // 8-bit word length
inline constexpr uint32_t UARTLCR_H_SPS = 1U << 7U;    // Stick parity select

// Control Register (UARTCR) bitmasks
inline constexpr uint32_t UARTCR_UARTEN = 1U << 0U; // UART enable
inline constexpr uint32_t UARTCR_LBE = 1U << 7U;    // Loopback enable
inline constexpr uint32_t UARTCR_TXE = 1U << 8U;    // Transmit enable
inline constexpr uint32_t UARTCR_RXE = 1U << 9U;    // Receive enable
inline constexpr uint32_t UARTCR_RTS = 1U << 11U;   // Request to send

// Interrupt Mask / Clear (UARTIMSC / UARTICR) bitmasks
inline constexpr uint32_t UARTINT_RXIM = 1U << 4U; // Receive interrupt
inline constexpr uint32_t UARTINT_TXIM = 1U << 5U; // Transmit interrupt
inline constexpr uint32_t UARTINT_RTIM = 1U << 6U; // Receive timeout interrupt
inline constexpr uint32_t UARTINT_ALL = 0x7FFU;

class Pl011Uart final : public HAL::Console {
  public:
    explicit constexpr Pl011Uart(uintptr_t phys_base = PL011_DEFAULT_BASE) noexcept
        : m_phys_base(phys_base), m_mmio_base(phys_base) {}
    ~Pl011Uart() override = default;

    Pl011Uart(const Pl011Uart&) = delete;
    Pl011Uart& operator=(const Pl011Uart&) = delete;
    Pl011Uart(Pl011Uart&&) = delete;
    Pl011Uart& operator=(Pl011Uart&&) = delete;

    // Configures explicit MMIO base (physical pre-MMU or higher-half virtual post-MMU)
    void set_mmio_base(uintptr_t mmio_base) noexcept;
    void set_phys_base(uintptr_t phys_base) noexcept;

    // Rebases active MMIO pointer to higher-half virtual address after MMU activation
    void on_mmu_enabled() noexcept;

    [[nodiscard]] constexpr uintptr_t phys_base() const noexcept { return m_phys_base; }
    [[nodiscard]] constexpr uintptr_t mmio_base() const noexcept { return m_mmio_base; }
    [[nodiscard]] constexpr bool is_higher_half_active() const noexcept {
        return m_higher_half_active;
    }

    // HAL::Console interface
    void init() override;
    void putc(char chr) override;
    [[nodiscard]] uint8_t getc() override;
    [[nodiscard]] bool has_input() const noexcept override;

    // Direct FIFO & status helpers
    [[nodiscard]] bool is_tx_full() const noexcept;
    [[nodiscard]] bool is_rx_empty() const noexcept;
    [[nodiscard]] bool is_busy() const noexcept;
    [[nodiscard]] bool try_putc(char chr) noexcept;
    [[nodiscard]] bool try_getc(uint8_t& out_byte) noexcept;
    void flush_tx() const noexcept;
    [[nodiscard]] uint32_t read_flags() const noexcept;
    [[nodiscard]] uint32_t read_control() const noexcept;

  private:
    [[nodiscard]] uint32_t read_reg(uintptr_t offset) const noexcept;
    void write_reg(uintptr_t offset, uint32_t value) const noexcept;

    uintptr_t m_phys_base{PL011_DEFAULT_BASE};
    uintptr_t m_mmio_base{PL011_DEFAULT_BASE};
    bool m_higher_half_active{false};
};

} // namespace Kernel::Drivers::UART