// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#ifndef MILO_ENABLE_KERNEL_SHELL
#define MILO_ENABLE_KERNEL_SHELL 1
#endif
#ifndef MILO_ENABLE_EXT2
#define MILO_ENABLE_EXT2 1
#endif
#ifndef MILO_ENABLE_VIRTIO_BUS
#define MILO_ENABLE_VIRTIO_BUS 1
#endif
#ifndef MILO_ENABLE_VIRTIO_NET
#define MILO_ENABLE_VIRTIO_NET 1
#endif
#ifndef MILO_ENABLE_VIRTIO_BLK
#define MILO_ENABLE_VIRTIO_BLK 1
#endif
#ifndef MILO_ENABLE_VIRTIO_GPU
#define MILO_ENABLE_VIRTIO_GPU 1
#endif
#ifndef MILO_ENABLE_VIRTIO_INPUT
#define MILO_ENABLE_VIRTIO_INPUT 1
#endif

#include "boot/fdt.hpp"
#include "core/log.hpp"
#if MILO_ENABLE_VIRTIO_BLK
#include "drivers/block/block_device.hpp"
#endif
#if MILO_ENABLE_VIRTIO_GPU
#include "drivers/firmware/fw_cfg.hpp"
#include "drivers/video/ramfb.hpp"
#endif
#if MILO_ENABLE_VIRTIO_BUS
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#endif
#if MILO_ENABLE_VIRTIO_BLK
#include "drivers/virtio/virtio_blk.hpp"
#endif
#if MILO_ENABLE_VIRTIO_GPU
#include "drivers/virtio/virtio_gpu.hpp"
#endif
#if MILO_ENABLE_VIRTIO_INPUT
#include "drivers/virtio/virtio_input.hpp"
#endif
#if MILO_ENABLE_VIRTIO_NET
#include "drivers/virtio/virtio_net.hpp"
#endif
#include "fs/devfs/devfs.hpp"
#if MILO_ENABLE_EXT2
#include "fs/ext2/ext2.hpp"
#endif
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#if MILO_ENABLE_KERNEL_SHELL
#include "shell/shell.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>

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

Kernel::Drivers::Video::Framebuffer* g_primary_fb = nullptr;

#if MILO_ENABLE_VIRTIO_GPU
Kernel::Drivers::Firmware::FwCfgDevice g_fw_cfg{};
Kernel::Drivers::Video::RamfbDevice g_ramfb{};

void init_fw_cfg_device(uintptr_t dtb_paddr) noexcept {
    const Kernel::Boot::FwCfgDevice fdt_cfg = Kernel::Boot::find_fw_cfg_device(dtb_paddr);
    uintptr_t base_paddr = 0U;
    size_t region_size = 0U;
    if (fdt_cfg.valid) {
        base_paddr = fdt_cfg.base_paddr;
        region_size = fdt_cfg.size;
    } else {
        HAL::Platform::default_fw_cfg_mmio(base_paddr, region_size);
    }

    if (!g_fw_cfg.init(base_paddr, region_size)) {
        Kernel::Log::info("fw_cfg", "Not detected.");
        return;
    }

    uintptr_t ramfb_paddr = 0U;
    bool ramfb_found = false;
    if (HAL::Platform::primary_framebuffer() == nullptr) {
        Kernel::Drivers::Firmware::FwCfgFileEntry ramfb_entry{};
        if (g_fw_cfg.find_file("etc/ramfb", ramfb_entry) ==
            Kernel::Drivers::Firmware::FwCfgError::Ok) {
            ramfb_found = true;
            if (g_ramfb.init(g_fw_cfg) == Kernel::Drivers::Video::RamfbError::Ok) {
                auto& fb = g_ramfb.framebuffer();
                fb.clear(0x001E1E2EU);
                fb.fill_rect(32U, 32U, 256U, 8U, 0x0089B4FAU);
                fb.flush();
                HAL::Platform::set_primary_framebuffer(&fb);
                ramfb_paddr = fb.phys_base();
            }
        }
    }
    Kernel::Log::info("fw_cfg", "MMIO {:x} ID={:x} dma={} ramfb={} ramfb_paddr={:x}",
                      Kernel::Log::hex(g_fw_cfg.base_paddr()),
                      Kernel::Log::hex(g_fw_cfg.id_features()), g_fw_cfg.has_dma(), ramfb_found,
                      Kernel::Log::hex(ramfb_paddr));
}
#endif

