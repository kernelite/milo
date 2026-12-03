// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "ddk/Bus.hpp"
#include "ddk/Driver.hpp"
#include "ddk/Resources.hpp"
#include "ddk/Services.hpp"
#include "ddk/Status.hpp"

#include <cstdint>

namespace Drivers::Dummy {

class DummyDriver final : public Kernel::DDK::Driver {
  public:
    static constexpr const char* kCompatible = "milo,dummy-device";
    static constexpr uint32_t kDefaultVendorId = 0x1AF4U;
    static constexpr uint32_t kDefaultDeviceId = 0xD001U;

    DummyDriver() noexcept = default;
    ~DummyDriver() noexcept override { shutdown(); }

    DummyDriver(const DummyDriver&) = delete;
    DummyDriver& operator=(const DummyDriver&) = delete;
    DummyDriver(DummyDriver&&) = delete;
    DummyDriver& operator=(DummyDriver&&) = delete;

    [[nodiscard]] bool probe(const Kernel::DDK::DeviceDescriptor& dev) noexcept override;
    [[nodiscard]] Kernel::DDK::Status
    init(Kernel::DDK::PlatformServices& services,
         const Kernel::DDK::DeviceDescriptor& dev) noexcept override;
    void shutdown() noexcept override;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] const Kernel::DDK::DmaBuffer& scratch_dma() const noexcept { return m_dma; }
    [[nodiscard]] const Kernel::DDK::EventHandle& event() const noexcept { return m_event; }
    [[nodiscard]] uint32_t irq_count() const noexcept { return m_irq_count; }

    static const Kernel::DDK::DriverMetadata& metadata() noexcept;

  private:
    static void on_irq(uint32_t irq, void* ctx) noexcept;

    Kernel::DDK::PlatformServices* m_services{nullptr};
    Kernel::DDK::MmioRegion m_mmio;
    Kernel::DDK::DmaBuffer m_dma;
    Kernel::DDK::IrqHandle m_irq;
    Kernel::DDK::EventHandle m_event;
    uint32_t m_irq_count{0U};
    bool m_initialized{false};
};

} // namespace Drivers::Dummy
