// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "hal/platform.hpp"
#include "hal/test_hooks.hpp"
#include "ipc/DeviceGrant.hpp"
#include "ipc/Endpoint.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/device.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

namespace {

using Kernel::IPC::DeviceGrant;
using Kernel::IPC::Endpoint;
using namespace Kernel::UAPI;

constexpr uint32_t kVirtioMagicValue = 0x74726976U; // "virt"
constexpr uint32_t kOpcodeDriverReady = 0x445256U;

struct DriverTaskArgs {
    uint64_t grant_id{0ULL};
    Endpoint* sync_ep{nullptr};
    uint32_t irq_line{DEV_IRQ_NONE};
    uintptr_t mmio_paddr{0U};
    uintptr_t mapped_va{0U};
    uintptr_t mapped_pa{0U};
    bool pte_is_device{false};
    uint32_t magic_read{0U};
    int64_t irq_wait_rc{-1};
    bool masked_before_ack{false};
    bool unmasked_after_ack{false};
    bool ok{false};
    bool done{false};
};

struct IrqTriggerArgs {
    Endpoint* sync_ep{nullptr};
    uint32_t irq_line{DEV_IRQ_NONE};
    bool dispatched{false};
    bool done{false};
};

void delegated_driver_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<DriverTaskArgs*>(raw_arg);
    auto* const proc = Kernel::Process::Process::current();
    if (args == nullptr || args->sync_ep == nullptr || proc == nullptr) {
        return;
    }

