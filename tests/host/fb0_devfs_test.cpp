// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/video/framebuffer.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fb.hpp"
#include "uapi/sys.hpp"
#include "uapi/termios.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>

namespace {

using namespace Kernel::Drivers::Video;
using namespace Kernel::FS;

void init_fb0_test_env() noexcept {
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

    vfs_reset();
    rootfs_reset();
    devfs_reset();
    HAL::Platform::set_primary_framebuffer(nullptr);

    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
}

} // namespace

TEST_CASE("Framebuffer UAPI structs match Linux AArch64 LP64 ABI sizes and offsets",
          "[fb0][uapi]") {
    CHECK(sizeof(linux_fb_bitfield) == 12U);
    CHECK(sizeof(linux_fb_var_screeninfo) == 160U);
    CHECK(sizeof(linux_fb_fix_screeninfo) == 80U);
    CHECK(offsetof(linux_fb_fix_screeninfo, id) == 0U);
    CHECK(offsetof(linux_fb_fix_screeninfo, smem_start) == 16U);
    CHECK(offsetof(linux_fb_fix_screeninfo, line_length) == 48U);
    CHECK(offsetof(linux_fb_fix_screeninfo, mmio_start) == 56U);
    CHECK(Kernel::UAPI::FB0_RDEV == 0x1D00ULL);
}

