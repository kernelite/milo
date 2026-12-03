// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::DDK {

enum class BusType : uint8_t {
    Mmio = 0U,
    Pci = 1U,
    Platform = 2U,
};

struct DeviceDescriptor {
    BusType bus{BusType::Mmio};
    const char* compatible{nullptr};
    uintptr_t mmio_base{0U};
    size_t mmio_size{0U};
    uint32_t irq{0U};
    uint32_t device_id{0U};
    uint32_t vendor_id{0U};
};

} // namespace Kernel::DDK
