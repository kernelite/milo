// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ddk/KernelPlatformServices.hpp"

#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/wait_queue.hpp"
#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::DDK {

namespace {

constinit Kernel::Sync::IrqSpinLock g_ddk_event_lock{};

struct EventSlot {
    Kernel::Process::WaitQueue queue;
    bool in_use{false};
};

EventSlot g_event_slots[KernelPlatformServices::MAX_EVENTS]{};
KernelPlatformServices g_kernel_platform_services{};

Kernel::Log::Level to_kernel_log_level(LogLevel lvl) noexcept {
    switch (lvl) {
    case LogLevel::Trace:
        return Kernel::Log::Level::Trace;
    case LogLevel::Debug:
        return Kernel::Log::Level::Debug;
    case LogLevel::Info:
        return Kernel::Log::Level::Info;
    case LogLevel::Warn:
        return Kernel::Log::Level::Warn;
    case LogLevel::Error:
        return Kernel::Log::Level::Error;
    default:
        return Kernel::Log::Level::Info;
    }
}

} // namespace

Result<MmioRegion> KernelPlatformServices::map_mmio(uintptr_t paddr, size_t size) noexcept {
    if (paddr == 0U || size == 0U) {
        return Status::InvalidArg;
    }
    const uintptr_t vaddr = Kernel::MM::phys_to_virt(paddr);
    if (vaddr == 0U) {
        return Status::IoError;
    }
    return MmioRegion(this, vaddr, size);
}

void KernelPlatformServices::unmap_mmio(uintptr_t /*vaddr*/, size_t /*size*/) noexcept {
    // MMIO regions are identity/linearly mapped in the kernel higher-half map.
}

Result<DmaBuffer> KernelPlatformServices::alloc_dma(size_t size, size_t align) noexcept {
    const size_t page_size = HAL::get_platform_info().page_size;
    if (size == 0U || page_size == 0U) {
        return Status::InvalidArg;
    }
    if (align > page_size) {
        return Status::Unsupported;
    }
    const size_t pages = (size + page_size - 1U) / page_size;
    const uintptr_t paddr = Kernel::MM::alloc_frames(pages);
    if (paddr == 0U) {
        return Status::OutOfMemory;
    }
    const uintptr_t vaddr = Kernel::MM::phys_to_virt(paddr);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    return DmaBuffer(this, reinterpret_cast<void*>(vaddr), paddr, pages * page_size);
}

void KernelPlatformServices::free_dma(void* virt_ptr, uintptr_t phys_addr, size_t size) noexcept {
    const size_t page_size = HAL::get_platform_info().page_size;
    if (virt_ptr == nullptr || phys_addr == 0U || size == 0U || page_size == 0U) {
        return;
    }
    const size_t pages = (size + page_size - 1U) / page_size;
    Kernel::MM::free_frames(phys_addr, pages);
}

Result<IrqHandle> KernelPlatformServices::register_irq(uint32_t irq, IrqHandler fn,
                                                       void* ctx) noexcept {
    if (fn == nullptr) {
        return Status::InvalidArg;
    }
    if (!HAL::Platform::irq_register_handler(irq, fn, ctx,
                                             Kernel::Drivers::IRQ::IrqTriggerMode::LevelHigh)) {
        return Status::Busy;
    }
    return IrqHandle(this, irq);
}

void KernelPlatformServices::unregister_irq(uint32_t irq) noexcept {
    (void)HAL::Platform::irq_unregister_handler(irq);
}

IrqLock KernelPlatformServices::acquire_irq_lock() noexcept {
    const uint64_t was_enabled = HAL::get_cpu().interrupts_enabled() ? 1ULL : 0ULL;
    HAL::get_cpu().disable_interrupts();
    return IrqLock(this, was_enabled);
}

void KernelPlatformServices::release_irq_lock(uint64_t saved_state) noexcept {
    if (saved_state != 0ULL) {
        HAL::get_cpu().enable_interrupts();
    }
}

Result<EventHandle> KernelPlatformServices::create_event() noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(g_ddk_event_lock);
    for (auto& slot : g_event_slots) {
        if (!slot.in_use) {
            slot.in_use = true;
            slot.queue.reset();
            return EventHandle(this, &slot);
        }
    }
    return Status::OutOfMemory;
}

void KernelPlatformServices::destroy_event(void* native_event) noexcept {
    if (native_event == nullptr) {
        return;
    }
    const Kernel::Sync::IrqSpinLockGuard guard(g_ddk_event_lock);
    auto* const slot = static_cast<EventSlot*>(native_event);
    slot->queue.wake_all();
    slot->in_use = false;
}

void KernelPlatformServices::wait_event(void* native_event) noexcept {
    if (native_event == nullptr) {
        return;
    }
    auto* const slot = static_cast<EventSlot*>(native_event);
    slot->queue.sleep();
}

void KernelPlatformServices::wake_one_event(void* native_event) noexcept {
    if (native_event == nullptr) {
        return;
    }
    auto* const slot = static_cast<EventSlot*>(native_event);
    slot->queue.wake_one();
}

void KernelPlatformServices::wake_all_event(void* native_event) noexcept {
    if (native_event == nullptr) {
        return;
    }
    auto* const slot = static_cast<EventSlot*>(native_event);
    slot->queue.wake_all();
}

void KernelPlatformServices::log(LogLevel level, const char* tag, const char* msg) noexcept {
    Kernel::Log::log(to_kernel_log_level(level), (tag != nullptr) ? tag : "ddk", "{}",
                     (msg != nullptr) ? msg : "");
}

KernelPlatformServices& kernel_platform_services() noexcept {
    return g_kernel_platform_services;
}

} // namespace Kernel::DDK
