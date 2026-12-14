// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "ipc/DeviceGrant.hpp"
#include "ipc/Endpoint.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/device.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

using Kernel::IPC::DeviceGrant;
using Kernel::IPC::Endpoint;
using namespace Kernel::UAPI;

constexpr int16_t kPollHupErr =
    static_cast<int16_t>(static_cast<uint16_t>(POLLHUP) | static_cast<uint16_t>(POLLERR));

class ScopedStdioOverride final {
  public:
    explicit ScopedStdioOverride(Kernel::Process::StdioInitFn fn) noexcept
        : m_prev(Kernel::Process::default_stdio_initializer()) {
        Kernel::Process::set_default_stdio_initializer(fn);
    }
    ~ScopedStdioOverride() noexcept { Kernel::Process::set_default_stdio_initializer(m_prev); }

    ScopedStdioOverride(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride& operator=(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride(ScopedStdioOverride&&) = delete;
    ScopedStdioOverride& operator=(ScopedStdioOverride&&) = delete;

  private:
    Kernel::Process::StdioInitFn m_prev{nullptr};
};

void dummy_kernel_irq_handler(uint32_t /*irq*/, void* /*ctx*/) noexcept {}

void init_dev_host_env() noexcept {
    HostTest::reset_host_hal();
    HostTest::enable_mock_irq_controller(true);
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
    Endpoint::reset_registry();
    DeviceGrant::reset_registry();
    Kernel::Process::Process::set_current(nullptr);
}

Kernel::Process::Process* create_user_proc_with_page(uintptr_t& out_scratch_va) noexcept {
    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        return nullptr;
    }
    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    const auto platform = HAL::get_platform_info();
    proc->set_mmap_next_vaddr(platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE);

    constexpr uintptr_t kScratchVa = 0x20000000ULL;
    const uintptr_t frame_pa = Kernel::MM::alloc_frame();
    if (frame_pa == 0U ||
        !proc->address_space().map_user_page(kScratchVa, frame_pa,
                                             HAL::PageFlags::User | HAL::PageFlags::Read |
                                                 HAL::PageFlags::Write)) {
        if (frame_pa != 0U) {
            Kernel::MM::free_frame(frame_pa);
        }
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    out_scratch_va = kScratchVa;
    return proc;
}

} // namespace

TEST_CASE("DeviceGrant enforces MMIO whitelist, SPI bounds, and exclusive resource ownership",
          "[ipc][device]") {
    init_dev_host_env();

    DeviceGrant* grant = nullptr;

    // Empty grant (no MMIO, no IRQ) rejected
    dev_grant_desc empty{};
    CHECK(DeviceGrant::create(1U, 2U, empty, nullptr, grant) == ERR_EINVAL);

    // Invalid flags rejected
    dev_grant_desc bad_flags{.mmio_paddr = 0x0A000000ULL, .mmio_size = 4096ULL, .flags = 0x800U};
    CHECK(DeviceGrant::create(1U, 2U, bad_flags, nullptr, grant) == ERR_EINVAL);

    // Sensitive physical ranges (RAM, GICv2, PL011 UART) strictly rejected with ERR_EPERM
    dev_grant_desc ram_desc{.mmio_paddr = HostTest::SIM_RAM_BASE, .mmio_size = 4096ULL};
    CHECK(DeviceGrant::create(1U, 2U, ram_desc, nullptr, grant) == ERR_EPERM);

    dev_grant_desc gic_desc{.mmio_paddr = 0x08000000ULL, .mmio_size = 4096ULL};
    CHECK(DeviceGrant::create(1U, 2U, gic_desc, nullptr, grant) == ERR_EPERM);

    dev_grant_desc uart_desc{.mmio_paddr = 0x09000000ULL, .mmio_size = 4096ULL};
    CHECK(DeviceGrant::create(1U, 2U, uart_desc, nullptr, grant) == ERR_EPERM);

    // Unaligned MMIO or non-SPI IRQs (timer PPI 30, SGI 0, out-of-range 1020) rejected
    dev_grant_desc unaligned{.mmio_paddr = 0x0A000200ULL, .mmio_size = 4096ULL};
    CHECK(DeviceGrant::create(1U, 2U, unaligned, nullptr, grant) == ERR_EINVAL);

    dev_grant_desc ppi_desc{.irq_line = 30U};
    CHECK(DeviceGrant::create(1U, 2U, ppi_desc, nullptr, grant) == ERR_EINVAL);

    dev_grant_desc oob_irq{.irq_line = 1020U};
    CHECK(DeviceGrant::create(1U, 2U, oob_irq, nullptr, grant) == ERR_EINVAL);

    // SPI already owned by an in-kernel driver is rejected with ERR_EBUSY
    REQUIRE(HAL::Platform::irq_register_handler(96U, &dummy_kernel_irq_handler, nullptr,
                                                Kernel::Drivers::IRQ::IrqTriggerMode::LevelHigh));
    dev_grant_desc busy_irq{.irq_line = 96U};
    CHECK(DeviceGrant::create(1U, 2U, busy_irq, nullptr, grant) == ERR_EBUSY);
    REQUIRE(HAL::Platform::irq_unregister_handler(96U));

    // Valid grant succeeds, and overlapping MMIO or duplicate SPI is rejected with ERR_EBUSY
    dev_grant_desc valid_desc{
        .mmio_paddr = 0x0A000000ULL,
        .mmio_size = 8192ULL,
        .irq_line = 96U,
    };
    const int64_t grant_id = DeviceGrant::create(1U, 2U, valid_desc, nullptr, grant);
    REQUIRE(grant_id > 0);
    REQUIRE(grant != nullptr);
    CHECK(DeviceGrant::active_grant_count() == 1U);

    DeviceGrant* dup = nullptr;
    dev_grant_desc overlap_mmio{.mmio_paddr = 0x0A001000ULL, .mmio_size = 4096ULL};
    CHECK(DeviceGrant::create(1U, 3U, overlap_mmio, nullptr, dup) == ERR_EBUSY);

    dev_grant_desc dup_irq{.irq_line = 96U};
    CHECK(DeviceGrant::create(1U, 3U, dup_irq, nullptr, dup) == ERR_EBUSY);

    grant->revoke();
    CHECK(DeviceGrant::active_grant_count() == 0U);
}

TEST_CASE("Device delegation syscalls handle MMIO mapping, level-IRQ mask/ack, and revocation",
          "[ipc][device][syscalls]") {
    init_dev_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    uintptr_t root_va = 0U;
    uintptr_t drv_va = 0U;
    uintptr_t other_va = 0U;
    auto* const root = create_user_proc_with_page(root_va);
    auto* const drv = create_user_proc_with_page(drv_va);
    auto* const other = create_user_proc_with_page(other_va);
    REQUIRE(root != nullptr);
    REQUIRE(drv != nullptr);
    REQUIRE(other != nullptr);

    // Root creates an IPC service endpoint and delegates VirtIO-MMIO page + SPI 96 to drv
    Kernel::Process::Process::set_current(root);
    const int64_t ep_fd = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(ep_fd >= 0);

    const dev_grant_desc desc{
        .mmio_paddr = 0x0A003000ULL,
        .mmio_size = 4096ULL,
        .irq_line = 96U,
        .flags = 0U,
        .endpoint_fd = static_cast<int32_t>(ep_fd),
    };
    REQUIRE(Kernel::MM::copy_to_user(root->address_space(), root_va, &desc, sizeof(desc)) == 0);

    const int64_t grant_id_i64 = Kernel::Syscalls::sys_milo_dev_grant(drv->tgid(), root_va);
    REQUIRE(grant_id_i64 > 0);
    const auto grant_id = static_cast<uint64_t>(grant_id_i64);

    // Unauthorized process cannot claim or revoke the grant
    Kernel::Process::Process::set_current(other);
    CHECK(Kernel::Syscalls::sys_milo_dev_claim(grant_id, 0U) == ERR_EACCES);
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(grant_id) == ERR_EPERM);

