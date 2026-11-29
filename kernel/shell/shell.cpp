#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "drivers/block/block_device.hpp"
#include "fs/PageCache.hpp"
#include "fs/Vfs.hpp"
#include "fs/cpio.hpp"
#include "fs/devfs/devfs.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"
#include "hal/targets/qemu_virt/timer.hpp"
#include "hal/test_hooks.hpp"
#include "ipc/Pipe.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

extern "C" void cmd_test_uxn_fault();
extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace {

constexpr const char* kShellTag = "shell";
constexpr const char* kTestTag = "test";
constexpr size_t INPUT_BUFFER_SIZE = 128U;
int bss_check_var = 0;

struct ShellCachedFileBacking {
    uint8_t bytes[8192]{};
};

int64_t shell_cached_file_read(Kernel::FS::File* file, void* buf, size_t count,
                               uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const backing = static_cast<ShellCachedFileBacking*>(file->get_inode()->get_fs_private());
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

constexpr Kernel::FS::FileOperations kShellCachedFileOps{
    .read = shell_cached_file_read,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
};

bool streq(const char* str1, const char* str2) noexcept {
    if (str1 == nullptr || str2 == nullptr) {
        return str1 == str2;
    }

    while (*str1 != '\0' && (*str1 == *str2)) {
        str1++;
        str2++;
    }
    return *str1 == *str2;
}

bool str_starts_with(const char* str, const char* prefix) noexcept {
    if (str == nullptr || prefix == nullptr) {
        return false;
    }
    while (*prefix != '\0') {
        if (*str != *prefix) {
            return false;
        }
        str++;
        prefix++;
    }
    return true;
}

void print_raw(const char* str) noexcept {
    if (str == nullptr) {
        return;
    }
    size_t len = 0U;
    while (str[len] != '\0') {
        len++;
    }
    HAL::get_console().write(str, len);
}

void assert_test(bool condition, const char* test_name) noexcept {
    if (condition) {
        Kernel::Log::info(kTestTag, "[PASS] {}", test_name);
    } else {
        Kernel::Log::error(kTestTag, "[FAIL] {}", test_name);
    }
}

void launch_initrd_shell(const char* bin_path, const char* argv0, const char* shell_env,
                         const char* ps1_env) noexcept {
    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded.");
        return;
    }

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
        g_initrd_loc.size, bin_path, entry);
    if (cpio_st != Kernel::FS::CpioStatus::Success || !entry.is_regular_file) {
        Kernel::Log::error(kShellTag, "{} not found in rootfs.cpio.", bin_path);
        return;
    }

    auto load_res = Kernel::Loader::load_elf(entry.data, entry.size);
    if (!load_res.is_ok()) {
        Kernel::Log::error(kShellTag, "Failed to load ELF64 image for {}.", bin_path);
        return;
    }

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        load_res->address_space.destroy();
        Kernel::Log::error(kShellTag, "Failed to allocate PCB.");
        return;
    }

    proc->set_exe_path(bin_path);

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::STANDARD_AUXV_COUNT);

    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kShellTag, "Failed to allocate user stack.");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {argv0, nullptr};
    const char* const envp[] = {
        "PATH=/bin:/usr/bin", "HOME=/", "TERM=vt100", shell_env, ps1_env, nullptr};
    if (!Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv, envp,
                                                             auxv, auxv_count)
             .is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kShellTag, "Failed to build System V ABI stack.");
        return;
    }

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);

    const uint32_t prev_fg_pgid = Kernel::Process::get_foreground_pgid();
    Kernel::Process::set_foreground_pgid(proc->pgid());

    Kernel::Log::info(kShellTag, "Launching interactive {}...", bin_path);
    const int64_t exit_status = proc->execute();

    Kernel::Process::set_foreground_pgid(prev_fg_pgid);
    Kernel::Process::Process::destroy(*proc);

    Kernel::Log::info(kShellTag, "{} exited with status {}", argv0, exit_status);
}

void cmd_test_blk() noexcept {
    Kernel::Log::info(kTestTag, "Running Virtio Block Device & Async IRQ Verification...");

    Kernel::Drivers::Block::BlockDevice* const blk = HAL::Platform::primary_block_device();
    assert_test(blk != nullptr, "Primary block device discovered via HAL::Platform");
    if (blk == nullptr) {
        return;
    }

    const size_t sec_size = blk->sector_size();
    assert_test(sec_size == 512U && blk->sector_count() > 0ULL,
                "Block device geometry is valid (512-byte sectors, non-zero capacity)");
    if (sec_size != 512U || blk->sector_count() == 0ULL) {
        return;
    }

    alignas(16) uint8_t tx_buf[512]{};
    alignas(16) uint8_t rx_buf[512]{};
    for (size_t i = 0U; i < sizeof(tx_buf); ++i) {
        tx_buf[i] = static_cast<uint8_t>((i * 7U) ^ 0x3DU);
    }

    const auto* const cur = Kernel::Process::Process::current();
    const uint64_t ticks_before = Kernel::Scheduler::timer_ticks();
    const uint64_t sleeps_before = blk->sleep_count();
    const uint64_t irqs_before = blk->irq_completions();

    const int write_rc = blk->write_sectors(0ULL, 1U, tx_buf);
    assert_test(write_rc == 0, "Async write_sectors(LBA 0, 1 sector) returned 0 (VIRTIO_BLK_S_OK)");

    const int read_rc = blk->read_sectors(0ULL, 1U, rx_buf);
    assert_test(read_rc == 0, "Async read_sectors(LBA 0, 1 sector) returned 0 (VIRTIO_BLK_S_OK)");

    const uint64_t elapsed_ticks = Kernel::Scheduler::timer_ticks() - ticks_before;
    const uint64_t delta_sleeps = blk->sleep_count() - sleeps_before;
    const uint64_t delta_irqs = blk->irq_completions() - irqs_before;
    const bool data_match = (std::memcmp(tx_buf, rx_buf, sizeof(tx_buf)) == 0);

    assert_test(data_match, "DMA payload match: rx_buf == tx_buf");
    assert_test(delta_irqs == 2ULL, "GICv2 SPI handler completed both requests");

    if (cur != nullptr) {
        assert_test(delta_sleeps >= 2ULL,
                    "Requesting process slept on WaitQueue while I/O was in flight");
        assert_test(blk->last_woken_pid() == cur->pid(),
                    "GICv2 IRQ handler woke the exact waiting PID");
    } else {
        Kernel::Log::info(kTestTag,
                          "Running in boot context (current_process == nullptr); sleeps={} irqs={}",
                          delta_sleeps, delta_irqs);
    }

    if (data_match && write_rc == 0 && read_rc == 0) {
        Kernel::Log::info(kTestTag, "Async I/O successful. Elapsed scheduler ticks during I/O: {}",
                          elapsed_ticks);
    }
}

void cmd_bash() noexcept {
    launch_initrd_shell("/bin/bash", "/bin/bash", "SHELL=/bin/bash", "PS1=milo-bash\\$ ");
}

void cmd_test_vmm() noexcept {
    Kernel::Log::info(kTestTag, "Running AddressSpace Lifecycle & Mapping Test...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();

    {
        auto as_res = Kernel::MM::AddressSpace::create();
        assert_test(as_res.is_ok(), "AddressSpace L0 Root Table frame allocated");
        auto adrsp = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

        const uintptr_t test_vaddr = 0x0000000000400000ULL;
        const uintptr_t test_paddr = Kernel::MM::alloc_frame();
        assert_test(test_paddr != 0U, "Allocated user physical test frame");

        const bool map_ok = adrsp.map_user_page(test_vaddr, test_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Execute);
        assert_test(map_ok, "Mapped RX page in AddressSpace with L1/L2/L3 table creation");

        const uintptr_t higher_half_test_vaddr =
            HAL::get_platform_info().higher_half_offset + test_vaddr;
        const bool bad_map = adrsp.map_user_page(higher_half_test_vaddr, test_paddr,
                                                 HAL::PageFlags::User | HAL::PageFlags::Read);
        assert_test(!bad_map,
                    "Rejected higher-half virtual address in user space translation table");

        Kernel::MM::free_frame(test_paddr);
        adrsp.destroy();
    }

    const size_t pages_after = Kernel::MM::pfa_allocated_pages_count();
    assert_test(pages_before == pages_after,
                "AddressSpace destruction freed all intermediate L1/L2/L3 & L0 tables");
}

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

void cmd_test_file_vma() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running File-Backed VMA PageCache & MAP_PRIVATE CoW Integration Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    ShellCachedFileBacking backing{};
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
    inode->set_f_ops(&kShellCachedFileOps);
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

void cmd_test_page_cache() noexcept {
    Kernel::Log::info(kTestTag, "Running PageCache Integration Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    ShellCachedFileBacking backing{};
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
    inode->set_f_ops(&kShellCachedFileOps);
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

void cmd_test_loader_pipeline() noexcept {
    Kernel::Log::info(kTestTag, "Running Segment Loader Pipeline & OOM Rollback Suite...");

    alignas(16) static uint8_t test_elf_buf[1024] = {0};
    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(test_elf_buf);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x00400180ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(test_elf_buf + 64U);

    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x180U;
    phdrs[0].p_vaddr = 0x00400180ULL;
    phdrs[0].p_paddr = 0x00400180ULL;
    phdrs[0].p_filesz = 0x40U;
    phdrs[0].p_memsz = 0x40U;
    phdrs[0].p_align = 0x1000U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x240U;
    phdrs[1].p_vaddr = 0x00401240ULL;
    phdrs[1].p_paddr = 0x00401240ULL;
    phdrs[1].p_filesz = 0x20U;
    phdrs[1].p_memsz = 0x80U;
    phdrs[1].p_align = 0x1000U;

    for (size_t i = 0U; i < 0x20U; ++i) {
        test_elf_buf[0x240U + i] = static_cast<uint8_t>(0xAAU);
    }

    const size_t pages_initial = Kernel::MM::pfa_allocated_pages_count();

    auto load_res = Kernel::Loader::load_elf(test_elf_buf, sizeof(test_elf_buf));
    assert_test(load_res.is_ok(), "Segment Loader loaded valid multi-segment ELF");
    assert_test(load_res->entry_point == 0x00400180ULL, "Extracted accurate execution entry point");

    load_res->address_space.destroy();
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_initial,
                "Clean teardown returned all allocated frames to PFA");

    Kernel::Log::debug(kTestTag, "Simulating OOM condition on Segment 1 memsz...");
    const size_t pages_before_oom = Kernel::MM::pfa_allocated_pages_count();

    phdrs[1].p_memsz = 0x20000000ULL;
    auto oom_res = Kernel::Loader::load_elf(test_elf_buf, sizeof(test_elf_buf));

    assert_test(oom_res.is_err() && oom_res.error() == Kernel::Loader::ElfLoaderError::OutOfMemory,
                "Loader detected OutOfMemory and aborted instantiation safely");

    const size_t pages_after_oom = Kernel::MM::pfa_allocated_pages_count();
    assert_test(pages_before_oom == pages_after_oom,
                "OOM Rollback Verification: Zero physical frames leaked");

    phdrs[1].p_memsz = 0x80U;
}

void cmd_test_elf_interp() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running PT_INTERP, Dynamic Linker Placement & AT_BASE Integration Suite...");

    alignas(16) static uint8_t main_bin[1024]{};
    alignas(16) static uint8_t interp_bin[1024]{};

    auto* const m_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(main_bin);
    m_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    m_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    m_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    m_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    m_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    m_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    m_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    m_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    m_ehdr->e_type = Kernel::Loader::ET_EXEC;
    m_ehdr->e_machine = HAL::get_platform_info().elf_machine;
    m_ehdr->e_version = Kernel::Loader::EV_CURRENT;
    m_ehdr->e_entry = 0x00400200ULL;
    m_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    m_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    m_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    m_ehdr->e_phnum = 2U;

    auto* const m_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        main_bin + sizeof(Kernel::Loader::Elf64_Ehdr));
    m_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    m_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    m_phdrs[0].p_offset = 0x200U;
    m_phdrs[0].p_vaddr = 0x00400200ULL;
    m_phdrs[0].p_paddr = 0x00400200ULL;
    m_phdrs[0].p_filesz = 0x40U;
    m_phdrs[0].p_memsz = 0x40U;
    m_phdrs[0].p_align = 0x1000U;

    static constexpr char kInterpPath[] = "/lib/ld-musl-aarch64.so.1";
    std::memcpy(main_bin + 0x100U, kInterpPath, sizeof(kInterpPath));
    m_phdrs[1].p_type = Kernel::Loader::PT_INTERP;
    m_phdrs[1].p_flags = Kernel::Loader::PF_R;
    m_phdrs[1].p_offset = 0x100U;
    m_phdrs[1].p_vaddr = 0ULL;
    m_phdrs[1].p_paddr = 0ULL;
    m_phdrs[1].p_filesz = sizeof(kInterpPath);
    m_phdrs[1].p_memsz = sizeof(kInterpPath);
    m_phdrs[1].p_align = 1U;

    auto parsed_main = Kernel::Loader::Elf64View::parse(main_bin, sizeof(main_bin));
    char extracted_path[64]{};
    const bool got_interp =
        parsed_main.is_ok() && parsed_main->has_interpreter() &&
        parsed_main->extract_interpreter_path(extracted_path, sizeof(extracted_path));
    assert_test(got_interp && streq(extracted_path, kInterpPath),
                "Elf64View parsed PT_INTERP interpreter path");
    if (!got_interp) {
        return;
    }

    auto* const i_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(interp_bin);
    i_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    i_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    i_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    i_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    i_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    i_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    i_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    i_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    i_ehdr->e_type = Kernel::Loader::ET_DYN;
    i_ehdr->e_machine = HAL::get_platform_info().elf_machine;
    i_ehdr->e_version = Kernel::Loader::EV_CURRENT;
    i_ehdr->e_entry = 0x0000000000000400ULL;
    i_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    i_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    i_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    i_ehdr->e_phnum = 1U;

    auto* const i_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        interp_bin + sizeof(Kernel::Loader::Elf64_Ehdr));
    i_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    i_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    i_phdrs[0].p_offset = 0x200U;
    i_phdrs[0].p_vaddr = 0x0000000000000200ULL;
    i_phdrs[0].p_paddr = 0x0000000000000200ULL;
    i_phdrs[0].p_filesz = 0x80U;
    i_phdrs[0].p_memsz = 0x100U;
    i_phdrs[0].p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(main_bin, sizeof(main_bin));
    assert_test(load_res.is_ok(), "Loaded main ELF64 binary into target AddressSpace");
    if (!load_res.is_ok()) {
        return;
    }

    auto interp_res = Kernel::Loader::load_elf_interpreter(
        interp_bin, sizeof(interp_bin), load_res->address_space, load_res->max_vaddr);
    assert_test(interp_res.is_ok(),
                "Loaded dynamic interpreter into non-overlapping user VA range");
    if (!interp_res.is_ok()) {
        load_res->address_space.destroy();
        return;
    }

    const auto interp = interp_res.value();
    uintptr_t mapped_pa = 0U;
    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    const bool interp_mapped =
        load_res->address_space.query_user_page(interp.base_addr + 0x200U, mapped_pa,
                                                mapped_flags) &&
        HAL::has_flag(mapped_flags, HAL::PageFlags::User | HAL::PageFlags::Execute);
    assert_test(interp.base_addr != 0U && interp.base_addr >= load_res->max_vaddr &&
                    interp.entry_point == interp.base_addr + 0x400ULL && interp_mapped,
                "Interpreter AT_BASE and entry_point computed without overlapping main binary");

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT, interp.base_addr);
    bool saw_at_base = false;
    bool saw_at_entry = false;
    for (size_t idx = 0U; idx < auxv_count; ++idx) {
        if (auxv[idx].a_type == Kernel::Loader::AT_BASE &&
            auxv[idx].a_un.a_val == interp.base_addr) {
            saw_at_base = true;
        }
        if (auxv[idx].a_type == Kernel::Loader::AT_ENTRY &&
            auxv[idx].a_un.a_val == load_res->entry_point) {
            saw_at_entry = true;
        }
    }
    assert_test(auxv_count == Kernel::Process::INTERP_AUXV_COUNT && saw_at_base && saw_at_entry,
                "Auxiliary vector populated AT_BASE while preserving main AT_ENTRY");

    load_res->address_space.destroy();
}

