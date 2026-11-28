#include "fs/Vfs.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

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
                         HostTest::SIM_RAM_BASE + Arch::AArch64::PAGE_SIZE, 0U, 0U, 0U, 0U,
                         nullptr);
    Kernel::MM::heap_init();
    Kernel::FS::vfs_reset();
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
    CHECK(found->inode == inode);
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
    proc->set_mmap_next_vaddr(0x3FFE0000ULL);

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
    CHECK(vma->inode == ro_inode);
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
    proc->set_mmap_next_vaddr(0x3FFE0000ULL);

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

    // Lazy mapping: 1 PFA frame is used for the VMA table page; no L3 PTEs are mapped yet
    const size_t free_with_vma_table = Kernel::MM::pfa_free_pages_count();
    CHECK(free_with_vma_table == free_before_mmap - 1U);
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
    CHECK(first_vma->inode == inode_b);
    CHECK(first_vma->file_offset == 8192ULL);
    CHECK(second_vma->inode == inode_a);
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
    proc->set_mmap_next_vaddr(0x3FFE0000ULL);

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
    CHECK(replaced_vma->inode == inode_b);
    CHECK(replaced_vma->file_offset == 8192ULL);

    proc->fds().close(4U);
    CHECK(inode_b->get_refcount() == 1U);

    CHECK(Kernel::Syscalls::sys_munmap(addr_a, 8192U) == 0);
    CHECK(inode_b->get_refcount() == 0U);

    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    Kernel::FS::vfs_reset();
}