    // Driver claims grant -> SPI 96 is bound & enabled
    Kernel::Process::Process::set_current(drv);
    const int64_t dev_fd_i64 =
        Kernel::Syscalls::sys_milo_dev_claim(grant_id, DEV_GRANT_FLAG_CLOEXEC);
    REQUIRE(dev_fd_i64 >= 0);
    const auto dev_fd = static_cast<int32_t>(dev_fd_i64);
    CHECK(HAL::Platform::irq_has_handler(96U));
    CHECK(HAL::Platform::irq_is_enabled(96U));

    // Double claim fails with ERR_EBUSY
    CHECK(Kernel::Syscalls::sys_milo_dev_claim(grant_id, 0U) == ERR_EBUSY);

    // W^X: PROT_EXEC rejected; OOB length rejected
    CHECK(Kernel::Syscalls::sys_milo_dev_map_mmio(dev_fd, 0U, PROT_READ | PROT_EXEC, 0ULL,
                                                  4096ULL) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_map_mmio(dev_fd, 0U, PROT_READ, 0ULL, 8192ULL) ==
          ERR_EINVAL);

    // Map delegated MMIO page into driver's AddressSpace with Device flags
    const int64_t mmio_va_i64 =
        Kernel::Syscalls::sys_milo_dev_map_mmio(dev_fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 4096ULL);
    REQUIRE(mmio_va_i64 > 0);
    const auto mmio_va = static_cast<uintptr_t>(mmio_va_i64);

