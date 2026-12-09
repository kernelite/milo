// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef CLONE_VM
#undef CLONE_FS
#undef CLONE_FILES
#undef CLONE_SIGHAND
#undef CLONE_VFORK
#undef CLONE_THREAD
#undef CLONE_PARENT_SETTID
#undef CLONE_CHILD_CLEARTID
#undef CLONE_CHILD_SETTID
#undef CLONE_SETTLS
#undef CLONE_SYSVSEM
#undef CLONE_DETACHED
#undef CSIGNAL_MASK
#undef FUTEX_WAIT
#undef FUTEX_WAKE
#undef FUTEX_REQUEUE
#undef FUTEX_CMP_REQUEUE
#undef FUTEX_WAIT_BITSET
#undef FUTEX_WAKE_BITSET
#undef FUTEX_PRIVATE_FLAG
#undef FUTEX_CLOCK_REALTIME
#undef FUTEX_CMD_MASK
#undef FUTEX_BITSET_MATCH_ANY
#undef FUTEX_WAITERS
#undef FUTEX_OWNER_DIED
#undef FUTEX_TID_MASK
#undef PROT_NONE
#undef PROT_READ
#undef PROT_WRITE
#undef PROT_EXEC
#undef MAP_SHARED
#undef MAP_PRIVATE
#undef MAP_FIXED
#undef MAP_ANONYMOUS
#undef MREMAP_MAYMOVE
#undef MREMAP_FIXED
#undef MREMAP_DONTUNMAP
#undef MADV_NORMAL
#undef MADV_RANDOM
#undef MADV_SEQUENTIAL
#undef MADV_WILLNEED
#undef MADV_DONTNEED
#undef MADV_FREE
#undef MADV_HUGEPAGE
#undef MADV_NOHUGEPAGE
#undef MS_ASYNC
#undef MS_INVALIDATE
#undef MS_SYNC
#undef MCL_CURRENT
#undef MCL_FUTURE
#undef MCL_ONFAULT
#undef P_ALL
#undef P_PID
#undef P_PGID
#undef WEXITED
#undef WSTOPPED
#undef WCONTINUED
#undef WNOWAIT
#undef PR_SET_PDEATHSIG
#undef PR_GET_PDEATHSIG
#undef PR_GET_DUMPABLE
#undef PR_SET_DUMPABLE
#undef PR_SET_NAME
#undef PR_GET_NAME
#undef PR_SET_NO_NEW_PRIVS
#undef PR_GET_NO_NEW_PRIVS
#undef SCHED_OTHER
#undef SCHED_FIFO
#undef SCHED_RR
#undef SCHED_BATCH
#undef SCHED_IDLE
#undef PRIO_PROCESS
#undef PRIO_PGRP
#undef PRIO_USER
#undef GRND_NONBLOCK
#undef GRND_RANDOM
#undef GRND_INSECURE
#undef POLLIN
#undef POLLOUT
#undef POLLERR
#undef POLLHUP
#undef POLLNVAL
#undef POLLRDNORM
#undef POLLWRNORM
#undef FD_SETSIZE
#undef PTRACE_TRACEME
#undef PTRACE_PEEKTEXT
#undef PTRACE_PEEKDATA
#undef PTRACE_POKETEXT
#undef PTRACE_POKEDATA
#undef PTRACE_CONT
#undef PTRACE_KILL
#undef PTRACE_SINGLESTEP
#undef PTRACE_ATTACH
#undef PTRACE_DETACH
#undef PTRACE_GETREGSET
#undef PTRACE_SETREGSET
#undef NT_PRSTATUS
#endif