TEST_CASE("/dev/fb0 ioctl, read/write/lseek, MAP_SHARED mmap, fork sharing, and PFA refcounts",
          "[fb0][devfs][mmap]") {
    init_fb0_test_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_slabs = Kernel::MM::heap_get_stats().slab_pages;
    REQUIRE(baseline_free > 16U);

    // /dev/null has no f_ops->mmap and must return -ENODEV on sys_mmap
    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    proc->set_mmap_next_vaddr(0x3FFE0000ULL);

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    File* null_file = nullptr;
    REQUIRE(vfs_open("/dev/null", kOpenReadWrite, 0U, &null_file) == kOk);
    REQUIRE(proc->fds().install(3U, null_file, 0U));
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_SHARED,
                                     3ULL, 0ULL) == Kernel::UAPI::ERR_ENODEV);
    proc->fds().close(3U);

    // Register 64x32 XRGB8888 framebuffer (8192 bytes = 2 pages)
    const size_t pre_fb_free = Kernel::MM::pfa_free_pages_count();
    Framebuffer fb{};
    REQUIRE(fb.init(64U, 32U, PixelFormat::XRGB8888));
    HAL::Platform::set_primary_framebuffer(&fb);
    devfs_register_fb0();

    const size_t fb_free_baseline = Kernel::MM::pfa_free_pages_count();
    CHECK(fb_free_baseline == pre_fb_free - 2U);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 1U);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base() + 4096U) == 1U);

    File* fb_file = nullptr;
    REQUIRE(vfs_open("/dev/fb0", kOpenReadWrite, 0U, &fb_file) == kOk);
    REQUIRE(proc->fds().install(3U, fb_file, 0U));

    // Query FBIOGET_VSCREENINFO and FBIOGET_FSCREENINFO via user memory
    constexpr uintptr_t IOCTL_BUF_VADDR = 0x24000000ULL;
    const uintptr_t ioctl_page_paddr = Kernel::MM::alloc_frame();
    REQUIRE(ioctl_page_paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(IOCTL_BUF_VADDR, ioctl_page_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Write));

    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FBIOGET_VSCREENINFO, 0U) ==
          Kernel::UAPI::ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FBIOGET_VSCREENINFO, IOCTL_BUF_VADDR) ==
          0);

    linux_fb_var_screeninfo var{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &var, IOCTL_BUF_VADDR, sizeof(var)) ==
            0);
    CHECK(var.xres == 64U);
    CHECK(var.yres == 32U);
    CHECK(var.xres_virtual == 64U);
    CHECK(var.yres_virtual == 32U);
    CHECK(var.bits_per_pixel == 32U);
    CHECK(var.red.offset == 16U);
    CHECK(var.green.offset == 8U);
    CHECK(var.blue.offset == 0U);
    CHECK(var.transp.length == 0U);

    // FBIOPUT_VSCREENINFO rejects mismatched resolution/bpp
    linux_fb_var_screeninfo bad_var = var;
    bad_var.xres = 128U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), IOCTL_BUF_VADDR, &bad_var,
                                     sizeof(bad_var)) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FBIOPUT_VSCREENINFO, IOCTL_BUF_VADDR) ==
          Kernel::UAPI::ERR_EINVAL);

    // FBIOPUT_VSCREENINFO accepts matching geometry and flushes
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), IOCTL_BUF_VADDR, &var, sizeof(var)) ==
            0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FBIOPUT_VSCREENINFO, IOCTL_BUF_VADDR) ==
          0);

    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FBIOGET_FSCREENINFO, IOCTL_BUF_VADDR) ==
          0);
    linux_fb_fix_screeninfo fix{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &fix, IOCTL_BUF_VADDR, sizeof(fix)) ==
            0);
    CHECK(std::string_view(fix.id) == "milo-fb0");
    CHECK(fix.smem_start == 0ULL);
    CHECK(fix.smem_len == 8192U);
    CHECK(fix.type == Kernel::UAPI::FB_TYPE_PACKED_PIXELS);
    CHECK(fix.visual == Kernel::UAPI::FB_VISUAL_TRUECOLOR);
    CHECK(fix.line_length == 256U);
    CHECK(fix.mmio_start == 0ULL);

    // Reject MAP_PRIVATE and out-of-bounds offset+length on /dev/fb0
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                     Kernel::UAPI::MAP_PRIVATE, 3ULL,
                                     0ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                     Kernel::UAPI::MAP_SHARED, 3ULL,
                                     4096ULL) == Kernel::UAPI::ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_mmap(0U, 4096U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                     Kernel::UAPI::MAP_SHARED, 3ULL,
                                     UINT64_MAX - 2048ULL) == Kernel::UAPI::ERR_EINVAL);

    // Map full 8192-byte framebuffer with MAP_SHARED
    const int64_t map_ret =
        Kernel::Syscalls::sys_mmap(0U, 8192U, Kernel::UAPI::PROT_READ | Kernel::UAPI::PROT_WRITE,
                                   Kernel::UAPI::MAP_SHARED, 3ULL, 0ULL);
    REQUIRE(map_ret > 0);
    const auto fb_vaddr = static_cast<uintptr_t>(map_ret);

    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 2U);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base() + 4096U) == 2U);

    uintptr_t mapped_pa0 = 0U;
    HAL::PageFlags mapped_fl0 = HAL::PageFlags::None;
    REQUIRE(proc->address_space().query_user_page(fb_vaddr, mapped_pa0, mapped_fl0));
    CHECK(HAL::has_flag(mapped_fl0, HAL::PageFlags::Shared));
    CHECK(HAL::has_flag(mapped_fl0, HAL::PageFlags::Cacheable));
    CHECK_FALSE(HAL::has_flag(mapped_fl0, HAL::PageFlags::Device));

    // Write pixel into first and second pages via user space and verify zero-copy visibility
    const uint32_t px_first = 0x00123456U;
    const uint32_t px_second = 0x00AABBCCU;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), fb_vaddr, &px_first,
                                     sizeof(px_first)) == 0);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), fb_vaddr + 4096U, &px_second,
                                     sizeof(px_second)) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FBIO_FLUSH, 0U) == 0);

    const auto* const fb_words = reinterpret_cast<const uint32_t*>(fb.virt_base());
    CHECK(fb_words[0] == px_first);
    CHECK(fb_words[1024] == px_second);

    // Clone AddressSpace (fork) and verify shared page without CoW split
    auto cloned_as_res = proc->address_space().clone();
    REQUIRE(cloned_as_res.is_ok());
    Kernel::MM::AddressSpace cloned_as =
        static_cast<Kernel::MM::AddressSpace&&>(cloned_as_res.value());
    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 3U);

    const uint32_t child_px = 0x00778899U;
    REQUIRE(Kernel::MM::copy_to_user(cloned_as, fb_vaddr, &child_px, sizeof(child_px)) == 0);
    CHECK(fb_words[0] == child_px);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 3U);

    cloned_as.destroy();
    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 2U);

    // Partial munmap of second page [fb_vaddr + 4096, fb_vaddr + 8192) drops ref only on page 1
    CHECK(Kernel::Syscalls::sys_munmap(fb_vaddr + 4096U, 4096U) == 0);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 2U);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base() + 4096U) == 1U);

    // Unmap test IOCTL scratch frame and destroy Process without unmapping page 0
    (void)proc->address_space().unmap_user_page(IOCTL_BUF_VADDR);
    if (Kernel::MM::page_ref_count(ioctl_page_paddr) > 1U) {
        Kernel::MM::page_put(ioctl_page_paddr);
    }
    Kernel::MM::free_frame(ioctl_page_paddr);
    proc->fds().close(3U);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base()) == 1U);
    CHECK(Kernel::MM::page_ref_count(fb.phys_base() + 4096U) == 1U);
    CHECK(Kernel::MM::pfa_free_pages_count() >= fb_free_baseline);

    HAL::Platform::set_primary_framebuffer(nullptr);
    fb.destroy();
    vfs_reset();
    const size_t final_free = Kernel::MM::pfa_free_pages_count();
    const size_t final_slabs = Kernel::MM::heap_get_stats().slab_pages;
    CHECK((final_free + final_slabs) == (baseline_free + baseline_slabs));
}

