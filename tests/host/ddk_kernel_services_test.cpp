// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "ddk/KernelPlatformServices.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>
#include <string>

namespace {

void init_ddk_host_env() noexcept {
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
}

void append_log(const char* data, size_t len, void* ctx) noexcept {
    auto* out = static_cast<std::string*>(ctx);
    if (out != nullptr && data != nullptr && len > 0U) {
        out->append(data, len);
    }
}

struct IrqTestCtx {
    uint32_t last_irq{0U};
    size_t count{0U};
};

void test_ddk_irq_handler(uint32_t irq, void* raw_ctx) noexcept {
    auto* ctx = static_cast<IrqTestCtx*>(raw_ctx);
    if (ctx != nullptr) {
        ctx->last_irq = irq;
        ctx->count++;
    }
}

} // namespace

TEST_CASE("KernelPlatformServices MMIO and DMA allocation with RAII cleanup", "[ddk][kernel]") {
    init_ddk_host_env();
    auto& svc = Kernel::DDK::kernel_platform_services();

    // Invalid MMIO args
    CHECK(svc.map_mmio(0U, 4096U).error() == Kernel::DDK::Status::InvalidArg);
    CHECK(svc.map_mmio(0x0A000000ULL, 0U).error() == Kernel::DDK::Status::InvalidArg);

    auto mmio_res = svc.map_mmio(0x0A000000ULL, 512U);
    REQUIRE(mmio_res.is_ok());
    CHECK(mmio_res->is_valid());
    CHECK(mmio_res->size() == 512U);

    // Invalid DMA args and unsupported alignment
    const size_t page_size = HAL::get_platform_info().page_size;
    CHECK(svc.alloc_dma(0U, page_size).error() == Kernel::DDK::Status::InvalidArg);
    CHECK(svc.alloc_dma(page_size, page_size * 2U).error() == Kernel::DDK::Status::Unsupported);

    // DMA allocation & RAII release preserves PFA free count
    const size_t free_before = Kernel::MM::pfa_free_pages_count();
    {
        auto dma_res = svc.alloc_dma(page_size + 128U, page_size);
        REQUIRE(dma_res.is_ok());
        CHECK(dma_res->is_valid());
        CHECK(dma_res->size() == page_size * 2U);
        CHECK(dma_res->virt_ptr() != nullptr);
        CHECK(dma_res->phys_addr() != 0U);
        CHECK(Kernel::MM::pfa_free_pages_count() == free_before - 2U);
    }
    CHECK(Kernel::MM::pfa_free_pages_count() == free_before);

    // OOM returns Status::OutOfMemory
    auto huge_dma = svc.alloc_dma(HostTest::SIM_RAM_SIZE * 2U, page_size);
    CHECK(huge_dma.is_err());
    CHECK(huge_dma.error() == Kernel::DDK::Status::OutOfMemory);
}

TEST_CASE("KernelPlatformServices IRQ registration, IrqLock, EventHandle pool, and logging",
          "[ddk][kernel]") {
    init_ddk_host_env();
    HAL::Platform::init_irq_controller();
    auto& svc = Kernel::DDK::kernel_platform_services();

    // IRQ registration validates nullptr and propagates HAL rejection as Status::Busy
    CHECK(svc.register_irq(48U, nullptr, nullptr).error() == Kernel::DDK::Status::InvalidArg);
    IrqTestCtx irq_ctx{};
    auto irq_res = svc.register_irq(48U, test_ddk_irq_handler, &irq_ctx);
    CHECK(irq_res.is_err());
    CHECK(irq_res.error() == Kernel::DDK::Status::Busy);
    svc.unregister_irq(48U);

    // IrqLock preserves prior interrupt state
    HAL::get_cpu().enable_interrupts();
    REQUIRE(HAL::get_cpu().interrupts_enabled());
    {
        auto lock = svc.acquire_irq_lock();
        CHECK(lock.is_locked());
        CHECK_FALSE(HAL::get_cpu().interrupts_enabled());
    }
    CHECK(HAL::get_cpu().interrupts_enabled());

    HAL::get_cpu().disable_interrupts();
    {
        auto lock = svc.acquire_irq_lock();
        CHECK_FALSE(HAL::get_cpu().interrupts_enabled());
    }
    CHECK_FALSE(HAL::get_cpu().interrupts_enabled());

    // EventHandle pool exhaustion & reclamation
    {
        Kernel::DDK::EventHandle pool[Kernel::DDK::KernelPlatformServices::MAX_EVENTS]{};
        for (size_t i = 0U; i < Kernel::DDK::KernelPlatformServices::MAX_EVENTS; ++i) {
            auto evt_res = svc.create_event();
            REQUIRE(evt_res.is_ok());
            pool[i] = static_cast<Kernel::DDK::EventHandle&&>(evt_res.value());
        }
        CHECK(svc.create_event().error() == Kernel::DDK::Status::OutOfMemory);
        pool[0].wake_one();
        pool[1].wake_all();
    }
    auto reused_evt = svc.create_event();
    CHECK(reused_evt.is_ok());

    // Logging routes into Kernel::Log ring buffer
    Kernel::Log::clear_ring();
    svc.log(Kernel::DDK::LogLevel::Trace, "ddk-test", "t");
    svc.log(Kernel::DDK::LogLevel::Debug, "ddk-test", "d");
    svc.log(Kernel::DDK::LogLevel::Info, "ddk-test", "i");
    svc.log(Kernel::DDK::LogLevel::Warn, "ddk-test", "bridge ok");
    svc.log(Kernel::DDK::LogLevel::Error, "ddk-test", "e");
    svc.log(static_cast<Kernel::DDK::LogLevel>(99), nullptr, nullptr);
    std::string jsonl;
    CHECK(Kernel::Log::dump_jsonl(append_log, &jsonl, Kernel::Log::Level::Trace, 0U) == 6U);
    CHECK(jsonl.find("\"level\":\"WARN\",\"tag\":\"ddk-test\",\"msg\":\"bridge ok\"") !=
          std::string::npos);

    // Null/zero defensive guards and successful IRQ registration
    svc.free_dma(nullptr, 0U, 0U);
    svc.destroy_event(nullptr);
    svc.wait_event(nullptr);
    svc.wake_one_event(nullptr);
    svc.wake_all_event(nullptr);
    HostTest::enable_mock_irq_controller(true);
    {
        auto ok_irq = svc.register_irq(96U, test_ddk_irq_handler, &irq_ctx);
        CHECK(ok_irq.is_ok());
    }
    HostTest::enable_mock_irq_controller(false);
}
