// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_pfa.cpp
// ==========================================================================

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

void cmd_test_pfa() noexcept {
    Kernel::Log::info(kTestTag, "Running Physical Frame Allocator verification suite...");
    const size_t page_size = HAL::get_platform_info().page_size;

    if (g_initrd_loc.valid) {
        bool all_pages_reserved = true;
        for (uintptr_t addr = g_initrd_loc.start_paddr; addr < g_initrd_loc.end_paddr;
             addr += page_size) {
            if (!Kernel::MM::pfa_is_page_allocated(addr)) {
                all_pages_reserved = false;
                break;
            }
        }
        assert_test(all_pages_reserved,
                    "Initrd physical memory range is marked reserved in PFA bitmap");
    }

    bool no_collision = true;
    uintptr_t test_pages[32];
    size_t allocated_count = 0U;

    for (size_t i = 0U; i < 32U; ++i) {
        test_pages[i] = Kernel::MM::alloc_frame();
        if (test_pages[i] == 0U) {
            break;
        }
        allocated_count++;

        if (g_initrd_loc.valid) {
            if (test_pages[i] >= g_initrd_loc.start_paddr &&
                test_pages[i] < g_initrd_loc.end_paddr) {
                no_collision = false;
            }
        }
    }

    assert_test(no_collision, "Newly allocated frames do not overlap with reserved Initrd region");

    for (size_t i = 0U; i < allocated_count; ++i) {
        Kernel::MM::free_frame(test_pages[i]);
    }

    const uintptr_t page1 = Kernel::MM::alloc_frame();
    assert_test(page1 != 0U, "Allocated single page frame");
    assert_test((page1 % page_size) == 0U, "Allocated frame is page-aligned");

    Kernel::MM::free_frame(page1);
    const uintptr_t page_recycled = Kernel::MM::alloc_frame();
    assert_test(page_recycled == page1, "Freed frame was recycled cleanly");
    Kernel::MM::free_frame(page_recycled);

    const size_t free_before_ref = Kernel::MM::pfa_free_pages_count();
    const uintptr_t shared_frame = Kernel::MM::alloc_frame();
    assert_test(shared_frame != 0U && Kernel::MM::page_ref_count(shared_frame) == 1U,
                "Newly allocated frame starts with ref_count == 1");

    Kernel::MM::page_get(shared_frame);
    Kernel::MM::page_get(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 3U,
                "Kernel::MM::page_get() atomically incremented ref_count to 3");

    Kernel::MM::page_put(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 2U &&
                    Kernel::MM::pfa_is_page_allocated(shared_frame),
                "First Kernel::MM::page_put() decremented ref_count to 2 without freeing frame");

    Kernel::MM::page_put(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 1U &&
                    Kernel::MM::pfa_is_page_allocated(shared_frame),
                "Second Kernel::MM::page_put() decremented ref_count to 1 without freeing frame");

    Kernel::MM::page_put(shared_frame);
    assert_test(
        Kernel::MM::page_ref_count(shared_frame) == 0U &&
            !Kernel::MM::pfa_is_page_allocated(shared_frame) &&
            Kernel::MM::pfa_free_pages_count() == free_before_ref,
        "Final Kernel::MM::page_put() transitioned ref_count to 0 and returned frame to free pool");

    Kernel::MM::page_put(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 0U &&
                    Kernel::MM::pfa_free_pages_count() == free_before_ref,
                "Duplicate Kernel::MM::page_put() on free frame is a safe no-op without underflow");

    if (g_initrd_loc.valid && g_initrd_loc.start_paddr != 0U) {
        const uint32_t reserved_refs = Kernel::MM::page_ref_count(g_initrd_loc.start_paddr);
        Kernel::MM::page_get(g_initrd_loc.start_paddr);
        Kernel::MM::page_put(g_initrd_loc.start_paddr);
        assert_test(Kernel::MM::page_ref_count(g_initrd_loc.start_paddr) == reserved_refs &&
                        Kernel::MM::pfa_is_page_allocated(g_initrd_loc.start_paddr),
                    "Reserved frames ignore Kernel::MM::page_get() and Kernel::MM::page_put()");
    }
}

} // namespace Kernel::Shell::Tests