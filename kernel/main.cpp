// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "core/subsystems.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/scheduler.hpp"

#include <cstddef>
#include <cstdint>

uintptr_t g_dtb_paddr = 0;
Kernel::Boot::InitrdLocation g_initrd_loc{};

extern "C" {
extern char _text_start[];
// NOLINTNEXTLINE(bugprone-reserved-identifier)
extern char __bss_end[];
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp)
extern void (*__init_array_start[])() noexcept;
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp)
extern void (*__init_array_end[])() noexcept;
}

namespace {

void run_init_array() noexcept {
    for (void (**ctor)() noexcept = __init_array_start; ctor < __init_array_end; ++ctor) {
        if (*ctor != nullptr) {
            (*ctor)();
        }
    }
}

} // namespace

extern "C" void kmain(uintptr_t dtb_paddr) {
    g_dtb_paddr = dtb_paddr;

    // Stage 1: Early Console Init (PL011 UART via physical MMIO) and .init_array constructors
    HAL::get_console().init();
    run_init_array();
    Kernel::Log::set_level(Kernel::Log::Level::Warn);
    Kernel::Log::info("kernel", "Core HAL initialised successfully.");
    Kernel::Log::info("boot", "DTB Pointer: {:x}", Kernel::Log::hex(dtb_paddr));

    // Stage 2: DTB Discovery (Pre-MMU)
    size_t dtb_size = 0U;
    const bool dtb_valid = Kernel::Boot::validate_header(dtb_paddr, &dtb_size);
    const Kernel::Boot::MemoryMap mem_map = Kernel::Boot::find_memory_regions(dtb_paddr);
    const Kernel::Boot::ReserveMap reserve_map = Kernel::Boot::find_memory_reservations(dtb_paddr);
    g_initrd_loc = Kernel::Boot::find_initrd(dtb_paddr);

    for (size_t i = 0U; i < mem_map.count; ++i) {
        Kernel::Log::info(
            "fdt", "Memory Bank: {:x} - {:x}", Kernel::Log::hex(mem_map.regions[i].base_paddr),
            Kernel::Log::hex(mem_map.regions[i].base_paddr + mem_map.regions[i].size));
    }
    Kernel::Log::info("fdt", "Discovered RAM Span: {:x} - {:x}",
                      Kernel::Log::hex(mem_map.min_paddr), Kernel::Log::hex(mem_map.max_paddr));

    // Stage 3: Platform Info Update
    const size_t discovered_ram_span = static_cast<size_t>(mem_map.max_paddr - mem_map.min_paddr);
    HAL::set_platform_memory(mem_map.min_paddr, discovered_ram_span);

    // Stage 4: Dynamic PFA Initialization (Pre-MMU)
    const uintptr_t kernel_start = reinterpret_cast<uintptr_t>(_text_start);
    const uintptr_t kernel_end = reinterpret_cast<uintptr_t>(__bss_end);
    Kernel::MM::pfa_init(mem_map, kernel_start, kernel_end, dtb_valid ? dtb_paddr : 0U,
                         dtb_valid ? dtb_size : 0U,
                         g_initrd_loc.valid ? g_initrd_loc.start_paddr : 0U,
                         g_initrd_loc.valid ? g_initrd_loc.end_paddr : 0U, &reserve_map);

    // Stage 5: Full-RAM MMU Activation & PFA/Console Higher-Half Pointer Rebasing
    Kernel::Log::info("kernel", "Activating MMU and Translation Tables...");
    HAL::get_mmu().activate();
    HAL::console_on_mmu_enabled();
    Kernel::MM::pfa_on_mmu_enabled();
    Kernel::Log::info("kernel", "MMU Activated successfully.");

    // Stage 6: Kernel Slab & Compound Heap Allocator Initialization
    Kernel::MM::heap_init();
    Kernel::Log::info("kernel", "Kernel Heap Allocator initialized.");

    const Kernel::Core::BootContext boot_ctx{
        .dtb_paddr = dtb_paddr,
        .initrd = &g_initrd_loc,
    };

    // Stage 6b: Run optional early VFS hooks registered by modular subsystems
    Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::EarlyVfs, boot_ctx);

    // Stage 7: Initialize GICv2, 100Hz Timer, and Preemptive Scheduler
    HAL::Platform::init_irq_controller();
    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();
    Kernel::Scheduler::init();
    Kernel::Log::info("kernel", "GICv2 & 100Hz Preemptive Scheduler initialized.");

    // Stage 7b: Run optional platform-device and late-mount subsystem hooks
    Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::PlatformDevices, boot_ctx);
    Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::LateMounts, boot_ctx);

    // Stage 8: Hand off to registered interactive shell hook or halt cleanly in minimal Ring-0
    if (Kernel::Core::SubsystemRegistry::has_hooks(Kernel::Core::BootStage::InteractiveShell)) {
        Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::InteractiveShell,
                                                   boot_ctx);
    }

    HAL::get_cpu().disable_interrupts();
    static constexpr const char kMinimalReady[] =
        "\r\n[milo] Minimal Ring-0 kernel ready (no interactive shell registered).\r\n";
    HAL::get_console().write(kMinimalReady, sizeof(kMinimalReady) - 1U);
    while (true) {
        HAL::get_cpu().halt();
    }
}
