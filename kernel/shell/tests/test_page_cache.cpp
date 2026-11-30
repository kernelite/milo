// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_page_cache.cpp
// ==========================================================================

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/PageCache.hpp"
#include "fs/Superblock.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "hal/cpu.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

namespace {

const Kernel::FS::FileOperations kPageCacheTestOps{
    .read = cached_file_read,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
};

} // namespace

void cmd_test_page_cache() noexcept {
    Kernel::Log::info(kTestTag, "Running PageCache Integration Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    CachedFileBacking backing{};
    for (size_t idx = 0U; idx < sizeof(backing.bytes); ++idx) {
        backing.bytes[idx] = static_cast<uint8_t>((idx * 11U + 3U) & 0xFFU);
    }

    Kernel::FS::Superblock* const sb = Kernel::FS::vfs_alloc_superblock();
    Kernel::FS::Inode* const inode = (sb != nullptr) ? Kernel::FS::vfs_alloc_inode(sb) : nullptr;
    if (sb == nullptr || inode == nullptr) {
        if (sb != nullptr) {
            Kernel::FS::vfs_free_superblock(sb);
        }
        assert_test(false, "Allocated VFS superblock and inode for PageCache integration test");
        return;
    }

    sb->set_fs_type("mock-pc-integ");
    inode->set_ino(702ULL);
    inode->set_mode(Kernel::FS::kModeReg | 0444U);
    inode->set_size(8192ULL);
    inode->set_f_ops(&kPageCacheTestOps);
    inode->set_fs_private(&backing);

    auto& cache = Kernel::FS::PageCache::instance();
    const size_t page_size = HAL::get_platform_info().page_size;

    uintptr_t p0_first = 0U;
    uintptr_t p0_second = 0U;
    const int32_t miss_rc = cache.get_or_load_page(inode, 0ULL, page_size, p0_first);
    const int32_t hit_rc = cache.get_or_load_page(inode, 0ULL, page_size, p0_second);

    assert_test(miss_rc == Kernel::FS::kOk && p0_first != 0U,
                "PageCache miss loaded frame from file read path");
    assert_test(hit_rc == Kernel::FS::kOk && p0_second == p0_first &&
                    Kernel::MM::page_ref_count(p0_first) == 3U,
                "PageCache hit returned same frame and incremented PFA refcount");

    Kernel::MM::page_put(p0_second);
    Kernel::MM::page_put(p0_first);
    assert_test(Kernel::MM::page_ref_count(p0_first) == 1U,
                "Releasing caller refs left cache refcount at 1");

    assert_test(inode->truncate(0ULL) == Kernel::FS::kOk &&
                    cache.entry_count_for_inode(inode) == 0U,
                "Truncating inode invalidated cached frame");

    inode->reset();
    Kernel::FS::vfs_free_superblock(sb);
    assert_test(Kernel::MM::pfa_free_pages_count() == free_before,
                "PageCache teardown returned all PFA frames to baseline");
}

} // namespace Kernel::Shell::Tests