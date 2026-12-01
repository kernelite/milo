// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/virtio/virtio_input.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "hal/mmu.hpp"
#include "input/InputEvent.hpp"
#include "input/InputQueue.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/input.hpp"
#include "uapi/sys.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::Drivers::Virtio;
using namespace Kernel::FS;
using namespace Kernel::Input;

void init_evdev_test_env() noexcept {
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

    vfs_reset();
    rootfs_reset();
    devfs_reset();
    InputQueue::instance().reset();

    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
}

void push_test_event(VirtioInputDevice& dev, uint64_t ts_ns, uint16_t raw_type, uint16_t code,
                     int32_t value) noexcept {
    const InputEvent ev{
        .timestamp_ns = ts_ns,
        .device_id = 0U,
        .device_kind = dev.device_kind(),
        .kind = classify_evdev_type(raw_type),
        .raw_type = raw_type,
        .code = code,
        .value = value,
    };
    dev.event_stream_queue().push(ev);
}

} // namespace

TEST_CASE("evdev /dev/input/event0 & event1 isolation, poll, read semantics, and ioctls",
          "[evdev][devfs][input]") {
    init_evdev_test_env();

    VirtioInputDevice kbd_dev{};
    VirtioInputDevice tab_dev{};

    REQUIRE(devfs_register_input_event(0U, &kbd_dev) == kOk);
    REQUIRE(devfs_register_input_event(1U, &tab_dev) == kOk);

    // Verify /dev/input/event0 and /dev/input/event1 resolve as char devices with major 13
    File* ev0_nb = nullptr;
    File* ev1_nb = nullptr;
    REQUIRE(vfs_open("/dev/input/event0",
                     static_cast<uint32_t>(kOpenReadOnly) | static_cast<uint32_t>(kOpenNonBlock),
                     0U, &ev0_nb) == kOk);
    REQUIRE(vfs_open("/dev/input/event1",
                     static_cast<uint32_t>(kOpenReadOnly) | static_cast<uint32_t>(kOpenNonBlock),
                     0U, &ev1_nb) == kOk);
    REQUIRE(ev0_nb != nullptr);
    REQUIRE(ev1_nb != nullptr);
    REQUIRE(ev0_nb->get_inode() != nullptr);
    REQUIRE(ev1_nb->get_inode() != nullptr);
    CHECK(ev0_nb->get_inode()->is_chr());
    CHECK(ev1_nb->get_inode()->is_chr());
    CHECK(ev0_nb->get_inode()->get_rdev() == ((13ULL << 8U) | 64ULL));
    CHECK(ev1_nb->get_inode()->get_rdev() == ((13ULL << 8U) | 65ULL));

    // Empty non-blocking poll returns 0 and read returns -EAGAIN
    CHECK(ev0_nb->get_f_ops()->poll(ev0_nb, static_cast<int16_t>(Kernel::UAPI::POLLIN)) == 0);
    linux_input_event single_ev{};
    uint64_t off = 0U;
    CHECK(ev0_nb->get_f_ops()->read(ev0_nb, &single_ev, sizeof(single_ev), &off) == kEagain);

    // Push 3 events into kbd_dev while keeping tab_dev empty
    push_test_event(kbd_dev, 1'500'000'000ULL, Kernel::UAPI::EV_KEY, Kernel::UAPI::KEY_A,
                    Kernel::UAPI::KEY_VALUE_PRESS);
    push_test_event(kbd_dev, 1'500'000'500ULL, Kernel::UAPI::EV_SYN, Kernel::UAPI::SYN_REPORT, 0);
    push_test_event(kbd_dev, 1'500'001'000ULL, Kernel::UAPI::EV_KEY, Kernel::UAPI::KEY_A,
                    Kernel::UAPI::KEY_VALUE_RELEASE);

    // Per-device isolation: event0 has POLLIN, event1 remains empty
    CHECK((ev0_nb->get_f_ops()->poll(ev0_nb, static_cast<int16_t>(Kernel::UAPI::POLLIN)) &&
           static_cast<int16_t>(Kernel::UAPI::POLLIN)) != 0);
    CHECK(ev1_nb->get_f_ops()->poll(ev1_nb, static_cast<int16_t>(Kernel::UAPI::POLLIN)) == 0);
    CHECK(ev1_nb->get_f_ops()->read(ev1_nb, &single_ev, sizeof(single_ev), &off) == kEagain);

    // Short read (< 24 bytes) returns -EINVAL without dropping the queued event
    uint8_t short_buf[16]{};
    CHECK(ev0_nb->get_f_ops()->read(ev0_nb, short_buf, sizeof(short_buf), &off) == kEinval);
    CHECK(kbd_dev.event_stream_queue().size() == 3U);

    // Batch read with 48-byte buffer reads 2 whole events (48 bytes) and leaves 1 event queued
    linux_input_event batch_buf[2]{};
    const int64_t batch_rc = ev0_nb->get_f_ops()->read(ev0_nb, batch_buf, sizeof(batch_buf), &off);
    CHECK(batch_rc == static_cast<int64_t>(2U * sizeof(linux_input_event)));
    CHECK(batch_buf[0].tv_sec == 1);
    CHECK(batch_buf[0].tv_usec == 500000);
    CHECK(batch_buf[0].type == Kernel::UAPI::EV_KEY);
    CHECK(batch_buf[0].code == Kernel::UAPI::KEY_A);
    CHECK(batch_buf[0].value == Kernel::UAPI::KEY_VALUE_PRESS);
    CHECK(batch_buf[1].type == Kernel::UAPI::EV_SYN);
    CHECK(batch_buf[1].code == Kernel::UAPI::SYN_REPORT);
    CHECK(kbd_dev.event_stream_queue().size() == 1U);

    // Final event read returns 24 bytes, then subsequent nonblock read returns -EAGAIN
    CHECK(ev0_nb->get_f_ops()->read(ev0_nb, &single_ev, sizeof(single_ev), &off) ==
          static_cast<int64_t>(sizeof(linux_input_event)));
    CHECK(single_ev.type == Kernel::UAPI::EV_KEY);
    CHECK(single_ev.code == Kernel::UAPI::KEY_A);
    CHECK(single_ev.value == Kernel::UAPI::KEY_VALUE_RELEASE);
    CHECK(ev0_nb->get_f_ops()->read(ev0_nb, &single_ev, sizeof(single_ev), &off) == kEagain);

    // Verify EVIOCGVERSION, EVIOCGID, EVIOCGNAME, EVIOCGBIT, and EVIOCGABS via sys_ioctl
    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);
    REQUIRE(proc->fds().install(
        5U, ev0_nb, static_cast<uint32_t>(kOpenReadOnly) | static_cast<uint32_t>(kOpenNonBlock)));
    ev0_nb = nullptr;

    constexpr uintptr_t IOCTL_VADDR = 0x25000000ULL;
    const uintptr_t ioctl_paddr = Kernel::MM::alloc_frame();
    REQUIRE(ioctl_paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(IOCTL_VADDR, ioctl_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Write));

    int32_t version = 0;
    CHECK(Kernel::Syscalls::sys_ioctl(5ULL, Kernel::UAPI::EVIOCGVERSION, IOCTL_VADDR) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &version, IOCTL_VADDR,
                                       sizeof(version)) == 0);
    CHECK(version == Kernel::UAPI::EV_VERSION);

    // Regression: musl ioctl(int fd, int req, ...) sign-extends 32-bit _IOC_READ cmds into x1.
    const uint64_t sign_ext_ver = static_cast<uint64_t>(
        static_cast<int64_t>(static_cast<int32_t>(Kernel::UAPI::EVIOCGVERSION)));
    version = 0;
    CHECK(Kernel::Syscalls::sys_ioctl(5ULL, sign_ext_ver, IOCTL_VADDR) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &version, IOCTL_VADDR,
                                       sizeof(version)) == 0);
    CHECK(version == Kernel::UAPI::EV_VERSION);

    linux_input_id dev_id{};
    CHECK(Kernel::Syscalls::sys_ioctl(5ULL, Kernel::UAPI::EVIOCGID, IOCTL_VADDR) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &dev_id, IOCTL_VADDR,
                                       sizeof(dev_id)) == 0);
    CHECK(dev_id.bustype == 0U);

    const uint64_t sign_ext_id =
        static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(Kernel::UAPI::EVIOCGID)));
    CHECK(Kernel::Syscalls::sys_ioctl(5ULL, sign_ext_id, IOCTL_VADDR) == 0);

    char name_buf[64]{};
    const int64_t name_rc =
        Kernel::Syscalls::sys_ioctl(5ULL, Kernel::UAPI::EVIOCGNAME(sizeof(name_buf)), IOCTL_VADDR);
    REQUIRE(name_rc == 1);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), name_buf, IOCTL_VADDR,
                                       static_cast<size_t>(name_rc)) == 0);
    CHECK(std::string_view(name_buf).empty());

    uint8_t ev_bits[8]{};
    CHECK(Kernel::Syscalls::sys_ioctl(5ULL, Kernel::UAPI::EVIOCGBIT(0U, sizeof(ev_bits)),
                                      IOCTL_VADDR) > 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), ev_bits, IOCTL_VADDR,
                                       sizeof(ev_bits)) == 0);
    CHECK(ev_bits[0] == 0U);

    linux_input_absinfo abs_info{};
    CHECK(Kernel::Syscalls::sys_ioctl(5ULL, Kernel::UAPI::EVIOCGABS(Kernel::UAPI::ABS_X),
                                      IOCTL_VADDR) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &abs_info, IOCTL_VADDR,
                                       sizeof(abs_info)) == 0);
    CHECK(abs_info.maximum == 0);

    // Cleanup test process and open files
    proc->fds().close(5U);
    ev1_nb->release();
    (void)proc->address_space().unmap_user_page(IOCTL_VADDR);
    if (Kernel::MM::page_ref_count(ioctl_paddr) > 1U) {
        Kernel::MM::page_put(ioctl_paddr);
    }
    Kernel::MM::free_frame(ioctl_paddr);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    vfs_reset();
}
