// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "DummyDriver.hpp"

#include <new>

namespace Drivers::Dummy {

namespace {

bool str_eq(const char* a, const char* b) noexcept {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

alignas(DummyDriver) unsigned char g_dummy_storage[sizeof(DummyDriver)]{};
bool g_dummy_in_use = false;

Kernel::DDK::Driver* create_dummy() noexcept {
    if (g_dummy_in_use) {
        return nullptr;
    }
    g_dummy_in_use = true;
    return new (g_dummy_storage) DummyDriver();
}

void destroy_dummy(Kernel::DDK::Driver* drv) noexcept {
    if (drv == nullptr || !g_dummy_in_use) {
        return;
    }
    drv->~Driver();
    g_dummy_in_use = false;
}

const Kernel::DDK::DriverMetadata kDummyMetadata{
    .ddk_abi_version = Kernel::DDK::DDK_ABI_VERSION,
    .name = "milo-dummy",
    .create_instance = create_dummy,
    .destroy_instance = destroy_dummy,
};

} // namespace

bool DummyDriver::probe(const Kernel::DDK::DeviceDescriptor& dev) noexcept {
    if (dev.compatible != nullptr && str_eq(dev.compatible, kCompatible)) {
        return true;
    }
    return dev.vendor_id == kDefaultVendorId && dev.device_id == kDefaultDeviceId;
}

Kernel::DDK::Status DummyDriver::init(Kernel::DDK::PlatformServices& services,
                                      const Kernel::DDK::DeviceDescriptor& dev) noexcept {
    if (m_initialized) {
        return Kernel::DDK::Status::AlreadyInitialized;
    }

    m_services = &services;

    if (dev.mmio_base != 0U && dev.mmio_size != 0U) {
        auto mmio_res = services.map_mmio(dev.mmio_base, dev.mmio_size);
        if (mmio_res.is_err()) {
            shutdown();
            return mmio_res.error();
        }
        m_mmio = static_cast<Kernel::DDK::MmioRegion&&>(mmio_res.value());
    }

    auto dma_res = services.alloc_dma(4096U, 4096U);
    if (dma_res.is_err()) {
        shutdown();
        return dma_res.error();
    }
    m_dma = static_cast<Kernel::DDK::DmaBuffer&&>(dma_res.value());
    m_dma.zero();

    auto evt_res = services.create_event();
    if (evt_res.is_err()) {
        shutdown();
        return evt_res.error();
    }
    m_event = static_cast<Kernel::DDK::EventHandle&&>(evt_res.value());

    if (dev.irq != 0U) {
        auto irq_res = services.register_irq(dev.irq, &DummyDriver::on_irq, this);
        if (irq_res.is_err()) {
            shutdown();
            return irq_res.error();
        }
        m_irq = static_cast<Kernel::DDK::IrqHandle&&>(irq_res.value());
    }

    m_initialized = true;
    services.log(Kernel::DDK::LogLevel::Info, "dummy", "DummyDriver initialized.");
    return Kernel::DDK::Status::Ok;
}

void DummyDriver::shutdown() noexcept {
    if (m_services != nullptr && m_initialized) {
        m_services->log(Kernel::DDK::LogLevel::Info, "dummy", "DummyDriver shutting down.");
    }
    m_irq.reset();
    m_event.reset();
    m_dma.reset();
    m_mmio.reset();
    m_irq_count = 0U;
    m_initialized = false;
    m_services = nullptr;
}

void DummyDriver::on_irq(uint32_t /*irq*/, void* ctx) noexcept {
    auto* const self = static_cast<DummyDriver*>(ctx);
    if (self == nullptr || self->m_services == nullptr) {
        return;
    }
    auto lock = self->m_services->acquire_irq_lock();
    self->m_irq_count++;
    self->m_event.wake_all();
    lock.unlock();
}

const Kernel::DDK::DriverMetadata& DummyDriver::metadata() noexcept {
    return kDummyMetadata;
}

} // namespace Drivers::Dummy
