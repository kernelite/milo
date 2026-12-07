// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "mm/AddressSpace.hpp"

#include <cstdint>

namespace Kernel::Sync {

void futex_reset() noexcept;

[[nodiscard]] int64_t futex_wait(uintptr_t uaddr, uint32_t expected_val, bool has_timeout,
                                 uint64_t timeout_ns, bool abs_timeout = false) noexcept;

[[nodiscard]] int64_t futex_wait_bitset(uintptr_t uaddr, uint32_t expected_val, uint32_t bitset,
                                        bool has_timeout, uint64_t timeout_ns, bool abs_timeout,
                                        bool clock_realtime = false) noexcept;

[[nodiscard]] int64_t futex_wake(uintptr_t uaddr, uint32_t max_wake) noexcept;

[[nodiscard]] int64_t futex_wake_bitset(uintptr_t uaddr, uint32_t max_wake,
                                        uint32_t bitset) noexcept;

[[nodiscard]] int64_t futex_wake_in_as(Kernel::MM::AddressSpace& as, uintptr_t uaddr,
                                       uint32_t max_wake) noexcept;

[[nodiscard]] int64_t futex_wake_bitset_in_as(Kernel::MM::AddressSpace& as, uintptr_t uaddr,
                                              uint32_t max_wake, uint32_t bitset) noexcept;

[[nodiscard]] int64_t futex_requeue(uintptr_t uaddr1, uintptr_t uaddr2, uint32_t max_wake,
                                    uint32_t max_requeue, bool has_cmp_val,
                                    uint32_t cmp_val) noexcept;

} // namespace Kernel::Sync