namespace Kernel::UAPI {

// Linux clone() flags
inline constexpr uint64_t CLONE_VM = 0x00000100ULL;
inline constexpr uint64_t CLONE_FS = 0x00000200ULL;
inline constexpr uint64_t CLONE_FILES = 0x00000400ULL;
inline constexpr uint64_t CLONE_SIGHAND = 0x00000800ULL;
inline constexpr uint64_t CLONE_VFORK = 0x00004000ULL;
inline constexpr uint64_t CLONE_THREAD = 0x00010000ULL;
inline constexpr uint64_t CLONE_SYSVSEM = 0x00040000ULL;
inline constexpr uint64_t CLONE_SETTLS = 0x00080000ULL;
inline constexpr uint64_t CLONE_PARENT_SETTID = 0x00100000ULL;
inline constexpr uint64_t CLONE_CHILD_CLEARTID = 0x00200000ULL;
inline constexpr uint64_t CLONE_DETACHED = 0x00400000ULL;
inline constexpr uint64_t CLONE_CHILD_SETTID = 0x01000000ULL;
inline constexpr uint64_t CSIGNAL_MASK = 0x000000FFULL;

// Linux futex() operations & flags
inline constexpr uint32_t FUTEX_WAIT = 0U;
inline constexpr uint32_t FUTEX_WAKE = 1U;
inline constexpr uint32_t FUTEX_REQUEUE = 3U;
inline constexpr uint32_t FUTEX_CMP_REQUEUE = 4U;
inline constexpr uint32_t FUTEX_WAIT_BITSET = 9U;
inline constexpr uint32_t FUTEX_WAKE_BITSET = 10U;
inline constexpr uint32_t FUTEX_PRIVATE_FLAG = 128U;
inline constexpr uint32_t FUTEX_CLOCK_REALTIME = 256U;
inline constexpr uint32_t FUTEX_CMD_MASK = ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
inline constexpr uint32_t FUTEX_BITSET_MATCH_ANY = 0xFFFFFFFFU;
inline constexpr uint32_t FUTEX_WAITERS = 0x80000000U;
inline constexpr uint32_t FUTEX_OWNER_DIED = 0x40000000U;
inline constexpr uint32_t FUTEX_TID_MASK = 0x3FFFFFFFU;

// Linux wait4() options
inline constexpr uint64_t WAIT_WNOHANG = 0x00000001ULL;
inline constexpr uint64_t WAIT_WUNTRACED = 0x00000002ULL;
inline constexpr uint64_t WAIT_WCONTINUED = 0x00000008ULL;

// Linux ptrace() requests & note types
inline constexpr uint64_t PTRACE_TRACEME = 0ULL;
inline constexpr uint64_t PTRACE_PEEKTEXT = 1ULL;
inline constexpr uint64_t PTRACE_PEEKDATA = 2ULL;
inline constexpr uint64_t PTRACE_POKETEXT = 4ULL;
inline constexpr uint64_t PTRACE_POKEDATA = 5ULL;
inline constexpr uint64_t PTRACE_CONT = 7ULL;
inline constexpr uint64_t PTRACE_KILL = 8ULL;
inline constexpr uint64_t PTRACE_SINGLESTEP = 9ULL;
inline constexpr uint64_t PTRACE_ATTACH = 16ULL;
inline constexpr uint64_t PTRACE_DETACH = 17ULL;
inline constexpr uint64_t PTRACE_GETREGSET = 0x4204ULL;
inline constexpr uint64_t PTRACE_SETREGSET = 0x4205ULL;
inline constexpr uint64_t NT_PRSTATUS = 1ULL;

// waitid() idtype & options
inline constexpr uint32_t P_ALL = 0U;
inline constexpr uint32_t P_PID = 1U;
inline constexpr uint32_t P_PGID = 2U;
inline constexpr uint64_t WSTOPPED = 0x00000002ULL;
inline constexpr uint64_t WEXITED = 0x00000004ULL;
inline constexpr uint64_t WCONTINUED = 0x00000008ULL;
inline constexpr uint64_t WNOWAIT = 0x01000000ULL;

// prctl() options
inline constexpr uint64_t PR_SET_PDEATHSIG = 1ULL;
inline constexpr uint64_t PR_GET_PDEATHSIG = 2ULL;
inline constexpr uint64_t PR_GET_DUMPABLE = 3ULL;
inline constexpr uint64_t PR_SET_DUMPABLE = 4ULL;
inline constexpr uint64_t PR_SET_NAME = 15ULL;
inline constexpr uint64_t PR_GET_NAME = 16ULL;
inline constexpr uint64_t PR_SET_NO_NEW_PRIVS = 38ULL;
inline constexpr uint64_t PR_GET_NO_NEW_PRIVS = 39ULL;

// sched_* policies & getpriority/setpriority selectors
inline constexpr uint32_t SCHED_OTHER = 0U;
inline constexpr uint32_t SCHED_FIFO = 1U;
inline constexpr uint32_t SCHED_RR = 2U;
inline constexpr uint32_t SCHED_BATCH = 3U;
inline constexpr uint32_t SCHED_IDLE = 5U;

inline constexpr uint32_t PRIO_PROCESS = 0U;
inline constexpr uint32_t PRIO_PGRP = 1U;
inline constexpr uint32_t PRIO_USER = 2U;

inline constexpr uint32_t LINUX_CAPABILITY_VERSION_1 = 0x19980330U;
inline constexpr uint32_t LINUX_CAPABILITY_VERSION_2 = 0x20071026U;
inline constexpr uint32_t LINUX_CAPABILITY_VERSION_3 = 0x20080522U;

// mmap() / mprotect() protection & mapping flags
inline constexpr uint64_t PROT_NONE = 0x0ULL;
inline constexpr uint64_t PROT_READ = 0x1ULL;
inline constexpr uint64_t PROT_WRITE = 0x2ULL;
inline constexpr uint64_t PROT_EXEC = 0x4ULL;

inline constexpr uint64_t MAP_SHARED = 0x01ULL;
inline constexpr uint64_t MAP_PRIVATE = 0x02ULL;
inline constexpr uint64_t MAP_FIXED = 0x10ULL;
inline constexpr uint64_t MAP_ANONYMOUS = 0x20ULL;

// mremap() flags
inline constexpr uint64_t MREMAP_MAYMOVE = 1ULL;
inline constexpr uint64_t MREMAP_FIXED = 2ULL;
inline constexpr uint64_t MREMAP_DONTUNMAP = 4ULL;

// madvise() advice values
inline constexpr uint64_t MADV_NORMAL = 0ULL;
inline constexpr uint64_t MADV_RANDOM = 1ULL;
inline constexpr uint64_t MADV_SEQUENTIAL = 2ULL;
inline constexpr uint64_t MADV_WILLNEED = 3ULL;
inline constexpr uint64_t MADV_DONTNEED = 4ULL;
inline constexpr uint64_t MADV_FREE = 8ULL;
inline constexpr uint64_t MADV_HUGEPAGE = 14ULL;
inline constexpr uint64_t MADV_NOHUGEPAGE = 15ULL;

// msync() flags
inline constexpr uint64_t MS_ASYNC = 1ULL;
inline constexpr uint64_t MS_INVALIDATE = 2ULL;
inline constexpr uint64_t MS_SYNC = 4ULL;

// mlockall() flags
inline constexpr uint64_t MCL_CURRENT = 1ULL;
inline constexpr uint64_t MCL_FUTURE = 2ULL;
inline constexpr uint64_t MCL_ONFAULT = 4ULL;

// getrandom() flags
inline constexpr uint64_t GRND_NONBLOCK = 0x0001ULL;
inline constexpr uint64_t GRND_RANDOM = 0x0002ULL;
inline constexpr uint64_t GRND_INSECURE = 0x0004ULL;

// ppoll() / pselect6() event bitmasks & fd_set bounds
inline constexpr int16_t POLLIN = 0x0001;
inline constexpr int16_t POLLOUT = 0x0004;
inline constexpr int16_t POLLERR = 0x0008;
inline constexpr int16_t POLLHUP = 0x0010;
inline constexpr int16_t POLLNVAL = 0x0020;
inline constexpr int16_t POLLRDNORM = 0x0040;
inline constexpr int16_t POLLWRNORM = 0x0100;
inline constexpr size_t FD_SETSIZE = 1024U;

} // namespace Kernel::UAPI

