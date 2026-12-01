// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "drivers/block/block_device.hpp"
#include "drivers/video/ramfb.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "drivers/virtio/virtio_blk.hpp"
#include "drivers/virtio/virtio_gpu.hpp"
#include "drivers/virtio/virtio_input.hpp"
#include "drivers/virtio/virtio_net.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/ext2/ext2.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "hal/targets/qemu_virt/fw_cfg.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"
#include "hal/targets/qemu_virt/timer.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/shell.hpp"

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

void print_str(const char* str) noexcept {
    size_t len = 0;
    while (str[len] != '\0') {
        len++;
    }
    HAL::get_console().write(str, len);
}

void print_hex64(uint64_t val) noexcept {
    char buf[19] = "0x0000000000000000";
    const char hex_chars[] = "0123456789ABCDEF";
    for (int i = 17; i >= 2; --i) {
        buf[i] = hex_chars[val & 0xFU];
        val >>= 4U;
    }
    print_str(buf);
}

Kernel::Drivers::Firmware::FwCfgDevice g_fw_cfg{};
Kernel::Drivers::Video::RamfbDevice g_ramfb{};
Kernel::Drivers::Video::Framebuffer* g_primary_fb = nullptr;

void init_fw_cfg_device(uintptr_t dtb_paddr) noexcept {
    const Kernel::Boot::FwCfgDevice fdt_cfg = Kernel::Boot::find_fw_cfg_device(dtb_paddr);
    const uintptr_t base_paddr =
        fdt_cfg.valid ? fdt_cfg.base_paddr : HAL::QemuVirt::FW_CFG_MMIO_BASE;
    const size_t region_size = fdt_cfg.valid ? fdt_cfg.size : HAL::QemuVirt::FW_CFG_MMIO_SIZE;

    if (!g_fw_cfg.init(base_paddr, region_size)) {
        print_str("[FW_CFG] Not detected.\r\n");
        return;
    }

    print_str("[FW_CFG] MMIO ");
    print_hex64(g_fw_cfg.base_paddr());
    print_str(" ID=");
    print_hex64(g_fw_cfg.id_features());
    if (g_fw_cfg.has_dma()) {
        print_str(" DMA=enabled");
    }

    if (HAL::Platform::primary_framebuffer() == nullptr) {
        Kernel::Drivers::Firmware::FwCfgFileEntry ramfb_entry{};
        if (g_fw_cfg.find_file("etc/ramfb", ramfb_entry) ==
            Kernel::Drivers::Firmware::FwCfgError::Ok) {
            print_str(" etc/ramfb=found");
            if (g_ramfb.init(g_fw_cfg) == Kernel::Drivers::Video::RamfbError::Ok) {
                auto& fb = g_ramfb.framebuffer();
                fb.clear(0x001E1E2EU);
                fb.fill_rect(32U, 32U, 256U, 8U, 0x0089B4FAU);
                fb.flush();
                HAL::Platform::set_primary_framebuffer(&fb);
                print_str(" ramfb=");
                print_hex64(fb.phys_base());
            }
        }
    }
    print_str("\r\n");
}

void init_virtio_mmio_bus(uintptr_t dtb_paddr) noexcept {
    auto& bus = Kernel::Drivers::Virtio::VirtioMmioBus::instance();
    const size_t active_count = bus.discover(dtb_paddr);

    for (size_t idx = 0U; idx < bus.slot_count(); ++idx) {
        const auto* const slot = bus.slot_at(idx);
        if (slot == nullptr || !slot->is_present()) {
            continue;
        }
        print_str("[VIRTIO] MMIO slot ");
        print_hex64(slot->base_paddr());
        print_str(" DeviceID=");
        print_hex64(slot->device_id());
        print_str(" (");
        print_str(Kernel::Drivers::Virtio::virtio_device_id_name(slot->device_id()));
        print_str(")");
        if (slot->spi_irq() >= Kernel::Drivers::IRQ::MIN_SPI_IRQ) {
            print_str(" IRQ=");
            print_hex64(slot->spi_irq());
        }
        print_str("\r\n");
    }

    if (active_count == 0U) {
        print_str("[VIRTIO] No active Virtio-MMIO v1.0+ devices attached.\r\n");
    }
}

void init_network_subsystem(uintptr_t dtb_paddr) noexcept {
    HAL::Platform::init_network_devices(dtb_paddr);
    const size_t nic_count = HAL::Platform::network_device_count();
    if (nic_count == 0U) {
        print_str("[NET] No VirtIO network device attached.\r\n");
        return;
    }

    for (size_t idx = 0U; idx < nic_count; ++idx) {
        const auto* const nic = HAL::Platform::network_device(idx);
        if (nic == nullptr) {
            continue;
        }
        const auto mac = nic->mac_address();
        print_str("[NET] virtio-net");
        print_hex64(idx);
        print_str(" MAC=");
        for (size_t b = 0U; b < Kernel::Net::ETH_ALEN; ++b) {
            if (b > 0U) {
                print_str(":");
            }
            print_hex64(mac.bytes[b]);
        }
        print_str(nic->link_up() ? " link=UP\r\n" : " link=DOWN\r\n");
    }
}

void init_input_subsystem(uintptr_t dtb_paddr) noexcept {
    const size_t dev_count = HAL::Platform::init_input_devices(dtb_paddr);
    for (size_t idx = 0U; idx < dev_count; ++idx) {
        const auto* const dev = HAL::Platform::input_device(idx);
        if (dev == nullptr) {
            continue;
        }
        print_str("[INPUT] /dev/input/event");
        print_hex64(idx);
        print_str(" name='");
        print_str(dev->device_name());
        print_str("'\r\n");
    }
}