#if MILO_ENABLE_VIRTIO_BUS
void init_virtio_mmio_bus(uintptr_t dtb_paddr) noexcept {
    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    const size_t active_count = bus.discover(dtb_paddr);

    for (size_t idx = 0U; idx < bus.slot_count(); ++idx) {
        const auto* const slot = bus.slot_at(idx);
        if (slot == nullptr || !slot->is_present()) {
            continue;
        }
        Kernel::Log::info("virtio", "MMIO slot {:x} DeviceID={:x} ({}) IRQ={}",
                          Kernel::Log::hex(slot->base_paddr()), Kernel::Log::hex(slot->device_id()),
                          Kernel::Drivers::Virtio::virtio_device_id_name(slot->device_id()),
                          slot->spi_irq());
    }

    if (active_count == 0U) {
        Kernel::Log::info("virtio", "No active Virtio-MMIO v1.0+ devices attached.");
    }
}
#endif

#if MILO_ENABLE_VIRTIO_NET
void init_network_subsystem(uintptr_t dtb_paddr) noexcept {
    HAL::Platform::init_network_devices(dtb_paddr);
    const size_t nic_count = HAL::Platform::network_device_count();
    if (nic_count == 0U) {
        Kernel::Log::info("net", "No VirtIO network device attached.");
        return;
    }

    for (size_t idx = 0U; idx < nic_count; ++idx) {
        const auto* const nic = HAL::Platform::network_device(idx);
        if (nic == nullptr) {
            continue;
        }
        const auto mac = nic->mac_address();
        Kernel::Log::info(
            "net", "virtio-net{} MAC={:x}:{:x}:{:x}:{:x}:{:x}:{:x} link={}", idx,
            Kernel::Log::hex(mac.bytes[0], false), Kernel::Log::hex(mac.bytes[1], false),
            Kernel::Log::hex(mac.bytes[2], false), Kernel::Log::hex(mac.bytes[3], false),
            Kernel::Log::hex(mac.bytes[4], false), Kernel::Log::hex(mac.bytes[5], false),
            nic->link_up() ? "UP" : "DOWN");
    }
}
#endif

#if MILO_ENABLE_VIRTIO_INPUT
void init_input_subsystem(uintptr_t dtb_paddr) noexcept {
    const size_t dev_count = HAL::Platform::init_input_devices(dtb_paddr);
    for (size_t idx = 0U; idx < dev_count; ++idx) {
        const auto* const dev = HAL::Platform::input_device(idx);
        if (dev == nullptr) {
            continue;
        }
        Kernel::Log::info("input", "/dev/input/event{} name='{}'", idx, dev->device_name());
    }
}
#endif

#if MILO_ENABLE_VIRTIO_BLK
void verify_primary_block_device() noexcept {
    Kernel::Drivers::Block::BlockDevice* const blk = HAL::Platform::primary_block_device();
    if (blk == nullptr) {
        Kernel::Log::info("block", "No block device detected");
        return;
    }

    const size_t sec_size = blk->sector_size();
    if (sec_size != 512U || blk->sector_count() == 0ULL) {
        Kernel::Log::warn("block", "Invalid block device geometry");
        return;
    }

    alignas(16) uint8_t tx_buf[512]{};
    alignas(16) uint8_t rx_buf[512]{};

    for (size_t i = 0U; i < sizeof(tx_buf); ++i) {
        tx_buf[i] = static_cast<uint8_t>((i * 3U) ^ 0xA5U);
    }

    const int write_rc = blk->write_sectors(0ULL, 1U, tx_buf);
    if (write_rc != 0) {
        Kernel::Log::warn("block", "Sector write failed");
        return;
    }

    const int read_rc = blk->read_sectors(0ULL, 1U, rx_buf);
    if (read_rc != 0) {
        Kernel::Log::warn("block", "Sector read failed");
        return;
    }

    if (std::memcmp(tx_buf, rx_buf, sizeof(tx_buf)) == 0) {
        Kernel::Log::info("block", "Raw sector read/write verification PASSED");
    } else {
        Kernel::Log::warn("block", "Raw sector read/write data mismatch");
    }
}
#endif
} // namespace

