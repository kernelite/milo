// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_cpio.cpp
// ==========================================================================

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "fs/cpio.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

void cmd_test_cpio() noexcept {
    Kernel::Log::info(kTestTag, "Running Read-Only CPIO Driver Verification Suite...");
    assert_test(sizeof(Kernel::FS::CpioNewcHeader) == 110U,
                "Kernel::FS::CpioNewcHeader size is exactly 110 bytes");

    Kernel::FS::CpioEntry entry{};
    assert_test(Kernel::FS::cpio_lookup(nullptr, 0U, "init.txt", entry) ==
                    Kernel::FS::CpioStatus::ArchiveTooSmall,
                "Lookup with nullptr base returns ArchiveTooSmall");
    assert_test(Kernel::FS::cpio_lookup(nullptr, 100U, "init.txt", entry) ==
                    Kernel::FS::CpioStatus::ArchiveTooSmall,
                "Lookup with size < 110 returns ArchiveTooSmall");

    if (g_initrd_loc.valid && g_initrd_loc.size > 0U) {
        Kernel::FS::CpioEntry init_entry{};
        const Kernel::FS::CpioStatus init_st =
            Kernel::FS::cpio_lookup(reinterpret_cast<const void*>(g_initrd_loc.start_paddr),
                                    g_initrd_loc.size, "/init.txt", init_entry);
        assert_test(init_st == Kernel::FS::CpioStatus::Success && init_entry.size >= 14U,
                    "Live QEMU initrd locates '/init.txt' successfully");
    }
}

} // namespace Kernel::Shell::Tests