TEST_CASE("devfs fb0 read/write/lseek, console TTY ioctl/poll, and /dev readdir", "[devfs][tty]") {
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
    vfs_reset();
    rootfs_reset();
    devfs_reset();
    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);

    // 1. /dev readdir
    {
        File* dev_dir = nullptr;
        REQUIRE(vfs_open("/dev", kOpenReadOnly | kOpenDirectory, 0U, &dev_dir) == kOk);
        DirEntryInfo entry{};
        size_t count = 0U;
        while (vfs_readdir(dev_dir, &entry) == kOk) {
            ++count;
        }
        CHECK(count >= 4U);
        CHECK(vfs_close(dev_dir) == kOk);
    }

    // 2. fb0 read / write / lseek when fb0 is active
    {
        Framebuffer fb{};
        REQUIRE(fb.init(16U, 16U, PixelFormat::XRGB8888));
        HAL::Platform::set_primary_framebuffer(&fb);
        devfs_register_fb0();

        File* fb_file = nullptr;
        REQUIRE(vfs_open("/dev/fb0", kOpenReadWrite, 0U, &fb_file) == kOk);
        uint32_t px = 0x11223344U;
        CHECK(vfs_write(fb_file, &px, sizeof(px)) == static_cast<int64_t>(sizeof(px)));
        CHECK(vfs_lseek(fb_file, 0, SeekWhence::kSet) == 0);
        uint32_t read_px = 0U;
        CHECK(vfs_read(fb_file, &read_px, sizeof(read_px)) ==
              static_cast<int64_t>(sizeof(read_px)));
        CHECK(read_px == px);
        CHECK(vfs_lseek(fb_file, 0, SeekWhence::kCur) == static_cast<int64_t>(sizeof(px)));
        CHECK(vfs_lseek(fb_file, 0, SeekWhence::kEnd) == static_cast<int64_t>(fb.size_bytes()));
        CHECK(vfs_read(fb_file, &read_px, sizeof(read_px)) == 0);
        CHECK(vfs_write(fb_file, &px, sizeof(px)) == kEnospc);
        CHECK(vfs_lseek(fb_file, -1, SeekWhence::kSet) == kEinval);
        CHECK(vfs_close(fb_file) == kOk);

        HAL::Platform::set_primary_framebuffer(nullptr);
        fb.destroy();
    }

    // 3. Console TTY ioctl, poll, nonblock read, raw VMIN=0 read, and muted write
    auto* const prev_proc = Kernel::Process::Process::current();
    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    constexpr uintptr_t USER_BUF = 0x25000000ULL;
    const uintptr_t user_page = Kernel::MM::alloc_frame();
    REQUIRE(user_page != 0U);
    REQUIRE(proc->address_space().map_user_page(
        USER_BUF, user_page, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    File* con = nullptr;
    REQUIRE(vfs_open("/dev/console", kOpenReadWrite | kOpenNonBlock, 0U, &con) == kOk);
    REQUIRE(proc->fds().install(3U, con, 0U));

    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TCGETS, USER_BUF) == 0);
    linux_ktermios tio{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &tio, USER_BUF, sizeof(tio)) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TCSETS, USER_BUF) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TCSETSW, USER_BUF) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TCSETSF, USER_BUF) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TIOCGWINSZ, USER_BUF) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TIOCGPGRP, USER_BUF) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::FIONREAD, USER_BUF) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, 0xDEADBEEFULL, USER_BUF) == Kernel::UAPI::ERR_EINVAL);

    int32_t bad_pgrp = 0;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_BUF, &bad_pgrp,
                                     sizeof(bad_pgrp)) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TIOCSPGRP, USER_BUF) ==
          Kernel::UAPI::ERR_EINVAL);
    int32_t good_pgrp = 42;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_BUF, &good_pgrp,
                                     sizeof(good_pgrp)) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TIOCSPGRP, USER_BUF) == 0);

    // Poll & nonblock read
    CHECK((static_cast<uint16_t>(
               con->get_f_ops()->poll(con, static_cast<int16_t>(Kernel::UAPI::POLLOUT))) &
           static_cast<uint16_t>(Kernel::UAPI::POLLOUT)) != 0U);
    char rbuf[16]{};
    CHECK(vfs_read(con, rbuf, sizeof(rbuf)) == kEagain);
    CHECK(vfs_read(con, rbuf, 0U) == 0);

    // Raw mode (ICANON=0, VMIN=0, VTIME=0)
    tio.c_lflag &= ~Kernel::UAPI::ICANON;
    tio.c_cc[Kernel::UAPI::VMIN] = 0U;
    tio.c_cc[Kernel::UAPI::VTIME] = 0U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_BUF, &tio, sizeof(tio)) == 0);
    CHECK(Kernel::Syscalls::sys_ioctl(3ULL, Kernel::UAPI::TCSETS, USER_BUF) == 0);
    CHECK(vfs_read(con, rbuf, sizeof(rbuf)) == kEagain);

    // Muted console write path
    const bool prev_muted = Kernel::Log::is_console_muted();
    Kernel::Log::set_console_muted(true);
    CHECK(vfs_write(con, "muted-msg\n", 10U) == 10);
    Kernel::Log::set_console_muted(prev_muted);

    (void)proc->address_space().unmap_user_page(USER_BUF);
    if (Kernel::MM::page_ref_count(user_page) > 1U) {
        Kernel::MM::page_put(user_page);
    }
    Kernel::MM::free_frame(user_page);
    proc->fds().close(3U);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    vfs_reset();
}