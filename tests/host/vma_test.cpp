// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/PageCache.hpp"
#include "fs/Vfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

struct FileBackedBacking {
    std::array<uint8_t, 8192> bytes{};
};

int64_t file_backed_read(Kernel::FS::File* file, void* buf, size_t count,
                         uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const backing = static_cast<FileBackedBacking*>(file->get_inode()->get_fs_private());
    if (backing == nullptr) {
        return Kernel::FS::kEio;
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

const Kernel::FS::FileOperations kFileBackedOps{
    .read = file_backed_read,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
};

void init_vma_test_env() noexcept {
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
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
    Kernel::MM::heap_init();
    Kernel::FS::vfs_reset();
    Kernel::FS::page_cache_reset();
}

Kernel::FS::Inode* make_test_inode(uint64_t ino_num, uint32_t mode, uint64_t sb_flags = 0ULL) {
    Kernel::FS::Superblock* const sb = Kernel::FS::vfs_alloc_superblock();
    REQUIRE(sb != nullptr);
    sb->set_fs_type("mock-vma");
    sb->set_flags(sb_flags);

    Kernel::FS::Inode* const inode = Kernel::FS::vfs_alloc_inode(sb);
    REQUIRE(inode != nullptr);
    inode->set_ino(ino_num);
    inode->set_mode(mode);
    return inode;
}

} // namespace

TEST_CASE("AddressSpace VMA lookup, split, unmap, protect, clone, and Inode release", "[vma][mm]") {
    init_vma_test_env();

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    Kernel::MM::AddressSpace as = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    Kernel::FS::Inode* const inode = make_test_inode(42ULL, Kernel::FS::kModeReg | 0644U);
    REQUIRE(inode->get_refcount() == 1U);

    constexpr uintptr_t BASE = 0x20000000ULL;
    constexpr uintptr_t MID = 0x20002000ULL;
    constexpr uintptr_t END = 0x20004000ULL;

    REQUIRE(as.add_vma(BASE, END,
                       HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write,
                       Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE, Kernel::UAPI::MAP_SHARED,
                       inode, 0x1000ULL));
    CHECK(inode->get_refcount() == 2U);

    // Overlapping and invalid VMA insertions must fail without altering vma_count
    CHECK_FALSE(as.add_vma(BASE + 0x1000ULL, BASE + 0x3000ULL,
                           HAL::PageFlags::User | HAL::PageFlags::Read, Kernel::UAPI::PROT_READ,
                           Kernel::UAPI::MAP_PRIVATE, nullptr, 0ULL));
    constexpr uintptr_t INV_START = END;
    constexpr uintptr_t INV_END = BASE;
    CHECK_FALSE(as.add_vma(INV_START, INV_END, HAL::PageFlags::User | HAL::PageFlags::Read,
                           Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE, nullptr, 0ULL));
    CHECK(as.vma_count() == 1U);

    const Kernel::MM::Vma* const found = as.find_vma(BASE + 0x500U);
    REQUIRE(found != nullptr);
    CHECK(found->start_vaddr == BASE);
    CHECK(found->end_vaddr == END);
    CHECK(found->file_offset == 0x1000ULL);
    CHECK(found->backing_obj == inode);
    CHECK(as.find_vma(END) == nullptr);

    // Split middle [0x20002000, 0x20003000) to Read-Only
    REQUIRE(as.protect_vma_range(MID, MID + 0x1000ULL, HAL::PageFlags::User | HAL::PageFlags::Read,
                                 Kernel::UAPI::PROT_READ));
    REQUIRE(as.vma_count() == 3U);

    const Kernel::MM::Vma* const head_vma = as.vma_at(0U);
    const Kernel::MM::Vma* const mid_vma = as.vma_at(1U);
    const Kernel::MM::Vma* const tail_vma = as.vma_at(2U);
    REQUIRE(head_vma != nullptr);
    REQUIRE(mid_vma != nullptr);
    REQUIRE(tail_vma != nullptr);

    CHECK(head_vma->file_offset == 0x1000ULL);
    CHECK(mid_vma->file_offset == 0x3000ULL);
    CHECK(mid_vma->prot == Kernel::UAPI::PROT_READ);
    CHECK(tail_vma->file_offset == 0x4000ULL);
    CHECK(tail_vma->prot == (Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE));
    CHECK(inode->get_refcount() == 4U);

    // Clone AddressSpace and verify independent VMAs + retained Inode refs
    auto cloned_res = as.clone();
    REQUIRE(cloned_res.is_ok());
    Kernel::MM::AddressSpace cloned = static_cast<Kernel::MM::AddressSpace&&>(cloned_res.value());
    CHECK(cloned.vma_count() == 3U);
    CHECK(inode->get_refcount() == 7U);

    // Mutating cloned VMAs must not remove or alter parent VMA metadata
    REQUIRE(cloned.unmap_vma_range(MID, MID + 0x1000ULL));
    CHECK(cloned.vma_count() == 2U);
    CHECK(as.vma_count() == 3U);
    CHECK(as.find_vma(MID + 0x500ULL) != nullptr);
    CHECK(inode->get_refcount() == 6U);

    // Unmap [0x20002000, 0x20004000) in original AddressSpace
    REQUIRE(as.unmap_vma_range(MID, END));
    CHECK(as.vma_count() == 1U);
    CHECK(inode->get_refcount() == 4U);

    as.destroy();
    CHECK(inode->get_refcount() == 3U);

    cloned.destroy();
    CHECK(inode->get_refcount() == 1U);
    Kernel::FS::vfs_reset();
}

TEST_CASE("sys_mmap, sys_munmap, and sys_mprotect support file-backed and anonymous VMAs lazily",
          "[vma][syscall]") {
    init_vma_test_env();

    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3F000000ULL);

    Kernel::Process::Process* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    Kernel::FS::Inode* const ro_inode =
        make_test_inode(77ULL, Kernel::FS::kModeReg | 0444U, Kernel::FS::kSbReadOnly);
    Kernel::FS::File* const ro_file = Kernel::FS::vfs_alloc_file();
    REQUIRE(ro_file != nullptr);
    ro_file->set_inode(ro_inode);
    ro_file->set_flags(Kernel::FS::kOpenReadOnly);
    REQUIRE(proc->fds().install(3U, ro_file, 0U));

    // Reject missing/conflicting MAP_SHARED/MAP_PRIVATE
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ,
                                     Kernel::UAPI::MAP_ANONYMOUS, static_cast<uint64_t>(-1),
                                     0ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ,
                                     Kernel::UAPI::MAP_ANONYMOUS | Kernel::UAPI::MAP_SHARED |
                                         Kernel::UAPI::MAP_PRIVATE,
                                     static_cast<uint64_t>(-1), 0ULL) == Kernel::UAPI::ERR_EINVAL);

    // Reject unaligned offset or PROT_WRITE + MAP_SHARED on read-only fd/sb
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     3ULL, 512ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_WRITE, Kernel::UAPI::MAP_SHARED,
                                     3ULL, 0ULL) == Kernel::UAPI::ERR_EACCES);

    // Valid file-backed MAP_PRIVATE mapping at page-aligned offset 4096 (8192 bytes)
    const int64_t mapped_ret = Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ,
                                                          Kernel::UAPI::MAP_PRIVATE, 3ULL, 4096ULL);
    REQUIRE(mapped_ret > 0);
    const auto mapped_addr = static_cast<uintptr_t>(mapped_ret);

    const Kernel::MM::Vma* const vma = proc->address_space().find_vma(mapped_addr);
    REQUIRE(vma != nullptr);
    CHECK(vma->backing_obj == ro_inode);
    CHECK(vma->file_offset == 4096ULL);

    // No L3 PTE mapped eagerly for un-faulted VMA
    uintptr_t dummy_paddr = 0U;
    HAL::PageFlags dummy_flags = HAL::PageFlags::None;
    CHECK_FALSE(proc->address_space().query_user_page(mapped_addr, dummy_paddr, dummy_flags));

    // Reprotect second half and unmap second half
    CHECK(Kernel::Syscalls::sys_mprotect(mapped_addr + 4096U, 4096U,
                                         Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_EXEC) == 0);
    CHECK(Kernel::Syscalls::sys_munmap(mapped_addr + 4096U, 4096U) == 0);
    CHECK(proc->address_space().find_vma(mapped_addr + 4096U) == nullptr);
    CHECK(proc->address_space().find_vma(mapped_addr) != nullptr);

    // Close FD while VMA still holds a reference to ro_inode
    proc->fds().close(3U);
    CHECK(ro_inode->get_refcount() >= 1U);

    // Destroy process and verify VMA releases its inode reference back to 0
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    CHECK(ro_inode->get_refcount() == 0U);
    Kernel::FS::vfs_reset();
}

