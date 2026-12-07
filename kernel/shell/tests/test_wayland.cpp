// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "drivers/video/framebuffer.hpp"
#include "drivers/virtio/virtio_input.hpp"
#include "fs/Vfs.hpp"
#include "fs/cpio.hpp"
#include "hal/platform.hpp"
#include "input/InputEvent.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "uapi/input.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

namespace {

Kernel::Process::Process* spawn_initrd_process(const char* bin_path, int argc,
                                               const char* const* argv) noexcept {
    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
        g_initrd_loc.size, bin_path, entry);
    if (cpio_st != Kernel::FS::CpioStatus::Success || !entry.is_regular_file) {
        return nullptr;
    }

    auto load_res = Kernel::Loader::load_elf(entry.data, entry.size);
    if (!load_res.is_ok()) {
        return nullptr;
    }

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        load_res->address_space.destroy();
        return nullptr;
    }
    proc->set_exe_path(bin_path);

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::STANDARD_AUXV_COUNT);
    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    proc->set_user_stack(stack_res.value());

    const char* const envp[] = {"PATH=/bin", "XDG_RUNTIME_DIR=/tmp", "WAYLAND_DISPLAY=wayland-0",
                                nullptr};
    if (!Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), argc, argv, envp,
                                                             auxv, auxv_count)
             .is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }

    Kernel::Process::init_user_cpu_context(proc->context(), proc->entry_point(),
                                           proc->user_stack().final_sp_el0, proc->user_stack().argc,
                                           proc->user_stack().argv_vaddr);
    return proc;
}

uint32_t read_fb_pixel(const Kernel::Drivers::Video::Framebuffer& fb, uint32_t x,
                       uint32_t y) noexcept {
    if (x >= fb.width() || y >= fb.height()) {
        return 0U;
    }
    const auto* const base = reinterpret_cast<const uint8_t*>(fb.virt_base());
    uint32_t pixel = 0U;
    std::memcpy(&pixel,
                base + (static_cast<size_t>(y) * static_cast<size_t>(fb.stride())) +
                    (static_cast<size_t>(x) * sizeof(uint32_t)),
                sizeof(pixel));
    return pixel;
}

} // namespace

