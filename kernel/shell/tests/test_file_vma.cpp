// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_file_vma.cpp
// ==========================================================================

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/PageCache.hpp"
#include "fs/Superblock.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

namespace {

const Kernel::FS::FileOperations kFileVmaTestOps{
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

void cmd_test_file_vma() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running File-Backed VMA PageCache & MAP_PRIVATE CoW Integration Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    CachedFileBacking backing{};
    for (size_t idx = 0U; idx < 4096U; ++idx) {
        backing.bytes[idx] = 0x11U;
    }
    for (size_t idx = 4096U; idx < 8192U; ++idx) {
        backing.bytes[idx] = static_cast<uint8_t>(0xA0U + (idx & 0xFU));
    }

    Kernel::FS::Superblock* const sb = Kernel::FS::vfs_alloc_superblock();
    Kernel::FS::Inode* const inode = (sb != nullptr) ? Kernel::FS::vfs_alloc_inode(sb) : nullptr;
    if (sb == nullptr || inode == nullptr) {
        if (sb != nullptr) {
            Kernel::FS::vfs_free_superblock(sb);
        }
        assert_test(false, "Allocated VFS superblock and inode for file-backed VMA test");
        return;
    }

    sb->set_fs_type("mock-file-vma");
    inode->set_ino(703ULL);
    inode->set_mode(Kernel::FS::kModeReg | 0644U);
    inode->set_size(8192ULL);
    inode->set_f_ops(&kFileVmaTestOps);
    inode->set_fs_private(&backing);

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        inode->reset();
        Kernel::FS::vfs_free_superblock(sb);
        assert_test(false, "Allocated PCB for file-backed VMA test");
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        inode->reset();
        Kernel::FS::vfs_free_superblock(sb);
        assert_test(false, "Created AddressSpace for file-backed VMA test");
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t PRIV_RW_BASE = 0x22000000ULL;
    constexpr uintptr_t RO_SHARED_BASE = 0x23000000ULL;
    const size_t page_size = HAL::get_platform_info().page_size;

    const bool rw_added = proc->address_space().add_vma(
        PRIV_RW_BASE, PRIV_RW_BASE + page_size,
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write,
        Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE, Kernel::UAPI::MAP_PRIVATE, inode,
        4096ULL);
    const bool ro_added = proc->address_space().add_vma(
        RO_SHARED_BASE, RO_SHARED_BASE + page_size, HAL::PageFlags::User | HAL::PageFlags::Read,
        Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE, inode, 4096ULL);
    assert_test(rw_added && ro_added,
                "Registered writable and read-only MAP_PRIVATE file-backed VMAs at offset 4096");

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    uint8_t read_byte = 0U;
    const int64_t read_rc =
        Kernel::MM::copy_from_user(proc->address_space(), &read_byte, PRIV_RW_BASE + 3U, 1U);
    uintptr_t cached_paddr = 0U;
    HAL::PageFlags cached_flags = HAL::PageFlags::None;
    const bool has_cached =
        proc->address_space().query_user_page(PRIV_RW_BASE, cached_paddr, cached_flags);
    const uintptr_t cached_frame = cached_paddr & ~(page_size - 1U);

    assert_test(read_rc == 0 && read_byte == backing.bytes[4099U] && has_cached &&
                    Kernel::FS::PageCache::instance().entry_count_for_inode(inode) == 1U,
                "Faulted file-backed VMA page via PageCache at computed file_offset");

    uint8_t ro_byte = 0U;
    uintptr_t ro_paddr = 0U;
    HAL::PageFlags ro_flags = HAL::PageFlags::None;
    const int64_t ro_read_rc =
        Kernel::MM::copy_from_user(proc->address_space(), &ro_byte, RO_SHARED_BASE + 3U, 1U);
    const bool has_ro = proc->address_space().query_user_page(RO_SHARED_BASE, ro_paddr, ro_flags);
    const uint8_t ro_reject_byte = 0xEEU;
    const int64_t ro_write_rc =
        Kernel::MM::copy_to_user(proc->address_space(), RO_SHARED_BASE, &ro_reject_byte, 1U);

    assert_test(ro_read_rc == 0 && ro_byte == backing.bytes[4099U] && has_ro &&
                    ((ro_paddr & ~(page_size - 1U)) == cached_frame) &&
                    !HAL::has_flag(ro_flags, HAL::PageFlags::Write) && ro_write_rc == -14,
                "Read-only MAP_PRIVATE VMA shared cached frame and rejected writes with -EFAULT");

    const uint8_t patched_byte = 0x77U;
    const int64_t cow_write_rc =
        Kernel::MM::copy_to_user(proc->address_space(), PRIV_RW_BASE + 3U, &patched_byte, 1U);
    uintptr_t cow_paddr = 0U;
    HAL::PageFlags cow_flags = HAL::PageFlags::None;
    const bool has_cow = proc->address_space().query_user_page(PRIV_RW_BASE, cow_paddr, cow_flags);
    uint8_t verify_byte = 0U;
    const int64_t verify_rc =
        Kernel::MM::copy_from_user(proc->address_space(), &verify_byte, PRIV_RW_BASE + 3U, 1U);
    const auto* const cache_kva =
        reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(cached_frame));

    assert_test(cow_write_rc == 0 && has_cow && ((cow_paddr & ~(page_size - 1U)) != cached_frame) &&
                    HAL::has_flag(cow_flags, HAL::PageFlags::Write) && verify_rc == 0 &&
                    verify_byte == 0x77U && cache_kva[3U] == 0xA3U,
                "MAP_PRIVATE write copied into private frame while preserving PageCache frame");

    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    Kernel::FS::page_cache_reset();
    inode->reset();
    Kernel::FS::vfs_free_superblock(sb);

    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_free_pages_count() == free_before,
                "File-backed VMA and PageCache teardown reclaimed all frames to baseline");
}

} // namespace Kernel::Shell::Tests