TEST_CASE("sys_mmap edge cases: closing fd, MAP_FIXED overwrite, overflow, and lazy mapping",
          "[vma][syscall][edge]") {
    init_vma_test_env();

    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3F000000ULL);

    Kernel::Process::Process* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    Kernel::FS::Inode* const inode_a = make_test_inode(101ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    Kernel::FS::Inode* const inode_b = make_test_inode(102ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    REQUIRE(inode_a->get_refcount() == 1U);
    REQUIRE(inode_b->get_refcount() == 1U);

    Kernel::FS::File* const file_a = Kernel::FS::vfs_alloc_file();
    Kernel::FS::File* const file_b = Kernel::FS::vfs_alloc_file();
    REQUIRE(file_a != nullptr);
    REQUIRE(file_b != nullptr);
    file_a->set_inode(inode_a);
    file_a->set_flags(Kernel::FS::kOpenReadWrite);
    file_b->set_inode(inode_b);
    file_b->set_flags(Kernel::FS::kOpenReadWrite);
    REQUIRE(proc->fds().install(3U, file_a, 0U));
    REQUIRE(proc->fds().install(4U, file_b, 0U));

    // Invalid / closed FDs and invalid flags/offsets
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     99ULL, 0ULL) == Kernel::UAPI::ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     static_cast<uint64_t>(INT32_MAX) + 1ULL,
                                     0ULL) == Kernel::UAPI::ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     3ULL, UINT64_MAX - 2048ULL) == Kernel::UAPI::ERR_EINVAL);

    const size_t free_before_mmap = Kernel::MM::pfa_free_pages_count();

    // Map two pages from file_a at page-aligned offset 4096, then close fd 3
    const int64_t map_a_ret =
        Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                   Kernel::UAPI::MAP_SHARED, 3ULL, 4096ULL);
    REQUIRE(map_a_ret > 0);
    const auto addr_a = static_cast<uintptr_t>(map_a_ret);

    // Lazy mapping: VMA_TABLE_PAGES PFA frames are used for the VMA table; no L3 PTEs are mapped
    // yet
    const size_t free_with_vma_table = Kernel::MM::pfa_free_pages_count();
    CHECK(free_with_vma_table == free_before_mmap - Kernel::MM::AddressSpace::VMA_TABLE_PAGES);
    uintptr_t dummy_paddr = 0U;
    HAL::PageFlags dummy_flags = HAL::PageFlags::None;
    CHECK_FALSE(proc->address_space().query_user_page(addr_a, dummy_paddr, dummy_flags));
    CHECK_FALSE(proc->address_space().query_user_page(addr_a + 4096U, dummy_paddr, dummy_flags));
    CHECK(inode_a->get_refcount() == 2U);

    // Closing fd 3 keeps inode_a alive via the VMA
    proc->fds().close(3U);
    CHECK(inode_a->get_refcount() == 1U);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     3ULL, 0ULL) == Kernel::UAPI::ERR_EBADF);

    // MAP_FIXED overwrite of [addr_a, addr_a + 4096) with file_b trims front of file_a VMA
    const int64_t fixed_ret = Kernel::Syscalls::sys_mmap(
        addr_a, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_FIXED,
        4ULL, 8192ULL);
    REQUIRE(fixed_ret == static_cast<int64_t>(addr_a));
    CHECK(inode_a->get_refcount() == 1U);
    CHECK(inode_b->get_refcount() == 2U);

    const Kernel::MM::Vma* const first_vma = proc->address_space().find_vma(addr_a);
    const Kernel::MM::Vma* const second_vma = proc->address_space().find_vma(addr_a + 4096U);
    REQUIRE(first_vma != nullptr);
    REQUIRE(second_vma != nullptr);
    CHECK(first_vma->backing_obj == inode_b);
    CHECK(first_vma->file_offset == 8192ULL);
    CHECK(second_vma->backing_obj == inode_a);
    CHECK(second_vma->file_offset == 8192ULL);

    proc->fds().close(4U);
    CHECK(inode_b->get_refcount() == 1U);

    // Unmap both ranges; inode_a and inode_b drop to 0 while the VMA table page stays until
    // destroy()
    CHECK(Kernel::Syscalls::sys_munmap(addr_a, 8192U) == 0);
    CHECK(inode_a->get_refcount() == 0U);
    CHECK(inode_b->get_refcount() == 0U);
    CHECK(Kernel::MM::pfa_free_pages_count() == free_with_vma_table);

    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    CHECK(Kernel::MM::pfa_free_pages_count() >= free_before_mmap);
    Kernel::FS::vfs_reset();
}