extern "C" struct linux_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

extern "C" struct linux_sched_param {
    int32_t sched_priority;
};
static_assert(std::is_standard_layout_v<linux_sched_param>,
              "linux_sched_param must be standard layout");
static_assert(std::is_trivial_v<linux_sched_param>, "linux_sched_param must be trivial");
static_assert(sizeof(linux_sched_param) == 4U, "linux_sched_param must be 4 bytes");

extern "C" struct linux_cap_user_header {
    uint32_t version;
    int32_t pid;
};
static_assert(std::is_standard_layout_v<linux_cap_user_header>,
              "linux_cap_user_header must be standard layout");
static_assert(std::is_trivial_v<linux_cap_user_header>, "linux_cap_user_header must be trivial");
static_assert(sizeof(linux_cap_user_header) == 8U, "linux_cap_user_header must be 8 bytes");

extern "C" struct linux_cap_user_data {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};
static_assert(std::is_standard_layout_v<linux_cap_user_data>,
              "linux_cap_user_data must be standard layout");
static_assert(std::is_trivial_v<linux_cap_user_data>, "linux_cap_user_data must be trivial");
static_assert(sizeof(linux_cap_user_data) == 12U, "linux_cap_user_data must be 12 bytes");
static_assert(std::is_standard_layout_v<linux_utsname>, "linux_utsname must be standard layout");
static_assert(std::is_trivial_v<linux_utsname>, "linux_utsname must be trivial");
static_assert(sizeof(linux_utsname) == 390U, "linux_utsname must be 390 bytes");
static_assert(offsetof(linux_utsname, sysname) == 0U);
static_assert(offsetof(linux_utsname, nodename) == 65U);
static_assert(offsetof(linux_utsname, release) == 130U);
static_assert(offsetof(linux_utsname, version) == 195U);
static_assert(offsetof(linux_utsname, machine) == 260U);
static_assert(offsetof(linux_utsname, domainname) == 325U);

