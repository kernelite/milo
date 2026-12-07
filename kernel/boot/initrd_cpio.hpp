// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "boot/fdt.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Boot {

// Minimal Ring-0 POSIX SVR4 newc CPIO reader for bootstrapping EL0 servers from the bootloader
// initrd without linking kernel/fs/.
[[nodiscard]] bool initrd_lookup_file(const InitrdLocation& initrd, const char* path,
                                      const uint8_t*& out_data, size_t& out_size) noexcept;

} // namespace Kernel::Boot
