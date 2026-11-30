// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_vma_mmap.cpp
// ==========================================================================

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Superblock.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_vma_mmap() noexcept {
    Kernel::Log::info(kTestTag, "Running VMA mmap/munmap/mprotect Integration Suite...");

    const size_t procs_before = Kernel::Process::Process::active_count();
    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for VMA mmap/munmap/mprotect integration test");
    if (proc == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Created AddressSpace for VMA mmap integration test");
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3FFDC000ULL);

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    assert_test(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ,
                                           Kernel::UAPI::MAP_PRIVATE, 99ULL,
                                           0ULL) == Kernel::UAPI::ERR_EBADF,
                "sys_mmap rejected closed/invalid FD with ERR_EBADF");

    Kernel::FS::Superblock* const sb = Kernel::FS::vfs_alloc_superblock();
    Kernel::FS::Inode* const inode = (sb != nullptr) ? Kernel::FS::vfs_alloc_inode(sb) : nullptr;
    Kernel::FS::File* const file = (inode != nullptr) ? Kernel::FS::vfs_alloc_file() : nullptr;
    if (sb == nullptr || inode == nullptr || file == nullptr) {
        if (file != nullptr) {
            (void)Kernel::FS::vfs_close(file);
        } else if (inode != nullptr) {
            inode->release();
        }
        if (sb != nullptr) {
            Kernel::FS::vfs_free_superblock(sb);
        }
        Kernel::Process::Process::set_current(prev_proc);
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Allocated mock VFS superblock/inode/file for VMA test");
        return;
    }

    sb->set_fs_type("mock-vma-integ");
    inode->set_ino(701ULL);
    inode->set_mode(Kernel::FS::kModeReg | 0644U);
    inode->set_size(16384ULL);
    file->set_inode(inode);
    file->set_flags(Kernel::FS::kOpenReadWrite);
    assert_test(proc->fds().install(3U, file, 0U), "Installed file-backed FD 3");

    assert_test(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ,
                                           Kernel::UAPI::MAP_PRIVATE, 3ULL,
                                           512ULL) == Kernel::UAPI::ERR_EINVAL,
                "sys_mmap rejected unaligned file offset with ERR_EINVAL");

    const int64_t map_ret =
        Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                   Kernel::UAPI::MAP_PRIVATE, 3ULL, 0x1000ULL);
    assert_test(map_ret > 0, "sys_mmap created lazy 8 KiB file-backed VMA");
    const auto base_addr = static_cast<uintptr_t>(map_ret);
    assert_test(inode->get_refcount() == 2U, "File-backed VMA retained Inode reference");

    proc->fds().close(3U);
    assert_test(inode->get_refcount() == 1U, "Closing FD kept Inode alive via VMA");

    assert_test(Kernel::Syscalls::sys_mprotect(base_addr + 4096U, 4096U, Kernel::UAPI::PROT_READ) ==
                    0,
                "sys_mprotect split VMA and updated upper page protection");
    const auto* const upper_vma = proc->address_space().find_vma(base_addr + 4096U);
    assert_test(upper_vma != nullptr && upper_vma->file_offset == 0x2000ULL &&
                    upper_vma->prot == Kernel::UAPI::PROT_READ,
                "Split upper VMA advanced file_offset to 0x2000");

    assert_test(Kernel::Syscalls::sys_munmap(base_addr, 8192U) == 0,
                "sys_munmap unmapped split file-backed VMAs");
    assert_test(inode->get_refcount() == 0U, "Unmapping VMAs released retained Inode reference");

    Kernel::FS::vfs_free_superblock(sb);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB count returned to baseline after VMA integration test");
}

} // namespace Kernel::Shell::Tests