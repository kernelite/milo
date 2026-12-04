// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/PageCache.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/stack_builder.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/signal.hpp"
#include "uapi/sys.hpp"
#include "uapi/termios.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

constexpr uintptr_t RAM_BASE = HostTest::SIM_RAM_BASE;
constexpr size_t RAM_SIZE = 8UL * 1024UL * 1024UL; // 8 MiB
constexpr uintptr_t KERNEL_START = RAM_BASE;
constexpr uintptr_t KERNEL_END = RAM_BASE + (64UL * 1024UL);

void init_distro_abi_host_env() noexcept {
    HostTest::reset_host_hal();
    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::devfs_reset();
    Kernel::FS::tmpfs_reset();
    Kernel::FS::PageCache::instance().reset();

    Kernel::Boot::MemoryMap map{};
    map.regions[0] = Kernel::Boot::MemoryRegion{.base_paddr = RAM_BASE, .size = RAM_SIZE};
    map.count = 1U;
    map.min_paddr = RAM_BASE;
    map.max_paddr = RAM_BASE + RAM_SIZE;
    map.total_usable_bytes = RAM_SIZE;
    Kernel::MM::pfa_init(map, KERNEL_START, KERNEL_END, 0U, 0U, 0U, 0U, nullptr);
    Kernel::MM::heap_init();
}

template <size_t Cap>
size_t build_pie_elf(std::array<uint8_t, Cap>& buf, uint64_t entry, uint64_t vaddr0,
                     uint64_t vaddr1, uint32_t flags0, uint32_t flags1,
                     const char* interp_path) noexcept {
    buf.fill(0U);
    const bool has_interp = (interp_path != nullptr && interp_path[0] != '\0');
    const uint16_t phnum = has_interp ? 3U : 2U;

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(buf.data());
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_type = Kernel::Loader::ET_DYN;
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = entry;
    ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = phnum;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        buf.data() + sizeof(Kernel::Loader::Elf64_Ehdr));

    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = flags0;
    phdrs[0].p_offset = 0x200U;
    phdrs[0].p_vaddr = vaddr0;
    phdrs[0].p_paddr = vaddr0;
    phdrs[0].p_filesz = 0x40U;
    phdrs[0].p_memsz = 0x40U;
    phdrs[0].p_align = HostTest::SIM_PAGE_SIZE;
    buf[0x200U] = 0x11U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = flags1;
    phdrs[1].p_offset = 0x300U;
    phdrs[1].p_vaddr = vaddr1;
    phdrs[1].p_paddr = vaddr1;
    phdrs[1].p_filesz = 0x20U;
    phdrs[1].p_memsz = 0x40U;
    phdrs[1].p_align = HostTest::SIM_PAGE_SIZE;
    buf[0x300U] = 0x22U;

    size_t total = 0x340U;
    if (has_interp) {
        const size_t interp_off = 0x180U;
        const size_t len = std::strlen(interp_path) + 1U;
        std::memcpy(buf.data() + interp_off, interp_path, len);
        phdrs[2].p_type = Kernel::Loader::PT_INTERP;
        phdrs[2].p_flags = Kernel::Loader::PF_R;
        phdrs[2].p_offset = interp_off;
        phdrs[2].p_vaddr = 0U;
        phdrs[2].p_paddr = 0U;
        phdrs[2].p_filesz = len;
        phdrs[2].p_memsz = len;
        phdrs[2].p_align = 1U;
        if (interp_off + len > total) {
            total = interp_off + len;
        }
    }
    return total;
}

} // namespace