TEST_CASE("sys_mmap all three edge cases: close after mmap, MAP_FIXED overwrite, and overflow",
          "[vma][syscall][edge]") {
    init_vma_test_env();

    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3F000000ULL);

    Kernel::Process::Process* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    Kernel::FS::Inode* const inode_a = make_test_inode(201ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    Kernel::FS::Inode* const inode_b = make_test_inode(202ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    REQUIRE(inode_a->get_refcount() == 1U);
    REQUIRE(inode_b->get_refcount() == 1U);

    Kernel::FS::File* const file_a = Kernel::FS::vfs_alloc_file();
    Kernel::FS::File* const file_b = Kernel::FS::vfs_alloc_file();
    REQUIRE(file_a != nullptr);
    REQUIRE(file_b != nullptr);
    file_a->set_inode(inode_a);
    file_a->set_flags(Kernel::FS::kOpenReadWrite);
    file_b->set_inode(inode_b);
    file_b->set_flags(Kernel::FS::kOpenReadWrite);
    REQUIRE(proc->fds().install(3U, file_a, 0U));
    REQUIRE(proc->fds().install(4U, file_b, 0U));

    // Edge case 1: Large offset + length uint64_t overflow must be rejected with ERR_EINVAL
    CHECK(Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     3ULL, UINT64_MAX - 4096ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     3ULL, UINT64_MAX - 4095ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(inode_a->get_refcount() == 1U);

    // Map two pages from file_a at page-aligned offset 4096
    const int64_t map_a_ret =
        Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                   Kernel::UAPI::MAP_SHARED, 3ULL, 4096ULL);
    REQUIRE(map_a_ret > 0);
    const auto addr_a = static_cast<uintptr_t>(map_a_ret);
    CHECK(inode_a->get_refcount() == 2U);

    // Edge case 2: Closing raw_fd after mmap keeps backing Inode alive until VMA is unmapped
    proc->fds().close(3U);
    CHECK(inode_a->get_refcount() == 1U);
    CHECK(proc->address_space().find_vma(addr_a) != nullptr);
    CHECK(proc->address_space().find_vma(addr_a + 4096U) != nullptr);

    // Edge case 3: MAP_FIXED overwrite releases replaced Inode refs cleanly without leaks
    const int64_t fixed_full_ret = Kernel::Syscalls::sys_mmap(
        addr_a, 8192U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_FIXED,
        4ULL, 8192ULL);
    REQUIRE(fixed_full_ret == static_cast<int64_t>(addr_a));
    CHECK(inode_a->get_refcount() == 0U);
    CHECK(inode_b->get_refcount() == 2U);

    const Kernel::MM::Vma* const replaced_vma = proc->address_space().find_vma(addr_a);
    REQUIRE(replaced_vma != nullptr);
    CHECK(replaced_vma->start_vaddr == addr_a);
    CHECK(replaced_vma->end_vaddr == addr_a + 8192U);
    CHECK(replaced_vma->backing_obj == inode_b);
    CHECK(replaced_vma->file_offset == 8192ULL);

    proc->fds().close(4U);
    CHECK(inode_b->get_refcount() == 1U);

    CHECK(Kernel::Syscalls::sys_munmap(addr_a, 8192U) == 0);
    CHECK(inode_b->get_refcount() == 0U);

    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    Kernel::FS::vfs_reset();
}

TEST_CASE("sys_mmap, sys_munmap, and sys_mprotect lifecycle, permissions, and file_offset splits",
          "[vma][syscall][lifecycle]") {
    init_vma_test_env();

    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3F000000ULL);

    Kernel::Process::Process* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    // Anonymous mmap validation and lazy VMA creation
    CHECK(Kernel::Syscalls::sys_mmap(0U, 0U, Kernel::UAPI::PROT_READ,
                                     Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1), 0ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ | 0x8ULL,
                                     Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1), 0ULL) == Kernel::UAPI::ERR_EINVAL);
    // Linux ignores fd when MAP_ANONYMOUS is set (e.g. Chromium GWP-ASan passes fd=0).
    const int64_t anon_fd0_ret = Kernel::Syscalls::sys_mmap(
        0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS,
        0ULL, 0ULL);
    REQUIRE(anon_fd0_ret > 0);
    CHECK(Kernel::Syscalls::sys_munmap(static_cast<uintptr_t>(anon_fd0_ret), 4096U) == 0);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ,
                                     Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1),
                                     4096ULL) == Kernel::UAPI::ERR_EINVAL);

    const int64_t anon_ret = Kernel::Syscalls::sys_mmap(
        0U, 8192U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
        Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS, static_cast<uint64_t>(-1), 0ULL);
    REQUIRE(anon_ret > 0);
    const auto anon_addr = static_cast<uintptr_t>(anon_ret);

    const Kernel::MM::Vma* const anon_vma = proc->address_space().find_vma(anon_addr);
    REQUIRE(anon_vma != nullptr);
    CHECK(anon_vma->is_anonymous());
    CHECK(anon_vma->backing_obj == nullptr);
    CHECK(anon_vma->file_offset == 0ULL);

    uintptr_t dummy_paddr = 0U;
    HAL::PageFlags dummy_flags = HAL::PageFlags::None;
    CHECK_FALSE(proc->address_space().query_user_page(anon_addr, dummy_paddr, dummy_flags));
    CHECK(Kernel::Syscalls::sys_munmap(anon_addr, 8192U) == 0);
    CHECK(proc->address_space().find_vma(anon_addr) == nullptr);

    // File-backed permission checks: RO superblock with MAP_SHARED + PROT_WRITE, and WO fd
    Kernel::FS::Inode* const ro_sb_inode =
        make_test_inode(301ULL, Kernel::FS::kModeReg | 0644U, Kernel::FS::kSbReadOnly);
    Kernel::FS::Inode* const rw_inode = make_test_inode(302ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    REQUIRE(ro_sb_inode->get_refcount() == 1U);
    REQUIRE(rw_inode->get_refcount() == 1U);

    Kernel::FS::File* const ro_sb_file = Kernel::FS::vfs_alloc_file();
    Kernel::FS::File* const wo_file = Kernel::FS::vfs_alloc_file();
    Kernel::FS::File* const rw_file = Kernel::FS::vfs_alloc_file();
    REQUIRE(ro_sb_file != nullptr);
    REQUIRE(wo_file != nullptr);
    REQUIRE(rw_file != nullptr);

    ro_sb_file->set_inode(ro_sb_inode);
    ro_sb_file->set_flags(Kernel::FS::kOpenReadWrite);
    wo_file->set_inode(rw_inode);
    wo_file->set_flags(Kernel::FS::kOpenWriteOnly);
    rw_file->set_inode(rw_inode);
    rw_file->set_flags(Kernel::FS::kOpenReadWrite);

    REQUIRE(proc->fds().install(3U, ro_sb_file, 0U));
    REQUIRE(proc->fds().install(4U, wo_file, 0U));
    REQUIRE(proc->fds().install(5U, rw_file, 0U));

    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                     Kernel::UAPI::MAP_SHARED, 3ULL,
                                     0ULL) == Kernel::UAPI::ERR_EROFS);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE,
                                     4ULL, 0ULL) == Kernel::UAPI::ERR_EACCES);

    // Map 3 pages (12288 bytes) starting at file_offset = 0x2000 (8192)
    const int64_t map_ret =
        Kernel::Syscalls::sys_mmap(0U, 12288U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                   Kernel::UAPI::MAP_PRIVATE, 5ULL, 0x2000ULL);
    REQUIRE(map_ret > 0);
    const auto base_addr = static_cast<uintptr_t>(map_ret);
    CHECK(rw_inode->get_refcount() == 2U);

    // Close FD 5; VMA still retains rw_inode
    proc->fds().close(5U);
    CHECK(rw_inode->get_refcount() == 1U);

    // mprotect middle page [base_addr + 4096, base_addr + 8192) to PROT_READ -> 3 VMAs
    CHECK(Kernel::Syscalls::sys_mprotect(base_addr + 4096U, 4096U, Kernel::UAPI::PROT_READ) == 0);
    REQUIRE(proc->address_space().vma_count() == 3U);

    const Kernel::MM::Vma* const vma0 = proc->address_space().vma_at(0U);
    const Kernel::MM::Vma* const vma1 = proc->address_space().vma_at(1U);
    const Kernel::MM::Vma* const vma2 = proc->address_space().vma_at(2U);
    REQUIRE(vma0 != nullptr);
    REQUIRE(vma1 != nullptr);
    REQUIRE(vma2 != nullptr);

    CHECK(vma0->start_vaddr == base_addr);
    CHECK(vma0->end_vaddr == base_addr + 4096U);
    CHECK(vma0->file_offset == 0x2000ULL);
    CHECK(vma0->prot == (Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE));

    CHECK(vma1->start_vaddr == base_addr + 4096U);
    CHECK(vma1->end_vaddr == base_addr + 8192U);
    CHECK(vma1->file_offset == 0x3000ULL);
    CHECK(vma1->prot == Kernel::UAPI::PROT_READ);

    CHECK(vma2->start_vaddr == base_addr + 8192U);
    CHECK(vma2->end_vaddr == base_addr + 12288U);
    CHECK(vma2->file_offset == 0x4000ULL);
    CHECK(vma2->prot == (Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE));
    CHECK(rw_inode->get_refcount() == 3U);

    // munmap middle page [base_addr + 4096, base_addr + 8192) -> removes middle VMA and drops ref
    CHECK(Kernel::Syscalls::sys_munmap(base_addr + 4096U, 4096U) == 0);
    REQUIRE(proc->address_space().vma_count() == 2U);
    CHECK(proc->address_space().find_vma(base_addr + 4096U) == nullptr);
    CHECK(rw_inode->get_refcount() == 2U);

    // Close remaining helper FDs; ro_sb_file drops ro_sb_inode to 0, wo_file drops rw_inode by 1
    proc->fds().close(3U);
    proc->fds().close(4U);
    CHECK(ro_sb_inode->get_refcount() == 0U);
    CHECK(rw_inode->get_refcount() == 1U);

    // Destroy AddressSpace/Process before vfs_reset(); remaining split VMAs drop rw_inode to 0
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    CHECK(ro_sb_inode->get_refcount() == 0U);
    CHECK(rw_inode->get_refcount() == 0U);
    Kernel::FS::vfs_reset();
}