void cmd_test_wayland() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Wayland Compositor + wl_shm Client (/dev/fb0 & evdev) Suite...");

    // 1. Verify /dev/shm is mounted
    Kernel::FS::Dentry* shm_dir = nullptr;
    const int32_t shm_rc = Kernel::FS::vfs_namei("/dev/shm", nullptr, &shm_dir);
    assert_test(shm_rc == Kernel::FS::kOk && shm_dir != nullptr &&
                    shm_dir->get_inode() != nullptr && shm_dir->get_inode()->is_dir(),
                "/dev/shm directory is mounted on tmpfs");
    if (shm_dir != nullptr) {
        shm_dir->release();
    }

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kTestTag, "No valid initrd loaded.");
        return;
    }

    auto* const fb = HAL::Platform::primary_framebuffer();
    assert_test(fb != nullptr && fb->is_initialized(),
                "Primary /dev/fb0 framebuffer initialized for Wayland compositing");
    if (fb == nullptr || !fb->is_initialized()) {
        return;
    }

    // Clear framebuffer to 0 before compositor launch so we can prove rendered output
    std::memset(reinterpret_cast<void*>(fb->virt_base()), 0, fb->size_bytes());

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const auto heap_before = Kernel::MM::heap_get_stats();
    const size_t procs_before = Kernel::Process::Process::active_count();

    const char* const comp_argv[] = {"/bin/wl_compositor", "--max-frames", "3",
                                     "--timeout-ms",       "5000",         nullptr};
    const char* const cli_argv[] = {"/bin/wl_client",  "--frames", "3",
                                    "--wait-input-ms", "120",      nullptr};

    auto* const comp_proc = spawn_initrd_process("/bin/wl_compositor", 5, comp_argv);
    assert_test(comp_proc != nullptr, "Loaded /bin/wl_compositor ELF64 binary");
    auto* const cli_proc = spawn_initrd_process("/bin/wl_client", 5, cli_argv);
    assert_test(cli_proc != nullptr, "Loaded /bin/wl_client ELF64 binary");
    if (comp_proc == nullptr || cli_proc == nullptr) {
        if (comp_proc != nullptr) {
            Kernel::Process::Process::destroy(*comp_proc);
        }
        if (cli_proc != nullptr) {
            Kernel::Process::Process::destroy(*cli_proc);
        }
        return;
    }

    // Inject synthetic evdev events into event0 (keyboard) and event1 (tablet) so
    // wl_compositor reads them via epoll and forwards them over the Wayland socket
    auto* const kbd = HAL::Platform::input_device(0U);
    if (kbd != nullptr) {
        kbd->event_stream_queue().push(Kernel::Input::InputEvent{
            .timestamp_ns = 1000000ULL,
            .device_id = 0U,
            .device_kind = kbd->device_kind(),
            .kind = Kernel::Input::InputEventKind::Key,
            .raw_type = Kernel::UAPI::EV_KEY,
            .code = Kernel::UAPI::KEY_A,
            .value = Kernel::UAPI::KEY_VALUE_PRESS,
        });
        kbd->event_stream_queue().push(Kernel::Input::InputEvent{
            .timestamp_ns = 1000500ULL,
            .device_id = 0U,
            .device_kind = kbd->device_kind(),
            .kind = Kernel::Input::InputEventKind::Sync,
            .raw_type = Kernel::UAPI::EV_SYN,
            .code = Kernel::UAPI::SYN_REPORT,
            .value = 0,
        });
    }
    auto* const tab = HAL::Platform::input_device(1U);
    if (tab != nullptr) {
        tab->event_stream_queue().push(Kernel::Input::InputEvent{
            .timestamp_ns = 1001000ULL,
            .device_id = 1U,
            .device_kind = tab->device_kind(),
            .kind = Kernel::Input::InputEventKind::AbsoluteAxis,
            .raw_type = Kernel::UAPI::EV_ABS,
            .code = Kernel::UAPI::ABS_X,
            .value = 16384,
        });
        tab->event_stream_queue().push(Kernel::Input::InputEvent{
            .timestamp_ns = 1001500ULL,
            .device_id = 1U,
            .device_kind = tab->device_kind(),
            .kind = Kernel::Input::InputEventKind::AbsoluteAxis,
            .raw_type = Kernel::UAPI::EV_ABS,
            .code = Kernel::UAPI::ABS_Y,
            .value = 16384,
        });
        tab->event_stream_queue().push(Kernel::Input::InputEvent{
            .timestamp_ns = 1002000ULL,
            .device_id = 1U,
            .device_kind = tab->device_kind(),
            .kind = Kernel::Input::InputEventKind::Sync,
            .raw_type = Kernel::UAPI::EV_SYN,
            .code = Kernel::UAPI::SYN_REPORT,
            .value = 0,
        });
    }

    // Run compositor and client concurrently under the kernel scheduler
    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();
    auto* const prev_proc = Kernel::Process::Process::current();

    Kernel::Scheduler::enqueue(comp_proc);
    Kernel::Scheduler::enqueue(cli_proc);
    while (comp_proc->state() != Kernel::Process::ProcessState::Zombie ||
           cli_proc->state() != Kernel::Process::ProcessState::Zombie) {
        Kernel::Scheduler::run_until_idle();
    }

    Kernel::MM::AddressSpace::activate_root(orig_root);
    Kernel::Process::Process::set_current(prev_proc);

    const int64_t comp_rc = comp_proc->exit_status();
    const int64_t cli_rc = cli_proc->exit_status();

    assert_test(cli_rc == 0,
                "/bin/wl_client connected, passed memfd via SCM_RIGHTS, rendered 3 frames on "
                "pthread/futex worker, and exited 0");
    assert_test(comp_rc == 0,
                "/bin/wl_compositor mapped wl_shm via SCM_RIGHTS, ran epoll/eventfd/timerfd/"
                "evdev loop, composited 3 frames to /dev/fb0, and exited 0");

    // Verify rendered pixels on /dev/fb0 (top bar + centered client surface)
    const uint32_t topbar_px = read_fb_pixel(*fb, 10U, 10U);
    const uint32_t center_px = read_fb_pixel(*fb, fb->width() / 2U, fb->height() / 2U);
    assert_test(topbar_px == 0xFF1F3B4DU,
                "/dev/fb0 top bar contains expected compositor backdrop pixel (0xFF1F3B4D)");
    assert_test(center_px != 0U && center_px != 0xFF18202CU,
                "/dev/fb0 center contains rendered client wl_shm surface pixel");

    if (kbd != nullptr) {
        assert_test(kbd->event_stream_queue().empty(),
                    "wl_compositor drained /dev/input/event0 keyboard queue via epoll");
    }
    if (tab != nullptr) {
        assert_test(tab->event_stream_queue().empty(),
                    "wl_compositor drained /dev/input/event1 tablet queue via epoll");
    }

    (void)Kernel::FS::vfs_unlink("/tmp/wayland-0");
    Kernel::Process::Process::destroy(*cli_proc);
    Kernel::Process::Process::destroy(*comp_proc);

    const size_t procs_after = Kernel::Process::Process::active_count();
    const size_t pages_after = Kernel::MM::pfa_allocated_pages_count();
    const auto heap_after = Kernel::MM::heap_get_stats();
    const size_t non_slab_before = pages_before - heap_before.slab_pages;
    const size_t non_slab_after = pages_after - heap_after.slab_pages;
    assert_test(procs_after == procs_before &&
                    heap_after.active_slab_objects == heap_before.active_slab_objects &&
                    heap_after.compound_pages == heap_before.compound_pages &&
                    non_slab_after == non_slab_before,
                "Wayland compositor + wl_shm client released all PCBs, threads, heap objects, and "
                "PFA frames");
}

} // namespace Kernel::Shell::Tests