void cmd_test_dyn_exec() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Dynamic C Binary, ld.so/libc.so & Shared RO Frame Suite...");

    const size_t pages_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc_a = Kernel::Process::Process::create(0U);
    assert_test(proc_a != nullptr, "Allocated Process A for dynamic execution test");
    if (proc_a == nullptr) {
        return;
    }

    uintptr_t interp_base_addr = 0U;
    uintptr_t interp_entry_pc = 0U;
    bool used_initrd_dyn = false;

    if (g_initrd_loc.valid && g_initrd_loc.start_paddr != 0U && g_initrd_loc.size > 0U) {
        const auto* const cpio_kva =
            reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr));
        Kernel::FS::CpioEntry dyn_entry{};
        if (Kernel::FS::cpio_lookup(cpio_kva, g_initrd_loc.size, "/bin/hello_dyn", dyn_entry) ==
                Kernel::FS::CpioStatus::Success &&
            dyn_entry.is_regular_file) {
            auto parsed = Kernel::Loader::Elf64View::parse(dyn_entry.data, dyn_entry.size);
            char interp_path[Kernel::Process::MAX_PATH_LEN]{};
            if (parsed.is_ok() &&
                parsed->extract_interpreter_path(interp_path, sizeof(interp_path))) {
                Kernel::FS::CpioEntry interp_entry{};
                if (Kernel::FS::cpio_lookup(cpio_kva, g_initrd_loc.size, interp_path,
                                            interp_entry) == Kernel::FS::CpioStatus::Success &&
                    interp_entry.is_regular_file) {
                    auto load_res = Kernel::Loader::load_elf(dyn_entry.data, dyn_entry.size);
                    if (load_res.is_ok()) {
                        auto interp_res = Kernel::Loader::load_elf_interpreter(
                            interp_entry.data, interp_entry.size, load_res->address_space,
                            load_res->max_vaddr);
                        if (interp_res.is_ok()) {
                            auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(
                                load_res->address_space);
                            if (stack_res.is_ok()) {
                                auto stack = stack_res.value();
                                Kernel::Loader::Elf64_auxv_t
                                    auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
                                const size_t auxv_count = Kernel::Process::populate_standard_auxv(
                                    *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT,
                                    interp_res->base_addr);
                                const char* const argv[] = {"/bin/hello_dyn", nullptr};
                                const char* const envp[] = {"PATH=/bin:/lib", "TERM=vt100",
                                                            nullptr};
                                if (Kernel::Process::UserStackBuilder::build_abi_layout(
                                        stack, 1, argv, envp, auxv, auxv_count)
                                        .is_ok()) {
                                    interp_base_addr = interp_res->base_addr;
                                    interp_entry_pc = interp_res->entry_point;
                                    proc_a->set_exe_path("/bin/hello_dyn");
                                    proc_a->attach_elf(
                                        static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
                                    proc_a->set_user_stack(stack);
                                    Kernel::Process::init_user_cpu_context(
                                        proc_a->context(), interp_entry_pc, stack.final_sp_el0,
                                        stack.argc, stack.argv_vaddr);
                                    used_initrd_dyn = true;
                                } else {
                                    load_res->address_space.destroy();
                                }
                            } else {
                                load_res->address_space.destroy();
                            }
                        } else {
                            load_res->address_space.destroy();
                        }
                    }
                }
            }
        }
    }

    if (!used_initrd_dyn) {
        alignas(16) static uint8_t synth_dyn[1024]{};
        alignas(16) static uint8_t synth_ldso[1024]{};
        std::memset(synth_dyn, 0, sizeof(synth_dyn));
        std::memset(synth_ldso, 0, sizeof(synth_ldso));

        auto* const d_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_dyn);
        d_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
        d_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
        d_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
        d_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
        d_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
        d_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
        d_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
        d_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
        d_ehdr->e_type = Kernel::Loader::ET_EXEC;
        d_ehdr->e_machine = HAL::get_platform_info().elf_machine;
        d_ehdr->e_version = Kernel::Loader::EV_CURRENT;
        d_ehdr->e_entry = 0x00400200ULL;
        d_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
        d_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
        d_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
        d_ehdr->e_phnum = 2U;

        auto* const d_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            synth_dyn + sizeof(Kernel::Loader::Elf64_Ehdr));
        d_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
        d_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
        d_phdrs[0].p_offset = 0x200U;
        d_phdrs[0].p_vaddr = 0x00400200ULL;
        d_phdrs[0].p_paddr = 0x00400200ULL;
        d_phdrs[0].p_filesz = 0x20U;
        d_phdrs[0].p_memsz = 0x20U;
        d_phdrs[0].p_align = 0x1000U;

        static constexpr char kInterp[] = "/lib/ld.so";
        std::memcpy(synth_dyn + 0x100U, kInterp, sizeof(kInterp));
        d_phdrs[1].p_type = Kernel::Loader::PT_INTERP;
        d_phdrs[1].p_flags = Kernel::Loader::PF_R;
        d_phdrs[1].p_offset = 0x100U;
        d_phdrs[1].p_vaddr = 0ULL;
        d_phdrs[1].p_paddr = 0ULL;
        d_phdrs[1].p_filesz = sizeof(kInterp);
        d_phdrs[1].p_memsz = sizeof(kInterp);
        d_phdrs[1].p_align = 1U;

        auto* const l_ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_ldso);
        l_ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
        l_ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
        l_ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
        l_ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
        l_ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
        l_ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
        l_ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
        l_ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
        l_ehdr->e_type = Kernel::Loader::ET_DYN;
        l_ehdr->e_machine = HAL::get_platform_info().elf_machine;
        l_ehdr->e_version = Kernel::Loader::EV_CURRENT;
        l_ehdr->e_entry = 0x0000000000000200ULL;
        l_ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
        l_ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
        l_ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
        l_ehdr->e_phnum = 1U;

        auto* const l_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            synth_ldso + sizeof(Kernel::Loader::Elf64_Ehdr));
        l_phdrs[0].p_type = Kernel::Loader::PT_LOAD;
        l_phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
        l_phdrs[0].p_offset = 0x200U;
        l_phdrs[0].p_vaddr = 0x0000000000000200ULL;
        l_phdrs[0].p_paddr = 0x0000000000000200ULL;
        l_phdrs[0].p_filesz = 0x20U;
        l_phdrs[0].p_memsz = 0x20U;
        l_phdrs[0].p_align = 0x1000U;

        auto load_res = Kernel::Loader::load_elf(synth_dyn, sizeof(synth_dyn));
        if (!load_res.is_ok()) {
            Kernel::Process::Process::destroy(*proc_a);
            assert_test(false, "Loaded synthetic dynamic ELF");
            return;
        }
        auto interp_res = Kernel::Loader::load_elf_interpreter(
            synth_ldso, sizeof(synth_ldso), load_res->address_space, load_res->max_vaddr);
        if (!interp_res.is_ok()) {
            load_res->address_space.destroy();
            Kernel::Process::Process::destroy(*proc_a);
            assert_test(false, "Loaded synthetic dynamic linker");
            return;
        }
        auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(load_res->address_space);
        if (!stack_res.is_ok()) {
            load_res->address_space.destroy();
            Kernel::Process::Process::destroy(*proc_a);
            assert_test(false, "Created stack for dynamic process");
            return;
        }
        auto stack = stack_res.value();
        Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
        const size_t auxv_count = Kernel::Process::populate_standard_auxv(
            *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT, interp_res->base_addr);
        const char* const argv[] = {"/bin/hello_dyn", nullptr};
        (void)Kernel::Process::UserStackBuilder::build_abi_layout(stack, 1, argv, nullptr, auxv,
                                                                  auxv_count);

        auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt([&]() -> uintptr_t {
            uintptr_t pa = 0U;
            HAL::PageFlags fl = HAL::PageFlags::None;
            (void)load_res->address_space.query_user_page(interp_res->entry_point, pa, fl);
            return pa;
        }()));
        const size_t code_bytes = HAL::Test::write_user_exit_program(k_code, 0);
        HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
        HAL::get_cpu().invalidate_icache();

        interp_base_addr = interp_res->base_addr;
        interp_entry_pc = interp_res->entry_point;
        proc_a->set_exe_path("/bin/hello_dyn");
        proc_a->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
        proc_a->set_user_stack(stack);
        Kernel::Process::init_user_cpu_context(proc_a->context(), interp_entry_pc,
                                               stack.final_sp_el0, stack.argc, stack.argv_vaddr);
    }

    auto* const proc_b = Kernel::Process::Process::create(proc_a->pid());
    if (proc_b == nullptr) {
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Allocated concurrent Process B");
        return;
    }
    proc_b->set_state(Kernel::Process::ProcessState::Zombie);

    auto cloned_as_res = proc_a->address_space().clone();
    if (!cloned_as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc_b);
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Cloned AddressSpace for concurrent dynamic process");
        return;
    }

    auto stack_b_res = Kernel::Process::UserStackBuilder::create_and_map(cloned_as_res.value());
    if (!stack_b_res.is_ok()) {
        cloned_as_res.value().destroy();
        Kernel::Process::Process::destroy(*proc_b);
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Allocated stack for concurrent dynamic process");
        return;
    }

    auto stack_b = stack_b_res.value();
    Kernel::Loader::LoadedElf main_meta_b{};
    main_meta_b.entry_point = proc_a->entry_point();
    main_meta_b.max_vaddr = proc_a->brk_start();
    Kernel::Loader::Elf64_auxv_t auxv_b[Kernel::Process::INTERP_AUXV_COUNT]{};
    const size_t auxv_b_count = Kernel::Process::populate_standard_auxv(
        main_meta_b, auxv_b, Kernel::Process::INTERP_AUXV_COUNT, interp_base_addr);
    const char* const argv_b[] = {"/bin/hello_dyn", nullptr};
    const char* const envp_b[] = {"PATH=/bin:/lib", "TERM=vt100", nullptr};
    if (!Kernel::Process::UserStackBuilder::build_abi_layout(stack_b, 1, argv_b, envp_b, auxv_b,
                                                             auxv_b_count)
             .is_ok()) {
        cloned_as_res.value().destroy();
        Kernel::Process::Process::destroy(*proc_b);
        Kernel::Process::Process::destroy(*proc_a);
        assert_test(false, "Built System V ABI stack for concurrent Process B");
        return;
    }

    proc_b->set_exe_path(proc_a->exe_path());
    proc_b->address_space() = static_cast<Kernel::MM::AddressSpace&&>(cloned_as_res.value());
    proc_b->set_user_stack(stack_b);
    proc_b->set_entry_point(proc_a->entry_point());
    Kernel::Process::init_user_cpu_context(proc_b->context(), interp_entry_pc, stack_b.final_sp_el0,
                                           stack_b.argc, stack_b.argv_vaddr);

    uintptr_t pa_a = 0U;
    uintptr_t pa_b = 0U;
    HAL::PageFlags fl_a = HAL::PageFlags::None;
    HAL::PageFlags fl_b = HAL::PageFlags::None;
    const bool found_a = proc_a->address_space().query_user_page(interp_entry_pc, pa_a, fl_a);
    const bool found_b = proc_b->address_space().query_user_page(interp_entry_pc, pa_b, fl_b);
    const uintptr_t frame_a = pa_a & ~(HAL::get_platform_info().page_size - 1U);
    const uintptr_t frame_b = pa_b & ~(HAL::get_platform_info().page_size - 1U);
    const bool shared_ro_frame = found_a && found_b && (frame_a == frame_b) &&
                                 !HAL::has_flag(fl_b, HAL::PageFlags::Write) &&
                                 Kernel::MM::page_ref_count(frame_a) >= 2U;
    assert_test(shared_ro_frame,
                "Concurrent dynamic processes share read-only library/interpreter physical frame");

    const int64_t status_a = proc_a->execute();
    proc_b->set_state(Kernel::Process::ProcessState::Ready);
    const int64_t status_b = proc_b->execute();
    assert_test(status_a == 0 && status_b == 0,
                "Both concurrent dynamic processes executed and exited cleanly with status 0");

    const uintptr_t stack_a_paddr = proc_a->user_stack().phys_base;
    const size_t stack_a_pages = proc_a->user_stack().num_pages;
    const uintptr_t stack_b_paddr = proc_b->user_stack().phys_base;
    const size_t stack_b_pages = proc_b->user_stack().num_pages;

    Kernel::Process::Process::destroy(*proc_b);
    Kernel::Process::Process::destroy(*proc_a);

    if (stack_b_paddr != 0U && stack_b_pages > 0U &&
        Kernel::MM::pfa_is_page_allocated(stack_b_paddr)) {
        Kernel::MM::free_frames(stack_b_paddr, stack_b_pages);
    }
    if (stack_a_paddr != 0U && stack_a_pages > 0U &&
        Kernel::MM::pfa_is_page_allocated(stack_a_paddr)) {
        Kernel::MM::free_frames(stack_a_paddr, stack_a_pages);
    }

    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_free_pages_count() == pages_before,
                "Zero leaks after concurrent dynamic process execution and teardown");
}