TEST_CASE("sys_mmap/mprotect/munmap multi-VMA spans, open vs alloc file refs, and teardown order",
          "[vma][syscall][edge]") {
    init_vma_test_env();

    Kernel::FS::Superblock* const root_sb = Kernel::FS::vfs_alloc_superblock();
    REQUIRE(root_sb != nullptr);
    root_sb->set_fs_type("mock-vma-root");

    Kernel::FS::Inode* const root_ino = Kernel::FS::vfs_alloc_inode(root_sb);
    REQUIRE(root_ino != nullptr);
    root_ino->set_ino(1ULL);
    root_ino->set_mode(Kernel::FS::kModeDir | 0755U);
    root_ino->set_nlink(2U);

    Kernel::FS::Dentry* const root_dentry = Kernel::FS::vfs_alloc_dentry(root_sb, nullptr, "/");
    REQUIRE(root_dentry != nullptr);
    root_dentry->bind_inode(root_ino);
    root_sb->set_root(root_dentry);
    REQUIRE(Kernel::FS::vfs_mount_root(root_sb) == Kernel::FS::kOk);

    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3F000000ULL);

    Kernel::Process::Process* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    // 1) Compare vfs_open() (retains inode) vs. vfs_alloc_file() + set_inode() (does not retain)
    Kernel::FS::Inode* const opened_inode =
        make_test_inode(401ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    Kernel::FS::Inode* const span_inode =
        make_test_inode(402ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    REQUIRE(opened_inode != nullptr);
    REQUIRE(span_inode != nullptr);
    REQUIRE(opened_inode->get_refcount() == 1U);
    REQUIRE(span_inode->get_refcount() == 1U);

    Kernel::FS::Dentry* const mounted_root = Kernel::FS::vfs_root_dentry();
    REQUIRE(mounted_root != nullptr);
    Kernel::FS::Dentry* const opened_dentry =
        Kernel::FS::vfs_alloc_dentry(opened_inode->get_sb(), mounted_root, "opened_edge.bin");
    REQUIRE(opened_dentry != nullptr);
    opened_inode->retain();
    opened_dentry->bind_inode(opened_inode);
    mounted_root->attach_child(opened_dentry);
    REQUIRE(opened_inode->get_refcount() == 2U);

    Kernel::FS::File* vfs_opened_file = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/opened_edge.bin", Kernel::FS::kOpenReadWrite, 0644U,
                                 &vfs_opened_file) == Kernel::FS::kOk);
    REQUIRE(vfs_opened_file != nullptr);
    CHECK(opened_inode->get_refcount() == 3U);

    Kernel::FS::File* const raw_alloc_file = Kernel::FS::vfs_alloc_file();
    REQUIRE(raw_alloc_file != nullptr);
    raw_alloc_file->set_inode(span_inode);
    raw_alloc_file->set_flags(Kernel::FS::kOpenReadWrite);
    CHECK(span_inode->get_refcount() == 1U);

    REQUIRE(proc->fds().install(3U, vfs_opened_file, 0U));
    REQUIRE(proc->fds().install(4U, raw_alloc_file, 0U));

    // Closing vfs_open() file drops one inode ref; VMA retains one ref when mapped
    const int64_t map_opened_ret = Kernel::Syscalls::sys_mmap(
        0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_PRIVATE, 3ULL, 0ULL);
    REQUIRE(map_opened_ret > 0);
    const auto opened_map_addr = static_cast<uintptr_t>(map_opened_ret);
    CHECK(opened_inode->get_refcount() == 4U);

    proc->fds().close(3U);
    CHECK(opened_inode->get_refcount() == 3U);

    CHECK(Kernel::Syscalls::sys_munmap(opened_map_addr, 4096U) == 0);
    CHECK(opened_inode->get_refcount() == 2U);

    // 2) Create 3 contiguous file-backed VMAs on span_inode (total 12 KiB = 3 pages)
    //    VMA A: [base, base + 4096), offset 0x1000
    //    VMA B: [base + 4096, base + 8192), offset 0x2000
    //    VMA C: [base + 8192, base + 12288), offset 0x3000
    const int64_t map_a =
        Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                   Kernel::UAPI::MAP_PRIVATE, 4ULL, 0x1000ULL);
    REQUIRE(map_a > 0);
    const auto base = static_cast<uintptr_t>(map_a);

    const int64_t map_b = Kernel::Syscalls::sys_mmap(base + 4096U, 4096U, Kernel::UAPI::PROT_READ,
                                                     Kernel::UAPI::MAP_PRIVATE, 4ULL, 0x2000ULL);
    REQUIRE(map_b == static_cast<int64_t>(base + 4096U));

    const int64_t map_c = Kernel::Syscalls::sys_mmap(base + 8192U, 4096U, Kernel::UAPI::PROT_READ,
                                                     Kernel::UAPI::MAP_PRIVATE, 4ULL, 0x3000ULL);
    REQUIRE(map_c == static_cast<int64_t>(base + 8192U));
    CHECK(span_inode->get_refcount() == 4U);

    // Close FD 4; 3 VMA references remain on span_inode
    proc->fds().close(4U);
    CHECK(span_inode->get_refcount() == 3U);

    // mprotect spanning 3 VMAs updates protections while preserving file_offset values
    CHECK(Kernel::Syscalls::sys_mprotect(base, 8192U,
                                         Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_EXEC) == 0);
    CHECK(proc->address_space().vma_at(0U)->prot ==
          (Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_EXEC));
    CHECK(proc->address_space().vma_at(1U)->prot ==
          (Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_EXEC));
    CHECK(proc->address_space().vma_at(0U)->file_offset == 0x1000ULL);
    CHECK(proc->address_space().vma_at(1U)->file_offset == 0x2000ULL);
    CHECK(proc->address_space().vma_at(2U)->file_offset == 0x3000ULL);

    // munmap middle VMA [base + 4096, base + 8192); lower and upper VMAs remain with exact offsets
    CHECK(Kernel::Syscalls::sys_munmap(base + 4096U, 4096U) == 0);
    REQUIRE(proc->address_space().vma_count() == 2U);
    CHECK(proc->address_space().find_vma(base + 4096U) == nullptr);
    CHECK(proc->address_space().vma_at(0U)->start_vaddr == base);
    CHECK(proc->address_space().vma_at(0U)->file_offset == 0x1000ULL);
    CHECK(proc->address_space().vma_at(1U)->start_vaddr == base + 8192U);
    CHECK(proc->address_space().vma_at(1U)->file_offset == 0x3000ULL);
    CHECK(span_inode->get_refcount() == 2U);

    // 3) Destroy Process/AddressSpace before vfs_reset() so VMA Inode refs release cleanly
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    CHECK(span_inode->get_refcount() == 0U);
    Kernel::FS::vfs_reset();
}

