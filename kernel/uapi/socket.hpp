// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef AF_UNIX
#undef AF_LOCAL
#undef AF_INET
#undef AF_INET6
#undef AF_PACKET
#undef SOCK_STREAM
#undef SOCK_DGRAM
#undef SOCK_NONBLOCK
#undef SOCK_CLOEXEC
#undef MSG_DONTWAIT
#undef MSG_NOSIGNAL
#undef MSG_CTRUNC
#undef MSG_CMSG_CLOEXEC
#undef SHUT_RD
#undef SHUT_WR
#undef SHUT_RDWR
#undef SOL_SOCKET
#undef SOL_TCP
#undef SCM_RIGHTS
#undef IPPROTO_IP
#undef IPPROTO_ICMP
#undef IPPROTO_TCP
#undef IPPROTO_UDP
#undef INADDR_ANY
#undef INADDR_LOOPBACK
#undef INADDR_BROADCAST
#undef SO_REUSEADDR
#undef SO_TYPE
#undef SO_ERROR
#undef SO_SNDBUF
#undef SO_RCVBUF
#undef SO_KEEPALIVE
#undef TCP_NODELAY
#endif

namespace Kernel::UAPI {

// Address families
inline constexpr int32_t AF_UNIX = 1;
inline constexpr int32_t AF_LOCAL = 1;
inline constexpr int32_t AF_INET = 2;
inline constexpr int32_t AF_INET6 = 10;
inline constexpr int32_t AF_PACKET = 17;

// Socket types & creation flags
inline constexpr int32_t SOCK_STREAM = 1;
inline constexpr int32_t SOCK_DGRAM = 2;
inline constexpr int32_t SOCK_TYPE_MASK = 0xFF;
inline constexpr int32_t SOCK_NONBLOCK = 0x800;
inline constexpr int32_t SOCK_CLOEXEC = 0x80000;

// Message flags
inline constexpr int32_t MSG_CTRUNC = 0x08;
inline constexpr int32_t MSG_DONTWAIT = 0x40;
inline constexpr int32_t MSG_NOSIGNAL = 0x4000;
inline constexpr int32_t MSG_CMSG_CLOEXEC = 0x40000000;

constexpr size_t cmsg_align(size_t len) noexcept {
    constexpr size_t kAlign = sizeof(size_t);
    return (len + kAlign - 1U) & ~(kAlign - 1U);
}

// shutdown() how constants
inline constexpr int32_t SHUT_RD = 0;
inline constexpr int32_t SHUT_WR = 1;
inline constexpr int32_t SHUT_RDWR = 2;

// Socket level & ancillary control message types
inline constexpr int32_t SOL_SOCKET = 1;
inline constexpr int32_t SOL_TCP = 6;
inline constexpr int32_t SCM_RIGHTS = 1;

// Socket options (SOL_SOCKET / SOL_TCP)
inline constexpr int32_t SO_REUSEADDR = 2;
inline constexpr int32_t SO_TYPE = 3;
inline constexpr int32_t SO_ERROR = 4;
inline constexpr int32_t SO_SNDBUF = 7;
inline constexpr int32_t SO_RCVBUF = 8;
inline constexpr int32_t SO_KEEPALIVE = 9;
inline constexpr int32_t TCP_NODELAY = 1;

// IP protocols
inline constexpr int32_t IPPROTO_IP = 0;
inline constexpr int32_t IPPROTO_ICMP = 1;
inline constexpr int32_t IPPROTO_TCP = 6;
inline constexpr int32_t IPPROTO_UDP = 17;

// IPv4 special addresses (host byte order)
inline constexpr uint32_t INADDR_ANY = 0x00000000U;
inline constexpr uint32_t INADDR_LOOPBACK = 0x7F000001U;
inline constexpr uint32_t INADDR_BROADCAST = 0xFFFFFFFFU;

inline constexpr size_t UNIX_PATH_MAX = 108U;

} // namespace Kernel::UAPI

using linux_sa_family_t = uint16_t;
using linux_socklen_t = uint32_t;