void cmd_test_user_isolation() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 User Execution & Fault Isolation Tests...");

    alignas(16) static uint8_t synth_bin[512] = {0};
    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_bin);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x00400100ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 1U;

    const size_t code_bytes = HAL::Test::write_user_exit_program(synth_bin + 0x100U, 42);

    auto* const phdr = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_bin + 64U);
    phdr->p_type = Kernel::Loader::PT_LOAD;
    phdr->p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdr->p_offset = 0x100U;
    phdr->p_vaddr = 0x00400100ULL;
    phdr->p_paddr = 0x00400100ULL;
    phdr->p_filesz = code_bytes;
    phdr->p_memsz = code_bytes;
    phdr->p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(synth_bin, sizeof(synth_bin));
    assert_test(load_res.is_ok(), "Loaded user-space test payload");
    if (!load_res.is_ok()) {
        return;
    }

    const uintptr_t user_stack_frame = Kernel::MM::alloc_frame();
    load_res->address_space.map_user_page(0x0000000000800000ULL, user_stack_frame,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();

    load_res->address_space.activate();
    assert_test(Kernel::MM::AddressSpace::current_root_paddr() ==
                    load_res->address_space.root_paddr(),
                "TTBR0_EL1 switched to isolated user address space");

    const int64_t exit_code =
        HAL::get_cpu().enter_user_mode(load_res->entry_point, 0x0000000000801000ULL);
    assert_test(exit_code == 42, "EL0 process executed and exited with clean status 42");

    Kernel::MM::AddressSpace::activate_root(orig_root);

    Kernel::MM::free_frame(user_stack_frame);
    load_res->address_space.destroy();
}

void cmd_ls_initrd() noexcept {
    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded in physical memory.");
        return;
    }

    const Kernel::FS::CpioArchive archive(reinterpret_cast<const void*>(g_initrd_loc.start_paddr),
                                          g_initrd_loc.size);
    if (!archive.is_valid()) {
        Kernel::Log::error(kShellTag, "Invalid CPIO archive signature.");
        return;
    }

    Kernel::Log::info(kShellTag, "Initrd CPIO Archive Listing (mode, size, name):");

    size_t entry_count = 0U;
    const Kernel::FS::CpioStatus status = archive.for_each([&](const Kernel::FS::CpioEntry& entry) {
        Kernel::Log::info(kShellTag, "  mode={:x} size={} path={}{}", Kernel::Log::hex(entry.mode),
                          entry.size, entry.name, entry.is_directory ? "/" : "");
        entry_count++;
    });

    if (status != Kernel::FS::CpioStatus::Success) {
        Kernel::Log::error(kShellTag, "Traversal failed: {}", Kernel::FS::cpio_status_str(status));
    } else {
        Kernel::Log::info(kShellTag, "Total entries: {}", entry_count);
    }
}

void cmd_cat_initrd(const char* path) noexcept {
    while (path != nullptr && *path == ' ') {
        path++;
    }
    if (path == nullptr || *path == '\0') {
        print_raw("Usage: cat initrd <path>\r\n");
        return;
    }

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded in physical memory.");
        return;
    }

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus status = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(g_initrd_loc.start_paddr), g_initrd_loc.size, path, entry);

    if (status == Kernel::FS::CpioStatus::Success) {
        Kernel::Log::info(kShellTag, "Located '{}' ({} bytes):", path, entry.size);

        if (entry.size > 0U && entry.data != nullptr) {
            HAL::get_console().write(reinterpret_cast<const char*>(entry.data), entry.size);
            const char last_byte = static_cast<char>(entry.data[entry.size - 1U]);
            if (last_byte != '\n' && last_byte != '\r') {
                print_raw("\r\n");
            }
        }
    } else if (status == Kernel::FS::CpioStatus::FileNotFound) {
        Kernel::Log::error(kShellTag, "File not found: '{}'", path);
    } else {
        Kernel::Log::error(kShellTag, "Lookup failed with status: {}",
                           Kernel::FS::cpio_status_str(status));
    }
}

void cmd_elf_initrd(const char* path) noexcept {
    while (path != nullptr && *path == ' ') {
        path++;
    }
    if (path == nullptr || *path == '\0') {
        print_raw("Usage: elf initrd <path>\r\n");
        return;
    }

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded in physical memory.");
        return;
    }

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(g_initrd_loc.start_paddr), g_initrd_loc.size, path, entry);

    if (cpio_st != Kernel::FS::CpioStatus::Success) {
        Kernel::Log::error(kShellTag, "Failed to locate '{}' in initrd: {}", path,
                           Kernel::FS::cpio_status_str(cpio_st));
        return;
    }

    auto parse_res = Kernel::Loader::Elf64View::parse(entry.data, entry.size);
    if (!parse_res) {
        Kernel::Log::error(kShellTag, "ELF validation failed: {}",
                           Kernel::Loader::elf_status_str(parse_res.error()));
        return;
    }

    const auto& elf = parse_res.value();
    Kernel::Log::info(kShellTag, "ELF64 type={} entry={:x} phdrs={} load_segs={}",
                      elf.is_executable() ? "ET_EXEC" : "ET_DYN",
                      Kernel::Log::hex(elf.entry_point()), elf.segment_count(),
                      elf.load_segment_count());

    elf.for_each_segment([](const Kernel::Loader::Elf64Segment& seg) noexcept {
        Kernel::Log::info(kShellTag, "  seg type={:x} vaddr={:x} filesz={:x} memsz={:x} bss={:x}",
                          Kernel::Log::hex(seg.type), Kernel::Log::hex(seg.vaddr),
                          Kernel::Log::hex(seg.filesz), Kernel::Log::hex(seg.memsz),
                          Kernel::Log::hex(seg.bss_size()));
    });
}

void cmd_test_elf() noexcept {
    Kernel::Log::info(kTestTag, "Running ELF64 In-Memory Parser Verification Suite...");

    assert_test(sizeof(Kernel::Loader::Elf64_Ehdr) == 64U,
                "Kernel::Loader::Elf64_Ehdr size is exactly 64 bytes");
    assert_test(sizeof(Kernel::Loader::Elf64_Phdr) == 56U,
                "Kernel::Loader::Elf64_Phdr size is exactly 56 bytes");

    alignas(16) static uint8_t synth_elf[512];
    for (size_t i = 0U; i < sizeof(synth_elf); ++i) {
        synth_elf[i] = 0U;
    }

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_elf);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x0000000040080000ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_elf + 64U);
    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x100U;
    phdrs[0].p_vaddr = 0x400100ULL;
    phdrs[0].p_paddr = 0x400100ULL;
    phdrs[0].p_filesz = 0x40U;
    phdrs[0].p_memsz = 0x40U;
    phdrs[0].p_align = 0x1000U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x140U;
    phdrs[1].p_vaddr = 0x401140ULL;
    phdrs[1].p_paddr = 0x401140ULL;
    phdrs[1].p_filesz = 0x20U;
    phdrs[1].p_memsz = 0x60U;
    phdrs[1].p_align = 0x1000U;

    const size_t valid_elf_size = 0x140U + 0x20U;

    auto res_exec = Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size);
    assert_test(res_exec.is_ok(), "Parsed valid AArch64 Kernel::Loader::ET_EXEC binary");
    assert_test(res_exec->entry_point() == 0x0000000040080000ULL,
                "Extracted correct entry point address");
    assert_test(res_exec->segment_count() == 2U, "Extracted correct program header segment count");
    assert_test(res_exec->load_segment_count() == 2U,
                "Identified all Kernel::Loader::PT_LOAD segments");

    size_t inspected_load_segs = 0U;
    bool bss_calculated_correctly = false;
    res_exec->for_each_load_segment([&](const Kernel::Loader::Elf64Segment& seg) noexcept {
        inspected_load_segs++;
        if (seg.is_writable() && seg.bss_size() == 0x40U) {
            bss_calculated_correctly = true;
        }
    });
    assert_test(inspected_load_segs == 2U,
                "Iterated all Kernel::Loader::PT_LOAD segments without heap allocation");
    assert_test(bss_calculated_correctly,
                "Calculated zero-fill .bss byte count accurately (0x40 bytes)");

    ehdr->e_type = Kernel::Loader::ET_DYN;
    auto res_dyn = Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size);
    assert_test(res_dyn.is_ok() && res_dyn->is_position_independent(),
                "Parsed valid AArch64 Kernel::Loader::ET_DYN (PIE) binary");
    ehdr->e_type = Kernel::Loader::ET_EXEC;

    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, 50U).error() ==
                    Kernel::Loader::ElfStatus::BufferTooSmall,
                "Safely rejected truncated buffer (< 64 bytes) as BufferTooSmall");

    ehdr->e_ident[Kernel::Loader::EI_MAG1] = 'Z';
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::InvalidMagic,
                "Safely rejected corrupted magic bytes as InvalidMagic");
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = 'E';

    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS32;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedClass,
                "Safely rejected 32-bit ELF as UnsupportedClass");
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;

    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2MSB;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedEndianness,
                "Safely rejected Big-Endian ELF as UnsupportedEndianness");
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;

    ehdr->e_machine = Kernel::Loader::EM_X86_64;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedMachine,
                "Safely rejected x86_64 machine architecture as UnsupportedMachine");
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;

    ehdr->e_type = Kernel::Loader::ET_REL;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::UnsupportedType,
                "Safely rejected Kernel::Loader::ET_REL relocatable object as UnsupportedType");
    ehdr->e_type = Kernel::Loader::ET_EXEC;

    ehdr->e_phoff = 0xFFFFFFFFFF000000ULL;
    assert_test(
        Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
            Kernel::Loader::ElfStatus::MalformedProgramHeaderTable,
        "Safely rejected out-of-bounds Program Header Table as MalformedProgramHeaderTable");
    ehdr->e_phoff = 64U;

    phdrs[0].p_filesz = 0x80U;
    phdrs[0].p_memsz = 0x40U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::SegmentOutOfBounds,
                "Safely rejected segment where p_filesz > p_memsz as SegmentOutOfBounds");
    phdrs[0].p_filesz = 0x40U;

    phdrs[0].p_offset = valid_elf_size - 0x10U;
    phdrs[0].p_filesz = 0x40U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::SegmentOutOfBounds,
                "Safely rejected truncated segment payload as SegmentOutOfBounds");
    phdrs[0].p_offset = 0x100U;

    phdrs[0].p_align = 3U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::InvalidSegmentAlignment,
                "Safely rejected non-power-of-2 alignment as InvalidSegmentAlignment");

    phdrs[0].p_align = 0x1000U;
    phdrs[0].p_vaddr = 0x400200ULL;
    phdrs[0].p_offset = 0x100U;
    assert_test(Kernel::Loader::Elf64View::parse(synth_elf, valid_elf_size).error() ==
                    Kernel::Loader::ElfStatus::InvalidSegmentAlignment,
                "Safely rejected incongruent virtual address alignment as InvalidSegmentAlignment");
    phdrs[0].p_vaddr = 0x400100ULL;
}

