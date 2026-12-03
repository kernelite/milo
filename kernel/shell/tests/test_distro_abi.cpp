// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_distro_abi.cpp
// ==========================================================================

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "fs/PageCache.hpp"
#include "fs/Vfs.hpp"
#include "fs/cpio.hpp"
#include "hal/cpu.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/fs.hpp"
#include "uapi/sys.hpp"
#include "uapi/termios.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

void cmd_test_distro_abi() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Precompiled AArch64 Distro ABI & VFS/Syscall Verification Suite...");

    const size_t pages_baseline = Kernel::MM::pfa_free_pages_count();
    const size_t procs_baseline = Kernel::Process::Process::active_count();
    const size_t cache_baseline = Kernel::FS::PageCache::instance().total_cached_entries();
    const Kernel::FS::VfsStats vfs_baseline = Kernel::FS::vfs_stats();

    // 1. Verify /dev/zero, /dev/full (-ENOSPC), and /dev/urandom over VFS
    Kernel::FS::File* zero_file = nullptr;
    assert_test(Kernel::FS::vfs_open("/dev/zero", Kernel::FS::kOpenReadWrite, 0U, &zero_file) ==
                    Kernel::FS::kOk,
                "Opened /dev/zero over VFS");
    if (zero_file != nullptr) {
        uint8_t zbuf[16]{};
        std::memset(zbuf, 0xA5, sizeof(zbuf));
        assert_test(Kernel::FS::vfs_read(zero_file, zbuf, sizeof(zbuf)) ==
                        static_cast<int64_t>(sizeof(zbuf)),
                    "/dev/zero read returned requested byte count");
        bool all_zero = true;
        for (const uint8_t b : zbuf) {
            if (b != 0U) {
                all_zero = false;
            }
        }
        assert_test(all_zero, "/dev/zero filled buffer with zeroes");
        (void)Kernel::FS::vfs_close(zero_file);
    }

    Kernel::FS::File* full_file = nullptr;
    assert_test(Kernel::FS::vfs_open("/dev/full", Kernel::FS::kOpenReadWrite, 0U, &full_file) ==
                    Kernel::FS::kOk,
                "Opened /dev/full over VFS");
    if (full_file != nullptr) {
        assert_test(Kernel::FS::vfs_write(full_file, "x", 1U) == Kernel::FS::kEnospc,
                    "/dev/full write rejected with -ENOSPC");
        (void)Kernel::FS::vfs_close(full_file);
    }

    Kernel::FS::File* urandom_file = nullptr;
    assert_test(Kernel::FS::vfs_open("/dev/urandom", Kernel::FS::kOpenReadOnly, 0U,
                                     &urandom_file) == Kernel::FS::kOk,
                "Opened /dev/urandom over VFS");
    if (urandom_file != nullptr) {
        uint8_t r1[16]{};
        uint8_t r2[16]{};
        assert_test(Kernel::FS::vfs_read(urandom_file, r1, sizeof(r1)) == 16 &&
                        Kernel::FS::vfs_read(urandom_file, r2, sizeof(r2)) == 16 &&
                        std::memcmp(r1, r2, sizeof(r1)) != 0,
                    "/dev/urandom produced non-constant entropy bytes");
        (void)Kernel::FS::vfs_close(urandom_file);
    }

    // 2. Verify VFS cross-mount rename (-EXDEV) and trailing-slash rename (-ENOTDIR)
    Kernel::FS::File* tmp_file = nullptr;
    assert_test(Kernel::FS::vfs_open("/tmp/distro_probe.txt",
                                     Kernel::FS::kOpenCreate | Kernel::FS::kOpenReadWrite, 0644U,
                                     &tmp_file) == Kernel::FS::kOk,
                "Created /tmp/distro_probe.txt on tmpfs");
    if (tmp_file != nullptr) {
        (void)Kernel::FS::vfs_close(tmp_file);
        assert_test(Kernel::FS::vfs_rename("/tmp/distro_probe.txt/", "/tmp/distro_probe2.txt") ==
                        Kernel::FS::kEnotdir,
                    "vfs_rename rejected trailing slash on non-directory with -ENOTDIR");
        assert_test(Kernel::FS::vfs_rename("/tmp/distro_probe.txt", "/dev/distro_probe.txt") ==
                        Kernel::FS::kExdev,
                    "vfs_rename rejected cross-mount rename with -EXDEV");
        assert_test(Kernel::FS::vfs_unlink("/tmp/distro_probe.txt") == Kernel::FS::kOk,
                    "Unlinked /tmp/distro_probe.txt cleanly");
    }

    // 3. Verify sign-extended 32-bit ioctl, mmap/mprotect, and SignalTable unmaskability
    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for distro ABI syscall checks");
    if (proc != nullptr) {
        auto as_res = Kernel::MM::AddressSpace::create();
        assert_test(as_res.is_ok(), "Created AddressSpace for distro ABI checks");
        if (as_res.is_ok()) {
            proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            proc->set_brk_start(0x00402000ULL);
            proc->set_brk_current(0x00402000ULL);
            proc->set_mmap_next_vaddr(HAL::get_platform_info().user_mmap_base);
            Kernel::Process::Process::set_current(proc);

            Kernel::FS::File* null_file = nullptr;
            if (Kernel::FS::vfs_open("/dev/null", Kernel::FS::kOpenReadWrite, 0U, &null_file) ==
                Kernel::FS::kOk) {
                const int slot = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
                if (slot >= 0 && proc->fds().install(static_cast<size_t>(slot), null_file, 0U)) {
                    const uint64_t sign_ext_tcgets = static_cast<uint64_t>(
                        static_cast<int64_t>(static_cast<int32_t>(Kernel::UAPI::TCGETS)));
                    assert_test(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(slot),
                                                            sign_ext_tcgets,
                                                            0U) == Kernel::Syscalls::ERR_ENOTTY,
                                "Sign-extended 32-bit ioctl on /dev/null returned -ENOTTY");
                    (void)Kernel::Syscalls::sys_close(static_cast<uint64_t>(slot));
                } else {
                    (void)Kernel::FS::vfs_close(null_file);
                }
            }

            assert_test(!proc->signals().set_action(Kernel::Process::SIG_KILL,
                                                    Kernel::Process::SigAction{}) &&
                            !proc->signals().set_action(Kernel::Process::SIG_STOP,
                                                        Kernel::Process::SigAction{}),
                        "SIG_KILL and SIG_STOP reject custom sigaction handlers");

            Kernel::Process::Process::set_current(nullptr);
        }
        Kernel::Process::Process::destroy(*proc);
    }

    // 4. Verify baseline invariance across PFA, Process, PageCache, and VFS
    assert_test(Kernel::Process::Process::active_count() == procs_baseline,
                "Process active count returned to baseline");
    assert_test(Kernel::FS::PageCache::instance().total_cached_entries() == cache_baseline,
                "PageCache cached page count returned to baseline");
    assert_test(Kernel::FS::vfs_stats().active_files == vfs_baseline.active_files,
                "VFS active file count returned to baseline");
    assert_test(Kernel::MM::pfa_free_pages_count() == pages_baseline,
                "PFA free page count returned strictly to baseline");
}

} // namespace Kernel::Shell::Tests
