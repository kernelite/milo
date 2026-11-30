// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_vmm.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_vmm() noexcept {
    Kernel::Log::info(kTestTag, "Running AddressSpace Lifecycle & Mapping Test...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();

    {
        auto as_res = Kernel::MM::AddressSpace::create();
        assert_test(as_res.is_ok(), "AddressSpace L0 Root Table frame allocated");
        auto adrsp = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

        const uintptr_t test_vaddr = 0x0000000000400000ULL;
        const uintptr_t test_paddr = Kernel::MM::alloc_frame();
        assert_test(test_paddr != 0U, "Allocated user physical test frame");

        const bool map_ok = adrsp.map_user_page(test_vaddr, test_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Execute);
        assert_test(map_ok, "Mapped RX page in AddressSpace with L1/L2/L3 table creation");

        const uintptr_t higher_half_test_vaddr =
            HAL::get_platform_info().higher_half_offset + test_vaddr;
        const bool bad_map = adrsp.map_user_page(higher_half_test_vaddr, test_paddr,
                                                 HAL::PageFlags::User | HAL::PageFlags::Read);
        assert_test(!bad_map,
                    "Rejected higher-half virtual address in user space translation table");

        Kernel::MM::free_frame(test_paddr);
        adrsp.destroy();
    }

    const size_t pages_after = Kernel::MM::pfa_allocated_pages_count();
    assert_test(pages_before == pages_after,
                "AddressSpace destruction freed all intermediate L1/L2/L3 & L0 tables");
}

} // namespace Kernel::Shell::Tests