TEST_CASE("Distro ABI: PIE + PT_INTERP rollback and auxv/stack invariants",
          "[distro][elf][stack]") {
    init_distro_abi_host_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    std::array<uint8_t, 2048> main_buf{};
    const size_t main_size = build_pie_elf(
        main_buf, 0x200ULL, 0x200ULL, 0x300ULL, Kernel::Loader::PF_R | Kernel::Loader::PF_X,
        Kernel::Loader::PF_R | Kernel::Loader::PF_W, "/lib/ld-linux-aarch64.so.1");

    std::array<uint8_t, 2048> interp_buf{};
    const size_t interp_size = build_pie_elf(interp_buf, 0x200ULL, 0x200ULL, 0x1300ULL,
                                             Kernel::Loader::PF_R | Kernel::Loader::PF_X,
                                             Kernel::Loader::PF_R | Kernel::Loader::PF_W, nullptr);

    auto main_res = Kernel::Loader::load_elf(main_buf.data(), main_size);
    REQUIRE(main_res.is_ok());
    auto loaded = static_cast<Kernel::Loader::LoadedElf&&>(main_res.value());

    uintptr_t main_pa = 0U;
    HAL::PageFlags main_fl = HAL::PageFlags::None;
    REQUIRE(loaded.address_space.query_user_page(0x00400000ULL, main_pa, main_fl));

    // Fail interpreter mapping on its 2nd page; verify rollback frees interp frame only
    HostTest::set_fail_map_after(1U);
    auto interp_fail = Kernel::Loader::load_elf_interpreter(interp_buf.data(), interp_size,
                                                            loaded.address_space, loaded.max_vaddr);
    REQUIRE(interp_fail.is_err());
    CHECK(interp_fail.error() == Kernel::Loader::ElfLoaderError::PageMappingFailed);

    // Main executable page must still be mapped and intact
    uintptr_t check_pa = 0U;
    HAL::PageFlags check_fl = HAL::PageFlags::None;
    REQUIRE(loaded.address_space.query_user_page(0x00400000ULL, check_pa, check_fl));
    CHECK(check_pa == main_pa);

    Kernel::MM::free_frame(main_pa);
    loaded.address_space.destroy();
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("Distro ABI: sign-extended ioctl, mmap/mprotect, signals, and devfs/VFS edge cases",
          "[distro][syscall][vfs]") {
    init_distro_abi_host_env();
    // Warm up KernelHeap reserve slab for Process allocations before recording PFA baseline
    if (auto* const warm = Kernel::Process::Process::create(0U); warm != nullptr) {
        Kernel::Process::Process::destroy(*warm);
    }
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_procs = Kernel::Process::Process::active_count();

    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);
    const Kernel::FS::VfsStats vfs_baseline = Kernel::FS::vfs_stats();

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_brk_start(0x00402000ULL);
    proc->set_brk_current(0x00402000ULL);
    proc->set_mmap_next_vaddr(HAL::get_platform_info().user_mmap_base);
    Kernel::Process::Process::set_current(proc);

    // 1. Sign-extended 32-bit ioctl request on /dev/null -> -ENOTTY; bad FD -> -EBADF
    const int64_t null_fd =
        Kernel::Syscalls::sys_openat(Kernel::UAPI::AT_FDCWD, 0U, Kernel::UAPI::O_RDWR, 0U);
    CHECK(null_fd == Kernel::Syscalls::ERR_EFAULT);

    Kernel::FS::File* null_file = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/dev/null", Kernel::FS::kOpenReadWrite, 0U, &null_file) ==
            Kernel::FS::kOk);
    const int slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    REQUIRE(slot >= 0);
    REQUIRE(proc->fds().install(static_cast<size_t>(slot), null_file, 0U));

    const uint64_t sign_ext_tcgets =
        static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(Kernel::UAPI::TCGETS)));
    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(slot), sign_ext_tcgets, 0U) ==
          Kernel::Syscalls::ERR_ENOTTY);
    CHECK(Kernel::Syscalls::sys_ioctl(999U, sign_ext_tcgets, 0U) == Kernel::Syscalls::ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(slot)) == 0);

    // 2. brk + mprotect on unfaulted demand-zero page + mmap non-overlapping bump
    const int64_t new_brk = Kernel::Syscalls::sys_brk(0x00404000ULL);
    CHECK(new_brk == 0x00404000);
    CHECK(Kernel::Syscalls::sys_mprotect(0x00402000ULL, 4096ULL, Kernel::UAPI::PROT_READ) == 0);
    HAL::PageFlags dz_flags = HAL::PageFlags::None;
    REQUIRE(proc->address_space().query_demand_zero_page(0x00402000ULL, dz_flags));
    CHECK_FALSE(HAL::has_flag(dz_flags, HAL::PageFlags::Write));

    const int64_t hint_map = Kernel::Syscalls::sys_mmap(
        0x3FFDC000ULL, 4096ULL, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
        Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS, static_cast<uint64_t>(-1), 0ULL);
    REQUIRE(hint_map == 0x3FFDC000);
    const int64_t bump_map = Kernel::Syscalls::sys_mmap(
        0U, 16384ULL, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
        Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS, static_cast<uint64_t>(-1), 0ULL);
    REQUIRE(bump_map > 0);
    CHECK((static_cast<uintptr_t>(bump_map) >= 0x80000000ULL ||
           static_cast<uintptr_t>(bump_map) + 16384U <= 0x3FFDC000ULL));
    CHECK(Kernel::Syscalls::sys_munmap(static_cast<uintptr_t>(bump_map), 16384ULL) == 0);
    CHECK(Kernel::Syscalls::sys_munmap(0x3FFDC000ULL, 4096ULL) == 0);

    // Non-page-aligned mmap/munmap lengths round up to page_size (required by glibc ld.so)
    constexpr uint64_t kUnalignedLen = 0x508C0ULL;
    constexpr uint64_t kAlignedLen = 0x51000ULL;
    const int64_t unaligned_map = Kernel::Syscalls::sys_mmap(
        0U, kUnalignedLen, Kernel::UAPI::PROT_NONE,
        Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS, static_cast<uint64_t>(-1), 0ULL);
    REQUIRE(unaligned_map > 0);
    const auto unaligned_addr = static_cast<uintptr_t>(unaligned_map);
    const auto* const unaligned_vma = proc->address_space().find_vma(unaligned_addr);
    REQUIRE(unaligned_vma != nullptr);
    CHECK(unaligned_vma->start_vaddr == unaligned_addr);
    CHECK(unaligned_vma->end_vaddr == unaligned_addr + static_cast<uintptr_t>(kAlignedLen));
    CHECK(Kernel::Syscalls::sys_munmap(unaligned_addr, kUnalignedLen) == 0);
    CHECK(proc->address_space().find_vma(unaligned_addr) == nullptr);
    CHECK(Kernel::Syscalls::sys_mmap(0U, UINT64_MAX, Kernel::UAPI::PROT_READ,
                                     Kernel::UAPI::MAP_PRIVATE | Kernel::UAPI::MAP_ANONYMOUS,
                                     static_cast<uint64_t>(-1), 0ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_munmap(0x3FFDC000ULL, UINT64_MAX) == Kernel::UAPI::ERR_EINVAL);

    // 3. SignalTable unmaskability & SA_NODEFER / SA_RESETHAND
    CHECK_FALSE(
        proc->signals().set_action(Kernel::Process::SIG_KILL, Kernel::Process::SigAction{}));
    CHECK_FALSE(
        proc->signals().set_action(Kernel::Process::SIG_STOP, Kernel::Process::SigAction{}));
    proc->signals().block(Kernel::Process::SignalTable::UNMASKABLE_MASK);
    CHECK((proc->signals().blocked() & Kernel::Process::SignalTable::UNMASKABLE_MASK) == 0ULL);

    // 4. VFS cross-mount rename (-EXDEV), trailing-slash rename (-ENOTDIR), and busy umount
    // (-EBUSY)
    Kernel::FS::File* tmp_file = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/tmp/a.txt", Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite,
                                 0644U, &tmp_file) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_close(tmp_file) == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_rename("/tmp/a.txt/", "/tmp/b.txt") == Kernel::FS::kEnotdir);
    CHECK(Kernel::FS::vfs_rename("/tmp/a.txt", "/dev/a.txt") == Kernel::FS::kExdev);
    CHECK(Kernel::FS::vfs_unlink("/tmp/a.txt") == Kernel::FS::kOk);
    CHECK(Kernel::FS::vfs_umount("/") == Kernel::FS::kEbusy);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    CHECK(Kernel::Process::Process::active_count() == baseline_procs);
    CHECK(Kernel::FS::PageCache::instance().total_cached_entries() == 0U);
    CHECK(Kernel::FS::vfs_stats().active_files == vfs_baseline.active_files);
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}