void verify_primary_block_device() noexcept {
    Kernel::Drivers::Block::BlockDevice* const blk = HAL::Platform::primary_block_device();
    if (blk == nullptr) {
        print_str("[block] No block device detected\r\n");
        return;
    }

    const size_t sec_size = blk->sector_size();
    if (sec_size != 512U || blk->sector_count() == 0ULL) {
        print_str("[block] Invalid block device geometry\r\n");
        return;
    }

    alignas(16) uint8_t tx_buf[512]{};
    alignas(16) uint8_t rx_buf[512]{};

    for (size_t i = 0U; i < sizeof(tx_buf); ++i) {
        tx_buf[i] = static_cast<uint8_t>((i * 3U) ^ 0xA5U);
    }

    const int write_rc = blk->write_sectors(0ULL, 1U, tx_buf);
    if (write_rc != 0) {
        print_str("[block] Sector write failed\r\n");
        return;
    }

    const int read_rc = blk->read_sectors(0ULL, 1U, rx_buf);
    if (read_rc != 0) {
        print_str("[block] Sector read failed\r\n");
        return;
    }

    if (std::memcmp(tx_buf, rx_buf, sizeof(tx_buf)) == 0) {
        print_str("[block] Raw sector read/write verification PASSED\r\n");
    } else {
        print_str("[block] Raw sector read/write data mismatch\r\n");
    }
}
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
    print_str("[KERNEL] Core HAL initialised successfully.\r\n");
    print_str("[BOOT] DTB Pointer: ");
    print_hex64(dtb_paddr);
    print_str("\r\n");

    // Stage 2: DTB Discovery (Pre-MMU)
    size_t dtb_size = 0U;
    const bool dtb_valid = Kernel::Boot::validate_header(dtb_paddr, &dtb_size);
    const Kernel::Boot::MemoryMap mem_map = Kernel::Boot::find_memory_regions(dtb_paddr);
    const Kernel::Boot::ReserveMap reserve_map = Kernel::Boot::find_memory_reservations(dtb_paddr);
    g_initrd_loc = Kernel::Boot::find_initrd(dtb_paddr);

    for (size_t i = 0U; i < mem_map.count; ++i) {
        print_str("[FDT] Memory Bank: ");
        print_hex64(mem_map.regions[i].base_paddr);
        print_str(" - ");
        print_hex64(mem_map.regions[i].base_paddr + mem_map.regions[i].size);
        print_str("\r\n");
    }
    print_str("[FDT] Discovered RAM Span: ");
    print_hex64(mem_map.min_paddr);
    print_str(" - ");
    print_hex64(mem_map.max_paddr);
    print_str("\r\n");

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
    print_str("[KERNEL] Activating MMU and Translation Tables...\r\n");
    HAL::get_mmu().activate();
    HAL::console_on_mmu_enabled();
    Kernel::MM::pfa_on_mmu_enabled();
    print_str("[KERNEL] MMU Activated successfully.\r\n");

    // Stage 6: Kernel Slab & Compound Heap Allocator Initialization
    Kernel::MM::heap_init();
    print_str("[KERNEL] Kernel Heap Allocator initialized.\r\n");

    // Stage 6b: Mount read-only CPIO rootfs at `/` and devfs at `/dev`
    if (Kernel::FS::rootfs_mount_from_initrd(g_initrd_loc) == Kernel::FS::kOk &&
        Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk &&
        Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk) {
        print_str("[KERNEL] VFS rootfs (/), devfs (/dev), and tmpfs (/tmp) mounted.\r\n");
    } else {
        print_str("[KERNEL] Warning: VFS initialization failed.\r\n");
    }

    // Stage 7: Initialize GICv2, 100Hz Timer, and Preemptive Scheduler
    HAL::QemuVirt::init_gicv2();
    HAL::QemuVirt::GenericTimer::init(100U);
    HAL::QemuVirt::GicV2::enable_irq(HAL::QemuVirt::TIMER_PPI_IRQ);
    Kernel::Scheduler::init();
    print_str("[KERNEL] GICv2 & 100Hz Preemptive Scheduler initialized.\r\n");
    init_virtio_mmio_bus(dtb_paddr);
    print_str("[KERNEL] Virtio-MMIO bus enumerated.\r\n");
    init_network_subsystem(dtb_paddr);
    init_input_subsystem(dtb_paddr);
    HAL::Platform::init_gpu_devices(dtb_paddr);
    if (auto* const gpu = HAL::Platform::primary_gpu_device(); gpu != nullptr) {
        auto& fb = gpu->framebuffer();
        fb.clear(0x001E1E2EU);
        fb.fill_rect(32U, 32U, 256U, 8U, 0x0089B4FAU);
        fb.flush();
        print_str("[GPU] virtio-gpu primary scanout=");
        print_hex64(fb.phys_base());
        print_str("\r\n");
    }
    init_fw_cfg_device(dtb_paddr);
    Kernel::FS::devfs_register_fb0();
    HAL::Platform::init_block_devices(dtb_paddr);
    if (auto* const blk = HAL::Platform::primary_block_device(); blk != nullptr) {
        if (Kernel::FS::ext2_mount(blk, "/mnt/disk", nullptr) == Kernel::FS::kOk) {
            print_str("[KERNEL] Mounted ext2 block device at /mnt/disk.\r\n");
        } else {
            print_str("[KERNEL] Warning: Primary block device is not a valid ext2 image.\r\n");
        }
    } else {
        print_str("[KERNEL] No primary block device detected.\r\n");
    }
    verify_primary_block_device();
    print_str("[KERNEL] Block device driver attached.\r\n");

    // Stage 8: Drop into interactive kernel shell
    HAL::get_cpu().disable_interrupts();
    Kernel::Shell::run();
}