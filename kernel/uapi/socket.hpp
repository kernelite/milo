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
#undef AF_NETLINK
#undef AF_PACKET
#undef SOCK_STREAM
#undef SOCK_DGRAM
#undef SOCK_RAW
#undef SOCK_NONBLOCK
#undef SOCK_CLOEXEC
#undef MSG_PEEK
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
#undef IP_RECVERR
#undef IPPROTO_ICMP
#undef IPPROTO_TCP
#undef IPPROTO_UDP
#undef IPPROTO_IPV6
#undef IPV6_RECVERR
#undef IPV6_V6ONLY
#undef SIOCGIFCONF
#undef SIOCGIFFLAGS
#undef SIOCGIFADDR
#undef SIOCGIFNETMASK
#undef SIOCGIFMTU
#undef SIOCGIFINDEX
#undef IFNAMSIZ
#undef INADDR_ANY
#undef INADDR_LOOPBACK
#undef INADDR_BROADCAST
#undef SO_REUSEADDR
#undef SO_TYPE
#undef SO_ERROR
#undef SO_SNDBUF
#undef SO_RCVBUF
#undef SO_KEEPALIVE
#undef SO_LINGER
#undef TCP_NODELAY
#undef NETLINK_ROUTE
#undef NETLINK_KOBJECT_UEVENT
#undef NLM_F_REQUEST
#undef NLM_F_MULTI
#undef NLM_F_ACK
#undef NLM_F_ROOT
#undef NLM_F_MATCH
#undef NLM_F_DUMP
#undef NLMSG_NOOP
#undef NLMSG_ERROR
#undef NLMSG_DONE
#undef NLMSG_OVERRUN
#undef NLMSG_MIN_TYPE
#undef RTM_NEWLINK
#undef RTM_GETLINK
#undef RTM_NEWADDR
#undef RTM_GETADDR
#undef RTM_GETROUTE
#undef IFLA_ADDRESS
#undef IFLA_IFNAME
#undef IFLA_MTU
#undef IFA_ADDRESS
#undef IFA_LOCAL
#undef IFA_LABEL
#undef IFF_UP
#undef IFF_LOOPBACK
#undef IFF_RUNNING
#endif

