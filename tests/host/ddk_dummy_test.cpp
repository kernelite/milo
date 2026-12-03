// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "../../drivers/dummy/DummyDriver.hpp"
#include "ddk/Bus.hpp"
#include "ddk/Driver.hpp"
#include "ddk/Resources.hpp"
#include "ddk/Services.hpp"
#include "ddk/Status.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

struct MockState {
    bool fail_alloc_dma{false};
    size_t mmio_mapped{0U};
    size_t mmio_unmapped{0U};
    size_t dma_allocated{0U};
    size_t dma_freed{0U};
    size_t irq_registered{0U};
    size_t irq_unregistered{0U};
    size_t events_created{0U};
    size_t events_destroyed{0U};
    size_t wakes{0U};
    size_t lock_acquires{0U};
    size_t lock_releases{0U};
    size_t log_calls{0U};
    Kernel::DDK::IrqHandler last_irq_fn{nullptr};
    void* last_irq_ctx{nullptr};
    uint32_t last_irq_num{0U};
};

class MockPlatformServices final : public Kernel::DDK::PlatformServices {
  public:
    MockPlatformServices() noexcept = default;
    ~MockPlatformServices() noexcept override = default;

    MockPlatformServices(const MockPlatformServices&) = delete;
    MockPlatformServices& operator=(const MockPlatformServices&) = delete;
    MockPlatformServices(MockPlatformServices&&) = delete;
    MockPlatformServices& operator=(MockPlatformServices&&) = delete;

    Kernel::DDK::Result<Kernel::DDK::MmioRegion> map_mmio(uintptr_t paddr,
                                                          size_t size) noexcept override {
        if (paddr == 0U || size == 0U) {
            return Kernel::DDK::Status::InvalidArg;
        }
        m_state.mmio_mapped++;
        return Kernel::DDK::MmioRegion(this, reinterpret_cast<uintptr_t>(m_mmio_backing), size);
    }

    void unmap_mmio(uintptr_t /*vaddr*/, size_t /*size*/) noexcept override {
        m_state.mmio_unmapped++;
    }

    Kernel::DDK::Result<Kernel::DDK::DmaBuffer> alloc_dma(size_t size,
                                                          size_t /*align*/) noexcept override {
        if (m_state.fail_alloc_dma) {
            return Kernel::DDK::Status::OutOfMemory;
        }
        if (size == 0U || size > sizeof(m_dma_backing)) {
            return Kernel::DDK::Status::InvalidArg;
        }
        for (size_t i = 0U; i < size; ++i) {
            m_dma_backing[i] = 0xAAU;
        }
        m_state.dma_allocated++;
        return Kernel::DDK::DmaBuffer(this, m_dma_backing, 0x41000000ULL, size);
    }

    void free_dma(void* /*virt_ptr*/, uintptr_t /*phys_addr*/, size_t /*size*/) noexcept override {
        m_state.dma_freed++;
    }

    Kernel::DDK::Result<Kernel::DDK::IrqHandle>
    register_irq(uint32_t irq, Kernel::DDK::IrqHandler fn, void* ctx) noexcept override {
        if (fn == nullptr) {
            return Kernel::DDK::Status::InvalidArg;
        }
        m_state.irq_registered++;
        m_state.last_irq_num = irq;
        m_state.last_irq_fn = fn;
        m_state.last_irq_ctx = ctx;
        return Kernel::DDK::IrqHandle(this, irq);
    }

    void unregister_irq(uint32_t /*irq*/) noexcept override {
        m_state.irq_unregistered++;
        m_state.last_irq_fn = nullptr;
        m_state.last_irq_ctx = nullptr;
    }

    Kernel::DDK::IrqLock acquire_irq_lock() noexcept override {
        m_state.lock_acquires++;
        return Kernel::DDK::IrqLock(this, 1ULL);
    }

    void release_irq_lock(uint64_t /*saved_state*/) noexcept override { m_state.lock_releases++; }

    Kernel::DDK::Result<Kernel::DDK::EventHandle> create_event() noexcept override {
        m_state.events_created++;
        return Kernel::DDK::EventHandle(this, &m_event_token);
    }

    void destroy_event(void* /*native_event*/) noexcept override { m_state.events_destroyed++; }
    void wait_event(void* /*native_event*/) noexcept override {}
    void wake_one_event(void* /*native_event*/) noexcept override { m_state.wakes++; }
    void wake_all_event(void* /*native_event*/) noexcept override { m_state.wakes++; }

