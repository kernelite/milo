// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "ddk/Services.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::DDK {

class KernelPlatformServices final : public PlatformServices {
  public:
    static constexpr size_t MAX_EVENTS = 32U;

    KernelPlatformServices() noexcept = default;
    ~KernelPlatformServices() noexcept override = default;

    KernelPlatformServices(const KernelPlatformServices&) = delete;
    KernelPlatformServices& operator=(const KernelPlatformServices&) = delete;
    KernelPlatformServices(KernelPlatformServices&&) = delete;
    KernelPlatformServices& operator=(KernelPlatformServices&&) = delete;

    [[nodiscard]] Result<MmioRegion> map_mmio(uintptr_t paddr, size_t size) noexcept override;
    void unmap_mmio(uintptr_t vaddr, size_t size) noexcept override;

    [[nodiscard]] Result<DmaBuffer> alloc_dma(size_t size, size_t align) noexcept override;
    void free_dma(void* virt_ptr, uintptr_t phys_addr, size_t size) noexcept override;

    [[nodiscard]] Result<IrqHandle> register_irq(uint32_t irq, IrqHandler fn,
                                                 void* ctx) noexcept override;
    void unregister_irq(uint32_t irq) noexcept override;

    [[nodiscard]] IrqLock acquire_irq_lock() noexcept override;
    void release_irq_lock(uint64_t saved_state) noexcept override;

    [[nodiscard]] Result<EventHandle> create_event() noexcept override;
    void destroy_event(void* native_event) noexcept override;
    void wait_event(void* native_event) noexcept override;
    void wake_one_event(void* native_event) noexcept override;
    void wake_all_event(void* native_event) noexcept override;

    void log(LogLevel level, const char* tag, const char* msg) noexcept override;
};

[[nodiscard]] KernelPlatformServices& kernel_platform_services() noexcept;

} // namespace Kernel::DDK