TEST_CASE("File-backed VMA page cache faulting, MAP_PRIVATE CoW isolation, and shared read-only",
          "[vma][page_cache][cow]") {
    init_vma_test_env();

    FileBackedBacking backing{};
    for (size_t idx = 0U; idx < 4096U; ++idx) {
        backing.bytes[idx] = 0x11U;
    }
    for (size_t idx = 4096U; idx < 8192U; ++idx) {
        backing.bytes[idx] = static_cast<uint8_t>(0xA0U + (idx & 0xFU));
    }

    Kernel::FS::Inode* const inode = make_test_inode(505ULL, Kernel::FS::kModeReg | 0644U, 0ULL);
    inode->set_size(8192ULL);
    inode->set_f_ops(&kFileBackedOps);
    inode->set_fs_private(&backing);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    Kernel::MM::AddressSpace as = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t PRIV_RW_BASE = 0x22000000ULL;
    constexpr uintptr_t RO_SHARED_BASE = 0x23000000ULL;

    // Writable MAP_PRIVATE VMA starting at file_offset = 4096 (page 1 of backing)
    REQUIRE(as.add_vma(PRIV_RW_BASE, PRIV_RW_BASE + 4096U,
                       HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write,
                       Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                       Kernel::UAPI::MAP_PRIVATE, inode, 4096ULL));

    // Read-only MAP_PRIVATE VMA starting at file_offset = 4096 (clean shared library page)
    REQUIRE(as.add_vma(RO_SHARED_BASE, RO_SHARED_BASE + 4096U,
                       HAL::PageFlags::User | HAL::PageFlags::Read, Kernel::UAPI::PROT_READ,
                       Kernel::UAPI::MAP_PRIVATE, inode, 4096ULL));

    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as);

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    // 1) Read from PRIV_RW_BASE + 3 resolves file_offset 4099 via PageCache
    uint8_t read_byte = 0U;
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &read_byte, PRIV_RW_BASE + 3U, 1U) ==
            0);
    CHECK(read_byte == backing.bytes[4099U]);

    uintptr_t cached_paddr = 0U;
    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    REQUIRE(proc->address_space().query_user_page(PRIV_RW_BASE, cached_paddr, mapped_flags));
    const uintptr_t cached_frame = cached_paddr & ~(HostTest::SIM_PAGE_SIZE - 1U);
    CHECK(Kernel::FS::PageCache::instance().entry_count_for_inode(inode) == 1U);

    // 2) Read from RO_SHARED_BASE shares the exact same cached frame without CoW
    uint8_t ro_byte = 0U;
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &ro_byte, RO_SHARED_BASE + 3U, 1U) ==
            0);
    CHECK(ro_byte == backing.bytes[4099U]);

    uintptr_t ro_paddr = 0U;
    HAL::PageFlags ro_flags = HAL::PageFlags::None;
    REQUIRE(proc->address_space().query_user_page(RO_SHARED_BASE, ro_paddr, ro_flags));
    CHECK((ro_paddr & ~(HostTest::SIM_PAGE_SIZE - 1U)) == cached_frame);
    CHECK_FALSE(HAL::has_flag(ro_flags, HAL::PageFlags::Write));

    // Writing to RO_SHARED_BASE must fail with -EFAULT (-14)
    const uint8_t patch = 0xEEU;
    CHECK(Kernel::MM::copy_to_user(proc->address_space(), RO_SHARED_BASE, &patch, 1U) == -14);

    // 3) Writing to PRIV_RW_BASE triggers CoW into a private frame while preserving PageCache
    const uint8_t new_val = 0x77U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), PRIV_RW_BASE + 3U, &new_val, 1U) == 0);

    uintptr_t cow_paddr = 0U;
    HAL::PageFlags cow_flags = HAL::PageFlags::None;
    REQUIRE(proc->address_space().query_user_page(PRIV_RW_BASE, cow_paddr, cow_flags));
    CHECK((cow_paddr & ~(HostTest::SIM_PAGE_SIZE - 1U)) != cached_frame);
    CHECK(HAL::has_flag(cow_flags, HAL::PageFlags::Write));

    // Page cache frame and RO_SHARED_BASE remain untouched at 0xA3U
    const auto* const cache_kva =
        reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(cached_frame));
    CHECK(cache_kva[3U] == backing.bytes[4099U]);
    CHECK(backing.bytes[4099U] == 0xA3U);

    uint8_t verify_priv = 0U;
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &verify_priv, PRIV_RW_BASE + 3U,
                                       1U) == 0);
    CHECK(verify_priv == 0x77U);

    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    Kernel::FS::page_cache_reset();
    Kernel::FS::vfs_reset();
}

