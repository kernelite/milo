// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "uapi/ipc.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::UAPI {

// Ring-0 -> userspace server syscall proxy opcodes (disjoint from user-defined opcodes)
inline constexpr uint32_t SYSCALL_PROXY_OP_DISPATCH = 0x53590001U;
inline constexpr uint32_t SYSCALL_PROXY_OP_FD_READ = 0x53590002U;
inline constexpr uint32_t SYSCALL_PROXY_OP_FD_WRITE = 0x53590003U;
inline constexpr uint32_t SYSCALL_PROXY_OP_FD_IOCTL = 0x53590004U;
inline constexpr uint32_t SYSCALL_PROXY_OP_FD_CLOSE = 0x53590005U;
inline constexpr uint32_t SYSCALL_PROXY_OP_SOCK_OP = 0x53590006U;
inline constexpr uint32_t SYSCALL_PROXY_OP_OPEN = 0x53590007U;

// Flags returned in syscall_proxy_reply::flags
inline constexpr uint32_t SYSCALL_PROXY_REPLY_CREATE_FD = 1U << 0U;
inline constexpr uint32_t SYSCALL_PROXY_REPLY_IS_SOCKET = 1U << 1U;
inline constexpr uint32_t SYSCALL_PROXY_REPLY_CLOEXEC = 1U << 2U;
inline constexpr uint32_t SYSCALL_PROXY_REPLY_NONBLOCK = 1U << 3U;

// Request flags in syscall_proxy_request::flags
inline constexpr uint32_t SYSCALL_PROXY_REQ_NONBLOCK = 1U << 0U;

inline constexpr size_t SYSCALL_PROXY_REQ_HEADER_BYTES = 80U;
inline constexpr size_t SYSCALL_PROXY_MAX_REQ_DATA =
    IPC_MAX_MSG_BYTES - SYSCALL_PROXY_REQ_HEADER_BYTES;

inline constexpr size_t SYSCALL_PROXY_REPLY_HEADER_BYTES = 32U;
inline constexpr size_t SYSCALL_PROXY_MAX_REPLY_DATA =
    IPC_MAX_MSG_BYTES - SYSCALL_PROXY_REPLY_HEADER_BYTES;

struct syscall_proxy_request {
    uint64_t syscall_num{0ULL};
    uint64_t remote_handle{0ULL};
    uint64_t args[6]{};
    uint32_t data_len{0U};
    uint32_t flags{0U};
    uint32_t caller_pid{0U};
    uint32_t aux{0U};
    uint8_t data[SYSCALL_PROXY_MAX_REQ_DATA]{};
};

static_assert(sizeof(syscall_proxy_request) == IPC_MAX_MSG_BYTES,
              "syscall_proxy_request must fit exactly in ipc_message::payload");

struct syscall_proxy_reply {
    int64_t result{0};
    uint64_t remote_handle{0ULL};
    uint32_t data_len{0U};
    uint32_t flags{0U};
    uint32_t aux{0U};
    uint32_t reserved{0U};
    uint8_t data[SYSCALL_PROXY_MAX_REPLY_DATA]{};
};

static_assert(sizeof(syscall_proxy_reply) == IPC_MAX_MSG_BYTES,
              "syscall_proxy_reply must fit exactly in ipc_message::payload");

} // namespace Kernel::UAPI
