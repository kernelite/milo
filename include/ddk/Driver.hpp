// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "ddk/Bus.hpp"
#include "ddk/Services.hpp"
#include "ddk/Status.hpp"

#include <cstdint>

namespace Kernel::DDK {

inline constexpr uint32_t DDK_ABI_VERSION = 1U;

class Driver {
  public:
    virtual ~Driver() noexcept = default;

    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;
    Driver(Driver&&) = delete;
    Driver& operator=(Driver&&) = delete;

    [[nodiscard]] virtual bool probe(const DeviceDescriptor& dev) noexcept = 0;
    [[nodiscard]] virtual Status init(PlatformServices& services,
                                      const DeviceDescriptor& dev) noexcept = 0;
    virtual void shutdown() noexcept = 0;

  protected:
    constexpr Driver() noexcept = default;
};

struct DriverMetadata {
    uint32_t ddk_abi_version{DDK_ABI_VERSION};
    const char* name{nullptr};
    Driver* (*create_instance)() noexcept {nullptr};
    void (*destroy_instance)(Driver*) noexcept {nullptr};
};

} // namespace Kernel::DDK