namespace Kernel::UAPI {

// Address families
inline constexpr int32_t AF_UNIX = 1;
inline constexpr int32_t AF_LOCAL = 1;
inline constexpr int32_t AF_INET = 2;
inline constexpr int32_t AF_INET6 = 10;
inline constexpr int32_t AF_NETLINK = 16;
inline constexpr int32_t AF_PACKET = 17;

// Socket types & creation flags
inline constexpr int32_t SOCK_STREAM = 1;
inline constexpr int32_t SOCK_DGRAM = 2;
inline constexpr int32_t SOCK_RAW = 3;
inline constexpr int32_t SOCK_SEQPACKET = 5;

[[nodiscard]] constexpr bool is_unix_dgram_like(int32_t sock_type) noexcept {
    return sock_type == SOCK_DGRAM || sock_type == SOCK_SEQPACKET;
}
inline constexpr int32_t SOCK_TYPE_MASK = 0xFF;
inline constexpr int32_t SOCK_NONBLOCK = 0x800;
inline constexpr int32_t SOCK_CLOEXEC = 0x80000;

// Message flags
inline constexpr int32_t MSG_PEEK = 0x02;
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
inline constexpr int32_t SO_LINGER = 13;
inline constexpr int32_t TCP_NODELAY = 1;

// IP protocols
inline constexpr int32_t IPPROTO_IP = 0;
inline constexpr int32_t IP_RECVERR = 11;
inline constexpr int32_t IPPROTO_ICMP = 1;
inline constexpr int32_t IPPROTO_TCP = 6;
inline constexpr int32_t IPPROTO_UDP = 17;
inline constexpr int32_t IPPROTO_IPV6 = 41;
inline constexpr int32_t IPV6_RECVERR = 25;
inline constexpr int32_t IPV6_V6ONLY = 26;

// Socket ioctl commands
inline constexpr uint64_t SIOCGIFCONF = 0x8912U;
inline constexpr uint64_t SIOCGIFFLAGS = 0x8913U;
inline constexpr uint64_t SIOCGIFADDR = 0x8915U;
inline constexpr uint64_t SIOCGIFNETMASK = 0x891BU;
inline constexpr uint64_t SIOCGIFMTU = 0x8921U;
inline constexpr uint64_t SIOCGIFINDEX = 0x8933U;
inline constexpr size_t IFNAMSIZ = 16U;

// IPv4 special addresses (host byte order)
inline constexpr uint32_t INADDR_ANY = 0x00000000U;
inline constexpr uint32_t INADDR_LOOPBACK = 0x7F000001U;
inline constexpr uint32_t INADDR_BROADCAST = 0xFFFFFFFFU;

// Netlink protocols & message flags
inline constexpr int32_t NETLINK_ROUTE = 0;
inline constexpr int32_t NETLINK_KOBJECT_UEVENT = 15;

inline constexpr uint16_t NLM_F_REQUEST = 0x0001U;
inline constexpr uint16_t NLM_F_MULTI = 0x0002U;
inline constexpr uint16_t NLM_F_ACK = 0x0004U;
inline constexpr uint16_t NLM_F_ROOT = 0x0100U;
inline constexpr uint16_t NLM_F_MATCH = 0x0200U;
inline constexpr uint16_t NLM_F_DUMP = 0x0300U;

inline constexpr uint16_t NLMSG_NOOP = 1U;
inline constexpr uint16_t NLMSG_ERROR = 2U;
inline constexpr uint16_t NLMSG_DONE = 3U;
inline constexpr uint16_t NLMSG_OVERRUN = 4U;
inline constexpr uint16_t NLMSG_MIN_TYPE = 0x10U;

constexpr size_t nlmsg_align(size_t len) noexcept {
    constexpr size_t kNlAlign = 4U;
    return (len + kNlAlign - 1U) & ~(kNlAlign - 1U);
}

inline constexpr uint16_t RTM_NEWLINK = 16U;
inline constexpr uint16_t RTM_GETLINK = 18U;
inline constexpr uint16_t RTM_NEWADDR = 20U;
inline constexpr uint16_t RTM_GETADDR = 22U;
inline constexpr uint16_t RTM_GETROUTE = 26U;

inline constexpr uint16_t IFLA_ADDRESS = 1U;
inline constexpr uint16_t IFLA_IFNAME = 3U;
inline constexpr uint16_t IFLA_MTU = 4U;

inline constexpr uint16_t IFA_ADDRESS = 1U;
inline constexpr uint16_t IFA_LOCAL = 2U;
inline constexpr uint16_t IFA_LABEL = 3U;

inline constexpr uint32_t IFF_UP = 0x1U;
inline constexpr uint32_t IFF_LOOPBACK = 0x8U;
inline constexpr uint32_t IFF_RUNNING = 0x40U;

inline constexpr size_t UNIX_PATH_MAX = 108U;

} // namespace Kernel::UAPI

using linux_sa_family_t = uint16_t;
using linux_socklen_t = uint32_t;

extern "C" struct linux_linger {
    int32_t l_onoff;
    int32_t l_linger;
};
static_assert(std::is_standard_layout_v<linux_linger>, "linux_linger must be standard layout");
static_assert(std::is_trivial_v<linux_linger>, "linux_linger must be trivial");
static_assert(sizeof(linux_linger) == 8U, "linux_linger must be 8 bytes");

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

extern "C" struct linux_in6_addr {
    uint8_t s6_addr[16];
};
static_assert(std::is_standard_layout_v<linux_in6_addr>, "linux_in6_addr must be standard layout");
static_assert(std::is_trivial_v<linux_in6_addr>, "linux_in6_addr must be trivial");
static_assert(sizeof(linux_in6_addr) == 16U, "linux_in6_addr must be 16 bytes");

extern "C" struct linux_sockaddr_in6 {
    linux_sa_family_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    linux_in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};
static_assert(std::is_standard_layout_v<linux_sockaddr_in6>,
              "linux_sockaddr_in6 must be standard layout");
static_assert(std::is_trivial_v<linux_sockaddr_in6>, "linux_sockaddr_in6 must be trivial");
static_assert(sizeof(linux_sockaddr_in6) == 28U, "linux_sockaddr_in6 must be 28 bytes");
static_assert(offsetof(linux_sockaddr_in6, sin6_family) == 0U);
static_assert(offsetof(linux_sockaddr_in6, sin6_port) == 2U);
static_assert(offsetof(linux_sockaddr_in6, sin6_flowinfo) == 4U);
static_assert(offsetof(linux_sockaddr_in6, sin6_addr) == 8U);
static_assert(offsetof(linux_sockaddr_in6, sin6_scope_id) == 24U);