extern "C" struct linux_sysinfo {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
};
static_assert(std::is_standard_layout_v<linux_sysinfo>, "linux_sysinfo must be standard layout");
static_assert(std::is_trivial_v<linux_sysinfo>, "linux_sysinfo must be trivial");
static_assert(sizeof(linux_sysinfo) == 112U, "linux_sysinfo must be 112 bytes");
static_assert(offsetof(linux_sysinfo, uptime) == 0U);
static_assert(offsetof(linux_sysinfo, loads) == 8U);
static_assert(offsetof(linux_sysinfo, totalram) == 32U);
static_assert(offsetof(linux_sysinfo, freeram) == 40U);
static_assert(offsetof(linux_sysinfo, procs) == 80U);
static_assert(offsetof(linux_sysinfo, totalhigh) == 88U);
static_assert(offsetof(linux_sysinfo, mem_unit) == 104U);

extern "C" struct linux_rlimit64 {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};
static_assert(std::is_standard_layout_v<linux_rlimit64>, "linux_rlimit64 must be standard layout");
static_assert(std::is_trivial_v<linux_rlimit64>, "linux_rlimit64 must be trivial");
static_assert(sizeof(linux_rlimit64) == 16U, "linux_rlimit64 must be 16 bytes");
static_assert(offsetof(linux_rlimit64, rlim_cur) == 0U);
static_assert(offsetof(linux_rlimit64, rlim_max) == 8U);

extern "C" struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};
static_assert(std::is_standard_layout_v<linux_pollfd>, "linux_pollfd must be standard layout");
static_assert(std::is_trivial_v<linux_pollfd>, "linux_pollfd must be trivial");
static_assert(sizeof(linux_pollfd) == 8U, "linux_pollfd must be 8 bytes");
static_assert(offsetof(linux_pollfd, fd) == 0U);
static_assert(offsetof(linux_pollfd, events) == 4U);
static_assert(offsetof(linux_pollfd, revents) == 6U);

extern "C" struct linux_clone_args {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
};
static_assert(std::is_standard_layout_v<linux_clone_args>,
              "linux_clone_args must be standard layout");
static_assert(std::is_trivial_v<linux_clone_args>, "linux_clone_args must be trivial");
static_assert(sizeof(linux_clone_args) == 88U, "linux_clone_args must be 88 bytes");
static_assert(offsetof(linux_clone_args, flags) == 0U);
static_assert(offsetof(linux_clone_args, pidfd) == 8U);
static_assert(offsetof(linux_clone_args, child_tid) == 16U);
static_assert(offsetof(linux_clone_args, parent_tid) == 24U);
static_assert(offsetof(linux_clone_args, exit_signal) == 32U);
static_assert(offsetof(linux_clone_args, stack) == 40U);
static_assert(offsetof(linux_clone_args, stack_size) == 48U);
static_assert(offsetof(linux_clone_args, tls) == 56U);
static_assert(offsetof(linux_clone_args, set_tid) == 64U);
static_assert(offsetof(linux_clone_args, set_tid_size) == 72U);
static_assert(offsetof(linux_clone_args, cgroup) == 80U);

extern "C" struct linux_robust_list {
    uint64_t next;
};
static_assert(std::is_standard_layout_v<linux_robust_list>,
              "linux_robust_list must be standard layout");
static_assert(std::is_trivial_v<linux_robust_list>, "linux_robust_list must be trivial");
static_assert(sizeof(linux_robust_list) == 8U, "linux_robust_list must be 8 bytes");
static_assert(offsetof(linux_robust_list, next) == 0U);

extern "C" struct linux_robust_list_head {
    linux_robust_list list;
    int64_t futex_offset;
    uint64_t list_op_pending;
};
static_assert(std::is_standard_layout_v<linux_robust_list_head>,
              "linux_robust_list_head must be standard layout");
static_assert(std::is_trivial_v<linux_robust_list_head>, "linux_robust_list_head must be trivial");
static_assert(sizeof(linux_robust_list_head) == 24U, "linux_robust_list_head must be 24 bytes");
static_assert(offsetof(linux_robust_list_head, list) == 0U);
static_assert(offsetof(linux_robust_list_head, futex_offset) == 8U);
static_assert(offsetof(linux_robust_list_head, list_op_pending) == 16U);

// Linux AArch64 struct user_pt_regs (272 bytes)
extern "C" struct linux_user_pt_regs {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};
static_assert(std::is_standard_layout_v<linux_user_pt_regs>,
              "linux_user_pt_regs must be standard layout");
static_assert(std::is_trivial_v<linux_user_pt_regs>, "linux_user_pt_regs must be trivial");
static_assert(sizeof(linux_user_pt_regs) == 272U, "linux_user_pt_regs must be 272 bytes");
static_assert(offsetof(linux_user_pt_regs, regs) == 0U);
static_assert(offsetof(linux_user_pt_regs, sp) == 248U);
static_assert(offsetof(linux_user_pt_regs, pc) == 256U);
static_assert(offsetof(linux_user_pt_regs, pstate) == 264U);