TEST_CASE("AddressSpace VMA split, extend, move_pages, discard_anon_range, and guards",
          "[vma][mm]") {
    init_vma_test_env();

    // Null / invalid AddressSpace and out-of-range VA guards
    Kernel::MM::AddressSpace empty_as;
    HAL::PageFlags tmp_flags = HAL::PageFlags::None;
    uint64_t tmp_pte = 0ULL;
    CHECK_FALSE(empty_as.query_pte_flags(0x10000U, tmp_pte));
    CHECK_FALSE(empty_as.query_demand_zero_page(0x10000U, tmp_flags));
    CHECK_FALSE(empty_as.is_cow_page(0x10000U));
    CHECK_FALSE(empty_as.remap_user_page(0x10000U, 0x40000000ULL, HAL::PageFlags::User));
    CHECK_FALSE(empty_as.map_demand_zero(0x10000U, HAL::PageFlags::User));
    CHECK_FALSE(empty_as.is_range_mapped(0x10000U, 0x20000U, HostTest::SIM_PAGE_SIZE));
    CHECK_FALSE(empty_as.is_range_free(0x10000U, 0x20000U, HostTest::SIM_PAGE_SIZE));
    empty_as.discard_anon_range(0x10000U, 0x20000U, HostTest::SIM_PAGE_SIZE);
    CHECK_FALSE(empty_as.extend_vma(0x10000U, 0x20000U, 0x30000U));
    CHECK_FALSE(
        empty_as.move_pages(0x10000U, 0x30000U, HostTest::SIM_PAGE_SIZE, HostTest::SIM_PAGE_SIZE));

    uint8_t byte_buf = 0U;
    CHECK(Kernel::MM::copy_from_user(empty_as, &byte_buf, Kernel::MM::user_addr_space_limit(), 1U) <
          0);
    CHECK(Kernel::MM::copy_from_user(empty_as, &byte_buf, 0x10000U, 0U) == 0);
    CHECK(Kernel::MM::copy_from_user(empty_as, nullptr, 0x10000U, 1U) < 0);

    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    auto as = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    const HAL::PageFlags rw_user =
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write;
    // Add 3-page anonymous VMA and split it in the middle via unmap_vma_range
    REQUIRE(as.add_vma(0x200000U, 0x203000U, rw_user, 3U, Kernel::UAPI::MAP_PRIVATE));
    REQUIRE(as.unmap_vma_range(0x201000U, 0x202000U));
    CHECK(as.find_vma(0x200000U) != nullptr);
    CHECK(as.find_vma(0x201000U) == nullptr);
    CHECK(as.find_vma(0x202000U) != nullptr);

    // extend_vma: reject shrink, collision with [0x202000, 0x203000), missing VMA; accept valid
    CHECK_FALSE(as.extend_vma(0x200000U, 0x201000U, 0x200800U));
    CHECK_FALSE(as.extend_vma(0x200000U, 0x201000U, 0x203000U));
    CHECK_FALSE(as.extend_vma(0x999000U, 0x99A000U, 0x99B000U));
    CHECK(as.extend_vma(0x202000U, 0x203000U, 0x204000U));

    // is_range_mapped / is_range_free / discard_anon_range / move_pages
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(as.map_user_page(0x200000U, frame, rw_user));
    REQUIRE(as.map_demand_zero(0x201000U, rw_user));
    CHECK(as.is_range_mapped(0x200000U, 0x203000U, HostTest::SIM_PAGE_SIZE));
    CHECK_FALSE(as.is_range_mapped(0x200000U, 0x205000U, HostTest::SIM_PAGE_SIZE));

    // discard_anon_range replaces mapped frame at 0x200000 with demand-zero
    as.discard_anon_range(0x200000U, 0x201000U, HostTest::SIM_PAGE_SIZE);
    CHECK(as.query_demand_zero_page(0x200000U, tmp_flags));

    // move_pages for demand-zero page (0x200000 -> 0x210000) and mapped page (0x202000 -> 0x212000)
    const uintptr_t frame2 = Kernel::MM::alloc_frame();
    REQUIRE(frame2 != 0U);
    REQUIRE(as.map_user_page(0x202000U, frame2, rw_user));
    CHECK(as.move_pages(0x200000U, 0x210000U, HostTest::SIM_PAGE_SIZE, HostTest::SIM_PAGE_SIZE));
    CHECK(as.query_demand_zero_page(0x210000U, tmp_flags));
    CHECK(as.move_pages(0x202000U, 0x212000U, HostTest::SIM_PAGE_SIZE, HostTest::SIM_PAGE_SIZE));
    uintptr_t moved_paddr = 0U;
    CHECK(as.query_user_page(0x212000U, moved_paddr, tmp_flags));

    as.destroy();
}

