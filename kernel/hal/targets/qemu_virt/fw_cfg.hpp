// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "drivers/firmware/fw_cfg.hpp"

#include <cstddef>
#include <cstdint>

namespace HAL::QemuVirt {

inline constexpr uintptr_t FW_CFG_MMIO_BASE = 0x09020000ULL;
inline constexpr size_t FW_CFG_MMIO_SIZE = 0x18U;

using FwCfgDevice = Kernel::Drivers::Firmware::FwCfgDevice;

} // namespace HAL::QemuVirt