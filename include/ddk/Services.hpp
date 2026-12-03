// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "ddk/Resources.hpp"
#include "ddk/Status.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::DDK {

enum class LogLevel : uint8_t {
    Trace = 0U,
    Debug = 1U,
    Info = 2U,
    Warn = 3U,
    Error = 4U,
};

using IrqHandler = void (*)(uint32_t irq, void* ctx) noexcept;

class PlatformServices {
  public:
    virtual ~PlatformServices() noexcept = default;

    PlatformServices(const PlatformServices&) = delete;
    PlatformServices& operator=(const PlatformServices&) = delete;
    PlatformServices(PlatformServices&&) = delete;
    PlatformServices& operator=(PlatformServices&&) = delete;

    [[nodiscard]] virtual Result<MmioRegion> map_mmio(uintptr_t paddr, size_t size) noexcept = 0;
    virtual void unmap_mmio(uintptr_t vaddr, size_t size) noexcept = 0;

    [[nodiscard]] virtual Result<DmaBuffer> alloc_dma(size_t size, size_t align) noexcept = 0;
    virtual void free_dma(void* virt_ptr, uintptr_t phys_addr, size_t size) noexcept = 0;

    [[nodiscard]] virtual Result<IrqHandle> register_irq(uint32_t irq, IrqHandler fn,
                                                         void* ctx) noexcept = 0;
    virtual void unregister_irq(uint32_t irq) noexcept = 0;

    [[nodiscard]] virtual IrqLock acquire_irq_lock() noexcept = 0;
    virtual void release_irq_lock(uint64_t saved_state) noexcept = 0;

    [[nodiscard]] virtual Result<EventHandle> create_event() noexcept = 0;
    virtual void destroy_event(void* native_event) noexcept = 0;
    virtual void wait_event(void* native_event) noexcept = 0;
    virtual void wake_one_event(void* native_event) noexcept = 0;
    virtual void wake_all_event(void* native_event) noexcept = 0;

    virtual void log(LogLevel level, const char* tag, const char* msg) noexcept = 0;

  protected:
    constexpr PlatformServices() noexcept = default;
};

inline void MmioRegion::reset() noexcept {
    if (m_services != nullptr && m_vaddr != 0U && m_size != 0U) {
        m_services->unmap_mmio(m_vaddr, m_size);
    }
    m_services = nullptr;
    m_vaddr = 0U;
    m_size = 0U;
}

inline void DmaBuffer::reset() noexcept {
    if (m_services != nullptr && m_virt_ptr != nullptr && m_size != 0U) {
        m_services->free_dma(m_virt_ptr, m_phys_addr, m_size);
    }
    m_services = nullptr;
    m_virt_ptr = nullptr;
    m_phys_addr = 0U;
    m_size = 0U;
}

inline void IrqHandle::reset() noexcept {
    if (m_services != nullptr && m_active) {
        m_services->unregister_irq(m_irq);
    }
    m_services = nullptr;
    m_irq = 0U;
    m_active = false;
}

inline void IrqLock::unlock() noexcept {
    if (m_services != nullptr && m_locked) {
        m_services->release_irq_lock(m_saved_state);
    }
    m_services = nullptr;
    m_saved_state = 0ULL;
    m_locked = false;
}

inline void EventHandle::reset() noexcept {
    if (m_services != nullptr && m_native_event != nullptr) {
        m_services->destroy_event(m_native_event);
    }
    m_services = nullptr;
    m_native_event = nullptr;
}

inline void EventHandle::wait() noexcept {
    if (m_services != nullptr && m_native_event != nullptr) {
        m_services->wait_event(m_native_event);
    }
}

inline void EventHandle::wake_one() noexcept {
    if (m_services != nullptr && m_native_event != nullptr) {
        m_services->wake_one_event(m_native_event);
    }
}

inline void EventHandle::wake_all() noexcept {
    if (m_services != nullptr && m_native_event != nullptr) {
        m_services->wake_all_event(m_native_event);
    }
}

} // namespace Kernel::DDK
