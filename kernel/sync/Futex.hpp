// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "mm/AddressSpace.hpp"

#include <cstdint>

namespace Kernel::Sync {

void futex_reset() noexcept;

[[nodiscard]] int64_t futex_wait(uintptr_t uaddr, uint32_t expected_val, bool has_timeout,
                                 uint64_t timeout_ns, bool abs_timeout = false) noexcept;

[[nodiscard]] int64_t futex_wake(uintptr_t uaddr, uint32_t max_wake) noexcept;

[[nodiscard]] int64_t futex_wake_in_as(Kernel::MM::AddressSpace& as, uintptr_t uaddr,
                                       uint32_t max_wake) noexcept;

} // namespace Kernel::Sync
