// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "drivers/video/framebuffer.hpp"
#include "fs/Vfs.hpp"
#include "fs/cpio.hpp"
#include "hal/platform.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

void cmd_test_fb() noexcept {
    Kernel::Log::info(kTestTag, "Running /dev/fb0 Framebuffer & EL0 MAP_SHARED Suite...");

    Kernel::FS::Dentry* fb_dentry = nullptr;
    const int32_t node_rc = Kernel::FS::vfs_namei("/dev/fb0", nullptr, &fb_dentry);
    assert_test(node_rc == Kernel::FS::kOk && fb_dentry != nullptr &&
                    fb_dentry->get_inode() != nullptr && fb_dentry->get_inode()->is_chr(),
                "/dev/fb0 character device registered in devfs");
    if (fb_dentry != nullptr) {
        fb_dentry->release();
    }

    auto* const fb = HAL::Platform::primary_framebuffer();
    assert_test(fb != nullptr && fb->is_initialized(),
                "Primary framebuffer active for /dev/fb0 verification");
    if (fb == nullptr || !fb->is_initialized()) {
        return;
    }

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::info(kTestTag, "No initrd present; skipping EL0 /bin/fb_test execution");
        return;
    }

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
        g_initrd_loc.size, "/bin/fb_test", entry);
    assert_test(cpio_st == Kernel::FS::CpioStatus::Success && entry.is_regular_file,
                "Located /bin/fb_test in initrd");
    if (cpio_st != Kernel::FS::CpioStatus::Success || !entry.is_regular_file) {
        return;
    }

    auto load_res = Kernel::Loader::load_elf(entry.data, entry.size);
    assert_test(load_res.is_ok(), "Loaded /bin/fb_test ELF64 binary into AddressSpace");
    if (!load_res.is_ok()) {
        return;
    }

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        load_res->address_space.destroy();
        assert_test(false, "Allocated PCB for /bin/fb_test");
        return;
    }

    proc->set_exe_path("/bin/fb_test");
    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::STANDARD_AUXV_COUNT);
    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Allocated user stack for /bin/fb_test");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"/bin/fb_test", nullptr};
    const char* const envp[] = {"PATH=/bin", "TERM=vt100", nullptr};
    if (!Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv, envp,
                                                             auxv, auxv_count)
             .is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Built System V ABI stack for /bin/fb_test");
        return;
    }

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0,
                "/bin/fb_test rendered SMPTE bars via /dev/fb0 MAP_SHARED and exited 0");

    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "/bin/fb_test released all process/mmap frames with zero PFA leaks");
}

} // namespace Kernel::Shell::Tests