TEST_CASE("MemorySyscalls brk, mmap, munmap, mprotect edge cases and null-current guards",
          "[vma][syscalls][mm]") {
    init_vma_test_env();

    // Null current process guards
    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(nullptr);
    CHECK(Kernel::Syscalls::sys_brk(0x400000U) == 0);
    CHECK(
        Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::Syscalls::PROT_READ,
                                   Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS,
                                   static_cast<uint64_t>(-1), 0U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_munmap(0x40000000U, 4096U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mprotect(0x40000000U, 4096U, Kernel::Syscalls::PROT_READ) ==
          Kernel::Syscalls::ERR_EINVAL);

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    // sys_brk growth, ceiling, and shrink
    proc->set_brk_start(0x400000U);
    proc->set_brk_current(0x400000U);
    proc->set_mmap_next_vaddr(0x40000000U);
    CHECK(Kernel::Syscalls::sys_brk(0U) == 0x400000);
    CHECK(Kernel::Syscalls::sys_brk(0x300000U) == 0x400000);
    CHECK(Kernel::Syscalls::sys_brk(0x50000000U) == 0x400000); // > brk_ceiling
    CHECK(Kernel::Syscalls::sys_brk(0x403000U) == 0x403000);
    CHECK(Kernel::Syscalls::sys_brk(0x401000U) == 0x401000); // shrink unmaps pages

    // sys_mmap validation & error paths
    CHECK(
        Kernel::Syscalls::sys_mmap(0U, 0U, Kernel::Syscalls::PROT_READ,
                                   Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS,
                                   static_cast<uint64_t>(-1), 0U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(
              0U, 4096U, 0x99U, Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS,
              static_cast<uint64_t>(-1), 0U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::Syscalls::PROT_READ,
                                     Kernel::Syscalls::MAP_SHARED | Kernel::Syscalls::MAP_PRIVATE |
                                         Kernel::Syscalls::MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1),
                                     0U) == Kernel::Syscalls::ERR_EINVAL);
    // Non-anon with negative fd / huge fd / bad fd
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::Syscalls::PROT_READ,
                                     Kernel::Syscalls::MAP_PRIVATE, static_cast<uint64_t>(-1),
                                     0U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::Syscalls::PROT_READ,
                                     Kernel::Syscalls::MAP_PRIVATE, 0x100000000ULL,
                                     0U) == Kernel::Syscalls::ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::Syscalls::PROT_READ,
                                     Kernel::Syscalls::MAP_PRIVATE, 99U,
                                     0U) == Kernel::Syscalls::ERR_EBADF);

    // Read-only fd 0 with PROT_WRITE | MAP_SHARED -> EACCES
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::Syscalls::PROT_WRITE,
                                     Kernel::Syscalls::MAP_SHARED, 0U,
                                     0U) == Kernel::Syscalls::ERR_EACCES);

    // MAP_FIXED out of valid arena -> ENOMEM
    CHECK(
        Kernel::Syscalls::sys_mmap(0x10000U, 4096U, Kernel::Syscalls::PROT_READ,
                                   Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS |
                                       Kernel::Syscalls::MAP_FIXED,
                                   static_cast<uint64_t>(-1), 0U) == Kernel::Syscalls::ERR_ENOMEM);

    // High arena fallback when lower arena is exhausted (mmap_next_vaddr == MMAP_ARENA_FLOOR)
    proc->set_mmap_next_vaddr(Kernel::Syscalls::MMAP_ARENA_FLOOR);
    const int64_t high_map = Kernel::Syscalls::sys_mmap(
        0U, 8192U, Kernel::Syscalls::PROT_READ | Kernel::Syscalls::PROT_WRITE,
        Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS, static_cast<uint64_t>(-1),
        0U);
    REQUIRE(high_map >= 0x80000000LL);
    // Demand-zero page + mprotect(PROT_NONE) + mprotect(PROT_EXEC)
    REQUIRE(proc->address_space().map_demand_zero(static_cast<uintptr_t>(high_map),
                                                  HAL::PageFlags::User | HAL::PageFlags::Read |
                                                      HAL::PageFlags::Write));
    CHECK(Kernel::Syscalls::sys_mprotect(static_cast<uintptr_t>(high_map), 4096U,
                                         Kernel::Syscalls::PROT_NONE) == 0);
    CHECK(Kernel::Syscalls::sys_mprotect(static_cast<uintptr_t>(high_map), 4096U,
                                         Kernel::Syscalls::PROT_READ |
                                             Kernel::Syscalls::PROT_EXEC) == 0);
    CHECK(Kernel::Syscalls::sys_munmap(static_cast<uintptr_t>(high_map), 8192U) == 0);

    // High-arena dynamic-ELF brk (0xA0000000..0xF0000000) must not overlap high-arena mmap
    const uintptr_t saved_brk_start = proc->brk_start();
    const uintptr_t saved_brk_cur = proc->brk_current();
    proc->set_brk_start(0xA0000000ULL);
    proc->set_brk_current(0xA0000000ULL);
    CHECK(Kernel::Syscalls::sys_brk(0xA0004000ULL) == 0xA0004000LL);
    const int64_t high_no_overlap = Kernel::Syscalls::sys_mmap(
        0U, 0x30000000ULL, Kernel::Syscalls::PROT_READ | Kernel::Syscalls::PROT_WRITE,
        Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS, static_cast<uint64_t>(-1),
        0U);
    REQUIRE(high_no_overlap > 0);
    const auto h_start = static_cast<uintptr_t>(high_no_overlap);
    const uintptr_t h_end = h_start + 0x30000000ULL;
    CHECK((h_end <= 0xA0000000ULL || h_start >= 0xF0000000ULL));
    CHECK(Kernel::Syscalls::sys_munmap(h_start, 0x30000000ULL) == 0);
    CHECK(Kernel::Syscalls::sys_brk(0xA0000000ULL) == 0xA0000000LL);
    proc->set_brk_start(saved_brk_start);
    proc->set_brk_current(saved_brk_cur);

    // Adjacent anonymous VMAs with identical flags/prot coalesce into one entry
    const size_t vma_before_merge = proc->address_space().vma_count();
    const uintptr_t merge_base = 0x200000000ULL;
    REQUIRE(proc->address_space().add_vma(
        merge_base, merge_base + 0x200000ULL,
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write,
        Kernel::Syscalls::PROT_READ | Kernel::Syscalls::PROT_WRITE,
        Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS, nullptr, 0ULL));
    REQUIRE(proc->address_space().add_vma(
        merge_base + 0x200000ULL, merge_base + 0x400000ULL,
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write,
        Kernel::Syscalls::PROT_READ | Kernel::Syscalls::PROT_WRITE,
        Kernel::Syscalls::MAP_PRIVATE | Kernel::Syscalls::MAP_ANONYMOUS, nullptr, 0ULL));
    CHECK(proc->address_space().vma_count() == vma_before_merge + 1U);
    CHECK(proc->address_space().unmap_vma_range(merge_base, merge_base + 0x400000ULL));
    CHECK(proc->address_space().vma_count() == vma_before_merge);

    // sys_munmap & sys_mprotect error branches
    CHECK(Kernel::Syscalls::sys_munmap(0x1000U, 4096U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_munmap(0x40000001U, 4096U) == Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mprotect(0x40000001U, 4096U, Kernel::Syscalls::PROT_READ) ==
          Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mprotect(0x40000000U, 4096U, 0x99U) ==
          Kernel::Syscalls::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mprotect(0x40000000U, 0U, Kernel::Syscalls::PROT_READ) == 0);
    CHECK(Kernel::Syscalls::sys_mprotect(0x40000000U, UINT64_MAX, Kernel::Syscalls::PROT_READ) ==
          Kernel::Syscalls::ERR_ENOMEM);
    CHECK(Kernel::Syscalls::sys_mprotect(Kernel::MM::user_addr_space_limit(), 4096U,
                                         Kernel::Syscalls::PROT_READ) ==
          Kernel::Syscalls::ERR_ENOMEM);

    // AddressSpace clone_from with MAP_SHARED VMA
    const int64_t shared_map = Kernel::Syscalls::sys_mmap(
        0x30000000U, 4096U, Kernel::Syscalls::PROT_READ | Kernel::Syscalls::PROT_WRITE,
        Kernel::Syscalls::MAP_SHARED | Kernel::Syscalls::MAP_ANONYMOUS |
            Kernel::Syscalls::MAP_FIXED,
        static_cast<uint64_t>(-1), 0U);
    REQUIRE(shared_map == 0x30000000LL);
    auto child_as = proc->address_space().clone();
    REQUIRE(child_as.is_ok());
    child_as.value().destroy();

    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    Kernel::FS::page_cache_reset();
    Kernel::FS::vfs_reset();
}