extern "C" struct linux_in_addr {
    uint32_t s_addr;
};
static_assert(std::is_standard_layout_v<linux_in_addr>, "linux_in_addr must be standard layout");
static_assert(std::is_trivial_v<linux_in_addr>, "linux_in_addr must be trivial");
static_assert(sizeof(linux_in_addr) == 4U, "linux_in_addr must be 4 bytes");

extern "C" struct linux_sockaddr_in {
    linux_sa_family_t sin_family;
    uint16_t sin_port;
    linux_in_addr sin_addr;
    uint8_t sin_zero[8];
};
static_assert(std::is_standard_layout_v<linux_sockaddr_in>,
              "linux_sockaddr_in must be standard layout");
static_assert(std::is_trivial_v<linux_sockaddr_in>, "linux_sockaddr_in must be trivial");
static_assert(sizeof(linux_sockaddr_in) == 16U, "linux_sockaddr_in must be 16 bytes");
static_assert(offsetof(linux_sockaddr_in, sin_family) == 0U);
static_assert(offsetof(linux_sockaddr_in, sin_port) == 2U);
static_assert(offsetof(linux_sockaddr_in, sin_addr) == 4U);
static_assert(offsetof(linux_sockaddr_in, sin_zero) == 8U);

extern "C" struct linux_sockaddr_un {
    linux_sa_family_t sun_family;
    char sun_path[108];
};
static_assert(std::is_standard_layout_v<linux_sockaddr_un>,
              "linux_sockaddr_un must be standard layout");
static_assert(std::is_trivial_v<linux_sockaddr_un>, "linux_sockaddr_un must be trivial");
static_assert(sizeof(linux_sockaddr_un) == 110U, "linux_sockaddr_un must be 110 bytes");
static_assert(offsetof(linux_sockaddr_un, sun_family) == 0U);
static_assert(offsetof(linux_sockaddr_un, sun_path) == 2U);

// Linux AArch64 LP64 struct msghdr (56 bytes)
extern "C" struct linux_msghdr {
    void* msg_name;
    linux_socklen_t msg_namelen;
    uint32_t _pad0;
    void* msg_iov;
    size_t msg_iovlen;
    void* msg_control;
    size_t msg_controllen;
    int32_t msg_flags;
    uint32_t _pad1;
};
static_assert(std::is_standard_layout_v<linux_msghdr>, "linux_msghdr must be standard layout");
static_assert(std::is_trivial_v<linux_msghdr>, "linux_msghdr must be trivial");
static_assert(sizeof(linux_msghdr) == 56U,
              "linux_msghdr must match Linux AArch64 LP64 ABI (56 bytes)");
static_assert(offsetof(linux_msghdr, msg_name) == 0U);
static_assert(offsetof(linux_msghdr, msg_namelen) == 8U);
static_assert(offsetof(linux_msghdr, msg_iov) == 16U);
static_assert(offsetof(linux_msghdr, msg_iovlen) == 24U);
static_assert(offsetof(linux_msghdr, msg_control) == 32U);
static_assert(offsetof(linux_msghdr, msg_controllen) == 40U);
static_assert(offsetof(linux_msghdr, msg_flags) == 48U);

// Linux AArch64 LP64 struct cmsghdr (16 bytes)
extern "C" struct linux_cmsghdr {
    size_t cmsg_len;
    int32_t cmsg_level;
    int32_t cmsg_type;
};
static_assert(std::is_standard_layout_v<linux_cmsghdr>, "linux_cmsghdr must be standard layout");
static_assert(std::is_trivial_v<linux_cmsghdr>, "linux_cmsghdr must be trivial");
static_assert(sizeof(linux_cmsghdr) == 16U,
              "linux_cmsghdr must match Linux AArch64 LP64 ABI (16 bytes)");
static_assert(offsetof(linux_cmsghdr, cmsg_len) == 0U);
static_assert(offsetof(linux_cmsghdr, cmsg_level) == 8U);
static_assert(offsetof(linux_cmsghdr, cmsg_type) == 12U);