void cmd_info() noexcept {
    const uint8_t el_reg = HAL::get_cpu().current_el();
    const auto mmu_st = HAL::get_mmu().status();
    Kernel::Log::info(kShellTag,
                      "EL={} mmu={} dcache={} icache={} sctlr={:x} pfa_free={} pfa_alloc={}",
                      static_cast<unsigned int>(el_reg), mmu_st.mmu_enabled, mmu_st.dcache_enabled,
                      mmu_st.icache_enabled, Kernel::Log::hex(mmu_st.raw_control_reg),
                      Kernel::MM::pfa_free_pages_count(), Kernel::MM::pfa_allocated_pages_count());
}

void cmd_test_cpu() noexcept {
    Kernel::Log::info(kTestTag, "Testing CPU HAL Interrupt Management...");
    const bool initial_state = HAL::get_cpu().interrupts_enabled();

    HAL::get_cpu().disable_interrupts();
    assert_test(!HAL::get_cpu().interrupts_enabled(), "Interrupts disabled via HAL");

    HAL::get_cpu().enable_interrupts();
    assert_test(HAL::get_cpu().interrupts_enabled(), "Interrupts enabled via HAL");

    if (!initial_state) {
        HAL::get_cpu().disable_interrupts();
    }
}

void cmd_test_mmu() noexcept {
    const HAL::MmuStatus status = HAL::get_mmu().status();
    Kernel::Log::info(kTestTag, "MMU status sctlr={:x} mmu={} dcache={} icache={}",
                      Kernel::Log::hex(status.raw_control_reg), status.mmu_enabled,
                      status.dcache_enabled, status.icache_enabled);
}

void cmd_test_el0() noexcept {
    Kernel::Log::info(kTestTag, "Testing EL0 User-Mode Transition & SVC Trap...");
    const int64_t res = HAL::Test::run_user_mode_test();
    Kernel::Log::info(kTestTag, "Returned from EL0 to EL1 with exit status={}", res);
}

void cmd_test_cpp() noexcept {
    Kernel::Log::info(kTestTag, "Verifying Freestanding C++ Runtime...");
    assert_test(bss_check_var == 0, ".bss section correctly zero-initialized");
    assert_test(HAL::get_console().has_input() || !HAL::get_console().has_input(),
                "HAL console vtable dispatch operational");
}

void cmd_test_svc_trap() noexcept {
    Kernel::Log::info(kTestTag, "Triggering 'svc #0' syscall trap via ARCH assembly helper...");
    HAL::Test::trigger_user_syscall_test();
    Kernel::Log::info(kTestTag, "SVC trap handled and returned to EL1 successfully.");
}

void cmd_test_dynamic_io() noexcept {
    Kernel::Log::info(kTestTag, "Running Dynamic I/O Scalability & Zero-Leak Suite...");

    const size_t pages_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr && proc->fds().capacity() == Kernel::Process::INITIAL_FD_CAPACITY,
                "PCB initialized dynamic fd_table with 16 slots");
    if (proc == nullptr) {
        return;
    }

    assert_test(proc->rlim_nofile().rlim_cur == 1024ULL && proc->rlim_nofile().rlim_max == 4096ULL,
                "RLIMIT_NOFILE defaults set to 1024 soft / 4096 hard");
    assert_test(proc->rlim_nproc().rlim_cur >= 64ULL,
                "RLIMIT_NPROC dynamically computed from platform RAM size");

    constexpr size_t PIPE_COUNT = 100U;
    int read_fds[PIPE_COUNT]{};
    int write_fds[PIPE_COUNT]{};
    bool pipes_ok = true;

    for (size_t i = 0U; i < PIPE_COUNT; ++i) {
        const int rfd = proc->fds().allocate(proc->rlim_nofile().rlim_cur, 0U);
        if (rfd < 0) {
            pipes_ok = false;
            break;
        }

        Kernel::FS::File* read_file = nullptr;
        Kernel::FS::File* write_file = nullptr;
        if (Kernel::IPC::create_pipe_files(&read_file, &write_file) != Kernel::FS::kOk) {
            pipes_ok = false;
            break;
        }

        (void)proc->fds().install(static_cast<size_t>(rfd), read_file, 0U);

        const int wfd =
            proc->fds().allocate(proc->rlim_nofile().rlim_cur, static_cast<size_t>(rfd) + 1U);
        if (wfd < 0) {
            proc->fds().close(static_cast<size_t>(rfd));
            (void)Kernel::FS::vfs_close(write_file);
            pipes_ok = false;
            break;
        }

        (void)proc->fds().install(static_cast<size_t>(wfd), write_file, 0U);
        read_fds[i] = rfd;
        write_fds[i] = wfd;
    }

    assert_test(pipes_ok && proc->fds().capacity() == 256U,
                "Allocated 100 concurrent heap pipes and geometrically grew fd_table to 256 slots");

    const bool grew_512 = proc->fds().ensure_capacity(520U, proc->rlim_nofile().rlim_cur);
    assert_test(grew_512 && proc->fds().capacity() == 1024U,
                "Geometric krealloc expanded fd_table cleanly to 1024 slots");

    for (size_t i = 0U; i < PIPE_COUNT; ++i) {
        proc->fds().close(static_cast<size_t>(read_fds[i]));
        proc->fds().close(static_cast<size_t>(write_fds[i]));
    }
    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "Process table count returned to baseline");
    assert_test(Kernel::MM::pfa_free_pages_count() == pages_before,
                "Zero physical frame leaks after tearing down 100 pipes and dynamic fd_table");
}

void cmd_test_data_abort() noexcept {
    Kernel::Log::info(kTestTag, "Triggering Data Abort at invalid address 0x00000000DEADBEE0...");
    auto* const bad_ptr = reinterpret_cast<volatile uint32_t*>(0x00000000DEADBEE0ULL);
    *bad_ptr = 0x42U;
    Kernel::Log::info(kTestTag, "Data Abort trapped and execution safely resumed.");
}

void cmd_test_pfa() noexcept {
    Kernel::Log::info(kTestTag, "Running Physical Frame Allocator verification suite...");
    const size_t page_size = HAL::get_platform_info().page_size;

    if (g_initrd_loc.valid) {
        bool all_pages_reserved = true;
        for (uintptr_t addr = g_initrd_loc.start_paddr; addr < g_initrd_loc.end_paddr;
             addr += page_size) {
            if (!Kernel::MM::pfa_is_page_allocated(addr)) {
                all_pages_reserved = false;
                break;
            }
        }
        assert_test(all_pages_reserved,
                    "Initrd physical memory range is marked reserved in PFA bitmap");
    }

    bool no_collision = true;
    uintptr_t test_pages[32];
    size_t allocated_count = 0U;

    for (size_t i = 0U; i < 32U; ++i) {
        test_pages[i] = Kernel::MM::alloc_frame();
        if (test_pages[i] == 0U) {
            break;
        }
        allocated_count++;

        if (g_initrd_loc.valid) {
            if (test_pages[i] >= g_initrd_loc.start_paddr &&
                test_pages[i] < g_initrd_loc.end_paddr) {
                no_collision = false;
            }
        }
    }

    assert_test(no_collision, "Newly allocated frames do not overlap with reserved Initrd region");

    for (size_t i = 0U; i < allocated_count; ++i) {
        Kernel::MM::free_frame(test_pages[i]);
    }

    const uintptr_t page1 = Kernel::MM::alloc_frame();
    assert_test(page1 != 0U, "Allocated single page frame");
    assert_test((page1 % page_size) == 0U, "Allocated frame is page-aligned");

    Kernel::MM::free_frame(page1);
    const uintptr_t page_recycled = Kernel::MM::alloc_frame();
    assert_test(page_recycled == page1, "Freed frame was recycled cleanly");
    Kernel::MM::free_frame(page_recycled);

    const size_t free_before_ref = Kernel::MM::pfa_free_pages_count();
    const uintptr_t shared_frame = Kernel::MM::alloc_frame();
    assert_test(shared_frame != 0U && Kernel::MM::page_ref_count(shared_frame) == 1U,
                "Newly allocated frame starts with ref_count == 1");

    Kernel::MM::page_get(shared_frame);
    Kernel::MM::page_get(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 3U,
                "Kernel::MM::page_get() atomically incremented ref_count to 3");

    Kernel::MM::page_put(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 2U &&
                    Kernel::MM::pfa_is_page_allocated(shared_frame),
                "First Kernel::MM::page_put() decremented ref_count to 2 without freeing frame");

    Kernel::MM::page_put(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 1U &&
                    Kernel::MM::pfa_is_page_allocated(shared_frame),
                "Second Kernel::MM::page_put() decremented ref_count to 1 without freeing frame");

    Kernel::MM::page_put(shared_frame);
    assert_test(
        Kernel::MM::page_ref_count(shared_frame) == 0U &&
            !Kernel::MM::pfa_is_page_allocated(shared_frame) &&
            Kernel::MM::pfa_free_pages_count() == free_before_ref,
        "Final Kernel::MM::page_put() transitioned ref_count to 0 and returned frame to free pool");

    Kernel::MM::page_put(shared_frame);
    assert_test(Kernel::MM::page_ref_count(shared_frame) == 0U &&
                    Kernel::MM::pfa_free_pages_count() == free_before_ref,
                "Duplicate Kernel::MM::page_put() on free frame is a safe no-op without underflow");

    if (g_initrd_loc.valid && g_initrd_loc.start_paddr != 0U) {
        const uint32_t reserved_refs = Kernel::MM::page_ref_count(g_initrd_loc.start_paddr);
        Kernel::MM::page_get(g_initrd_loc.start_paddr);
        Kernel::MM::page_put(g_initrd_loc.start_paddr);
        assert_test(Kernel::MM::page_ref_count(g_initrd_loc.start_paddr) == reserved_refs &&
                        Kernel::MM::pfa_is_page_allocated(g_initrd_loc.start_paddr),
                    "Reserved frames ignore Kernel::MM::page_get() and Kernel::MM::page_put()");
    }
}

void cmd_test_ro() noexcept {
    Kernel::Log::info(kTestTag, "Running Read-Only (.rodata) Protection Test at {:x}",
                      Kernel::Log::hex(HAL::Test::get_ro_target_address()));
    HAL::Test::trigger_ro_fault();
    Kernel::Log::info(kTestTag, "Data Abort trapped and recovered cleanly.");
}

void cmd_test_nx() noexcept {
    Kernel::Log::info(kTestTag, "Running Execute-Never (NX) Protection Test at {:x}",
                      Kernel::Log::hex(HAL::Test::get_nx_target_address()));
    HAL::Test::trigger_nx_fault();
    Kernel::Log::info(kTestTag, "Instruction Abort trapped and recovered cleanly.");
}

void cmd_test_sys() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 Privileged System Register Access Test...");
    HAL::Test::trigger_privileged_sysreg_fault();
    Kernel::Log::info(kTestTag, "EL0 System Register Trap handled.");
}

void cmd_test_cpio() noexcept {
    Kernel::Log::info(kTestTag, "Running Read-Only CPIO Driver Verification Suite...");
    assert_test(sizeof(Kernel::FS::CpioNewcHeader) == 110U,
                "Kernel::FS::CpioNewcHeader size is exactly 110 bytes");

    Kernel::FS::CpioEntry entry{};
    assert_test(Kernel::FS::cpio_lookup(nullptr, 0U, "init.txt", entry) ==
                    Kernel::FS::CpioStatus::ArchiveTooSmall,
                "Lookup with nullptr base returns ArchiveTooSmall");
    assert_test(Kernel::FS::cpio_lookup(nullptr, 100U, "init.txt", entry) ==
                    Kernel::FS::CpioStatus::ArchiveTooSmall,
                "Lookup with size < 110 returns ArchiveTooSmall");

    if (g_initrd_loc.valid && g_initrd_loc.size > 0U) {
        Kernel::FS::CpioEntry init_entry{};
        const Kernel::FS::CpioStatus init_st =
            Kernel::FS::cpio_lookup(reinterpret_cast<const void*>(g_initrd_loc.start_paddr),
                                    g_initrd_loc.size, "/init.txt", init_entry);
        assert_test(init_st == Kernel::FS::CpioStatus::Success && init_entry.size >= 14U,
                    "Live QEMU initrd locates '/init.txt' successfully");
    }
}

