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
#include "core/subsystems.hpp"
#if MILO_ENABLE_VIRTIO_BLK
#include "drivers/block/block_device.hpp"
#include "drivers/virtio/virtio_blk.hpp"
#endif
#if MILO_ENABLE_VIRTIO_GPU
#include "drivers/firmware/fw_cfg.hpp"
#include "drivers/video/framebuffer.hpp"
#include "drivers/video/ramfb.hpp"
#include "drivers/virtio/virtio_gpu.hpp"
#endif
#if MILO_ENABLE_VIRTIO_BUS
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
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
#include "fs/procfs/procfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/sysfs/sysfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#if MILO_ENABLE_KERNEL_SHELL
#include "shell/shell.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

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

    alignas(16) uint8_t saved_lba0[512]{};
    alignas(16) uint8_t tx_buf[512]{};
    alignas(16) uint8_t rx_buf[512]{};

    const bool had_lba0 = (blk->read_sectors(0ULL, 1U, saved_lba0) == 0);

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
        if (had_lba0) {
            (void)blk->write_sectors(0ULL, 1U, saved_lba0);
        }
        Kernel::Log::warn("block", "Sector read failed");
        return;
    }

    if (had_lba0) {
        (void)blk->write_sectors(0ULL, 1U, saved_lba0);
    }

    if (std::memcmp(tx_buf, rx_buf, sizeof(tx_buf)) == 0) {
        Kernel::Log::info("block", "Raw sector read/write verification PASSED");
    } else {
        Kernel::Log::warn("block", "Raw sector read/write data mismatch");
    }
}
#endif

bool mount_tmpfs_at(const char* path) noexcept {
    Kernel::FS::Superblock* sb = nullptr;
    if (Kernel::FS::tmpfs_create_sb(&sb) != Kernel::FS::kOk || sb == nullptr) {
        return false;
    }
    if (Kernel::FS::vfs_mount(path, sb) != Kernel::FS::kOk) {
        if (Kernel::FS::Dentry* const root = sb->get_root(); root != nullptr) {
            root->release();
        }
        Kernel::FS::vfs_free_superblock(sb);
        return false;
    }
    return true;
}

void init_early_vfs_hook(const Kernel::Core::BootContext& ctx) noexcept {
    if (ctx.initrd == nullptr) {
        return;
    }
    if (Kernel::FS::rootfs_mount_from_initrd(*ctx.initrd) == Kernel::FS::kOk &&
        Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk &&
        Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk) {
        (void)mount_tmpfs_at("/dev/shm");
        if (mount_tmpfs_at("/run")) {
            (void)Kernel::FS::vfs_mkdir("/run/lock", 01777U);
            (void)Kernel::FS::vfs_mkdir("/run/user", 0755U);
            (void)Kernel::FS::vfs_mkdir("/run/user/0", 0700U);
        }
        if (mount_tmpfs_at("/var")) {
            (void)Kernel::FS::vfs_mkdir("/var/tmp", 01777U);
            (void)Kernel::FS::vfs_mkdir("/var/log", 0755U);
            (void)Kernel::FS::vfs_mkdir("/var/lib", 0755U);
            (void)Kernel::FS::vfs_mkdir("/var/cache", 0755U);
            (void)Kernel::FS::vfs_symlink("/run", "/var/run");
            (void)Kernel::FS::vfs_symlink("/run/lock", "/var/lock");
        }
        (void)Kernel::FS::procfs_init_and_mount();
        (void)Kernel::FS::sysfs_init_and_mount();
        Kernel::Log::info("kernel", "VFS rootfs (/), devfs (/dev), tmpfs (/tmp, /dev/shm, /run, "
                                    "/var), procfs (/proc), sysfs (/sys) mounted.");
    } else {
        Kernel::Log::warn("kernel", "VFS initialization failed.");
    }
}

void init_platform_devices_hook(const Kernel::Core::BootContext& ctx) noexcept {
    const uintptr_t dtb_paddr = ctx.dtb_paddr;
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
#else
    (void)dtb_paddr;
#endif
}

void init_late_mounts_hook(const Kernel::Core::BootContext& /*ctx*/) noexcept {
#if MILO_ENABLE_VIRTIO_BLK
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
}

#if MILO_ENABLE_KERNEL_SHELL
void run_interactive_shell_hook(const Kernel::Core::BootContext& /*ctx*/) noexcept {
    HAL::get_cpu().disable_interrupts();
    Kernel::Shell::run();
}
#endif

// Self-register transitional in-tree subsystems into Ring-0 SubsystemRegistry via .init_array
const Kernel::Core::BootHookRegistrar g_reg_early_vfs(Kernel::Core::BootStage::EarlyVfs,
                                                      "in-tree-vfs", init_early_vfs_hook);
const Kernel::Core::BootHookRegistrar g_reg_platform_devs(Kernel::Core::BootStage::PlatformDevices,
                                                          "in-tree-devices",
                                                          init_platform_devices_hook);
const Kernel::Core::BootHookRegistrar g_reg_late_mounts(Kernel::Core::BootStage::LateMounts,
                                                        "in-tree-mounts", init_late_mounts_hook);
#if MILO_ENABLE_KERNEL_SHELL
const Kernel::Core::BootHookRegistrar g_reg_shell(Kernel::Core::BootStage::InteractiveShell,
                                                  "kernel-shell", run_interactive_shell_hook);
#endif

} // namespace
