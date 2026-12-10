// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/Vfs.hpp"

#include <cstdint>

namespace Kernel::FS {

inline constexpr int64_t kSysfsMagic = 0x62656572; // SYSFS_MAGIC

// Allocates and initializes a read-only sysfs Superblock.
[[nodiscard]] int32_t sysfs_create_sb(Superblock** out_sb) noexcept;

// Creates a sysfs instance and mounts it at `/sys`.
[[nodiscard]] int32_t sysfs_init_and_mount() noexcept;

} // namespace Kernel::FS
