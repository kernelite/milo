// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_common.hpp
// ==========================================================================

#pragma once

#include "fs/VfsTypes.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

inline constexpr const char* kTestTag = "test";

struct CachedFileBacking {
    uint8_t bytes[8192]{};
};

int64_t cached_file_read(Kernel::FS::File* file, void* buf, size_t count,
                         uint64_t* offset) noexcept;

bool str_equal(const char* str1, const char* str2) noexcept;
void assert_test(bool condition, const char* test_name) noexcept;

} // namespace Kernel::Shell::Tests