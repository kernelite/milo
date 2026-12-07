// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::UAPI {

inline constexpr size_t SERVICE_NAME_MAX = 32U;
inline constexpr size_t SERVICE_MAX_ENTRIES = 32U;

// Service registration, spawn, and lookup flags
inline constexpr uint32_t SERVICE_FLAG_OPTIONAL = 1U << 0U;
inline constexpr uint32_t SERVICE_FLAG_CLOEXEC = 1U << 1U;
inline constexpr uint32_t SERVICE_FLAG_NONBLOCK = 1U << 2U;

enum class ServiceKind : uint8_t {
    Generic = 0U,
    NetStack = 1U,
    SocketDomain = 2U,
    Filesystem = 3U,
    DeviceDriver = 4U,
};

enum class ServiceState : uint8_t {
    Absent = 0U,
    Starting = 1U,
    Ready = 2U,
    Stopped = 3U,
};

// Well-known optional microkernel server names
inline constexpr const char* SVC_NAME_NET_TCPIP = "net.tcpip";
inline constexpr const char* SVC_NAME_VFS = "fs.vfs";
inline constexpr const char* SVC_NAME_BLK = "drv.blk";
inline constexpr const char* SVC_NAME_DISPLAY = "gui.wayland";

// Milo-native microkernel service lifecycle syscall numbers (continuing after SYS_MILO_DEV_*)
inline constexpr uint64_t SYS_MILO_SVC_REGISTER = 531U;
inline constexpr uint64_t SYS_MILO_SVC_UNREGISTER = 532U;
inline constexpr uint64_t SYS_MILO_SVC_LOOKUP = 533U;
inline constexpr uint64_t SYS_MILO_SVC_STAT = 534U;
inline constexpr uint64_t SYS_MILO_SVC_SPAWN = 535U;
inline constexpr uint64_t SYS_MILO_SVC_ROUTE = 536U;

inline constexpr size_t SERVICE_ROUTE_PREFIX_MAX = 64U;
inline constexpr uint32_t SERVICE_ROUTE_FLAG_UNREGISTER = 1U << 0U;

enum class ServiceRouteType : uint8_t {
    SyscallNumber = 0U,
    PathPrefix = 1U,
};

struct service_desc {
    char name[SERVICE_NAME_MAX]{};
    uint32_t kind{0U};
    uint32_t flags{0U};
    int32_t endpoint_fd{-1};
    int32_t fallback_errno{0}; // 0 -> use kind-appropriate fallback (ENOSYS/EAFNOSUPPORT/ENETDOWN)
};

static_assert(sizeof(service_desc) == 48U, "service_desc ABI size mismatch");

struct service_info {
    char name[SERVICE_NAME_MAX]{};
    uint32_t kind{0U};
    uint32_t state{0U};
    uint32_t owner_pid{0U};
    uint32_t flags{0U};
    int32_t fallback_errno{0};
    uint32_t reserved{0U};
};

static_assert(sizeof(service_info) == 56U, "service_info ABI size mismatch");

struct service_route_desc {
    uint64_t syscall_num{0ULL};
    uint32_t route_type{0U};
    uint32_t flags{0U};
    char service_name[SERVICE_NAME_MAX]{};
    char path_prefix[SERVICE_ROUTE_PREFIX_MAX]{};
};

static_assert(sizeof(service_route_desc) == 112U, "service_route_desc ABI size mismatch");

} // namespace Kernel::UAPI