    uintptr_t mapped_pa = 0U;
    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    REQUIRE(drv->address_space().query_user_page(mmio_va, mapped_pa, mapped_flags));
    CHECK(mapped_pa == 0x0A003000ULL);
    CHECK(HAL::has_flag(mapped_flags, HAL::PageFlags::User));
    CHECK(HAL::has_flag(mapped_flags, HAL::PageFlags::Device));
    CHECK(HAL::has_flag(mapped_flags, HAL::PageFlags::Write));

    // No IRQ pending yet -> immediate wait returns ERR_EAGAIN
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_wait(dev_fd, IPC_TIMEOUT_IMMEDIATE) == ERR_EAGAIN);

    // Dispatch delegated level-triggered SPI 96 -> masks SPI in HAL and sets pending_irqs=1
    REQUIRE(HAL::Platform::irq_dispatch(96U));
    CHECK(!HAL::Platform::irq_is_enabled(96U));

    // Stat reflects attached endpoint & pending/total IRQ counters
    dev_grant_info info{};
    REQUIRE(Kernel::Syscalls::sys_milo_dev_stat(dev_fd, drv_va) == 0);
    REQUIRE(Kernel::MM::copy_from_user(drv->address_space(), &info, drv_va, sizeof(info)) == 0);
    CHECK(info.grant_id == grant_id);
    CHECK(info.mmio_paddr == 0x0A003000ULL);
    CHECK(info.mmio_size == 4096ULL);
    CHECK(info.irq_line == 96U);
    CHECK(info.owner_pid == drv->tgid());
    CHECK((info.flags & DEV_GRANT_FLAG_HAS_ENDPOINT) != 0U);
    CHECK(info.pending_irqs == 1U);
    CHECK(info.total_irqs == 1ULL);

    // Poll reports POLLIN while IRQ is pending
    Kernel::Core::KernelHandle* const dev_handle =
        drv->fds().get_handle(static_cast<uint64_t>(dev_fd));
    REQUIRE(dev_handle != nullptr);
    auto* const grant_obj = DeviceGrant::from_handle(dev_handle);
    REQUIRE(grant_obj != nullptr);
    CHECK(grant_obj->poll(POLLIN) == POLLIN);

    // Wait consumes the pending IRQ, and ack unmasks SPI 96 in HAL
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_wait(dev_fd, IPC_TIMEOUT_IMMEDIATE) == 1);
    CHECK(grant_obj->poll(POLLIN) == 0);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_ack(dev_fd) == 0);
    CHECK(HAL::Platform::irq_is_enabled(96U));

    // Unmapping MMIO removes PTE cleanly without touching PFA
    CHECK(Kernel::Syscalls::sys_munmap(mmio_va, 4096ULL) == 0);
    CHECK(!drv->address_space().query_user_page(mmio_va, mapped_pa, mapped_flags));

    // Revoking unregisters SPI 96, sets POLLHUP|POLLERR, and fails further IRQ ops with ERR_EPIPE
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(grant_id) == 0);
    CHECK(!HAL::Platform::irq_has_handler(96U));
    CHECK(grant_obj->poll(POLLIN) == kPollHupErr);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_wait(dev_fd, IPC_TIMEOUT_IMMEDIATE) == ERR_EPIPE);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_ack(dev_fd) == ERR_EPIPE);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*drv);
    Kernel::Process::Process::destroy(*root);
    Kernel::Process::Process::destroy(*other);
    CHECK(DeviceGrant::active_grant_count() == 0U);
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("Device delegation enforces MMIO_RO and auto-revokes on driver process exit",
          "[ipc][device][teardown]") {
    init_dev_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    uintptr_t root_va = 0U;
    uintptr_t drv_va = 0U;
    auto* const root = create_user_proc_with_page(root_va);
    auto* const drv = create_user_proc_with_page(drv_va);
    REQUIRE(root != nullptr);
    REQUIRE(drv != nullptr);

    // Grant read-only fw_cfg MMIO + SPI 97 to drv
    Kernel::Process::Process::set_current(root);
    const dev_grant_desc desc{
        .mmio_paddr = 0x09020000ULL,
        .mmio_size = 4096ULL,
        .irq_line = 97U,
        .flags = DEV_GRANT_FLAG_MMIO_RO,
        .endpoint_fd = -1,
    };
    REQUIRE(Kernel::MM::copy_to_user(root->address_space(), root_va, &desc, sizeof(desc)) == 0);
    const int64_t grant_id = Kernel::Syscalls::sys_milo_dev_grant(drv->tgid(), root_va);
    REQUIRE(grant_id > 0);

    Kernel::Process::Process::set_current(drv);
    const int64_t dev_fd_i64 =
        Kernel::Syscalls::sys_milo_dev_claim(static_cast<uint64_t>(grant_id), 0U);
    REQUIRE(dev_fd_i64 >= 0);
    const auto dev_fd = static_cast<int32_t>(dev_fd_i64);

    // Write mapping rejected on MMIO_RO grant; read mapping succeeds
    CHECK(Kernel::Syscalls::sys_milo_dev_map_mmio(dev_fd, 0U, PROT_READ | PROT_WRITE, 0ULL,
                                                  4096ULL) == ERR_EACCES);
    CHECK(Kernel::Syscalls::sys_milo_dev_map_mmio(dev_fd, 0U, PROT_READ, 0ULL, 4096ULL) > 0);

    // Pending signal interrupts blocking wait_irq with ERR_EINTR
    Kernel::Process::send_signal(*drv, Kernel::Process::SIG_TERM);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_wait(dev_fd, IPC_NO_TIMEOUT) == ERR_EINTR);

    // Destroying drv automatically revokes grant and unregisters SPI 97
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*drv);
    CHECK(!HAL::Platform::irq_has_handler(97U));
    CHECK(DeviceGrant::active_grant_count() == 0U);

    // Unclaimed grant is also cleaned up when its creator exits
    Kernel::Process::Process::set_current(root);
    const int64_t orphan_id = Kernel::Syscalls::sys_milo_dev_grant(999U, root_va);
    REQUIRE(orphan_id > 0);
    CHECK(DeviceGrant::active_grant_count() == 1U);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*root);
    CHECK(DeviceGrant::active_grant_count() == 0U);
}

