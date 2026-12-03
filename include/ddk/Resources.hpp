// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::DDK {

class PlatformServices;

namespace Detail {

inline void io_barrier() noexcept {
#if defined(__aarch64__) && !defined(HOST_TEST)
    asm volatile("dmb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

} // namespace Detail

class MmioRegion final {
  public:
    MmioRegion() noexcept = default;
    MmioRegion(PlatformServices* services, uintptr_t vaddr, size_t size) noexcept
        : m_services(services), m_vaddr(vaddr), m_size(size) {}
    ~MmioRegion() noexcept { reset(); }

    MmioRegion(const MmioRegion&) = delete;
    MmioRegion& operator=(const MmioRegion&) = delete;

    MmioRegion(MmioRegion&& other) noexcept
        : m_services(other.m_services), m_vaddr(other.m_vaddr), m_size(other.m_size) {
        other.m_services = nullptr;
        other.m_vaddr = 0U;
        other.m_size = 0U;
    }

    MmioRegion& operator=(MmioRegion&& other) noexcept {
        if (this != &other) {
            reset();
            m_services = other.m_services;
            m_vaddr = other.m_vaddr;
            m_size = other.m_size;
            other.m_services = nullptr;
            other.m_vaddr = 0U;
            other.m_size = 0U;
        }
        return *this;
    }

    void reset() noexcept;

    [[nodiscard]] bool is_valid() const noexcept { return m_vaddr != 0U && m_size != 0U; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_valid(); }
    [[nodiscard]] uintptr_t base() const noexcept { return m_vaddr; }
    [[nodiscard]] size_t size() const noexcept { return m_size; }

    [[nodiscard]] uint8_t read8(size_t offset) const noexcept {
        if (!is_valid() || offset >= m_size) {
            return 0U;
        }
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const uint8_t val = *reinterpret_cast<const volatile uint8_t*>(m_vaddr + offset);
        Detail::io_barrier();
        return val;
    }

    [[nodiscard]] uint16_t read16(size_t offset) const noexcept {
        if (!is_valid() || offset + sizeof(uint16_t) > m_size) {
            return 0U;
        }
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const uint16_t val = *reinterpret_cast<const volatile uint16_t*>(m_vaddr + offset);
        Detail::io_barrier();
        return val;
    }

    [[nodiscard]] uint32_t read32(size_t offset) const noexcept {
        if (!is_valid() || offset + sizeof(uint32_t) > m_size) {
            return 0U;
        }
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const uint32_t val = *reinterpret_cast<const volatile uint32_t*>(m_vaddr + offset);
        Detail::io_barrier();
        return val;
    }

    [[nodiscard]] uint64_t read64(size_t offset) const noexcept {
        if (!is_valid() || offset + sizeof(uint64_t) > m_size) {
            return 0ULL;
        }
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const uint64_t val = *reinterpret_cast<const volatile uint64_t*>(m_vaddr + offset);
        Detail::io_barrier();
        return val;
    }

    void write8(size_t offset, uint8_t val) const noexcept {
        if (!is_valid() || offset >= m_size) {
            return;
        }
        Detail::io_barrier();
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<volatile uint8_t*>(m_vaddr + offset) = val;
    }

    void write16(size_t offset, uint16_t val) const noexcept {
        if (!is_valid() || offset + sizeof(uint16_t) > m_size) {
            return;
        }
        Detail::io_barrier();
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<volatile uint16_t*>(m_vaddr + offset) = val;
    }

    void write32(size_t offset, uint32_t val) const noexcept {
        if (!is_valid() || offset + sizeof(uint32_t) > m_size) {
            return;
        }
        Detail::io_barrier();
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<volatile uint32_t*>(m_vaddr + offset) = val;
    }

    void write64(size_t offset, uint64_t val) const noexcept {
        if (!is_valid() || offset + sizeof(uint64_t) > m_size) {
            return;
        }
        Detail::io_barrier();
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<volatile uint64_t*>(m_vaddr + offset) = val;
    }

  private:
    PlatformServices* m_services{nullptr};
    uintptr_t m_vaddr{0U};
    size_t m_size{0U};
};

class DmaBuffer final {
  public:
    DmaBuffer() noexcept = default;
    DmaBuffer(PlatformServices* services, void* virt_ptr, uintptr_t phys_addr, size_t size) noexcept
        : m_services(services), m_virt_ptr(virt_ptr), m_phys_addr(phys_addr), m_size(size) {}
    ~DmaBuffer() noexcept { reset(); }

    DmaBuffer(const DmaBuffer&) = delete;
    DmaBuffer& operator=(const DmaBuffer&) = delete;

    DmaBuffer(DmaBuffer&& other) noexcept
        : m_services(other.m_services), m_virt_ptr(other.m_virt_ptr),
          m_phys_addr(other.m_phys_addr), m_size(other.m_size) {
        other.m_services = nullptr;
        other.m_virt_ptr = nullptr;
        other.m_phys_addr = 0U;
        other.m_size = 0U;
    }

    DmaBuffer& operator=(DmaBuffer&& other) noexcept {
        if (this != &other) {
            reset();
            m_services = other.m_services;
            m_virt_ptr = other.m_virt_ptr;
            m_phys_addr = other.m_phys_addr;
            m_size = other.m_size;
            other.m_services = nullptr;
            other.m_virt_ptr = nullptr;
            other.m_phys_addr = 0U;
            other.m_size = 0U;
        }
        return *this;
    }

    void reset() noexcept;

    [[nodiscard]] bool is_valid() const noexcept { return m_virt_ptr != nullptr && m_size != 0U; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_valid(); }
    [[nodiscard]] void* virt_ptr() const noexcept { return m_virt_ptr; }
    [[nodiscard]] uintptr_t phys_addr() const noexcept { return m_phys_addr; }
    [[nodiscard]] size_t size() const noexcept { return m_size; }

    void zero() noexcept {
        if (!is_valid()) {
            return;
        }
        auto* const bytes = static_cast<uint8_t*>(m_virt_ptr);
        for (size_t i = 0U; i < m_size; ++i) {
            bytes[i] = 0U;
        }
    }

  private:
    PlatformServices* m_services{nullptr};
    void* m_virt_ptr{nullptr};
    uintptr_t m_phys_addr{0U};
    size_t m_size{0U};
};

class IrqHandle final {
  public:
    IrqHandle() noexcept = default;
    IrqHandle(PlatformServices* services, uint32_t irq) noexcept
        : m_services(services), m_irq(irq), m_active(services != nullptr) {}
    ~IrqHandle() noexcept { reset(); }

    IrqHandle(const IrqHandle&) = delete;
    IrqHandle& operator=(const IrqHandle&) = delete;

    IrqHandle(IrqHandle&& other) noexcept
        : m_services(other.m_services), m_irq(other.m_irq), m_active(other.m_active) {
        other.m_services = nullptr;
        other.m_irq = 0U;
        other.m_active = false;
    }

    IrqHandle& operator=(IrqHandle&& other) noexcept {
        if (this != &other) {
            reset();
            m_services = other.m_services;
            m_irq = other.m_irq;
            m_active = other.m_active;
            other.m_services = nullptr;
            other.m_irq = 0U;
            other.m_active = false;
        }
        return *this;
    }

    void reset() noexcept;

    [[nodiscard]] bool is_valid() const noexcept { return m_active; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_valid(); }
    [[nodiscard]] uint32_t irq() const noexcept { return m_irq; }

  private:
    PlatformServices* m_services{nullptr};
    uint32_t m_irq{0U};
    bool m_active{false};
};

class IrqLock final {
  public:
    IrqLock() noexcept = default;
    IrqLock(PlatformServices* services, uint64_t saved_state) noexcept
        : m_services(services), m_saved_state(saved_state), m_locked(services != nullptr) {}
    ~IrqLock() noexcept { unlock(); }

    IrqLock(const IrqLock&) = delete;
    IrqLock& operator=(const IrqLock&) = delete;

    IrqLock(IrqLock&& other) noexcept
        : m_services(other.m_services), m_saved_state(other.m_saved_state),
          m_locked(other.m_locked) {
        other.m_services = nullptr;
        other.m_saved_state = 0ULL;
        other.m_locked = false;
    }

    IrqLock& operator=(IrqLock&& other) noexcept {
        if (this != &other) {
            unlock();
            m_services = other.m_services;
            m_saved_state = other.m_saved_state;
            m_locked = other.m_locked;
            other.m_services = nullptr;
            other.m_saved_state = 0ULL;
            other.m_locked = false;
        }
        return *this;
    }

    void unlock() noexcept;

    [[nodiscard]] bool is_locked() const noexcept { return m_locked; }

  private:
    PlatformServices* m_services{nullptr};
    uint64_t m_saved_state{0ULL};
    bool m_locked{false};
};

class EventHandle final {
  public:
    EventHandle() noexcept = default;
    EventHandle(PlatformServices* services, void* native_event) noexcept
        : m_services(services), m_native_event(native_event) {}
    ~EventHandle() noexcept { reset(); }

    EventHandle(const EventHandle&) = delete;
    EventHandle& operator=(const EventHandle&) = delete;

    EventHandle(EventHandle&& other) noexcept
        : m_services(other.m_services), m_native_event(other.m_native_event) {
        other.m_services = nullptr;
        other.m_native_event = nullptr;
    }

    EventHandle& operator=(EventHandle&& other) noexcept {
        if (this != &other) {
            reset();
            m_services = other.m_services;
            m_native_event = other.m_native_event;
            other.m_services = nullptr;
            other.m_native_event = nullptr;
        }
        return *this;
    }

    void reset() noexcept;
    void wait() noexcept;
    void wake_one() noexcept;
    void wake_all() noexcept;

    [[nodiscard]] bool is_valid() const noexcept { return m_native_event != nullptr; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_valid(); }
    [[nodiscard]] void* native_handle() const noexcept { return m_native_event; }

  private:
    PlatformServices* m_services{nullptr};
    void* m_native_event{nullptr};
};

} // namespace Kernel::DDK