namespace HAL::Platform {

Kernel::Drivers::Video::Framebuffer* primary_framebuffer() noexcept {
    return g_primary_fb;
}

void set_primary_framebuffer(Kernel::Drivers::Video::Framebuffer* fb) noexcept {
    g_primary_fb = fb;
}

} // namespace HAL::Platform

extern "C" void kmain(uintptr_t dtb_paddr) {
    g_dtb_paddr = dtb_paddr;

    // Stage 1: Early Console Init (PL011 UART @ 0x09000000 via physical MMIO)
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

    // Stage 6b: Mount read-only CPIO rootfs at `/` and devfs at `/dev`
    if (Kernel::FS::rootfs_mount_from_initrd(g_initrd_loc) == Kernel::FS::kOk &&
        Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk &&
        Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk) {
        Kernel::FS::Superblock* shm_sb = nullptr;
        if (Kernel::FS::tmpfs_create_sb(&shm_sb) == Kernel::FS::kOk && shm_sb != nullptr) {
            if (Kernel::FS::vfs_mount("/dev/shm", shm_sb) != Kernel::FS::kOk) {
                if (Kernel::FS::Dentry* const root = shm_sb->get_root(); root != nullptr) {
                    root->release();
                }
                Kernel::FS::vfs_free_superblock(shm_sb);
            }
        }
        Kernel::Log::info("kernel",
                          "VFS rootfs (/), devfs (/dev), tmpfs (/tmp, /dev/shm) mounted.");
    } else {
        Kernel::Log::warn("kernel", "VFS initialization failed.");
    }

    // Stage 7: Initialize GICv2, 100Hz Timer, and Preemptive Scheduler
    HAL::Platform::init_irq_controller();
    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();
    Kernel::Scheduler::init();
    Kernel::Log::info("kernel", "GICv2 & 100Hz Preemptive Scheduler initialized.");
#if MILO_ENABLE_VIRTIO_BUS
    init_virtio_mmio_bus(dtb_paddr);
    Kernel::Log::info("kernel", "Virtio-MMIO bus enumerated.");
#endif
#if MILO_ENABLE_VIRTIO_NET
    init_network_subsystem(dtb_paddr);
#endif
#if MILO_ENABLE_VIRTIO_INPUT
    init_input_subsystem(dtb_paddr);
#endif
#if MILO_ENABLE_VIRTIO_GPU
    HAL::Platform::init_gpu_devices(dtb_paddr);
    if (auto* const gpu = HAL::Platform::primary_gpu_device(); gpu != nullptr) {
        auto& fb = gpu->framebuffer();
        fb.clear(0x001E1E2EU);
        fb.fill_rect(32U, 32U, 256U, 8U, 0x0089B4FAU);
        fb.flush();
        Kernel::Log::info("gpu", "virtio-gpu primary scanout={:x}",
                          Kernel::Log::hex(fb.phys_base()));
    }
    init_fw_cfg_device(dtb_paddr);
    Kernel::FS::devfs_register_fb0();
#endif
#if MILO_ENABLE_VIRTIO_BLK
    HAL::Platform::init_block_devices(dtb_paddr);
#if MILO_ENABLE_EXT2
    if (auto* const blk = HAL::Platform::primary_block_device(); blk != nullptr) {
        if (Kernel::FS::ext2_mount(blk, "/mnt/disk", nullptr) == Kernel::FS::kOk) {
            Kernel::Log::info("kernel", "Mounted ext2 block device at /mnt/disk.");
        } else {
            Kernel::Log::warn("kernel", "Primary block device is not a valid ext2 image.");
        }
    } else {
        Kernel::Log::info("kernel", "No primary block device detected.");
    }
#endif
    verify_primary_block_device();
    Kernel::Log::info("kernel", "Block device driver attached.");
#endif

    // Stage 8: Drop into interactive kernel shell (or halt cleanly in minimal Ring-0 builds)
    HAL::get_cpu().disable_interrupts();
#if MILO_ENABLE_KERNEL_SHELL
    Kernel::Shell::run();
#else
    static constexpr const char kMinimalReady[] =
        "\r\n[milo] Minimal Ring-0 kernel ready (in-kernel shell omitted).\r\n";
    HAL::get_console().write(kMinimalReady, sizeof(kMinimalReady) - 1U);
    while (true) {
        HAL::get_cpu().halt();
    }
#endif
}