// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/Vfs.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::FS {

inline constexpr size_t kTmpfsMaxInodes = 512U;
inline constexpr size_t kTmpfsMaxPagesPerFile = 16384U; // 64 MiB per file (16384 * 4 KiB)

void tmpfs_reset() noexcept;

// Allocates and initializes an empty writable tmpfs Superblock.
[[nodiscard]] int32_t tmpfs_create_sb(Superblock** out_sb) noexcept;

// Creates a tmpfs instance and mounts it at `/tmp`.
[[nodiscard]] int32_t tmpfs_init_and_mount() noexcept;

// Creates an anonymous tmpfs-backed regular File (for memfd_create).
[[nodiscard]] int32_t tmpfs_create_anon_file(uint32_t open_flags, File** out_file) noexcept;

} // namespace Kernel::FS