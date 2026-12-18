// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::Boot {

struct MemoryRegion {
    uintptr_t base_paddr{0U};
    size_t size{0U};
};

struct MemoryMap {
    static constexpr size_t MAX_REGIONS = 16U;
    MemoryRegion regions[MAX_REGIONS]{};
    size_t count{0U};
    uintptr_t min_paddr{0U};
    uintptr_t max_paddr{0U};
    size_t total_usable_bytes{0U};
};

struct ReserveMap {
    static constexpr size_t MAX_ENTRIES = 32U;
    MemoryRegion entries[MAX_ENTRIES]{};
    size_t count{0U};
};

struct InitrdLocation {
    uintptr_t start_paddr{0U};
    uintptr_t end_paddr{0U};
    size_t size{0U};
    bool valid{false};
};

struct VirtioMmioDevice {
    uintptr_t base_paddr{0U};
    size_t size{0U};
    uint32_t irq_intid{0U};
    uint32_t irq_trigger{0U};
    bool has_irq{false};
};

struct VirtioMmioList {
    static constexpr size_t MAX_DEVICES = 32U;
    VirtioMmioDevice devices[MAX_DEVICES]{};
    size_t count{0U};
};

struct FwCfgDevice {
    uintptr_t base_paddr{0U};
    size_t size{0U};
    bool valid{false};
};

enum class PsciMethod : uint8_t {
    None = 0U,
    Hvc = 1U,
    Smc = 2U,
};

struct CpuTopology {
    static constexpr size_t MAX_DISCOVERED_CPUS = 16U;
    uint64_t mpidrs[MAX_DISCOVERED_CPUS]{};
    size_t count{0U};
    PsciMethod psci_method{PsciMethod::None};
};

bool validate_header(uintptr_t dtb_paddr, size_t* out_totalsize = nullptr) noexcept;
bool find_memory_regions(uintptr_t dtb_paddr, MemoryMap& out_map) noexcept;
MemoryMap find_memory_regions(uintptr_t dtb_paddr) noexcept;
ReserveMap find_memory_reservations(uintptr_t dtb_paddr) noexcept;
InitrdLocation find_initrd(uintptr_t dtb_paddr) noexcept;
bool find_virtio_mmio_devices(uintptr_t dtb_paddr, VirtioMmioList& out_list) noexcept;
VirtioMmioList find_virtio_mmio_devices(uintptr_t dtb_paddr) noexcept;
bool find_fw_cfg_device(uintptr_t dtb_paddr, FwCfgDevice& out_dev) noexcept;
FwCfgDevice find_fw_cfg_device(uintptr_t dtb_paddr) noexcept;
bool find_cpu_topology(uintptr_t dtb_paddr, CpuTopology& out_topo) noexcept;
CpuTopology find_cpu_topology(uintptr_t dtb_paddr) noexcept;

} // namespace Kernel::Boot