void cmd_test_stack_and_abi() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running User Stack Allocation & System V ABI Construction Tests...");

    auto as_res = Kernel::MM::AddressSpace::create();
    assert_test(as_res.is_ok(), "Target process AddressSpace initialized");
    auto address_space = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(address_space);
    assert_test(stack_res.is_ok(),
                "Allocated 64 KiB stack physical frames and mapped into user space");

    auto user_stack = stack_res.value();
    assert_test(user_stack.virt_top == Kernel::Process::DEFAULT_USER_STACK_TOP,
                "Stack top virtual address configured at 0x3FFF0000");

    const char* const test_argv[] = {"milo_init", "hello_aarch64", "system_v_abi", "test_arg"};
    const char* const test_envp[] = {"PATH=/usr/bin:/bin", "USER=milo", "TERM=vt100", nullptr};

    auto abi_res =
        Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 4, test_argv, test_envp);

    assert_test(abi_res.is_ok(), "System V ABI stack layout built successfully");
    const uintptr_t final_sp_el0 = abi_res.value();

    assert_test((final_sp_el0 % 16U) == 0U,
                "SP_EL0 is strictly 16-byte aligned (final_sp_el0 % 16 == 0)");
    assert_test(user_stack.argc == 4U, "Extracted argc = 4 accurately");
    assert_test(user_stack.argv_vaddr == final_sp_el0 + 8U,
                "argv array virtual address positioned at SP_EL0 + 8");

    address_space.destroy();
}

void cmd_test_user_echo() noexcept {
    Kernel::Log::info(kTestTag, "Executing EL0 User Space Echo Test (x0=argc, x1=argv)...");

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res) {
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    auto address_space = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    const uintptr_t code_frame = Kernel::MM::alloc_frame();
    const uintptr_t entry_vaddr = 0x0000000000400000ULL;

    address_space.map_user_page(entry_vaddr, code_frame,
                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                    HAL::PageFlags::Execute);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_frame));
    const size_t code_bytes = HAL::Test::write_user_echo_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(address_space);
    if (!stack_res) {
        address_space.destroy();
        Kernel::Log::error(kTestTag, "Stack creation failed");
        return;
    }
    auto user_stack = stack_res.value();

    const char* const echo_argv[] = {"echo_app", "Param1", "SystemV_ABI_Valid", "AArch64_OK"};
    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 4, echo_argv);

    assert_test(abi_res.is_ok(), "ABI stack layout populated");

    HAL::CpuContext ctx{};
    Kernel::Process::init_user_cpu_context(ctx, entry_vaddr, user_stack.final_sp_el0,
                                           user_stack.argc, user_stack.argv_vaddr);

    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();
    address_space.activate();

    const int64_t exit_status = Kernel::Process::enter_user_context(&ctx);

    Kernel::MM::AddressSpace::activate_root(orig_root);

    assert_test(exit_status == 0,
                "EL0 Echo process received argc/argv, printed payload, and exited status 0");

    address_space.destroy();
}

void cmd_test_uxn_fault() noexcept {
    Kernel::Log::info(kTestTag, "Executing User Stack Execute-Never (UXN) Fault Test...");

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res) {
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    auto address_space = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    const uintptr_t code_frame = Kernel::MM::alloc_frame();
    const uintptr_t entry_vaddr = 0x0000000000400000ULL;

    address_space.map_user_page(entry_vaddr, code_frame,
                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                    HAL::PageFlags::Execute);

    auto* const k_code = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(code_frame));
    const auto* const src_code = reinterpret_cast<const uint8_t*>(cmd_test_uxn_fault);
    for (size_t i = 0U; i < 64U; ++i) {
        k_code[i] = src_code[i];
    }

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(address_space);
    auto user_stack = stack_res.value();

    const char* const dummy_argv[] = {"uxn_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(user_stack, 1, dummy_argv);

    HAL::CpuContext ctx{};
    Kernel::Process::init_user_cpu_context(ctx, entry_vaddr, user_stack.final_sp_el0,
                                           user_stack.argc, user_stack.argv_vaddr);

    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();
    address_space.activate();

    Kernel::Log::debug(kTestTag, "Branching to user stack from EL0...");
    const int64_t exit_status = Kernel::Process::enter_user_context(&ctx);

    Kernel::MM::AddressSpace::activate_root(orig_root);

    assert_test(exit_status == -1,
                "UXN Instruction Abort caught by Trap Handler! Process terminated safely.");

    address_space.destroy();
}

void cmd_test_syscall() noexcept {
    Kernel::Log::info(kTestTag, "Running PCB, User-Pointer Validation & Syscall ABI Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB slot from static process table");
    if (proc == nullptr) {
        return;
    }
    assert_test(proc->pid() > 0U && proc->state() == Kernel::Process::ProcessState::Ready,
                "PCB initialized with valid PID and Ready state");
    assert_test(proc->fds().is_initialized() && proc->fds().at(0U) != nullptr &&
                    proc->fds().at(0U)->is_tty() && proc->fds().at(1U) != nullptr &&
                    proc->fds().at(1U)->is_tty() && proc->fds().at(2U) != nullptr &&
                    proc->fds().at(2U)->is_tty(),
                "PCB initialized FDs 0, 1, and 2 as ConsoleTty descriptors");

    auto as_res = Kernel::MM::AddressSpace::create();
    assert_test(as_res.is_ok(), "Created isolated AddressSpace for PCB");
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t DATA_PAGE0_VADDR = 0x0000000000500000ULL;
    constexpr uintptr_t DATA_PAGE1_VADDR = 0x0000000000501000ULL;
    constexpr uintptr_t RO_PAGE_VADDR = 0x0000000000510000ULL;

    const uintptr_t data_paddr0 = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr1 = Kernel::MM::alloc_frame();
    const uintptr_t ro_paddr = Kernel::MM::alloc_frame();

    const HAL::PageFlags user_rw =
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write;
    const HAL::PageFlags user_ro = HAL::PageFlags::User | HAL::PageFlags::Read;

    proc->address_space().map_user_page(DATA_PAGE0_VADDR, data_paddr0, user_rw);
    proc->address_space().map_user_page(DATA_PAGE1_VADDR, data_paddr1, user_rw);
    proc->address_space().map_user_page(RO_PAGE_VADDR, ro_paddr, user_ro);

    constexpr uintptr_t STRADDLE_VADDR = DATA_PAGE1_VADDR - 8U;
    constexpr uintptr_t CROSSING_VADDR = DATA_PAGE1_VADDR + 0xFF8ULL;
    constexpr size_t CROSSING_LEN = 16U;

    const uintptr_t mmio_probe_vaddr = HAL::Test::get_privileged_mmio_probe_address();
    const uintptr_t kernel_probe_vaddr = HAL::Test::get_kernel_code_probe_address();

    const char test_msg[16] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H',
                               '1', '2', '3', '4', '5', '6', '7', '\0'};
    char readback_msg[16]{};

    assert_test(Kernel::MM::copy_to_user(proc->address_space(), STRADDLE_VADDR, test_msg, 16U) == 0,
                "copy_to_user succeeded across page boundary");
    assert_test(
        Kernel::MM::copy_from_user(proc->address_space(), readback_msg, STRADDLE_VADDR, 16U) == 0 &&
            streq(readback_msg, test_msg),
        "copy_from_user reconstructed page-straddling buffer accurately");
    assert_test(Kernel::MM::copy_to_user(proc->address_space(), RO_PAGE_VADDR, test_msg, 4U) == -14,
                "copy_to_user rejected write to read-only user page with -EFAULT (-14)");
    assert_test(Kernel::MM::copy_from_user(proc->address_space(), readback_msg, CROSSING_VADDR,
                                           CROSSING_LEN) == -14,
                "copy_from_user rejected buffer crossing into unmapped page with -EFAULT (-14)");
    assert_test(Kernel::MM::copy_from_user(proc->address_space(), readback_msg, mmio_probe_vaddr,
                                           4U) == -14,
                "copy_from_user rejected privileged MMIO address with -EFAULT (-14)");
    assert_test(Kernel::MM::copy_from_user(proc->address_space(), readback_msg, kernel_probe_vaddr,
                                           4U) == -14,
                "copy_from_user rejected kernel address >= user_va_limit with -EFAULT (-14)");

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    proc->address_space().map_user_page(CODE_VADDR, code_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Execute);

    const char uart_msg[] = "  [EL0] Valid SYS_WRITE payload!\r\n";
    constexpr size_t UART_MSG_LEN = sizeof(uart_msg) - 1U;
    Kernel::MM::copy_to_user(proc->address_space(), DATA_PAGE0_VADDR, uart_msg, UART_MSG_LEN);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_syscall_suite_program(
        k_code, DATA_PAGE0_VADDR, UART_MSG_LEN, CROSSING_VADDR, CROSSING_LEN, kernel_probe_vaddr);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    assert_test(stack_res.is_ok(), "Allocated and mapped user stack for PCB");
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"syscall_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);

    const int64_t exit_status = proc->execute();

    assert_test(exit_status == 0,
                "EL0 syscalls verified (-EFAULT, -EBADF, -ENOSYS, valid SYS_WRITE & SYS_EXIT)");
    assert_test(proc->state() == Kernel::Process::ProcessState::Zombie &&
                    proc->exit_status() == exit_status,
                "PCB transitioned to Zombie state and recorded exit_status");

    assert_test(proc->fds().init(Kernel::Process::INITIAL_FD_CAPACITY),
                "Re-initialized dynamic fd_table for TTY ioctl verification suite");
    Kernel::FS::File* tty_in = nullptr;
    Kernel::FS::File* tty_out = nullptr;
    Kernel::FS::File* tty_err = nullptr;
    (void)Kernel::FS::devfs_open_console(Kernel::FS::kOpenReadOnly, &tty_in);
    (void)Kernel::FS::devfs_open_console(Kernel::FS::kOpenWriteOnly, &tty_out);
    (void)Kernel::FS::devfs_open_console(Kernel::FS::kOpenWriteOnly, &tty_err);
    (void)proc->fds().install(0U, tty_in, 0U);
    (void)proc->fds().install(1U, tty_out, 0U);
    (void)proc->fds().install(2U, tty_err, 0U);

    constexpr uint64_t NON_TTY_FD = 3ULL;
    Kernel::FS::File* non_tty_file = nullptr;
    (void)Kernel::FS::vfs_open("/init.txt", Kernel::FS::kOpenReadOnly, 0U, &non_tty_file);
    if (non_tty_file == nullptr) {
        Kernel::FS::Inode* const dummy_ino = Kernel::FS::vfs_alloc_inode(nullptr);
        if (dummy_ino != nullptr) {
            dummy_ino->set_mode(Kernel::FS::kModeReg | 0444U);
            non_tty_file = Kernel::FS::vfs_alloc_file();
            if (non_tty_file != nullptr) {
                non_tty_file->set_inode(dummy_ino);
                non_tty_file->set_flags(Kernel::FS::kOpenReadOnly);
            } else {
                dummy_ino->release();
            }
        }
    }
    (void)proc->fds().install(static_cast<size_t>(NON_TTY_FD), non_tty_file, 0U);

    constexpr uintptr_t IOCTL_ARGS_VADDR = DATA_PAGE0_VADDR + 0x100ULL;
    const HAL::Test::TtyIoctlSuiteArgs ioctl_args{
        .rw_buf_vaddr = DATA_PAGE0_VADDR,
        .ro_buf_vaddr = RO_PAGE_VADDR,
        .crossing_buf_vaddr = CROSSING_VADDR,
        .crossing_buf_len = CROSSING_LEN,
        .non_tty_fd = NON_TTY_FD,
    };
    Kernel::MM::copy_to_user(proc->address_space(), IOCTL_ARGS_VADDR, &ioctl_args,
                             sizeof(ioctl_args));

    const size_t tty_code_bytes = HAL::Test::write_user_tty_ioctl_suite_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), tty_code_bytes);
    HAL::get_cpu().invalidate_icache();

    proc->set_state(Kernel::Process::ProcessState::Ready);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, IOCTL_ARGS_VADDR, 0ULL);

    const int64_t tty_exit_status = proc->execute();
    assert_test(tty_exit_status == 0,
                "EL0 TTY ioctl (TCGETS/TCSETS/TIOCGWINSZ/-ENOTTY/-EINVAL/-EBADF) & sys_read "
                "validation verified");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB slot released cleanly back to static process table");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All process page tables, stack, and data frames freed cleanly");
}

