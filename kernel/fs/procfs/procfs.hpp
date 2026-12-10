// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/Vfs.hpp"

#include <cstdint>

namespace Kernel::FS {

inline constexpr int64_t kProcSuperMagic = 0x9FA0; // PROC_SUPER_MAGIC

// Allocates and initializes a read-only procfs Superblock.
[[nodiscard]] int32_t procfs_create_sb(Superblock** out_sb) noexcept;

// Creates a procfs instance and mounts it at `/proc`.
[[nodiscard]] int32_t procfs_init_and_mount() noexcept;

} // namespace Kernel::FS