TEST_CASE("DeviceSyscalls null-current guards, EBADF, EFAULT, and validation errors",
          "[device][syscalls][edge]") {
    init_dev_host_env();

    // Null current process guards
    Kernel::Process::Process::set_current(nullptr);
    CHECK(Kernel::Syscalls::sys_milo_dev_grant(1U, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_claim(1ULL, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_map_mmio(3, 0U, 0U, 0U, 4096U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_wait(3, 0ULL) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_ack(3) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_stat(3, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(1ULL) == ERR_EINVAL);

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    // EFAULT / EBADF / ENOENT guards
    CHECK(Kernel::Syscalls::sys_milo_dev_grant(proc->pid(), 0x1000U) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_dev_claim(99999ULL, 0U) == ERR_ENOENT);
    CHECK(Kernel::Syscalls::sys_milo_dev_map_mmio(99, 0U, 0U, 0U, 4096U) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_wait(99, 0ULL) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_dev_irq_ack(99) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_dev_stat(99, 0x1000U) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(99999ULL) == ERR_ENOENT);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
}

TEST_CASE("DeviceGrant direct API validation, claim/revoke errors, and handle guards",
          "[ipc][device][edge]") {
    init_dev_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    CHECK(DeviceGrant::from_handle(nullptr) == nullptr);
    CHECK(DeviceGrant::find_by_id(99999ULL) == nullptr);

    uintptr_t root_va = 0U;
    uintptr_t drv_va = 0U;
    auto* const root = create_user_proc_with_page(root_va);
    auto* const drv = create_user_proc_with_page(drv_va);
    REQUIRE(root != nullptr);
    REQUIRE(drv != nullptr);

    // Invalid grant descriptors
    Kernel::Process::Process::set_current(root);
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(99999ULL) == ERR_ENOENT);
    dev_grant_desc bad_desc{};
    bad_desc.mmio_paddr = 0x0A003000ULL;
    bad_desc.mmio_size = 0U; // invalid zero size
    REQUIRE(Kernel::MM::copy_to_user(root->address_space(), root_va, &bad_desc, sizeof(bad_desc)) ==
            0);
    CHECK(Kernel::Syscalls::sys_milo_dev_grant(drv->tgid(), root_va) == ERR_EINVAL);

    bad_desc.mmio_paddr = 0x0A003001ULL; // unaligned
    bad_desc.mmio_size = 4096U;
    REQUIRE(Kernel::MM::copy_to_user(root->address_space(), root_va, &bad_desc, sizeof(bad_desc)) ==
            0);
    CHECK(Kernel::Syscalls::sys_milo_dev_grant(drv->tgid(), root_va) == ERR_EINVAL);

    // Valid grant -> wrong-PID claim -> valid claim -> duplicate claim -> unauthorized revoke
    bad_desc.mmio_paddr = 0x0A003000ULL;
    bad_desc.mmio_size = 4096U;
    bad_desc.irq_line = 98U;
    REQUIRE(Kernel::MM::copy_to_user(root->address_space(), root_va, &bad_desc, sizeof(bad_desc)) ==
            0);
    const int64_t gid = Kernel::Syscalls::sys_milo_dev_grant(drv->tgid(), root_va);
    REQUIRE(gid > 0);

    DeviceGrant* const grant = DeviceGrant::find_by_id(static_cast<uint64_t>(gid));
    REQUIRE(grant != nullptr);
    Kernel::Core::KernelHandle* claimed_h = nullptr;
    CHECK(grant->claim_handle(root->tgid(), 0U, &claimed_h) == ERR_EACCES);
    REQUIRE(grant->claim_handle(drv->tgid(), 0U, &claimed_h) == 0);
    REQUIRE(claimed_h != nullptr);
    Kernel::Core::KernelHandle* dup_h = nullptr;
    CHECK(grant->claim_handle(drv->tgid(), 0U, &dup_h) == ERR_EBUSY);

    uintptr_t other_va = 0U;
    auto* const other = create_user_proc_with_page(other_va);
    REQUIRE(other != nullptr);
    Kernel::Process::Process::set_current(other);
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(static_cast<uint64_t>(gid)) == ERR_EPERM);

    Kernel::Process::Process::set_current(root);
    CHECK(Kernel::Syscalls::sys_milo_dev_revoke(static_cast<uint64_t>(gid)) == 0);
    claimed_h->release();
    grant->release();

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*other);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*drv);
    Kernel::Process::Process::destroy(*root);
    CHECK(DeviceGrant::active_grant_count() == 0U);
}
