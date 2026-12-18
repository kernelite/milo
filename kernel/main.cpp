// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "boot/initrd_cpio.hpp"
#include "core/KernelHandle.hpp"
#include "core/PerCpu.hpp"
#include "core/log.hpp"
#include "core/subsystems.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"

#include <cstddef>
#include <cstdint>

uintptr_t g_dtb_paddr = 0;
Kernel::Boot::InitrdLocation g_initrd_loc{};

namespace {

class UartConsoleHandle final : public Kernel::Core::KernelHandle {
  public:
    void retain() noexcept override { __atomic_add_fetch(&m_refs, 1U, __ATOMIC_RELAXED); }
    void release() noexcept override { (void)__atomic_sub_fetch(&m_refs, 1U, __ATOMIC_ACQ_REL); }
    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::Generic;
    }
    [[nodiscard]] bool is_active() const noexcept override { return true; }
    [[nodiscard]] uint32_t open_flags() const noexcept override {
        return Kernel::Core::kHandleReadWrite;
    }
    void set_status_flags(uint32_t /*flags*/) noexcept override {}
    [[nodiscard]] bool is_tty() const noexcept override { return true; }
    [[nodiscard]] int64_t read(void* /*buf*/, size_t /*count*/) noexcept override { return 0; }
    [[nodiscard]] int64_t write(const void* buf, size_t count) noexcept override {
        auto& console = HAL::get_console();
        const auto* const chars = static_cast<const char*>(buf);
        for (size_t i = 0U; i < count; ++i) {
            if (chars[i] == '\n') {
                console.putc('\r');
            }
            console.putc(chars[i]);
        }
        return static_cast<int64_t>(count);
    }
    [[nodiscard]] int32_t ioctl(uint64_t /*req*/, uint64_t /*arg*/) noexcept override { return 0; }
    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        return static_cast<int16_t>(static_cast<uint16_t>(events) & 0x0004U);
    }

  private:
    uint32_t m_refs{1U};
};

UartConsoleHandle g_minimal_console_handle{};

void install_minimal_stdio(Kernel::Process::Process& proc) noexcept {
    for (size_t fd = 0U; fd < 3U; ++fd) {
        if (proc.fds().get_handle(fd) == nullptr) {
            g_minimal_console_handle.retain();
            (void)proc.fds().install(fd, &g_minimal_console_handle, 0U);
        }
    }
}

} // namespace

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
    Kernel::Core::PerCpu::init_bsp(HAL::get_cpu().hardware_cpu_id());
    Kernel::Log::set_level(Kernel::Log::Level::Warn);
    Kernel::Log::info("kernel", "Core HAL initialised successfully.");
    Kernel::Log::info("boot", "DTB Pointer: {:x}", Kernel::Log::hex(dtb_paddr));

    // Stage 2: DTB Discovery (Pre-MMU)
    size_t dtb_size = 0U;
    const bool dtb_valid = Kernel::Boot::validate_header(dtb_paddr, &dtb_size);
    const Kernel::Boot::MemoryMap mem_map = Kernel::Boot::find_memory_regions(dtb_paddr);
    const Kernel::Boot::ReserveMap reserve_map = Kernel::Boot::find_memory_reservations(dtb_paddr);
    const Kernel::Boot::CpuTopology cpu_topo = Kernel::Boot::find_cpu_topology(dtb_paddr);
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
    Kernel::IPC::ServiceRegistry::set_initrd(&g_initrd_loc);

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
    const size_t online_cpus = HAL::Platform::boot_secondary_cpus(cpu_topo);
    Kernel::Log::info("kernel", "GICv2, 100Hz Timer, Scheduler & {} CPU(s) online.", online_cpus);

    // Stage 7b: Run optional platform-device and late-mount subsystem hooks
    Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::PlatformDevices, boot_ctx);
    Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::LateMounts, boot_ctx);

    // Stage 8: Hand off to registered interactive shell hook or bootstrap EL0 root server
    if (Kernel::Core::SubsystemRegistry::has_hooks(Kernel::Core::BootStage::InteractiveShell)) {
        Kernel::Core::SubsystemRegistry::run_stage(Kernel::Core::BootStage::InteractiveShell,
                                                   boot_ctx);
    } else if (g_initrd_loc.valid) {
        const uint8_t* root_data = nullptr;
        size_t root_size = 0U;
        static constexpr char kRootServerPath[] = "/bin/root_vfs_server";
        if (Kernel::Boot::initrd_lookup_file(g_initrd_loc, kRootServerPath, root_data, root_size)) {
            uint32_t root_pid = 0U;
            const int64_t s_rc = Kernel::IPC::ServiceRegistry::spawn_server(
                kRootServerPath, Kernel::UAPI::SVC_NAME_VFS, Kernel::UAPI::ServiceKind::Filesystem,
                0U, 0U, root_pid);
            if (s_rc > 0 && root_pid != 0U) {
                if (auto* const root_proc = Kernel::Process::Process::find_by_pid(root_pid);
                    root_proc != nullptr) {
                    install_minimal_stdio(*root_proc);
                    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();
                    Kernel::Scheduler::run_until_quiescent();
                    Kernel::MM::AddressSpace::activate_root(orig_root);
                    if (Kernel::IPC::ServiceRegistry::query_state(Kernel::UAPI::SVC_NAME_VFS) ==
                        Kernel::UAPI::ServiceState::Ready) {
                        Kernel::Log::info("kernel", "EL0 root_vfs_server ready (pid={}).",
                                          root_pid);
                    }
                    if (root_proc->state() == Kernel::Process::ProcessState::Zombie) {
                        Kernel::Process::Process::destroy(*root_proc);
                    }
                }
            }
        }
    }

    HAL::get_cpu().disable_interrupts();
    static constexpr const char kMinimalReady[] =
        "\r\n[milo] Minimal Ring-0 kernel ready (no interactive shell registered).\r\n";
    HAL::get_console().write(kMinimalReady, sizeof(kMinimalReady) - 1U);
    while (true) {
        HAL::get_cpu().halt();
    }
}
