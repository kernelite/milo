// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::UAPI {

inline constexpr size_t IPC_MAX_MSG_BYTES = 512U;
inline constexpr size_t IPC_MAX_QUEUE_DEPTH = 16U;
inline constexpr size_t IPC_MAX_PENDING_CALLS = 16U;

inline constexpr uint64_t IPC_TIMEOUT_IMMEDIATE = 0ULL;
inline constexpr uint64_t IPC_NO_TIMEOUT = UINT64_MAX;

// Endpoint creation & message flags
inline constexpr uint32_t IPC_FLAG_NONBLOCK = 1U << 0U;
inline constexpr uint32_t IPC_FLAG_CLOEXEC = 1U << 1U;
inline constexpr uint32_t IPC_FLAG_EXPECT_REPLY = 1U << 2U;
inline constexpr uint32_t IPC_FLAG_IS_REPLY = 1U << 3U;

// Milo-native microkernel IPC syscall numbers (disjoint from Linux AArch64 ABI)
inline constexpr uint64_t SYS_MILO_IPC_CREATE = 512U;
inline constexpr uint64_t SYS_MILO_IPC_SEND = 513U;
inline constexpr uint64_t SYS_MILO_IPC_RECV = 514U;
inline constexpr uint64_t SYS_MILO_IPC_CALL = 515U;
inline constexpr uint64_t SYS_MILO_IPC_REPLY = 516U;
inline constexpr uint64_t SYS_MILO_IPC_CLOSE = 517U;

struct ipc_message_header {
    uint32_t opcode{0U};
    uint32_t flags{0U};
    uint64_t reply_token{0ULL};
    uint32_t sender_pid{0U};
    uint32_t payload_len{0U};
    int64_t status{0};
};

static_assert(sizeof(ipc_message_header) == 32U, "ipc_message_header ABI size mismatch");

struct ipc_message {
    ipc_message_header header{};
    uint8_t payload[IPC_MAX_MSG_BYTES]{};
};

static_assert(sizeof(ipc_message) == 32U + IPC_MAX_MSG_BYTES, "ipc_message ABI size mismatch");

} // namespace Kernel::UAPI
