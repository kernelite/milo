// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_common.cpp
// ==========================================================================

#include "shell/tests/test_common.hpp"

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"

#include <cstring>

namespace Kernel::Shell::Tests {

int64_t cached_file_read(Kernel::FS::File* file, void* buf, size_t count,
                         uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const backing = static_cast<CachedFileBacking*>(file->get_inode()->get_fs_private());
    if (backing == nullptr) {
        return Kernel::FS::kEio;
    }
    const uint64_t fsize = file->get_inode()->get_size();
    if (*offset >= fsize) {
        return 0;
    }
    const size_t avail = static_cast<size_t>(fsize - *offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, backing->bytes + static_cast<size_t>(*offset), to_copy);
    *offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

bool str_equal(const char* str1, const char* str2) noexcept {
    if (str1 == nullptr || str2 == nullptr) {
        return str1 == str2;
    }
    while (*str1 != '\0' && (*str1 == *str2)) {
        str1++;
        str2++;
    }
    return *str1 == *str2;
}

void assert_test(bool condition, const char* test_name) noexcept {
    if (condition) {
        Kernel::Log::info(kTestTag, "[PASS] {}", test_name);
    } else {
        Kernel::Log::error(kTestTag, "[FAIL] {}", test_name);
    }
}

} // namespace Kernel::Shell::Tests