    void log(Kernel::DDK::LogLevel /*level*/, const char* /*tag*/,
             const char* /*msg*/) noexcept override {
        m_state.log_calls++;
    }

    void trigger_irq() const noexcept {
        if (m_state.last_irq_fn != nullptr) {
            m_state.last_irq_fn(m_state.last_irq_num, m_state.last_irq_ctx);
        }
    }

    [[nodiscard]] MockState& state() noexcept { return m_state; }

  private:
    MockState m_state{};
    alignas(16) uint8_t m_mmio_backing[256]{};
    alignas(16) uint8_t m_dma_backing[4096]{};
    uint32_t m_event_token{1U};
};

} // namespace

TEST_CASE("DummyDriver metadata and RAII lifecycle via Driver interface", "[ddk][dummy]") {
    const auto& meta = Drivers::Dummy::DummyDriver::metadata();
    CHECK(meta.ddk_abi_version == Kernel::DDK::DDK_ABI_VERSION);
    REQUIRE(meta.name != nullptr);
    REQUIRE(meta.create_instance != nullptr);
    REQUIRE(meta.destroy_instance != nullptr);

    Kernel::DDK::Driver* const drv = meta.create_instance();
    REQUIRE(drv != nullptr);

    Kernel::DDK::DeviceDescriptor bad_dev{};
    bad_dev.compatible = "other,device";
    CHECK_FALSE(drv->probe(bad_dev));

    Kernel::DDK::DeviceDescriptor dev{};
    dev.bus = Kernel::DDK::BusType::Mmio;
    dev.compatible = Drivers::Dummy::DummyDriver::kCompatible;
    dev.mmio_base = 0x0A000000ULL;
    dev.mmio_size = 256U;
    dev.irq = 48U;
    CHECK(drv->probe(dev));

    MockPlatformServices mock;
    REQUIRE(drv->init(mock, dev) == Kernel::DDK::Status::Ok);
    CHECK(mock.state().mmio_mapped == 1U);
    CHECK(mock.state().dma_allocated == 1U);
    CHECK(mock.state().events_created == 1U);
    CHECK(mock.state().irq_registered == 1U);
    CHECK(mock.state().log_calls >= 1U);

    mock.trigger_irq();
    CHECK(mock.state().lock_acquires == 1U);
    CHECK(mock.state().lock_releases == 1U);
    CHECK(mock.state().wakes == 1U);

    CHECK(drv->init(mock, dev) == Kernel::DDK::Status::AlreadyInitialized);

    meta.destroy_instance(drv);
    CHECK(mock.state().mmio_unmapped == 1U);
    CHECK(mock.state().dma_freed == 1U);
    CHECK(mock.state().events_destroyed == 1U);
    CHECK(mock.state().irq_unregistered == 1U);
}

TEST_CASE("DummyDriver zeroes DMA buffer, tracks IRQ count, and rolls back on OOM",
          "[ddk][dummy]") {
    Drivers::Dummy::DummyDriver dummy;
    MockPlatformServices mock;

    Kernel::DDK::DeviceDescriptor dev{};
    dev.bus = Kernel::DDK::BusType::Mmio;
    dev.vendor_id = Drivers::Dummy::DummyDriver::kDefaultVendorId;
    dev.device_id = Drivers::Dummy::DummyDriver::kDefaultDeviceId;
    dev.mmio_base = 0x0A000000ULL;
    dev.mmio_size = 256U;
    dev.irq = 48U;

    REQUIRE(dummy.probe(dev));
    REQUIRE(dummy.init(mock, dev) == Kernel::DDK::Status::Ok);
    CHECK(dummy.is_initialized());

    const auto* dma_bytes = static_cast<const uint8_t*>(dummy.scratch_dma().virt_ptr());
    REQUIRE(dma_bytes != nullptr);
    CHECK(dma_bytes[0] == 0U);
    CHECK(dma_bytes[4095] == 0U);

    mock.trigger_irq();
    CHECK(dummy.irq_count() == 1U);
    dummy.shutdown();
    CHECK_FALSE(dummy.is_initialized());

    mock.state().fail_alloc_dma = true;
    CHECK(dummy.init(mock, dev) == Kernel::DDK::Status::OutOfMemory);
    CHECK(mock.state().mmio_unmapped == 2U);
}
