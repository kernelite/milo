// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::UAPI {

inline constexpr size_t DEV_MAX_MMIO_PAGES = 64U; // Up to 256 KiB per delegated MMIO window
inline constexpr uint32_t DEV_IRQ_NONE = UINT32_MAX;

// Device grant & claim flags
inline constexpr uint32_t DEV_GRANT_FLAG_CLOEXEC = 1U << 0U;
inline constexpr uint32_t DEV_GRANT_FLAG_NONBLOCK = 1U << 1U;
inline constexpr uint32_t DEV_GRANT_FLAG_MMIO_RO = 1U << 2U;
inline constexpr uint32_t DEV_GRANT_FLAG_EDGE_IRQ = 1U << 3U;
inline constexpr uint32_t DEV_GRANT_FLAG_HAS_ENDPOINT = 1U << 4U;

// Milo-native microkernel device delegation syscall numbers (continuing after SYS_MILO_SHM_*)
inline constexpr uint64_t SYS_MILO_DEV_GRANT = 524U;
inline constexpr uint64_t SYS_MILO_DEV_CLAIM = 525U;
inline constexpr uint64_t SYS_MILO_DEV_MAP_MMIO = 526U;
inline constexpr uint64_t SYS_MILO_DEV_IRQ_WAIT = 527U;
inline constexpr uint64_t SYS_MILO_DEV_IRQ_ACK = 528U;
inline constexpr uint64_t SYS_MILO_DEV_STAT = 529U;
inline constexpr uint64_t SYS_MILO_DEV_REVOKE = 530U;

struct dev_grant_desc {
    uint64_t mmio_paddr{0ULL};
    uint64_t mmio_size{0ULL};
    uint32_t irq_line{DEV_IRQ_NONE};
    uint32_t flags{0U};
    int32_t endpoint_fd{-1};
    uint32_t reserved{0U};
};

static_assert(sizeof(dev_grant_desc) == 32U, "dev_grant_desc ABI size mismatch");

struct dev_grant_info {
    uint64_t grant_id{0ULL};
    uint64_t mmio_paddr{0ULL};
    uint64_t mmio_size{0ULL};
    uint32_t irq_line{DEV_IRQ_NONE};
    uint32_t owner_pid{0U};
    uint32_t flags{0U};
    uint32_t pending_irqs{0U};
    uint64_t total_irqs{0ULL};
};

static_assert(sizeof(dev_grant_info) == 48U, "dev_grant_info ABI size mismatch");

} // namespace Kernel::UAPI