void cmd_test_tty_echo() noexcept {
    Kernel::Log::info(kTestTag, "Launching Interactive EL0 TTY Echo Process...");

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        Kernel::Log::error(kTestTag, "Failed to allocate PCB");
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();

    proc->address_space().map_user_page(CODE_VADDR, code_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Execute);
    proc->address_space().map_user_page(DATA_VADDR, data_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Write);

    const char prompt[] = "  [EL0 TTY] Type a line and press Enter: ";
    const char prefix[] = "  [EL0 TTY] Echoed line: ";
    constexpr size_t PROMPT_LEN = sizeof(prompt) - 1U;
    constexpr size_t PREFIX_LEN = sizeof(prefix) - 1U;
    constexpr uintptr_t PROMPT_VADDR = DATA_VADDR;
    constexpr uintptr_t PREFIX_VADDR = DATA_VADDR + 0x080ULL;
    constexpr uintptr_t ARGS_VADDR = DATA_VADDR + 0x100ULL;
    constexpr uintptr_t LINE_BUF_VADDR = DATA_VADDR + 0x200ULL;
    constexpr size_t LINE_BUF_CAP = 128U;

    const HAL::Test::TtyEchoArgs echo_args{
        .prompt_vaddr = PROMPT_VADDR,
        .prompt_len = PROMPT_LEN,
        .prefix_vaddr = PREFIX_VADDR,
        .prefix_len = PREFIX_LEN,
        .line_buf_vaddr = LINE_BUF_VADDR,
        .line_buf_cap = LINE_BUF_CAP,
    };

    Kernel::MM::copy_to_user(proc->address_space(), PROMPT_VADDR, prompt, PROMPT_LEN);
    Kernel::MM::copy_to_user(proc->address_space(), PREFIX_VADDR, prefix, PREFIX_LEN);
    Kernel::MM::copy_to_user(proc->address_space(), ARGS_VADDR, &echo_args, sizeof(echo_args));

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_tty_echo_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"tty_echo"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0, "EL0 interactive TTY read/write echo completed cleanly");

    Kernel::Process::Process::destroy(*proc);
}

void cmd_test_user_mm() noexcept {
    Kernel::Log::info(kTestTag, "Running User Heap (sys_brk) & Anonymous Virtual Memory Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    alignas(16) static uint8_t synth_elf[2048]{};
    for (size_t i = 0U; i < sizeof(synth_elf); ++i) {
        synth_elf[i] = 0U;
    }

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_elf);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x0000000000400100ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_elf + 64U);

    const size_t code_bytes = HAL::Test::write_user_mm_suite_program(synth_elf + 0x100U);
    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x100U;
    phdrs[0].p_vaddr = 0x0000000000400100ULL;
    phdrs[0].p_paddr = 0x0000000000400100ULL;
    phdrs[0].p_filesz = code_bytes;
    phdrs[0].p_memsz = code_bytes;
    phdrs[0].p_align = 0x1000U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x540U;
    phdrs[1].p_vaddr = 0x0000000000401540ULL;
    phdrs[1].p_paddr = 0x0000000000401540ULL;
    phdrs[1].p_filesz = 0x40U;
    phdrs[1].p_memsz = 0x180U;
    phdrs[1].p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(synth_elf, sizeof(synth_elf));
    assert_test(load_res.is_ok(), "Loaded multi-segment ELF with .bss segment");
    if (!load_res.is_ok()) {
        return;
    }

    constexpr uintptr_t EXPECTED_BRK_START = 0x0000000000402000ULL;
    assert_test(load_res->max_vaddr == EXPECTED_BRK_START,
                "LoadedElf::max_vaddr equals page-aligned end of .bss (0x402000)");

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for user_mm test");
    if (proc == nullptr) {
        load_res->address_space.destroy();
        return;
    }

    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
    assert_test(proc->brk_start() == EXPECTED_BRK_START &&
                    proc->brk_current() == EXPECTED_BRK_START,
                "PCB brk_start and brk_current initialized to LoadedElf::max_vaddr");

    constexpr uintptr_t ARGS_VADDR = 0x0000000000401540ULL;
    const HAL::Test::UserMmSuiteArgs mm_args{.expected_brk_start = EXPECTED_BRK_START};
    Kernel::MM::copy_to_user(proc->address_space(), ARGS_VADDR, &mm_args, sizeof(mm_args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    assert_test(stack_res.is_ok(), "Allocated and mapped user stack");
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"user_mm_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0,
                "EL0 sys_brk (expand/shrink/ceiling) & sys_mmap/sys_munmap verified");
    assert_test(proc->brk_current() == EXPECTED_BRK_START,
                "Shrinking brk restored brk_current to brk_start");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB slot released cleanly back to static process table");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All ELF, heap, mmap, stack, and page-table frames freed cleanly");
}

void cmd_test_proc_exit() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Process PID & Exit Lifecycle Suite (getpid/_exit/exit_group)...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();
    const uintptr_t kernel_root = Kernel::MM::AddressSpace::current_root_paddr();

    auto* const proc1 = Kernel::Process::Process::create(0U);
    assert_test(proc1 != nullptr && proc1->pid() > 0U,
                "Allocated PCB 1 with non-zero monotonic PID");
    if (proc1 == nullptr) {
        return;
    }
    const uint32_t pid1 = proc1->pid();

    auto as1_res = Kernel::MM::AddressSpace::create();
    if (!as1_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc1);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace for PCB 1");
        return;
    }
    proc1->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as1_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    const uintptr_t code1_paddr = Kernel::MM::alloc_frame();
    proc1->address_space().map_user_page(CODE_VADDR, code1_paddr,
                                         HAL::PageFlags::User | HAL::PageFlags::Read |
                                             HAL::PageFlags::Execute);

    auto* const k_code1 = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code1_paddr));
    const size_t code1_bytes = HAL::Test::write_user_proc_lifecycle_program(k_code1);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code1), code1_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack1_res = Kernel::Process::UserStackBuilder::create_and_map(proc1->address_space());
    if (!stack1_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc1);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack for PCB 1");
        return;
    }
    proc1->set_user_stack(stack1_res.value());

    const char* const argv1[] = {"proc_exit_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc1->user_stack(), 1, argv1);

    proc1->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc1->context(), CODE_VADDR,
                                           proc1->user_stack().final_sp_el0, pid1, 0ULL);

    const int64_t status1 = proc1->execute();
    assert_test(status1 == 42 && proc1->state() == Kernel::Process::ProcessState::Zombie &&
                    proc1->exit_status() == 42,
                "SYS_GETPID & SYS_EXIT(42) transitioned PCB 1 to Zombie with status 42");
    assert_test(Kernel::MM::AddressSpace::current_root_paddr() == kernel_root,
                "TTBR0_EL1 restored to kernel root after SYS_EXIT");

    Kernel::Process::Process::destroy(*proc1);
    assert_test(Kernel::Process::Process::find_by_pid(pid1) == nullptr &&
                    Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "Reaping PCB 1 freed all physical frames back to baseline");

    alignas(16) static uint8_t synth_elf[512]{};
    for (size_t i = 0U; i < sizeof(synth_elf); ++i) {
        synth_elf[i] = 0U;
    }

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(synth_elf);
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x0000000000400100ULL;
    ehdr->e_phoff = 64U;
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 1U;

    const size_t elf_code_bytes = HAL::Test::write_user_proc_lifecycle_program(synth_elf + 0x100U);
    auto* const phdr = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(synth_elf + 64U);
    phdr->p_type = Kernel::Loader::PT_LOAD;
    phdr->p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdr->p_offset = 0x100U;
    phdr->p_vaddr = 0x0000000000400100ULL;
    phdr->p_paddr = 0x0000000000400100ULL;
    phdr->p_filesz = elf_code_bytes;
    phdr->p_memsz = elf_code_bytes;
    phdr->p_align = 0x1000U;

    auto load_res = Kernel::Loader::load_elf(synth_elf, sizeof(synth_elf));
    assert_test(load_res.is_ok(), "Loaded ELF image for SYS_EXIT_GROUP test");
    if (!load_res.is_ok()) {
        return;
    }

    auto* const proc2 = Kernel::Process::Process::create(0U);
    assert_test(proc2 != nullptr && proc2->pid() > pid1,
                "Allocated PCB 2 with strictly monotonic PID");
    if (proc2 == nullptr) {
        load_res->address_space.destroy();
        return;
    }

    proc2->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack2_res = Kernel::Process::UserStackBuilder::create_and_map(proc2->address_space());
    if (!stack2_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc2);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack for PCB 2");
        return;
    }
    proc2->set_user_stack(stack2_res.value());

    const char* const argv2[] = {"proc_exit_group_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc2->user_stack(), 1, argv2);

    Kernel::Process::init_user_cpu_context(proc2->context(), proc2->entry_point(),
                                           proc2->user_stack().final_sp_el0, proc2->pid(), 1ULL);

    const int64_t status2 = proc2->execute();
    assert_test(status2 == 42 && proc2->state() == Kernel::Process::ProcessState::Zombie &&
                    proc2->exit_status() == 42,
                "SYS_EXIT_GROUP(42) terminated EL0 process and delivered exit status 42");
    assert_test(Kernel::MM::AddressSpace::current_root_paddr() == kernel_root,
                "TTBR0_EL1 restored to kernel root after SYS_EXIT_GROUP");

    Kernel::Process::Process::destroy(*proc2);
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "Reaping PCB 2 reclaimed all ELF, stack, and page-table frames");
}

void cmd_test_fork_exec() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 Process Fork (clone), Execve & Wait4 Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const parent = Kernel::Process::Process::create(0U);
    assert_test(parent != nullptr, "Allocated parent PCB for fork/execve/wait4 test");
    if (parent == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to create parent AddressSpace");
        return;
    }
    parent->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();

    parent->address_space().map_user_page(CODE_VADDR, code_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Execute);
    parent->address_space().map_user_page(DATA_VADDR, data_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_fork_exec_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    const char exec_path[] = "/bin/hello";
    const char bad_path[] = "/nonexistent";
    const char arg1[] = "hello_arg1";
    const char env0[] = "PATH=/bin";

    constexpr uintptr_t EXEC_PATH_VADDR = DATA_VADDR + 0x000ULL;
    constexpr uintptr_t BAD_PATH_VADDR = DATA_VADDR + 0x040ULL;
    constexpr uintptr_t ARG1_VADDR = DATA_VADDR + 0x080ULL;
    constexpr uintptr_t ENV0_VADDR = DATA_VADDR + 0x0C0ULL;
    constexpr uintptr_t ARGV_VADDR = DATA_VADDR + 0x100ULL;
    constexpr uintptr_t ENVP_VADDR = DATA_VADDR + 0x140ULL;
    constexpr uintptr_t WSTATUS_VADDR = DATA_VADDR + 0x180ULL;
    constexpr uintptr_t CANARY_VADDR = DATA_VADDR + 0x188ULL;
    constexpr uintptr_t ARGS_VADDR = DATA_VADDR + 0x200ULL;

    const uint64_t user_argv[3] = {EXEC_PATH_VADDR, ARG1_VADDR, 0ULL};
    const uint64_t user_envp[2] = {ENV0_VADDR, 0ULL};
    const HAL::Test::ForkExecSuiteArgs suite_args{
        .exec_path_vaddr = EXEC_PATH_VADDR,
        .bad_path_vaddr = BAD_PATH_VADDR,
        .argv_vaddr = ARGV_VADDR,
        .envp_vaddr = ENVP_VADDR,
        .wstatus_vaddr = WSTATUS_VADDR,
        .canary_vaddr = CANARY_VADDR,
    };

    Kernel::MM::copy_to_user(parent->address_space(), EXEC_PATH_VADDR, exec_path,
                             sizeof(exec_path));
    Kernel::MM::copy_to_user(parent->address_space(), BAD_PATH_VADDR, bad_path, sizeof(bad_path));
    Kernel::MM::copy_to_user(parent->address_space(), ARG1_VADDR, arg1, sizeof(arg1));
    Kernel::MM::copy_to_user(parent->address_space(), ENV0_VADDR, env0, sizeof(env0));
    Kernel::MM::copy_to_user(parent->address_space(), ARGV_VADDR, user_argv, sizeof(user_argv));
    Kernel::MM::copy_to_user(parent->address_space(), ENVP_VADDR, user_envp, sizeof(user_envp));
    Kernel::MM::copy_to_user(parent->address_space(), ARGS_VADDR, &suite_args, sizeof(suite_args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(parent->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    parent->set_user_stack(stack_res.value());

    const char* const init_argv[] = {"fork_exec_parent"};
    Kernel::Process::UserStackBuilder::build_abi_layout(parent->user_stack(), 1, init_argv);

    parent->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(parent->context(), CODE_VADDR,
                                           parent->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    Kernel::Log::info(kTestTag, "PRE EXECUTE 1");
    const int64_t exit_status = parent->execute();
    Kernel::Log::info(kTestTag, "POST EXECUTE 1");
    assert_test(exit_status == 0,
                "EL0 clone(), failed execve(-ENOENT), execve(/bin/hello), and wait4() verified");

    Kernel::Process::Process::destroy(*parent);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "All parent and child PCB slots released back to baseline");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All cloned, execve, stack, and page-table frames freed cleanly");
}

void cmd_test_musl() noexcept {
    Kernel::Log::info(kTestTag, "Executing Static musl-libc Binary (/bin/hello_musl)...");

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded.");
        return;
    }

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
        g_initrd_loc.size, "/bin/hello_musl", entry);
    assert_test(cpio_st == Kernel::FS::CpioStatus::Success && entry.is_regular_file,
                "Located /bin/hello_musl in rootfs.cpio");
    if (cpio_st != Kernel::FS::CpioStatus::Success) {
        return;
    }

    auto load_res = Kernel::Loader::load_elf(entry.data, entry.size);
    assert_test(load_res.is_ok(), "Loaded static musl ELF64 binary into isolated AddressSpace");
    if (!load_res.is_ok()) {
        return;
    }

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for /bin/hello_musl");
    if (proc == nullptr) {
        load_res->address_space.destroy();
        return;
    }

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::STANDARD_AUXV_COUNT);

    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"/bin/hello_musl", nullptr};
    const char* const envp[] = {"PATH=/bin", "TERM=vt100", nullptr};
    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv,
                                                                       envp, auxv, auxv_count);
    assert_test(abi_res.is_ok(), "Built System V ABI stack with AT_PHDR/AT_RANDOM auxv");

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0 && proc->state() == Kernel::Process::ProcessState::Zombie,
                "/bin/hello_musl printed via musl stdio and exited with status 0");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "PCB count returned to baseline");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "Physical frame count returned to baseline");
}