extern "C" struct linux_ifreq {
    char ifr_name[16];
    union {
        linux_sockaddr_in ifr_addr;
        int32_t ifr_flags;
        int32_t ifr_ifindex;
        int32_t ifr_mtu;
        uint8_t raw[24];
    } ifr_ifru;
};
static_assert(std::is_standard_layout_v<linux_ifreq>, "linux_ifreq must be standard layout");
static_assert(std::is_trivial_v<linux_ifreq>, "linux_ifreq must be trivial");
static_assert(sizeof(linux_ifreq) == 40U, "linux_ifreq must be 40 bytes");

extern "C" struct linux_ifconf {
    int32_t ifc_len;
    uint32_t _pad;
    union {
        void* ifc_buf;
        linux_ifreq* ifc_req;
    } ifc_ifcu;
};
static_assert(std::is_standard_layout_v<linux_ifconf>, "linux_ifconf must be standard layout");
static_assert(std::is_trivial_v<linux_ifconf>, "linux_ifconf must be trivial");
static_assert(sizeof(linux_ifconf) == 16U, "linux_ifconf must be 16 bytes");

extern "C" struct linux_sockaddr_nl {
    linux_sa_family_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};
static_assert(std::is_standard_layout_v<linux_sockaddr_nl>,
              "linux_sockaddr_nl must be standard layout");
static_assert(std::is_trivial_v<linux_sockaddr_nl>, "linux_sockaddr_nl must be trivial");
static_assert(sizeof(linux_sockaddr_nl) == 12U, "linux_sockaddr_nl must be 12 bytes");
static_assert(offsetof(linux_sockaddr_nl, nl_family) == 0U);
static_assert(offsetof(linux_sockaddr_nl, nl_pad) == 2U);
static_assert(offsetof(linux_sockaddr_nl, nl_pid) == 4U);
static_assert(offsetof(linux_sockaddr_nl, nl_groups) == 8U);

extern "C" struct linux_nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};
static_assert(std::is_standard_layout_v<linux_nlmsghdr>, "linux_nlmsghdr must be standard layout");
static_assert(std::is_trivial_v<linux_nlmsghdr>, "linux_nlmsghdr must be trivial");
static_assert(sizeof(linux_nlmsghdr) == 16U, "linux_nlmsghdr must be 16 bytes");
static_assert(offsetof(linux_nlmsghdr, nlmsg_len) == 0U);
static_assert(offsetof(linux_nlmsghdr, nlmsg_type) == 4U);
static_assert(offsetof(linux_nlmsghdr, nlmsg_flags) == 6U);
static_assert(offsetof(linux_nlmsghdr, nlmsg_seq) == 8U);
static_assert(offsetof(linux_nlmsghdr, nlmsg_pid) == 12U);

extern "C" struct linux_nlmsgerr {
    int32_t error;
    linux_nlmsghdr msg;
};
static_assert(std::is_standard_layout_v<linux_nlmsgerr>, "linux_nlmsgerr must be standard layout");
static_assert(std::is_trivial_v<linux_nlmsgerr>, "linux_nlmsgerr must be trivial");
static_assert(sizeof(linux_nlmsgerr) == 20U, "linux_nlmsgerr must be 20 bytes");

extern "C" struct linux_ifinfomsg {
    uint8_t ifi_family;
    uint8_t _ifi_pad;
    uint16_t ifi_type;
    int32_t ifi_index;
    uint32_t ifi_flags;
    uint32_t ifi_change;
};
static_assert(sizeof(linux_ifinfomsg) == 16U, "linux_ifinfomsg must be 16 bytes");

extern "C" struct linux_ifaddrmsg {
    uint8_t ifa_family;
    uint8_t ifa_prefixlen;
    uint8_t ifa_flags;
    uint8_t ifa_scope;
    uint32_t ifa_index;
};
static_assert(sizeof(linux_ifaddrmsg) == 8U, "linux_ifaddrmsg must be 8 bytes");

extern "C" struct linux_rtattr {
    uint16_t rta_len;
    uint16_t rta_type;
};
static_assert(sizeof(linux_rtattr) == 4U, "linux_rtattr must be 4 bytes");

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