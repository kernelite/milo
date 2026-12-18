// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/uart/pl011.hpp"

#include "mm/AddressSpace.hpp"

namespace Kernel::Drivers::UART {

uint32_t Pl011Uart::read_reg(uintptr_t offset) const noexcept {
    const auto* const reg = reinterpret_cast<const volatile uint32_t*>(m_mmio_base + offset);
    return *reg;
}

void Pl011Uart::write_reg(uintptr_t offset, uint32_t value) const noexcept {
    auto* const reg = reinterpret_cast<volatile uint32_t*>(m_mmio_base + offset);
    *reg = value;
}

void Pl011Uart::set_mmio_base(uintptr_t mmio_base) noexcept {
    m_mmio_base = mmio_base;
}

void Pl011Uart::set_phys_base(uintptr_t phys_base) noexcept {
    m_phys_base = phys_base;
    m_mmio_base = m_higher_half_active ? Kernel::MM::phys_to_virt(phys_base) : phys_base;
}

void Pl011Uart::on_mmu_enabled() noexcept {
    if (m_phys_base != 0U) {
        m_mmio_base = Kernel::MM::phys_to_virt(m_phys_base);
        m_higher_half_active = true;
    }
}

void Pl011Uart::init() {
    if (m_mmio_base == 0U) {
        return;
    }

    // 1. Disable UART while configuring FIFOs and line control
    write_reg(UARTCR_OFF, 0U);

    // 2. Mask all interrupts and clear any pending interrupt/error flags
    write_reg(UARTIMSC_OFF, 0U);
    write_reg(UARTICR_OFF, UARTINT_ALL);
    write_reg(UARTRSR_OFF, 0U);

    // 3. Configure 8N1 frame format and enable 16-byte RX/TX FIFOs
    write_reg(UARTLCR_H_OFF, UARTLCR_H_WLEN_8 | UARTLCR_H_FEN);

    // 4. Enable UART, TX, and RX engines
    write_reg(UARTCR_OFF, UARTCR_UARTEN | UARTCR_TXE | UARTCR_RXE);
}

bool Pl011Uart::is_tx_full() const noexcept {
    return (read_reg(UARTFR_OFF) & UARTFR_TXFF) != 0U;
}

bool Pl011Uart::is_rx_empty() const noexcept {
    return (read_reg(UARTFR_OFF) & UARTFR_RXFE) != 0U;
}

bool Pl011Uart::is_busy() const noexcept {
    return (read_reg(UARTFR_OFF) & UARTFR_BUSY) != 0U;
}

bool Pl011Uart::has_input() const noexcept {
    return !is_rx_empty();
}

bool Pl011Uart::try_putc(char chr) noexcept {
    if (m_mmio_base == 0U || is_tx_full()) {
        return false;
    }
    write_reg(UARTDR_OFF, static_cast<uint32_t>(static_cast<uint8_t>(chr)));
    return true;
}

void Pl011Uart::putc(char chr) {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (m_mmio_base == 0U) {
        return;
    }
    while (is_tx_full()) {
    }
    write_reg(UARTDR_OFF, static_cast<uint32_t>(static_cast<uint8_t>(chr)));
}

bool Pl011Uart::try_getc(uint8_t& out_byte) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(m_lock);
    if (m_mmio_base == 0U || is_rx_empty()) {
        return false;
    }
    const uint32_t raw = read_reg(UARTDR_OFF);
    if ((raw & UARTDR_ERROR_MASK) != 0U) {
        write_reg(UARTRSR_OFF, 0U);
    }
    out_byte = static_cast<uint8_t>(raw & UARTDR_DATA_MASK);
    return true;
}

uint8_t Pl011Uart::getc() {
    if (m_mmio_base == 0U) {
        return 0U;
    }
    while (is_rx_empty()) {
    }
    const uint32_t raw = read_reg(UARTDR_OFF);
    if ((raw & UARTDR_ERROR_MASK) != 0U) {
        write_reg(UARTRSR_OFF, 0U);
    }
    return static_cast<uint8_t>(raw & UARTDR_DATA_MASK);
}

void Pl011Uart::flush_tx() const noexcept {
    if (m_mmio_base == 0U) {
        return;
    }
    while (is_busy()) {
    }
}

uint32_t Pl011Uart::read_flags() const noexcept {
    return (m_mmio_base != 0U) ? read_reg(UARTFR_OFF) : 0U;
}

uint32_t Pl011Uart::read_control() const noexcept {
    return (m_mmio_base != 0U) ? read_reg(UARTCR_OFF) : 0U;
}

} // namespace Kernel::Drivers::UART