// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_ddk.cpp
// ==========================================================================

#include "../../drivers/dummy/DummyDriver.hpp"
#include "core/log.hpp"
#include "ddk/Bus.hpp"
#include "ddk/Driver.hpp"
#include "ddk/KernelPlatformServices.hpp"
#include "ddk/Status.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_ddk() noexcept {
    Kernel::Log::info(kTestTag, "Running Modular DDK & KernelPlatformServices Suite...");

    const size_t free_baseline = Kernel::MM::pfa_free_pages_count();
    auto& services = Kernel::DDK::kernel_platform_services();
    const auto& meta = Drivers::Dummy::DummyDriver::metadata();

    assert_test(meta.ddk_abi_version == Kernel::DDK::DDK_ABI_VERSION &&
                    meta.create_instance != nullptr && meta.destroy_instance != nullptr,
                "DummyDriver metadata ABI version and lifecycle hooks are valid");
    if (meta.create_instance == nullptr || meta.destroy_instance == nullptr) {
        return;
    }

    Kernel::DDK::Driver* const drv = meta.create_instance();
    assert_test(drv != nullptr, "DummyDriver instantiated from static storage");
    if (drv == nullptr) {
        return;
    }

    Kernel::DDK::DeviceDescriptor dev{};
    dev.bus = Kernel::DDK::BusType::Mmio;
    dev.compatible = Drivers::Dummy::DummyDriver::kCompatible;
    dev.mmio_base = 0x09000000ULL;
    dev.mmio_size = 4096U;
    dev.irq = 0U;

    assert_test(drv->probe(dev), "DummyDriver::probe matched compatible device descriptor");

    const auto init_st = drv->init(services, dev);
    assert_test(init_st == Kernel::DDK::Status::Ok,
                "DummyDriver::init succeeded via KernelPlatformServices");
    assert_test(Kernel::MM::pfa_free_pages_count() < free_baseline,
                "DummyDriver allocated DMA frame from PFA via KernelPlatformServices");

    {
        auto lock = services.acquire_irq_lock();
        assert_test(lock.is_locked(), "KernelPlatformServices::acquire_irq_lock acquired");
    }

    meta.destroy_instance(drv);
    assert_test(Kernel::MM::pfa_free_pages_count() == free_baseline,
                "DummyDriver teardown reclaimed all DMA frames to PFA baseline");
}

} // namespace Kernel::Shell::Tests
