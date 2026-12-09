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
#undef IN_NONBLOCK
#undef IN_CLOEXEC
#undef IN_ACCESS
#undef IN_MODIFY
#undef IN_ATTRIB
#undef IN_CLOSE_WRITE
#undef IN_CLOSE_NOWRITE
#undef IN_OPEN
#undef IN_MOVED_FROM
#undef IN_MOVED_TO
#undef IN_CREATE
#undef IN_DELETE
#undef IN_DELETE_SELF
#undef IN_MOVE_SELF
#undef IN_UNMOUNT
#undef IN_Q_OVERFLOW
#undef IN_IGNORED
#undef IN_CLOSE
#undef IN_MOVE
#undef IN_ONLYDIR
#undef IN_DONT_FOLLOW
#undef IN_MASK_ADD
#undef IN_ISDIR
#undef IN_ONESHOT
#undef IN_ALL_EVENTS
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

// inotify_init1() flags & watch masks (Linux AArch64 ABI)
inline constexpr uint32_t IN_NONBLOCK = 0x0800U;
inline constexpr uint32_t IN_CLOEXEC = 0x80000U;

inline constexpr uint32_t IN_ACCESS = 0x00000001U;
inline constexpr uint32_t IN_MODIFY = 0x00000002U;
inline constexpr uint32_t IN_ATTRIB = 0x00000004U;
inline constexpr uint32_t IN_CLOSE_WRITE = 0x00000008U;
inline constexpr uint32_t IN_CLOSE_NOWRITE = 0x00000010U;
inline constexpr uint32_t IN_OPEN = 0x00000020U;
inline constexpr uint32_t IN_MOVED_FROM = 0x00000040U;
inline constexpr uint32_t IN_MOVED_TO = 0x00000080U;
inline constexpr uint32_t IN_CREATE = 0x00000100U;
inline constexpr uint32_t IN_DELETE = 0x00000200U;
inline constexpr uint32_t IN_DELETE_SELF = 0x00000400U;
inline constexpr uint32_t IN_MOVE_SELF = 0x00000800U;
inline constexpr uint32_t IN_UNMOUNT = 0x00002000U;
inline constexpr uint32_t IN_Q_OVERFLOW = 0x00004000U;
inline constexpr uint32_t IN_IGNORED = 0x00008000U;

inline constexpr uint32_t IN_CLOSE = IN_CLOSE_WRITE | IN_CLOSE_NOWRITE;
inline constexpr uint32_t IN_MOVE = IN_MOVED_FROM | IN_MOVED_TO;
inline constexpr uint32_t IN_ALL_EVENTS = 0x00000FFFU;

inline constexpr uint32_t IN_ONLYDIR = 0x01000000U;
inline constexpr uint32_t IN_DONT_FOLLOW = 0x02000000U;
inline constexpr uint32_t IN_MASK_ADD = 0x20000000U;
inline constexpr uint32_t IN_ISDIR = 0x40000000U;
inline constexpr uint32_t IN_ONESHOT = 0x80000000U;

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

// Linux AArch64 LP64 struct inotify_event (16-byte fixed header + variable padded name)
extern "C" struct linux_inotify_event {
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
};
static_assert(std::is_standard_layout_v<linux_inotify_event>,
              "linux_inotify_event must be standard layout");
static_assert(std::is_trivial_v<linux_inotify_event>, "linux_inotify_event must be trivial");
static_assert(sizeof(linux_inotify_event) == 16U, "linux_inotify_event header must be 16 bytes");
static_assert(offsetof(linux_inotify_event, wd) == 0U);
static_assert(offsetof(linux_inotify_event, mask) == 4U);
static_assert(offsetof(linux_inotify_event, cookie) == 8U);
static_assert(offsetof(linux_inotify_event, len) == 12U);