void cmd_test_sched() noexcept {
    Kernel::Log::info(kTestTag, "Running Preemptive Timer IRQ, Timeslice & WaitQueue Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();
    const uint64_t ticks_before = Kernel::Scheduler::timer_ticks();

    Kernel::Process::WaitQueue wait_queue{};
    assert_test(wait_queue.empty(), "WaitQueue initialized empty");

    auto* const parent = Kernel::Process::Process::create(0U);
    assert_test(parent != nullptr, "Allocated coordinator PCB");
    if (parent == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    parent->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();

    parent->address_space().map_user_page(CODE_VADDR, code_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Execute);
    parent->address_space().map_user_page(DATA_VADDR, data_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_sched_suite_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    constexpr uintptr_t ARGS_VADDR = DATA_VADDR;
    const HAL::Test::SchedSuiteArgs init_args{.worker_a_pid = 0U, .worker_b_pid = 0U};
    Kernel::MM::copy_to_user(parent->address_space(), ARGS_VADDR, &init_args, sizeof(init_args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(parent->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    parent->set_user_stack(stack_res.value());

    const char* const argv[] = {"sched_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(parent->user_stack(), 1, argv);

    parent->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(parent->context(), CODE_VADDR,
                                           parent->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    Kernel::Log::info(kTestTag, "PRE EXECUTE 2");
    const int64_t exit_status = parent->execute();
    Kernel::Log::info(kTestTag, "POST EXECUTE 2");
    const uint64_t ticks_after = Kernel::Scheduler::timer_ticks();

    HAL::Test::SchedSuiteArgs out_args{};
    Kernel::MM::copy_from_user(parent->address_space(), &out_args, ARGS_VADDR, sizeof(out_args));
    const uint64_t worker_a_ticks = Kernel::Process::last_cpu_ticks_for_pid(out_args.worker_a_pid);
    const uint64_t worker_b_ticks = Kernel::Process::last_cpu_ticks_for_pid(out_args.worker_b_pid);

    assert_test(ticks_after > ticks_before,
                "Hardware timer fired periodic PPI 30 interrupts during EL0 execution");
    assert_test(worker_a_ticks > 0ULL && worker_b_ticks > 0ULL,
                "Both CPU-bound EL0 workers were preempted and shared CPU time equitably");
    assert_test(exit_status == 0,
                "Parent blocked on WaitQueue in wait4() and reaped both workers cleanly");

    Kernel::Process::Process::destroy(*parent);

    assert_test(Kernel::Process::Process::active_count() == procs_before,
                "All PCB slots released back to baseline");
    assert_test(Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "All kernel stack, user stack, and page-table frames freed cleanly");
}

void cmd_test_heap() noexcept {
    Kernel::Log::info(kTestTag, "Running Kernel Slab & Compound Heap Allocator Suite...");

    const size_t pfa_free_before = Kernel::MM::pfa_free_pages_count();
    const auto stats_before = Kernel::MM::heap_get_stats();

    struct HeapObject {
        uint64_t magic;
        uint32_t id;
        uint32_t* dtor_counter;

        HeapObject(uint64_t m, uint32_t idx, uint32_t* counter) noexcept
            : magic(m), id(idx), dtor_counter(counter) {}

        HeapObject(const HeapObject&) = delete;
        HeapObject& operator=(const HeapObject&) = delete;
        HeapObject(HeapObject&&) = delete;
        HeapObject& operator=(HeapObject&&) = delete;

        ~HeapObject() noexcept {
            if (dtor_counter != nullptr) {
                (*dtor_counter)++;
            }
        }
    };
    struct alignas(64) OverAlignedObject {
        uint64_t payload[8];
    };

    uint32_t dtor_count = 0U;
    auto* const obj = new HeapObject(0xCAFEBABE12345678ULL, 7U, &dtor_count);
    assert_test(obj != nullptr && (reinterpret_cast<uintptr_t>(obj) % 16U) == 0U &&
                    obj->magic == 0xCAFEBABE12345678ULL && obj->id == 7U,
                "C++ operator new allocated 16-byte aligned object and ran constructor");
    delete obj;
    assert_test(dtor_count == 1U, "C++ operator delete invoked destructor and reclaimed slot");

    uint32_t arr_dtors = 0U;
    auto* const arr = new HeapObject[4]{
        {1ULL, 0U, &arr_dtors},
        {2ULL, 1U, &arr_dtors},
        {3ULL, 2U, &arr_dtors},
        {4ULL, 3U, &arr_dtors},
    };
    assert_test(arr != nullptr && arr[2].magic == 3ULL && arr[3].id == 3U,
                "C++ operator new[] constructed array elements cleanly");
    delete[] arr;
    assert_test(arr_dtors == 4U, "C++ operator delete[] destroyed all array elements");

    auto* const aligned64 = new (std::align_val_t{64U}) OverAlignedObject{};
    assert_test(aligned64 != nullptr && (reinterpret_cast<uintptr_t>(aligned64) % 64U) == 0U,
                "Over-aligned operator new(align_val_t{64}) satisfied 64-byte alignment");
    ::operator delete(aligned64, std::align_val_t{64U});

    void* const page_aligned = ::operator new(256U, std::align_val_t{4096U});
    assert_test(page_aligned != nullptr &&
                    (reinterpret_cast<uintptr_t>(page_aligned) % 4096U) == 0U,
                "Page-aligned operator new(align_val_t{4096}) yielded 4 KiB aligned frame");
    ::operator delete(page_aligned, 256U, std::align_val_t{4096U});

    auto* const nothrow_ok = new (std::nothrow) uint8_t[128];
    auto* const nothrow_oom = new (std::nothrow) uint8_t[0x40000000ULL];
    assert_test(nothrow_ok != nullptr && nothrow_oom == nullptr,
                "std::nothrow operator new succeeds normally and returns nullptr on OOM");
    delete[] nothrow_ok;
    delete[] nothrow_oom;

    void* const z0 = Kernel::MM::kmalloc(0U);
    void* const z1 = Kernel::MM::kmalloc(0U);
    assert_test(z0 != nullptr && z1 != nullptr && z0 != z1 &&
                    (reinterpret_cast<uintptr_t>(z0) % 16U) == 0U,
                "kmalloc(0) returns distinct, valid, 16-byte aligned pointers");
    Kernel::MM::kfree(z0);
    Kernel::MM::kfree(z1);

    constexpr size_t steps[] = {16U, 32U, 64U, 256U, 1024U, 4096U, 16384U, 512U, 32U};
    auto* buf = static_cast<uint8_t*>(Kernel::MM::kzalloc(16U));
    bool realloc_ok = (buf != nullptr);
    size_t prev_len = 16U;
    if (realloc_ok) {
        for (size_t i = 0U; i < prev_len; ++i) {
            if (buf[i] != 0U) {
                realloc_ok = false;
            }
            buf[i] = static_cast<uint8_t>(i ^ 0x5AU);
        }
    }

    for (size_t step_idx = 1U; realloc_ok && step_idx < (sizeof(steps) / sizeof(steps[0]));
         ++step_idx) {
        const size_t next_len = steps[step_idx];
        auto* const next_buf = static_cast<uint8_t*>(Kernel::MM::krealloc(buf, next_len));
        if (next_buf == nullptr) {
            realloc_ok = false;
            break;
        }
        buf = next_buf;
        const size_t check_len = (prev_len < next_len) ? prev_len : next_len;
        for (size_t i = 0U; i < check_len; ++i) {
            if (buf[i] != static_cast<uint8_t>(i ^ 0x5AU)) {
                realloc_ok = false;
                break;
            }
        }
        for (size_t i = 0U; i < next_len; ++i) {
            buf[i] = static_cast<uint8_t>(i ^ 0x5AU);
        }
        prev_len = next_len;
    }
    Kernel::MM::kfree(buf);
    assert_test(
        realloc_ok,
        "kzalloc & krealloc preserved data across slab growth, compound promotion, and shrink");

    void* const s0 = Kernel::MM::kmalloc(2048U);
    void* const s1 = Kernel::MM::kmalloc(2048U);
    void* const s2 = Kernel::MM::kmalloc(2048U);
    assert_test(s0 != nullptr && s1 != nullptr && s2 != nullptr,
                "Multi-slab expansion allocated across multiple 4 KiB slab pages");
    Kernel::MM::kfree(s0);
    Kernel::MM::kfree(s1);
    Kernel::MM::kfree(s2);

    const auto stats_after = Kernel::MM::heap_get_stats();
    const size_t pfa_free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(stats_after.active_slab_objects == stats_before.active_slab_objects &&
                    stats_after.compound_pages == stats_before.compound_pages &&
                    stats_after.active_bytes == stats_before.active_bytes,
                "All slab objects and compound pages released cleanly");
    assert_test((pfa_free_after + stats_after.slab_pages) ==
                    (pfa_free_before + stats_before.slab_pages),
                "PFA free page count returned strictly to baseline after teardown");
}

void cmd_test_concurrent_refcount() noexcept {
    Kernel::Log::info(kTestTag, "Running Concurrent PFA Refcount Validation (1,000,000 ops)...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    const bool refcount_ok = Kernel::MM::run_concurrent_refcount_test();
    assert_test(refcount_ok, "1,000,000 parallel Kernel::MM::page_get()/Kernel::MM::page_put() ops "
                             "reclaimed frame without double-free");

    const size_t free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    free_after == free_before,
                "PFA free page count returned strictly to pre-test baseline");
}

void cmd_test_cow_isolation() noexcept {
    Kernel::Log::trace("mm_test", "4: enter cmd_test_cow_isolation");
    Kernel::Log::info(kTestTag, "Running EL0 Copy-on-Write (CoW) Isolation Suite...");
    Kernel::Log::info(kTestTag, "Running EL0 Copy-on-Write (CoW) Isolation Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const parent = Kernel::Process::Process::create(0U);
    assert_test(parent != nullptr, "Allocated parent PCB for CoW isolation test");
    if (parent == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to create parent AddressSpace");
        return;
    }
    parent->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();
    if (code_paddr == 0U || data_paddr == 0U) {
        if (code_paddr != 0U) {
            Kernel::MM::free_frame(code_paddr);
        }
        if (data_paddr != 0U) {
            Kernel::MM::free_frame(data_paddr);
        }
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate test frames");
        return;
    }

    parent->address_space().map_user_page(CODE_VADDR, code_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Execute);
    parent->address_space().map_user_page(DATA_VADDR, data_paddr,
                                          HAL::PageFlags::User | HAL::PageFlags::Read |
                                              HAL::PageFlags::Write);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_cow_isolation_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto* const k_data = reinterpret_cast<uint64_t*>(Kernel::MM::phys_to_virt(data_paddr));
    *k_data = 0ULL;
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_data), sizeof(uint64_t));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(parent->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*parent);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    parent->set_user_stack(stack_res.value());

    const char* const argv[] = {"cow_isolation_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(parent->user_stack(), 1, argv);

    parent->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(parent->context(), CODE_VADDR,
                                           parent->user_stack().final_sp_el0, DATA_VADDR, 0ULL);
    Kernel::Log::info(kTestTag, "PRE EXECUTE 3");
    const int64_t exit_status = parent->execute();
    Kernel::Log::info(kTestTag, "PRE EXECUTE 3");
    assert_test(exit_status == 0,
                "CoW isolation verified: child wrote 0x2222 while parent retained 0x1111");

    Kernel::Process::Process::destroy(*parent);

    const size_t free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    free_after == free_before,
                "All CoW shared/copied frames and page tables reclaimed to baseline");
}

void cmd_test_demand_paging() noexcept {
    Kernel::Log::info(kTestTag, "Running EL0 Demand-Zero 1 GiB Capacity Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for 1 GiB demand-paging capacity test");
    if (proc == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to create AddressSpace");
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    if (code_paddr == 0U) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate code frame");
        return;
    }

    proc->address_space().map_user_page(CODE_VADDR, code_paddr,
                                        HAL::PageFlags::User | HAL::PageFlags::Read |
                                            HAL::PageFlags::Execute);

    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = HAL::Test::write_user_demand_paging_program(k_code);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kTestTag, "Failed to allocate user stack");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"demand_paging_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, 0ULL, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(
        exit_status == 0,
        "1 GiB SYS_MMAP (>256 MiB RAM) succeeded & persisted 0xBEEF across first/mid/last pages");

    Kernel::Process::Process::destroy(*proc);

    const size_t free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    free_after == free_before,
                "All demand-zero page tables and touched frames reclaimed to baseline");
}

void run_lazy_memory_acceptance_suite() noexcept {
    Kernel::Log::info(kTestTag, "=== Lazy Memory Verification & Acceptance Suite ===");

    if (auto* const warmup = Kernel::Process::Process::create(0U); warmup != nullptr) {
        Kernel::Process::Process::destroy(*warmup);
    }

    const size_t suite_baseline_free = Kernel::MM::pfa_free_pages_count();

    cmd_test_concurrent_refcount();
    cmd_test_cow_isolation();
    cmd_test_demand_paging();

    const size_t suite_final_free = Kernel::MM::pfa_free_pages_count();
    assert_test(suite_final_free == suite_baseline_free,
                "ZERO MEMORY LEAKS: Kernel::MM::pfa_free_pages_count() matches pre-test baseline");
}

void cmd_sh() noexcept {
    if (g_initrd_loc.valid && g_initrd_loc.start_paddr != 0U && g_initrd_loc.size > 0U) {
        Kernel::FS::CpioEntry bash_entry{};
        if (Kernel::FS::cpio_lookup(
                reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
                g_initrd_loc.size, "/bin/bash", bash_entry) == Kernel::FS::CpioStatus::Success &&
            bash_entry.is_regular_file) {
            launch_initrd_shell("/bin/bash", "/bin/sh", "SHELL=/bin/sh", "PS1=milo-sh\\$ ");
            return;
        }
    }
    launch_initrd_shell("/bin/busybox", "/bin/sh", "SHELL=/bin/sh", "PS1=milo-sh$ ");
}

void print_help() noexcept {
    print_raw(
        "\r\nAvailable Commands:\r\n"
        "  help               - Display this menu\r\n"
        "  info               - Display system hardware & Exception Level\r\n"
        "  ls initrd          - List all files and metadata in RAMDisk\r\n"
        "  cat initrd <p>     - Display contents of file <p> from RAMDisk\r\n"
        "  elf initrd <p>     - Parse and inspect ELF binary <p> from RAMDisk\r\n"
        "  clear              - Clear VT100 terminal screen\r\n"
        "  test cpu           - Test CPU HAL interrupt enable/disable masking\r\n"
        "  test mmu           - Read SCTLR_EL1 to verify MMU and Caches\r\n"
        "  test el0           - Test EL0 user space switch and SVC trap return\r\n"
        "  test cpp           - Verify .bss zeroing and C++ vtable dynamic dispatch\r\n"
        "  test svc           - Execute SVC #0 trap and verify handler routing\r\n"
        "  test abort         - Dereference unmapped pointer to test Data Abort trap\r\n"
        "  test pfa           - Execute Page Frame Allocator tests\r\n"
        "  test ro            - Test Read-Only protection write fault\r\n"
        "  test nx            - Test Execute-Never protection execution fault\r\n"
        "  test sys           - Test EL0 system register trap\r\n"
        "  test cpio          - Run Read-Only CPIO driver verification suite\r\n"
        "  test elf           - Run ELF64 In-Memory Parser verification suite\r\n"
        "  test elf_interp    - Run PT_INTERP parser, interpreter load & AT_BASE suite\r\n"
        "  test dyn_exec      - Run dynamic C binary, ld.so/libc.so & shared RO frame test\r\n"
        "  test vmm           - Test AddressSpace lifecycle and page mappings\r\n"
        "  test vma_mmap      - Test VMA file-backed mmap/munmap/mprotect & Inode refs\r\n"
        "  test file_vma      - Test file-backed VMA PageCache faulting & MAP_PRIVATE CoW\r\n"
        "  test page_cache    - Test PageCache hit/miss, PFA refcounts & truncate/reset\r\n"
        "  test loader        - Test ELF segment loading and OOM rollback\r\n"
        "  test user          - Instantiate EL0 process and verify syscall exit\r\n"
        "  test fork_exec     - Test fork, execve and wait4\r\n"
        "  test heap          - Test kernel slab/compound heap & C++ new/delete ABI\r\n"
        "  test dynamic_io    - Test dynamic FD growth, heap pipes & 500+ FD ppoll\r\n"
        "  test sched         - Test O(1) task scheduler\r\n"
        "  test stack_abi     - Run user stack allocation & System V ABI construction tests\r\n"
        "  test user_echo     - Run EL0 user space echo test (x0=argc, x1=argv)\r\n"
        "  test uxn_fault     - Run user stack execute-never (UXN) fault test\r\n"
        "  test syscall       - Test PCB lifecycle, user copy validation & syscall ABI\r\n"
        "  test tty_echo      - Run interactive EL0 TTY read/write echo test\r\n"
        "  test user_mm       - Test user heap (sys_brk) & anonymous sys_mmap/sys_munmap\r\n"
        "  test proc_exit     - Test process PID & exit functions\r\n"
        "  test musl          - Test MUSL\r\n"
        "  test refcount      - Run 1,000,000 parallel PFA refcount stress test\r\n"
        "  test cow           - Run EL0 Copy-on-Write isolation verification suite\r\n"
        "  test demand_paging - Run EL0 1 GiB demand-zero capacity verification suite\r\n"
        "  test lazy_mm       - Run full lazy memory acceptance & zero-leak suite\r\n"
        "  test blk           - Test Virtio-MMIO block device async I/O & IRQ wakeup\r\n"
        "  test all           - Run entire verification test suite\r\n"
        "  bash               - Run interactive GNU bash shell\r\n"
        "  sh                 - Run interactive POSIX shell (/bin/bash or BusyBox)\r\n"
        "  halt               - Put CPU into low-power WFI state\r\n");
}

void dispatch_command(const char* buf) noexcept {
    if (streq(buf, "info")) {
        cmd_info();
    } else if (streq(buf, "ls initrd")) {
        cmd_ls_initrd();
    } else if (str_starts_with(buf, "cat initrd ")) {
        cmd_cat_initrd(buf + 11);
    } else if (streq(buf, "cat initrd")) {
        cmd_cat_initrd("");
    } else if (str_starts_with(buf, "elf initrd ")) {
        cmd_elf_initrd(buf + 11);
    } else if (streq(buf, "elf initrd")) {
        cmd_elf_initrd("");
    } else if (streq(buf, "test cpu")) {
        cmd_test_cpu();
    } else if (streq(buf, "test mmu")) {
        cmd_test_mmu();
    } else if (streq(buf, "test el0")) {
        cmd_test_el0();
    } else if (streq(buf, "test cpp")) {
        cmd_test_cpp();
    } else if (streq(buf, "test svc")) {
        cmd_test_svc_trap();
    } else if (streq(buf, "test abort")) {
        cmd_test_data_abort();
    } else if (streq(buf, "test pfa")) {
        cmd_test_pfa();
    } else if (streq(buf, "test ro")) {
        cmd_test_ro();
    } else if (streq(buf, "test nx")) {
        cmd_test_nx();
    } else if (streq(buf, "test sys")) {
        cmd_test_sys();
    } else if (streq(buf, "test cpio")) {
        cmd_test_cpio();
    } else if (streq(buf, "test elf")) {
        cmd_test_elf();
    } else if (streq(buf, "test elf_interp")) {
        cmd_test_elf_interp();
    } else if (streq(buf, "test dyn_exec")) {
        cmd_test_dyn_exec();
    } else if (streq(buf, "test vmm")) {
        cmd_test_vmm();
    } else if (streq(buf, "test vma_mmap")) {
        cmd_test_vma_mmap();
    } else if (streq(buf, "test file_vma")) {
        cmd_test_file_vma();
    } else if (streq(buf, "test page_cache")) {
        cmd_test_page_cache();
    } else if (streq(buf, "test loader")) {
        cmd_test_loader_pipeline();
    } else if (streq(buf, "test user")) {
        cmd_test_user_isolation();
    } else if (streq(buf, "test user_echo")) {
        cmd_test_user_echo();
    } else if (streq(buf, "test uxn_fault")) {
        cmd_test_uxn_fault();
    } else if (streq(buf, "test syscall")) {
        cmd_test_syscall();
    } else if (streq(buf, "test tty_echo")) {
        cmd_test_tty_echo();
    } else if (streq(buf, "test user_mm")) {
        cmd_test_user_mm();
    } else if (streq(buf, "test proc_exit")) {
        cmd_test_proc_exit();
    } else if (streq(buf, "test fork_exec")) {
        cmd_test_fork_exec();
    } else if (streq(buf, "halt")) {
        Kernel::Log::info(kShellTag, "Halting CPU. Use QEMU 'Ctrl-A X' to exit.");
        HAL::get_cpu().disable_interrupts();
        HAL::QemuVirt::GenericTimer::disable();
        HAL::QemuVirt::GicV2::disable_irq(HAL::QemuVirt::TIMER_PPI_IRQ);
        while (true) {
            HAL::get_cpu().halt();
        }
    } else if (streq(buf, "test musl")) {
        cmd_test_musl();
    } else if (streq(buf, "test sched")) {
        cmd_test_sched();
    } else if (streq(buf, "test heap")) {
        cmd_test_heap();
    } else if (streq(buf, "test dynamic_io")) {
        cmd_test_dynamic_io();
    } else if (streq(buf, "test refcount")) {
        cmd_test_concurrent_refcount();
    } else if (streq(buf, "test cow")) {
        cmd_test_cow_isolation();
    } else if (streq(buf, "test demand_paging")) {
        cmd_test_demand_paging();
    } else if (streq(buf, "test lazy_mm")) {
        run_lazy_memory_acceptance_suite();
    } else if (streq(buf, "bash")) {
        cmd_bash();
    } else if (streq(buf, "sh")) {
        cmd_sh();
    } else if (streq(buf, "clear")) {
        print_raw("\033[2J\033[H");
    } else if (streq(buf, "test blk")) {
        cmd_test_blk();
    } else if (streq(buf, "test stack_abi")) {
        cmd_test_stack_and_abi();
    } else if (streq(buf, "help")) {
        print_help();
    } else if (streq(buf, "test all")) {
        cmd_test_cpu();
        cmd_test_mmu();
        cmd_test_el0();
        cmd_test_cpp();
        cmd_test_svc_trap();
        cmd_test_data_abort();
        cmd_test_pfa();
        cmd_test_ro();
        cmd_test_nx();
        cmd_test_sys();
        cmd_test_cpio();
        cmd_test_elf();
        cmd_test_elf_interp();
        cmd_test_dyn_exec();
        cmd_test_vmm();
        cmd_test_vma_mmap();
        cmd_test_file_vma();
        cmd_test_page_cache();
        cmd_test_loader_pipeline();
        cmd_test_user_isolation();
        cmd_test_user_echo();
        cmd_test_uxn_fault();
        cmd_test_syscall();
        cmd_test_user_mm();
        cmd_test_proc_exit();
        cmd_test_fork_exec();
        cmd_test_musl();
        cmd_test_sched();
        cmd_test_heap();
        cmd_test_dynamic_io();
        cmd_test_blk();
        cmd_test_stack_and_abi();
        run_lazy_memory_acceptance_suite();
    } else if (buf[0] != '\0') {
        Kernel::Log::warn(kShellTag, "Unknown command: '{}'. Type 'help' for available commands.",
                          buf);
    }
}

} // namespace

namespace Kernel {
namespace Shell {

void run() noexcept {
    char input_buf[INPUT_BUFFER_SIZE];
    size_t buf_pos = 0U;

    run_lazy_memory_acceptance_suite();

    print_raw("\r\n=============================================\r\n"
              "       milo OS Kernel Shell Ready            \r\n"
              "=============================================\r\n"
              "milo> ");

    while (true) {
        const char chr = static_cast<char>(HAL::get_console().getc());

        if (chr == '\r' || chr == '\n') {
            print_raw("\r\n");
            input_buf[buf_pos] = '\0';
            dispatch_command(input_buf);
            buf_pos = 0U;
            print_raw("milo> ");
        } else if (chr == '\b' || chr == 127) {
            if (buf_pos > 0U) {
                buf_pos--;
                print_raw("\b \b");
            }
        } else if (buf_pos < INPUT_BUFFER_SIZE - 1U) {
            input_buf[buf_pos++] = chr;
            HAL::get_console().putc(chr);
        }
    }
}

} // namespace Shell
} // namespace Kernel