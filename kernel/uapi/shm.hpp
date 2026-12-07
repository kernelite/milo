// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::UAPI {

inline constexpr size_t SHM_MAX_PAGES = 256U; // Up to 1 MiB per shared-memory region (4 KiB pages)
inline constexpr size_t SHM_MAX_GRANTS = 16U; // Max concurrent peer PID grants per region

// Shared-memory creation, grant, and attach flags
inline constexpr uint32_t SHM_FLAG_CLOEXEC = 1U << 0U;
inline constexpr uint32_t SHM_FLAG_READONLY = 1U << 1U;

// Milo-native microkernel SHM syscall numbers (continuing after SYS_MILO_IPC_*)
inline constexpr uint64_t SYS_MILO_SHM_CREATE = 518U;
inline constexpr uint64_t SYS_MILO_SHM_MAP = 519U;
inline constexpr uint64_t SYS_MILO_SHM_UNMAP = 520U;
inline constexpr uint64_t SYS_MILO_SHM_GRANT = 521U;
inline constexpr uint64_t SYS_MILO_SHM_ATTACH = 522U;
inline constexpr uint64_t SYS_MILO_SHM_STAT = 523U;

struct shm_region_info {
    uint64_t shm_id{0ULL};
    uint64_t size_bytes{0ULL};
    uint32_t owner_pid{0U};
    uint32_t flags{0U};
};

static_assert(sizeof(shm_region_info) == 24U, "shm_region_info ABI size mismatch");

// Lock-free single-producer / single-consumer (SPSC) shared-memory ring header.
// Placed at offset 0 of a mapped ShmRegion; data bytes immediately follow at
// sizeof(shm_ring_header).
inline constexpr uint32_t SHM_RING_MAGIC = 0x4D524E47U; // "MRNG"
inline constexpr uint32_t SHM_RING_VERSION = 1U;
inline constexpr uint32_t SHM_RING_MIN_CAPACITY = 64U;

struct alignas(64) shm_ring_header {
    uint32_t magic{0U};
    uint32_t version{0U};
    uint32_t capacity{0U}; // Power-of-two byte capacity of trailing ring data buffer
    uint32_t mask{0U};     // capacity - 1
    uint32_t flags{0U};
    uint32_t reserved0{0U};
    uint64_t reserved1{0ULL};
    uint8_t pad0[32]{};

    // Producer-owned cache line
    uint32_t head{0U};
    uint32_t producer_notify{0U};
    uint8_t pad1[56]{};

    // Consumer-owned cache line
    uint32_t tail{0U};
    uint32_t consumer_notify{0U};
    uint8_t pad2[56]{};
};

static_assert(sizeof(shm_ring_header) == 192U, "shm_ring_header ABI size mismatch");
static_assert(offsetof(shm_ring_header, head) == 64U, "shm_ring_header::head cacheline alignment");
static_assert(offsetof(shm_ring_header, tail) == 128U, "shm_ring_header::tail cacheline alignment");

// Framed record prefix stored inside a shm_ring data buffer for packet/block streaming
struct shm_ring_record_header {
    uint32_t type{0U};
    uint32_t length{0U};
};

static_assert(sizeof(shm_ring_record_header) == 8U, "shm_ring_record_header ABI size mismatch");

} // namespace Kernel::UAPI