    const int64_t dev_fd_i64 =
        Kernel::Syscalls::sys_milo_dev_claim(args->grant_id, DEV_GRANT_FLAG_CLOEXEC);
    if (dev_fd_i64 < 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    const auto dev_fd = static_cast<int32_t>(dev_fd_i64);

    const int64_t va_i64 =
        Kernel::Syscalls::sys_milo_dev_map_mmio(dev_fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 4096ULL);
    if (va_i64 <= 0) {
        __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
        return;
    }
    args->mapped_va = static_cast<uintptr_t>(va_i64);

    HAL::PageFlags flags = HAL::PageFlags::None;
    if (proc->address_space().query_user_page(args->mapped_va, args->mapped_pa, flags)) {
        args->pte_is_device = HAL::has_flag(flags, HAL::PageFlags::User) &&
                              HAL::has_flag(flags, HAL::PageFlags::Device);
    }

    // Read 32-bit VirtIO-MMIO magic register directly through the delegated TTBR0 Device PTE
    // (VirtIO-MMIO requires 32-bit aligned loads; byte-wise memcpy returns 0 on QEMU virt).
    args->magic_read = *reinterpret_cast<const volatile uint32_t*>(args->mapped_va);

    // Notify trigger peer that driver is armed and entering blocking irq_wait()
    ipc_message ready{};
    ready.header.opcode = kOpcodeDriverReady;
    (void)args->sync_ep->send(ready, IPC_NO_TIMEOUT);

    // Block on WaitQueue until delegated GICv2 SPI fires
    args->irq_wait_rc = Kernel::Syscalls::sys_milo_dev_irq_wait(dev_fd, IPC_NO_TIMEOUT);
    args->masked_before_ack = !HAL::Platform::irq_is_enabled(args->irq_line);

    const int64_t ack_rc = Kernel::Syscalls::sys_milo_dev_irq_ack(dev_fd);
    args->unmasked_after_ack = (ack_rc == 0) && HAL::Platform::irq_is_enabled(args->irq_line);

    const int64_t unmap_rc = Kernel::Syscalls::sys_munmap(args->mapped_va, 4096ULL);
    args->ok = args->pte_is_device && (args->mapped_pa == args->mmio_paddr) &&
               (args->magic_read == kVirtioMagicValue) && (args->irq_wait_rc == 1) &&
               args->masked_before_ack && args->unmasked_after_ack && (unmap_rc == 0);
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

void irq_trigger_entry(uintptr_t raw_arg) noexcept {
    auto* const args = reinterpret_cast<IrqTriggerArgs*>(raw_arg);
    if (args == nullptr || args->sync_ep == nullptr) {
        return;
    }

    ipc_message ready{};
    if (args->sync_ep->recv(ready, IPC_NO_TIMEOUT) == 0 &&
        ready.header.opcode == kOpcodeDriverReady) {
        // Yield once so driver enters blocking wait_irq(), then trigger real GICv2 SPI dispatch
        Kernel::Scheduler::yield();
        args->dispatched = HAL::Platform::irq_dispatch(args->irq_line);
    }
    __atomic_store_n(&args->done, true, __ATOMIC_RELEASE);
}

} // namespace

void cmd_test_dev() noexcept {
    Kernel::Log::info(kTestTag,
                      "Running Controlled IRQ, MMIO & Device Endpoint Delegation Suite...");

    const size_t grants_before = DeviceGrant::active_grant_count();
    const size_t procs_before = Kernel::Process::Process::active_count();
    const uintptr_t orig_root = Kernel::MM::AddressSpace::current_root_paddr();

    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();

    size_t slot_count = 0U;
    uintptr_t virtio_base = 0U;
    size_t stride = 0U;
    uint32_t first_spi = 0U;
    HAL::Platform::default_virtio_mmio_layout(slot_count, virtio_base, stride, first_spi);
    const uintptr_t delegated_mmio_pa =
        virtio_base + (uintptr_t{3U} * 4096U); // Top 4 KiB VirtIO-MMIO page
    const uint32_t probe_irq = HAL::Platform::probe_spi_irq_id();

    Endpoint* const sync_ep = Endpoint::create(0U);
    auto* const drv = Kernel::Process::Process::create(0U);
    auto* const trig = Kernel::Process::Process::create(0U);

    bool setup_ok = false;
    DeviceGrant* grant_obj = nullptr;
    int64_t grant_id = -1;
    if (sync_ep != nullptr && drv != nullptr && trig != nullptr) {
        auto drv_as = Kernel::MM::AddressSpace::create();
        if (drv_as.is_ok()) {
            drv->address_space() = static_cast<Kernel::MM::AddressSpace&&>(drv_as.value());
            const auto platform = HAL::get_platform_info();
            drv->set_mmap_next_vaddr(platform.user_stack_top -
                                     Kernel::Process::DEFAULT_USER_STACK_SIZE);

            const dev_grant_desc desc{
                .mmio_paddr = delegated_mmio_pa,
                .mmio_size = 4096ULL,
                .irq_line = probe_irq,
                .flags = 0U,
                .endpoint_fd = -1,
            };
            grant_id = DeviceGrant::create(0U, drv->tgid(), desc, sync_ep, grant_obj);
            setup_ok = (grant_id > 0 && grant_obj != nullptr);
        }
    }

    assert_test(setup_ok,
                "Created controlled DeviceGrant (VirtIO-MMIO page + GICv2 SPI + Endpoint)");

    if (setup_ok) {
        DriverTaskArgs drv_args{
            .grant_id = static_cast<uint64_t>(grant_id),
            .sync_ep = sync_ep,
            .irq_line = probe_irq,
            .mmio_paddr = delegated_mmio_pa,
        };
        IrqTriggerArgs trig_args{
            .sync_ep = sync_ep,
            .irq_line = probe_irq,
        };

        HAL::Test::init_kernel_thread_context(drv->kctx(), drv->kstack_top(),
                                              &delegated_driver_entry,
                                              reinterpret_cast<uintptr_t>(&drv_args));
        drv->set_kctx_initialized(true);

        HAL::Test::init_kernel_thread_context(trig->kctx(), trig->kstack_top(), &irq_trigger_entry,
                                              reinterpret_cast<uintptr_t>(&trig_args));
        trig->set_kctx_initialized(true);

        Kernel::Scheduler::enqueue(drv);
        Kernel::Scheduler::enqueue(trig);
        while (drv->state() != Kernel::Process::ProcessState::Zombie ||
               trig->state() != Kernel::Process::ProcessState::Zombie) {
            Kernel::Scheduler::run_until_idle();
        }
        Kernel::MM::AddressSpace::activate_root(orig_root);

        assert_test(drv_args.pte_is_device && drv_args.mapped_pa == delegated_mmio_pa &&
                        drv_args.magic_read == kVirtioMagicValue,
                    "Delegated Device-nGnRnE MMIO page mapped in user AS and read VirtIO magic");
        assert_test(trig_args.done && trig_args.dispatched && drv_args.done &&
                        drv_args.irq_wait_rc == 1 && drv_args.masked_before_ack &&
                        drv_args.unmasked_after_ack && drv_args.ok,
                    "Delegated GICv2 SPI masked on delivery, woke driver, and unmasked on irq_ack");
    }

    if (drv != nullptr) {
        Kernel::Process::Process::destroy(*drv);
    }
    if (trig != nullptr) {
        Kernel::Process::Process::destroy(*trig);
    }
    if (sync_ep != nullptr) {
        sync_ep->release();
    }

    assert_test(!HAL::Platform::irq_has_handler(probe_irq) &&
                    DeviceGrant::active_grant_count() == grants_before &&
                    Kernel::Process::Process::active_count() == procs_before,
                "Driver exit automatically unregistered GICv2 SPI and released DeviceGrant");
}

} // namespace Kernel::Shell::Tests
