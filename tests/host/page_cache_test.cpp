// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/PageCache.hpp"
#include "fs/Vfs.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;

struct CachedTestFileBacking {
    std::array<uint8_t, 12288> bytes{};
};

int64_t cached_test_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr || buf == nullptr) {
        return kEinval;
    }
    auto* const backing = static_cast<CachedTestFileBacking*>(file->get_inode()->get_fs_private());
    if (backing == nullptr) {
        return kEio;
    }
    const uint64_t fsize = file->get_inode()->get_size();
    if (*offset >= fsize) {
        return 0;
    }
    const size_t avail = static_cast<size_t>(fsize - *offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, backing->bytes.data() + static_cast<size_t>(*offset), to_copy);
    *offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

const FileOperations kCachedTestFileOps{
    .read = cached_test_read,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
};

void init_page_cache_test_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + Arch::AArch64::PAGE_SIZE, 0U, 0U, 0U, 0U,
                         nullptr);
    vfs_reset();
    page_cache_reset();
}

} // namespace

TEST_CASE("PageCache hit/miss loading, multi-reader PFA refcounts, truncate, and inode reset",
          "[mm][fs][page_cache]") {
    init_page_cache_test_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    REQUIRE(baseline_free > 16U);

    CachedTestFileBacking backing{};
    for (size_t idx = 0U; idx < backing.bytes.size(); ++idx) {
        backing.bytes[idx] = static_cast<uint8_t>((idx * 5U + 1U) & 0xFFU);
    }

    Superblock* const sb = vfs_alloc_superblock();
    REQUIRE(sb != nullptr);
    sb->set_fs_type("mock-pc");

    Inode* const inode = vfs_alloc_inode(sb);
    REQUIRE(inode != nullptr);
    inode->set_ino(501ULL);
    inode->set_mode(kModeReg | 0444U);
    inode->set_size(8192ULL);
    inode->set_f_ops(&kCachedTestFileOps);
    inode->set_fs_private(&backing);

    PageCache& cache = PageCache::instance();

    // 1) Cache miss loads page 0 and page 1; caller gets 1 ref + cache holds 1 ref (total 2 each)
    uintptr_t paddr0_a = 0U;
    REQUIRE(cache.get_or_load_page(inode, 0ULL, Arch::AArch64::PAGE_SIZE, paddr0_a) == kOk);
    REQUIRE(paddr0_a != 0U);
    CHECK(Kernel::MM::page_ref_count(paddr0_a) == 2U);
    CHECK(cache.entry_count_for_inode(inode) == 1U);

    const auto* const kva0 = reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(paddr0_a));
    CHECK(std::memcmp(kva0, backing.bytes.data(), Arch::AArch64::PAGE_SIZE) == 0);

    // 2) Cache hit on page 0 returns same physical frame and bumps refcount to 3
    uintptr_t paddr0_b = 0U;
    REQUIRE(cache.get_or_load_page(inode, 0ULL, Arch::AArch64::PAGE_SIZE, paddr0_b) == kOk);
    CHECK(paddr0_b == paddr0_a);
    CHECK(Kernel::MM::page_ref_count(paddr0_a) == 3U);

    // Release both caller references; cache still retains 1 reference
    Kernel::MM::page_put(paddr0_b);
    Kernel::MM::page_put(paddr0_a);
    CHECK(Kernel::MM::page_ref_count(paddr0_a) == 1U);
    CHECK(Kernel::MM::pfa_is_page_allocated(paddr0_a));

    // Load page 1 at offset 4096, then truncate file to 4096 bytes (drops page 1, keeps page 0)
    uintptr_t paddr1 = 0U;
    REQUIRE(cache.get_or_load_page(inode, 4096ULL, Arch::AArch64::PAGE_SIZE, paddr1) == kOk);
    REQUIRE(paddr1 != 0U);
    Kernel::MM::page_put(paddr1);
    CHECK(cache.entry_count_for_inode(inode) == 2U);

    REQUIRE(inode->truncate(4096ULL) == kOk);
    CHECK(cache.entry_count_for_inode(inode) == 1U);
    CHECK_FALSE(Kernel::MM::pfa_is_page_allocated(paddr1));

    // 3) Resetting/releasing Inode releases remaining cached frame back to PFA
    inode->reset();
    CHECK(cache.entry_count_for_inode(inode) == 0U);
    CHECK_FALSE(Kernel::MM::pfa_is_page_allocated(paddr0_a));
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

    vfs_free_superblock(sb);
    vfs_reset();
}