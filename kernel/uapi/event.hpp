// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "uapi/time.hpp"

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef EPOLL_CLOEXEC
#undef EPOLL_CTL_ADD
#undef EPOLL_CTL_DEL
#undef EPOLL_CTL_MOD
#undef EPOLLIN
#undef EPOLLPRI
#undef EPOLLOUT
#undef EPOLLERR
#undef EPOLLHUP
#undef EPOLLRDHUP
#undef EPOLLONESHOT
#undef EPOLLET
#undef EFD_SEMAPHORE
#undef EFD_NONBLOCK
#undef EFD_CLOEXEC
#undef TFD_NONBLOCK
#undef TFD_CLOEXEC
#undef TFD_TIMER_ABSTIME
#undef SFD_NONBLOCK
#undef SFD_CLOEXEC
#endif

namespace Kernel::UAPI {

// epoll flags & operations (Linux AArch64 ABI)
inline constexpr uint32_t EPOLL_CLOEXEC = 0x80000U;
inline constexpr int32_t EPOLL_CTL_ADD = 1;
inline constexpr int32_t EPOLL_CTL_DEL = 2;
inline constexpr int32_t EPOLL_CTL_MOD = 3;

inline constexpr uint32_t EPOLLIN = 0x0001U;
inline constexpr uint32_t EPOLLPRI = 0x0002U;
inline constexpr uint32_t EPOLLOUT = 0x0004U;
inline constexpr uint32_t EPOLLERR = 0x0008U;
inline constexpr uint32_t EPOLLHUP = 0x0010U;
inline constexpr uint32_t EPOLLRDHUP = 0x2000U;
inline constexpr uint32_t EPOLLONESHOT = 1U << 30U;
inline constexpr uint32_t EPOLLET = 1U << 31U;

// eventfd2() flags
inline constexpr uint32_t EFD_SEMAPHORE = 0x0001U;
inline constexpr uint32_t EFD_NONBLOCK = 0x0800U;
inline constexpr uint32_t EFD_CLOEXEC = 0x80000U;

// timerfd flags
inline constexpr uint32_t TFD_NONBLOCK = 0x0800U;
inline constexpr uint32_t TFD_CLOEXEC = 0x80000U;
inline constexpr uint32_t TFD_TIMER_ABSTIME = 0x0001U;

// signalfd4() flags
inline constexpr uint32_t SFD_NONBLOCK = 0x0800U;
inline constexpr uint32_t SFD_CLOEXEC = 0x80000U;

} // namespace Kernel::UAPI

// Linux AArch64 LP64 struct epoll_event (16 bytes, naturally aligned)
extern "C" struct linux_epoll_event {
    uint32_t events;
    uint32_t _pad;
    uint64_t data;
};
static_assert(std::is_standard_layout_v<linux_epoll_event>,
              "linux_epoll_event must be standard layout");
static_assert(std::is_trivial_v<linux_epoll_event>, "linux_epoll_event must be trivial");
static_assert(sizeof(linux_epoll_event) == 16U,
              "linux_epoll_event must match Linux AArch64 LP64 ABI (16 bytes)");
static_assert(offsetof(linux_epoll_event, events) == 0U);
static_assert(offsetof(linux_epoll_event, data) == 8U);

// Linux AArch64 LP64 struct itimerspec (32 bytes)
extern "C" struct linux_itimerspec {
    linux_timespec it_interval;
    linux_timespec it_value;
};
static_assert(std::is_standard_layout_v<linux_itimerspec>,
              "linux_itimerspec must be standard layout");
static_assert(std::is_trivial_v<linux_itimerspec>, "linux_itimerspec must be trivial");
static_assert(sizeof(linux_itimerspec) == 32U,
              "linux_itimerspec must match Linux AArch64 LP64 ABI (32 bytes)");
static_assert(offsetof(linux_itimerspec, it_interval) == 0U);
static_assert(offsetof(linux_itimerspec, it_value) == 16U);

// Linux AArch64 LP64 struct signalfd_siginfo (128 bytes)
extern "C" struct linux_signalfd_siginfo {
    uint32_t ssi_signo;
    int32_t ssi_errno;
    int32_t ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t ssi_status;
    int32_t ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t _pad2;
    int32_t ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t _pad[28];
};
static_assert(std::is_standard_layout_v<linux_signalfd_siginfo>,
              "linux_signalfd_siginfo must be standard layout");
static_assert(std::is_trivial_v<linux_signalfd_siginfo>, "linux_signalfd_siginfo must be trivial");
static_assert(sizeof(linux_signalfd_siginfo) == 128U,
              "linux_signalfd_siginfo must match Linux AArch64 LP64 ABI (128 bytes)");
static_assert(offsetof(linux_signalfd_siginfo, ssi_signo) == 0U);
static_assert(offsetof(linux_signalfd_siginfo, ssi_code) == 8U);
static_assert(offsetof(linux_signalfd_siginfo, ssi_pid) == 12U);
static_assert(offsetof(linux_signalfd_siginfo, ssi_ptr) == 48U);
