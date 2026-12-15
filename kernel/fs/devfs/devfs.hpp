// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/Vfs.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Virtio {
class VirtioInputDevice;
} // namespace Kernel::Drivers::Virtio

namespace Kernel::FS {

inline constexpr uint64_t kEvdevMajor = 13ULL;
inline constexpr uint64_t kEvdevMinorBase = 64ULL;

void devfs_reset() noexcept;

// Initializes devfs, mounts it at `/dev`, and registers `/dev/console`, `/dev/tty`, `/dev/null`.
[[nodiscard]] int32_t devfs_init_and_mount() noexcept;
[[nodiscard]] int32_t devfs_mount_at(StringView target_path) noexcept;

// Ensures a subdirectory exists under `/dev` (for example `/dev/input`) and returns its Dentry.
[[nodiscard]] Dentry* devfs_ensure_subdir(StringView name, uint32_t mode = 0755U) noexcept;

// Registers a character device node inside `/dev` or an explicit `devfs` directory.
[[nodiscard]] int32_t devfs_register_chrdev(StringView name, uint32_t mode, uint64_t rdev,
                                            const FileOperations* f_ops) noexcept;
[[nodiscard]] int32_t devfs_register_chrdev_at(Dentry* parent_dir, StringView name, uint32_t mode,
                                               uint64_t rdev, const FileOperations* f_ops,
                                               void* private_data = nullptr) noexcept;

// Registers `/dev/input/event<event_idx>` backed by `dev` (`rdev = (13 << 8) | (64 + event_idx)`).
[[nodiscard]] int32_t
devfs_register_input_event(uint32_t event_idx,
                           Kernel::Drivers::Virtio::VirtioInputDevice* dev) noexcept;

// Registers `/dev/fb0` backed by HAL::Platform::primary_framebuffer() when available.
void devfs_register_fb0() noexcept;

// Opens a File backed by `/dev/console` (used for initial stdio FDs 0, 1, 2).
[[nodiscard]] int32_t devfs_open_console(uint32_t flags, File** out_file) noexcept;

// Console TTY polling and foreground job-control helpers.
void console_poll_rx() noexcept;
void console_set_foreground_pgid(uint32_t pgid) noexcept;
[[nodiscard]] uint32_t console_get_foreground_pgid() noexcept;
void console_reset_tty() noexcept;

} // namespace Kernel::FS