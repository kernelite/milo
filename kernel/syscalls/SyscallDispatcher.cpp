// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "hal/trap.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/device.hpp"
#include "uapi/ipc.hpp"
#include "uapi/service.hpp"
#include "uapi/shm.hpp"

#include <cstdint>

namespace Kernel::Syscalls {

namespace {

// Linux AArch64 Syscall Numbers
constexpr uint64_t SYS_SETXATTR = 5U;
constexpr uint64_t SYS_LSETXATTR = 6U;
constexpr uint64_t SYS_FSETXATTR = 7U;
constexpr uint64_t SYS_GETXATTR = 8U;
constexpr uint64_t SYS_LGETXATTR = 9U;
constexpr uint64_t SYS_FGETXATTR = 10U;
constexpr uint64_t SYS_LISTXATTR = 11U;
constexpr uint64_t SYS_LLISTXATTR = 12U;
constexpr uint64_t SYS_FLISTXATTR = 13U;
constexpr uint64_t SYS_REMOVEXATTR = 14U;
constexpr uint64_t SYS_LREMOVEXATTR = 15U;
constexpr uint64_t SYS_FREMOVEXATTR = 16U;
constexpr uint64_t SYS_GETCWD = 17U;
constexpr uint64_t SYS_EVENTFD2 = 19U;
constexpr uint64_t SYS_EPOLL_CREATE1 = 20U;
constexpr uint64_t SYS_EPOLL_CTL = 21U;
constexpr uint64_t SYS_EPOLL_PWAIT = 22U;
constexpr uint64_t SYS_INOTIFY_INIT1 = 26U;
constexpr uint64_t SYS_INOTIFY_ADD_WATCH = 27U;
constexpr uint64_t SYS_INOTIFY_RM_WATCH = 28U;
constexpr uint64_t SYS_DUP = 23U;
constexpr uint64_t SYS_DUP3 = 24U;
constexpr uint64_t SYS_FCNTL = 25U;
constexpr uint64_t SYS_IOCTL = 29U;
constexpr uint64_t SYS_FLOCK = 32U;
constexpr uint64_t SYS_MKNODAT = 33U;
constexpr uint64_t SYS_MKDIRAT = 34U;
constexpr uint64_t SYS_UNLINKAT = 35U;
constexpr uint64_t SYS_SYMLINKAT = 36U;
constexpr uint64_t SYS_LINKAT = 37U;
constexpr uint64_t SYS_RENAMEAT = 38U;
constexpr uint64_t SYS_STATFS = 43U;
constexpr uint64_t SYS_UMOUNT2 = 39U;
constexpr uint64_t SYS_MOUNT = 40U;
constexpr uint64_t SYS_PIVOT_ROOT = 41U;
constexpr uint64_t SYS_CHROOT = 51U;
constexpr uint64_t SYS_FSTATFS = 44U;
constexpr uint64_t SYS_TRUNCATE = 45U;
constexpr uint64_t SYS_FTRUNCATE = 46U;
constexpr uint64_t SYS_FALLOCATE = 47U;
constexpr uint64_t SYS_FACCESSAT = 48U;
constexpr uint64_t SYS_CHDIR = 49U;
constexpr uint64_t SYS_FCHDIR = 50U;
constexpr uint64_t SYS_FCHMOD = 52U;
constexpr uint64_t SYS_FCHMODAT = 53U;
constexpr uint64_t SYS_FCHOWNAT = 54U;
constexpr uint64_t SYS_FCHOWN = 55U;
constexpr uint64_t SYS_OPENAT = 56U;
constexpr uint64_t SYS_CLOSE = 57U;
constexpr uint64_t SYS_PIPE2 = 59U;
constexpr uint64_t SYS_GETDENTS64 = 61U;
constexpr uint64_t SYS_LSEEK = 62U;
constexpr uint64_t SYS_READ = 63U;
constexpr uint64_t SYS_WRITE = 64U;
constexpr uint64_t SYS_READV = 65U;
constexpr uint64_t SYS_WRITEV = 66U;
constexpr uint64_t SYS_PREAD64 = 67U;
constexpr uint64_t SYS_PWRITE64 = 68U;
constexpr uint64_t SYS_PREADV = 69U;
constexpr uint64_t SYS_PWRITEV = 70U;
constexpr uint64_t SYS_SENDFILE = 71U;
constexpr uint64_t SYS_PSELECT6 = 72U;
constexpr uint64_t SYS_PPOLL = 73U;
constexpr uint64_t SYS_SIGNALFD4 = 74U;
constexpr uint64_t SYS_SPLICE = 76U;
constexpr uint64_t SYS_READLINKAT = 78U;
constexpr uint64_t SYS_NEWFSTATAT = 79U;
constexpr uint64_t SYS_FSTAT = 80U;
constexpr uint64_t SYS_SYNC = 81U;
constexpr uint64_t SYS_FSYNC = 82U;
constexpr uint64_t SYS_FDATASYNC = 83U;
constexpr uint64_t SYS_TIMERFD_CREATE = 85U;
constexpr uint64_t SYS_TIMERFD_SETTIME = 86U;
constexpr uint64_t SYS_TIMERFD_GETTIME = 87U;
constexpr uint64_t SYS_UTIMENSAT = 88U;
constexpr uint64_t SYS_CAPGET = 90U;
constexpr uint64_t SYS_CAPSET = 91U;
constexpr uint64_t SYS_EXIT = 93U;
constexpr uint64_t SYS_EXIT_GROUP = 94U;
constexpr uint64_t SYS_WAITID = 95U;
constexpr uint64_t SYS_SET_TID_ADDRESS = 96U;
constexpr uint64_t SYS_FUTEX = 98U;
constexpr uint64_t SYS_SET_ROBUST_LIST = 99U;
constexpr uint64_t SYS_GET_ROBUST_LIST = 100U;
constexpr uint64_t SYS_NANOSLEEP = 101U;
constexpr uint64_t SYS_GETITIMER = 102U;
constexpr uint64_t SYS_SETITIMER = 103U;
constexpr uint64_t SYS_TIMER_CREATE = 107U;
constexpr uint64_t SYS_TIMER_GETTIME = 108U;
constexpr uint64_t SYS_TIMER_GETOVERRUN = 109U;
constexpr uint64_t SYS_TIMER_SETTIME = 110U;
constexpr uint64_t SYS_TIMER_DELETE = 111U;
constexpr uint64_t SYS_CLOCK_GETTIME = 113U;
constexpr uint64_t SYS_CLOCK_GETRES = 114U;
constexpr uint64_t SYS_CLOCK_NANOSLEEP = 115U;
constexpr uint64_t SYS_PTRACE = 117U;
constexpr uint64_t SYS_SCHED_SETPARAM = 118U;
constexpr uint64_t SYS_SCHED_SETSCHEDULER = 119U;
constexpr uint64_t SYS_SCHED_GETSCHEDULER = 120U;
constexpr uint64_t SYS_SCHED_GETPARAM = 121U;
constexpr uint64_t SYS_SCHED_SETAFFINITY = 122U;
constexpr uint64_t SYS_SCHED_GETAFFINITY = 123U;
constexpr uint64_t SYS_SCHED_YIELD = 124U;
constexpr uint64_t SYS_KILL = 129U;
constexpr uint64_t SYS_TKILL = 130U;
constexpr uint64_t SYS_TGKILL = 131U;
constexpr uint64_t SYS_SIGALTSTACK = 132U;
constexpr uint64_t SYS_RT_SIGSUSPEND = 133U;
constexpr uint64_t SYS_RT_SIGACTION = 134U;
constexpr uint64_t SYS_RT_SIGPROCMASK = 135U;
constexpr uint64_t SYS_RT_SIGPENDING = 136U;
constexpr uint64_t SYS_RT_SIGTIMEDWAIT = 137U;
constexpr uint64_t SYS_RT_SIGQUEUEINFO = 138U;
constexpr uint64_t SYS_RT_SIGRETURN = 139U;
constexpr uint64_t SYS_SETPRIORITY = 140U;
constexpr uint64_t SYS_GETPRIORITY = 141U;
constexpr uint64_t SYS_SETRESUID = 147U;
constexpr uint64_t SYS_GETRESUID = 148U;
constexpr uint64_t SYS_SETRESGID = 149U;
constexpr uint64_t SYS_GETRESGID = 150U;
constexpr uint64_t SYS_TIMES = 153U;
constexpr uint64_t SYS_SETPGID = 154U;
constexpr uint64_t SYS_GETPGID = 155U;
constexpr uint64_t SYS_GETSID = 156U;
constexpr uint64_t SYS_SETSID = 157U;
constexpr uint64_t SYS_GETGROUPS = 158U;
constexpr uint64_t SYS_SETGROUPS = 159U;
constexpr uint64_t SYS_UNAME = 160U;
constexpr uint64_t SYS_GETRUSAGE = 165U;
constexpr uint64_t SYS_UMASK = 166U;
constexpr uint64_t SYS_PRCTL = 167U;
constexpr uint64_t SYS_GETTIMEOFDAY = 169U;
constexpr uint64_t SYS_GETPID = 172U;
constexpr uint64_t SYS_GETPPID = 173U;
constexpr uint64_t SYS_GETUID = 174U;
constexpr uint64_t SYS_GETEUID = 175U;
constexpr uint64_t SYS_GETGID = 176U;
constexpr uint64_t SYS_GETEGID = 177U;
constexpr uint64_t SYS_GETTID = 178U;
constexpr uint64_t SYS_SYSINFO = 179U;
constexpr uint64_t SYS_BRK = 214U;
constexpr uint64_t SYS_MUNMAP = 215U;
constexpr uint64_t SYS_MREMAP = 216U;
constexpr uint64_t SYS_CLONE = 220U;
constexpr uint64_t SYS_EXECVE = 221U;
constexpr uint64_t SYS_MMAP = 222U;
constexpr uint64_t SYS_MPROTECT = 226U;
constexpr uint64_t SYS_MSYNC = 227U;
constexpr uint64_t SYS_MLOCK = 228U;
constexpr uint64_t SYS_MUNLOCK = 229U;
constexpr uint64_t SYS_MLOCKALL = 230U;
constexpr uint64_t SYS_MUNLOCKALL = 231U;
constexpr uint64_t SYS_MINCORE = 232U;
constexpr uint64_t SYS_MADVISE = 233U;
constexpr uint64_t SYS_WAIT4 = 260U;
constexpr uint64_t SYS_PRLIMIT64 = 261U;
constexpr uint64_t SYS_SYNCFS = 267U;
constexpr uint64_t SYS_PROCESS_VM_READV = 270U;
constexpr uint64_t SYS_PROCESS_VM_WRITEV = 271U;
constexpr uint64_t SYS_RENAMEAT2 = 276U;
constexpr uint64_t SYS_GETRANDOM = 278U;
constexpr uint64_t SYS_MEMFD_CREATE = 279U;
constexpr uint64_t SYS_COPY_FILE_RANGE = 285U;
constexpr uint64_t SYS_PREADV2 = 286U;
constexpr uint64_t SYS_PWRITEV2 = 287U;
constexpr uint64_t SYS_STATX = 291U;
constexpr uint64_t SYS_RSEQ = 293U;
constexpr uint64_t SYS_CLONE3 = 435U;
constexpr uint64_t SYS_FACCESSAT2 = 439U;
constexpr uint64_t SYS_EPOLL_PWAIT2 = 441U;

} // namespace

#if !MILO_ENABLE_VFS
namespace {

int64_t sys_openat_route_only(int32_t dirfd, uintptr_t user_pathname, uint64_t flags,
                              uint64_t mode) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EBADF;
    }
    if (dirfd != AT_FDCWD) {
        return ERR_ENOSYS;
    }
    char raw_path[Kernel::Process::MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t copy_res = copy_user_cstring(proc->address_space().root_paddr(), user_pathname,
                                               raw_path, sizeof(raw_path), path_len);
    if (copy_res < 0) {
        return copy_res;
    }
    char canon_path[Kernel::Process::MAX_PATH_LEN]{};
    if (!normalize_vfs_path(proc->cwd(), raw_path, canon_path, sizeof(canon_path))) {
        return ERR_ENOENT;
    }
    int64_t routed_res = 0;
    const uint32_t acc = static_cast<uint32_t>(flags & 0x3ULL);
    const uint32_t vfs_flags = (acc <= 2U) ? (acc + 1U) : Kernel::Core::kHandleReadOnly;
    const uint32_t fd_flags =
        ((flags & 0x80000ULL) != 0ULL) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (SyscallRouter::try_route_openat(*proc, canon_path, vfs_flags, static_cast<uint32_t>(mode),
                                        fd_flags, routed_res)) {
        return routed_res;
    }
    return ERR_ENOSYS;
}

} // namespace
#endif // !MILO_ENABLE_VFS

class SyscallDispatcher : public HAL::TrapHandler {
  public:
    constexpr SyscallDispatcher() = default;

    void handle_trap(HAL::TrapFrame& frame) override {
        if (frame.type != HAL::TrapType::Syscall || frame.context == nullptr) {
            return;
        }

        auto& cpu = HAL::get_cpu();
        auto& ctx = *frame.context;
        const uint64_t syscall_num = cpu.get_syscall_number(ctx);
        int64_t ret_val = ERR_ENOSYS;

        switch (syscall_num) {
#if MILO_ENABLE_VFS
        case SYS_GETCWD:
            ret_val = sys_getcwd(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 cpu.get_syscall_arg(ctx, 1U));
            break;
#endif

        case SYS_EVENTFD2:
            ret_val = sys_eventfd2(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)),
                                   static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_EPOLL_CREATE1:
            ret_val = sys_epoll_create1(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_EPOLL_CTL:
            ret_val = sys_epoll_ctl(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_EPOLL_PWAIT:
            ret_val = sys_epoll_pwait(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 3U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)), cpu.get_syscall_arg(ctx, 5U));
            break;

        case SYS_EPOLL_PWAIT2:
            ret_val = sys_epoll_pwait2(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)), cpu.get_syscall_arg(ctx, 5U));
            break;

        case SYS_SIGNALFD4:
            ret_val = sys_signalfd4(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_INOTIFY_INIT1:
            ret_val = sys_inotify_init1(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_INOTIFY_ADD_WATCH:
            ret_val = sys_inotify_add_watch(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_INOTIFY_RM_WATCH:
            ret_val = sys_inotify_rm_watch(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))));
            break;

        case SYS_DUP:
            ret_val = sys_dup(cpu.get_syscall_arg(ctx, 0U));
            break;

        case SYS_DUP3:
            ret_val = sys_dup3(cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U),
                               cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_FCNTL:
            ret_val = sys_fcntl(cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U),
                                cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_IOCTL:
            ret_val = sys_ioctl(cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

#if MILO_ENABLE_VFS
        case SYS_FACCESSAT:
            // Linux faccessat(2) takes only 3 arguments (dirfd, pathname, mode);
            // x3 is caller scratch and must not be interpreted as faccessat2 flags.
            ret_val = sys_faccessat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                0ULL);
            break;

        case SYS_FACCESSAT2:
            ret_val = sys_faccessat2(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_CHDIR:
            ret_val = sys_chdir(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_FCHDIR:
            ret_val = sys_fchdir(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_MKNODAT:
            ret_val = sys_mknodat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_MKDIRAT:
            ret_val = sys_mkdirat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_UNLINKAT:
            ret_val = sys_unlinkat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_SYMLINKAT:
            ret_val = sys_symlinkat(
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_LINKAT:
            ret_val = sys_linkat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)), cpu.get_syscall_arg(ctx, 4U));
            break;

        case SYS_UMOUNT2:
            ret_val = sys_umount2(
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))));
            break;

        case SYS_MOUNT:
            ret_val = sys_mount(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                cpu.get_syscall_arg(ctx, 3U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)));
            break;

        case SYS_PIVOT_ROOT:
            ret_val = sys_pivot_root(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                     static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_CHROOT:
            ret_val = sys_chroot(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_STATFS:
            ret_val = sys_statfs(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_FSTATFS:
            ret_val = sys_fstatfs(cpu.get_syscall_arg(ctx, 0U),
                                  static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_RENAMEAT:
            ret_val = sys_renameat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_RENAMEAT2:
            ret_val = sys_renameat2(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)), cpu.get_syscall_arg(ctx, 4U));
            break;

        case SYS_TRUNCATE:
            ret_val = sys_truncate(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                   static_cast<int64_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_FTRUNCATE:
            ret_val = sys_ftruncate(cpu.get_syscall_arg(ctx, 0U),
                                    static_cast<int64_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_FCHMOD:
            ret_val = sys_fchmod(cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_FCHMODAT:
            ret_val = sys_fchmodat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                0ULL);
            break;

        case SYS_FCHOWNAT:
            ret_val = sys_fchownat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 3U)), cpu.get_syscall_arg(ctx, 4U));
            break;

        case SYS_FCHOWN:
            ret_val = sys_fchown(cpu.get_syscall_arg(ctx, 0U),
                                 static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                                 static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;
#endif

        case SYS_OPENAT:
#if MILO_ENABLE_VFS
            ret_val = sys_openat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                cpu.get_syscall_arg(ctx, 3U));
#else
            ret_val = sys_openat_route_only(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                cpu.get_syscall_arg(ctx, 3U));
#endif
            break;

        case SYS_CLOSE:
            ret_val = sys_close(cpu.get_syscall_arg(ctx, 0U));
            break;

        case SYS_PIPE2:
            ret_val = sys_pipe2(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                cpu.get_syscall_arg(ctx, 1U));
            break;

#if MILO_ENABLE_VFS
        case SYS_GETDENTS64:
            ret_val = sys_getdents64(cpu.get_syscall_arg(ctx, 0U),
                                     static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                     cpu.get_syscall_arg(ctx, 2U));
            break;
#endif

        case SYS_LSEEK:
            ret_val = sys_lseek(cpu.get_syscall_arg(ctx, 0U),
                                static_cast<int64_t>(cpu.get_syscall_arg(ctx, 1U)),
                                cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_READ:
            ret_val = sys_read(cpu.get_syscall_arg(ctx, 0U),
                               static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                               cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_WRITE:
            ret_val = sys_write(cpu.get_syscall_arg(ctx, 0U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_READV:
            ret_val = sys_readv(cpu.get_syscall_arg(ctx, 0U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_WRITEV:
            ret_val = sys_writev(cpu.get_syscall_arg(ctx, 0U),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                 cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_PREAD64:
            ret_val = sys_pread64(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_PWRITE64:
            ret_val = sys_pwrite64(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_PREADV:
            ret_val = sys_preadv(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_PWRITEV:
            ret_val = sys_pwritev(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_PSELECT6:
            ret_val = sys_pselect6(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 5U)));
            break;

        case SYS_PPOLL:
            ret_val = sys_ppoll(
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)), cpu.get_syscall_arg(ctx, 1U),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)), cpu.get_syscall_arg(ctx, 4U));
            break;

#if MILO_ENABLE_VFS
        case SYS_READLINKAT:
            ret_val = sys_readlinkat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_NEWFSTATAT:
            ret_val = sys_newfstatat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_FSTAT:
            ret_val = sys_fstat(cpu.get_syscall_arg(ctx, 0U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_STATX:
            ret_val = sys_statx(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 3U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)));
            break;

        case SYS_FLOCK:
            ret_val = sys_flock(cpu.get_syscall_arg(ctx, 0U),
                                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_FALLOCATE:
            ret_val = sys_fallocate(cpu.get_syscall_arg(ctx, 0U),
                                    static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    static_cast<int64_t>(cpu.get_syscall_arg(ctx, 2U)),
                                    static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_SENDFILE:
            ret_val = sys_sendfile(cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U),
                                   static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                   cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_SPLICE:
            ret_val = sys_splice(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)),
                cpu.get_syscall_arg(ctx, 4U), static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 5U)));
            break;

        case SYS_SYNC:
            ret_val = sys_sync();
            break;

        case SYS_SYNCFS:
            ret_val = sys_syncfs(cpu.get_syscall_arg(ctx, 0U));
            break;

        case SYS_PROCESS_VM_READV:
            ret_val = sys_process_vm_readv(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)), cpu.get_syscall_arg(ctx, 4U),
                cpu.get_syscall_arg(ctx, 5U));
            break;

        case SYS_PROCESS_VM_WRITEV:
            ret_val = sys_process_vm_writev(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)), cpu.get_syscall_arg(ctx, 4U),
                cpu.get_syscall_arg(ctx, 5U));
            break;

        case SYS_COPY_FILE_RANGE:
            ret_val = sys_copy_file_range(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)),
                cpu.get_syscall_arg(ctx, 4U), static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 5U)));
            break;

        case SYS_SETXATTR:
            ret_val = sys_setxattr(
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 4U))));
            break;

        case SYS_LSETXATTR:
            ret_val = sys_lsetxattr(
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 4U))));
            break;

        case SYS_FSETXATTR:
            ret_val = sys_fsetxattr(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 4U))));
            break;

        case SYS_GETXATTR:
            ret_val = sys_getxattr(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                   static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                   static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                   cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_LGETXATTR:
            ret_val = sys_lgetxattr(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                    cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_FGETXATTR:
            ret_val = sys_fgetxattr(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_LISTXATTR:
            ret_val = sys_listxattr(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_LLISTXATTR:
            ret_val = sys_llistxattr(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                     static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                     cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_FLISTXATTR:
            ret_val = sys_flistxattr(cpu.get_syscall_arg(ctx, 0U),
                                     static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                     cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_REMOVEXATTR:
            ret_val = sys_removexattr(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                      static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_LREMOVEXATTR:
            ret_val = sys_lremovexattr(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                       static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_FREMOVEXATTR:
            ret_val = sys_fremovexattr(cpu.get_syscall_arg(ctx, 0U),
                                       static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;
#endif

        case SYS_FSYNC:
            ret_val = sys_fsync(cpu.get_syscall_arg(ctx, 0U), 0);
            break;

        case SYS_FDATASYNC:
            ret_val = sys_fsync(cpu.get_syscall_arg(ctx, 0U), 1);
            break;

        case SYS_TIMERFD_CREATE:
            ret_val = sys_timerfd_create(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_TIMERFD_SETTIME:
            ret_val = sys_timerfd_settime(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_TIMERFD_GETTIME:
            ret_val = sys_timerfd_gettime(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

#if MILO_ENABLE_VFS
        case SYS_UTIMENSAT:
            ret_val = sys_utimensat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;
#endif

        case SYS_EXIT:
            sys_exit(cpu.get_syscall_arg(ctx, 0U));

        case SYS_EXIT_GROUP:
            sys_exit_group(cpu.get_syscall_arg(ctx, 0U));

        case SYS_SET_TID_ADDRESS:
            ret_val = sys_set_tid_address(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_FUTEX:
            ret_val = sys_futex(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)),
                                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 5U)));
            break;

        case SYS_SET_ROBUST_LIST:
            ret_val = sys_set_robust_list(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                          cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_GET_ROBUST_LIST:
            ret_val = sys_get_robust_list(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_NANOSLEEP:
            ret_val = sys_nanosleep(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_CLOCK_GETTIME:
            ret_val = sys_clock_gettime(cpu.get_syscall_arg(ctx, 0U),
                                        static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_GETITIMER:
            ret_val = sys_getitimer(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_SETITIMER:
            ret_val = sys_setitimer(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_TIMER_CREATE:
            ret_val = sys_timer_create(cpu.get_syscall_arg(ctx, 0U),
                                       static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                       static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_TIMER_GETTIME:
            ret_val = sys_timer_gettime(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_TIMER_GETOVERRUN:
            ret_val = sys_timer_getoverrun(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_TIMER_SETTIME:
            ret_val = sys_timer_settime(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_TIMER_DELETE:
            ret_val = sys_timer_delete(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_CLOCK_GETRES:
            ret_val = sys_clock_getres(cpu.get_syscall_arg(ctx, 0U),
                                       static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_CLOCK_NANOSLEEP:
            ret_val = sys_clock_nanosleep(cpu.get_syscall_arg(ctx, 0U),
                                          static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                                          static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                          static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_SCHED_YIELD:
            Kernel::Scheduler::yield();
            ret_val = 0;
            break;

        case SYS_KILL:
            ret_val =
                sys_kill(static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                         cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_TKILL:
            ret_val =
                sys_tkill(static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                          cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_TGKILL:
            ret_val = sys_tgkill(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))),
                cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_SIGALTSTACK:
            ret_val = sys_sigaltstack(ctx, static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                      static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_RT_SIGSUSPEND:
            ret_val = sys_rt_sigsuspend(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                        cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_RT_SIGACTION:
            ret_val = sys_rt_sigaction(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_RT_SIGPROCMASK:
            ret_val = sys_rt_sigprocmask(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_RT_SIGPENDING:
            ret_val = sys_rt_sigpending(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                        cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_RT_SIGTIMEDWAIT:
            ret_val = sys_rt_sigtimedwait(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                          static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                          static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                          cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_RT_SIGQUEUEINFO:
            ret_val = sys_rt_sigqueueinfo(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                cpu.get_syscall_arg(ctx, 1U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_RT_SIGRETURN:
            ret_val = sys_rt_sigreturn(ctx);
            break;

        case SYS_TIMES:
            ret_val = sys_times(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_SETPGID:
            ret_val = sys_setpgid(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))));
            break;

        case SYS_GETPGID:
            ret_val = sys_getpgid(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_GETSID:
            ret_val = sys_getsid(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_SETSID:
            ret_val = sys_setsid();
            break;

        case SYS_UNAME:
            ret_val = sys_uname(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_GETRUSAGE:
            ret_val = sys_getrusage(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_UMASK:
            ret_val = sys_umask(cpu.get_syscall_arg(ctx, 0U));
            break;

        case SYS_GETTIMEOFDAY:
            ret_val = sys_gettimeofday(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                       static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_GETPID:
            ret_val = sys_getpid();
            break;

        case SYS_GETPPID:
            ret_val = sys_getppid();
            break;

        case SYS_GETUID: {
            const auto* const cur_p = Kernel::Process::Process::current();
            ret_val = (cur_p != nullptr) ? static_cast<int64_t>(cur_p->uid()) : 0;
            break;
        }
        case SYS_GETEUID: {
            const auto* const cur_p = Kernel::Process::Process::current();
            ret_val = (cur_p != nullptr) ? static_cast<int64_t>(cur_p->euid()) : 0;
            break;
        }
        case SYS_GETGID: {
            const auto* const cur_p = Kernel::Process::Process::current();
            ret_val = (cur_p != nullptr) ? static_cast<int64_t>(cur_p->gid()) : 0;
            break;
        }
        case SYS_GETEGID: {
            const auto* const cur_p = Kernel::Process::Process::current();
            ret_val = (cur_p != nullptr) ? static_cast<int64_t>(cur_p->egid()) : 0;
            break;
        }

        case SYS_CAPGET:
            ret_val = sys_capget(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_CAPSET:
            ret_val = sys_capset(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_WAITID:
            ret_val = sys_waitid(
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)), cpu.get_syscall_arg(ctx, 1U),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)));
            break;

        case SYS_PTRACE:
            ret_val = sys_ptrace(
                cpu.get_syscall_arg(ctx, 0U),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_SCHED_SETPARAM:
            ret_val = sys_sched_setparam(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_SCHED_SETSCHEDULER:
            ret_val = sys_sched_setscheduler(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_SCHED_GETSCHEDULER:
            ret_val = sys_sched_getscheduler(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_SCHED_GETPARAM:
            ret_val = sys_sched_getparam(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_SCHED_SETAFFINITY:
            ret_val = sys_sched_setaffinity(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                cpu.get_syscall_arg(ctx, 1U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_SCHED_GETAFFINITY:
            ret_val = sys_sched_getaffinity(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                cpu.get_syscall_arg(ctx, 1U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_SETPRIORITY:
            ret_val = sys_setpriority(
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))));
            break;

        case SYS_GETPRIORITY:
            ret_val = sys_getpriority(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)),
                                      static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_SETRESUID:
            ret_val = sys_setresuid(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_GETRESUID:
            ret_val = sys_getresuid(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_SETRESGID:
            ret_val = sys_setresgid(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_GETRESGID:
            ret_val = sys_getresgid(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                    static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_GETGROUPS:
            ret_val = sys_getgroups(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_SETGROUPS:
            ret_val = sys_setgroups(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_PRCTL:
            ret_val = sys_prctl(cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U),
                                cpu.get_syscall_arg(ctx, 2U), cpu.get_syscall_arg(ctx, 3U),
                                cpu.get_syscall_arg(ctx, 4U));
            break;

        case SYS_GETTID:
            ret_val = sys_gettid();
            break;

        case SYS_SYSINFO:
            ret_val = sys_sysinfo(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_BRK:
            ret_val = sys_brk(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_MUNMAP:
            ret_val = sys_munmap(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 cpu.get_syscall_arg(ctx, 1U));
            if (ret_val < 0) {
                Kernel::Log::debug("sys", "munmap failed addr={:x} len={:x} rc={}",
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 0U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 1U)), ret_val);
            }
            break;

        case SYS_MMAP:
            ret_val = sys_mmap(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                               cpu.get_syscall_arg(ctx, 1U), cpu.get_syscall_arg(ctx, 2U),
                               cpu.get_syscall_arg(ctx, 3U), cpu.get_syscall_arg(ctx, 4U),
                               cpu.get_syscall_arg(ctx, 5U));
            if (ret_val < 0) {
                Kernel::Log::debug("sys",
                                   "mmap failed addr={:x} len={:x} prot={:x} flags={:x} fd={} "
                                   "off={:x} rc={}",
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 0U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 1U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 2U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 3U)),
                                   static_cast<int64_t>(cpu.get_syscall_arg(ctx, 4U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 5U)), ret_val);
            }
            break;

        case SYS_MPROTECT:
            ret_val = sys_mprotect(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                   cpu.get_syscall_arg(ctx, 1U), cpu.get_syscall_arg(ctx, 2U));
            if (ret_val < 0) {
                Kernel::Log::debug("sys", "mprotect failed addr={:x} len={:x} prot={:x} rc={}",
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 0U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 1U)),
                                   Kernel::Log::hex(cpu.get_syscall_arg(ctx, 2U)), ret_val);
            }
            break;

        case SYS_MREMAP:
            ret_val = sys_mremap(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 cpu.get_syscall_arg(ctx, 1U), cpu.get_syscall_arg(ctx, 2U),
                                 cpu.get_syscall_arg(ctx, 3U),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)));
            break;

        case SYS_MSYNC:
            ret_val = sys_msync(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                cpu.get_syscall_arg(ctx, 1U), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_MLOCK:
            ret_val = sys_mlock(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_MUNLOCK:
            ret_val = sys_munlock(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                  cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_MLOCKALL:
            ret_val = sys_mlockall(cpu.get_syscall_arg(ctx, 0U));
            break;

        case SYS_MUNLOCKALL:
            ret_val = sys_munlockall();
            break;

        case SYS_MINCORE:
            ret_val = sys_mincore(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                  cpu.get_syscall_arg(ctx, 1U),
                                  static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_MADVISE:
            ret_val = sys_madvise(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                  cpu.get_syscall_arg(ctx, 1U), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_CLONE:
            ret_val = sys_clone(ctx, cpu.get_syscall_arg(ctx, 0U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                                cpu.get_syscall_arg(ctx, 3U),
                                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 4U)));
            break;

        case SYS_CLONE3:
            ret_val = sys_clone3(ctx, static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_EXECVE:
            ret_val = sys_execve(ctx, static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                 static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)));
            if (ret_val == 0) {
                return;
            }
            break;

        case SYS_WAIT4:
            ret_val = sys_wait4(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_PRLIMIT64:
            ret_val = sys_prlimit64(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_GETRANDOM:
            ret_val = sys_getrandom(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                    cpu.get_syscall_arg(ctx, 1U), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_PREADV2:
            ret_val = sys_preadv2(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 5U)));
            break;

        case SYS_PWRITEV2:
            ret_val = sys_pwritev2(
                cpu.get_syscall_arg(ctx, 0U), static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                cpu.get_syscall_arg(ctx, 2U), static_cast<int64_t>(cpu.get_syscall_arg(ctx, 3U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 5U)));
            break;

        case SYS_RSEQ:
            ret_val =
                sys_rseq(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                         static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                         static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U))),
                         static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

#if MILO_ENABLE_VFS
        case SYS_MEMFD_CREATE:
            ret_val = sys_memfd_create(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                       static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;
#endif

        case SYS_MILO_IPC_CREATE:
            ret_val = sys_milo_ipc_create(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_MILO_IPC_SEND:
            ret_val = sys_milo_ipc_send(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_MILO_IPC_RECV:
            ret_val = sys_milo_ipc_recv(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U));
            break;

        case SYS_MILO_IPC_CALL:
            ret_val = sys_milo_ipc_call(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 2U)), cpu.get_syscall_arg(ctx, 3U));
            break;

        case SYS_MILO_IPC_REPLY:
            ret_val = sys_milo_ipc_reply(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_IPC_CLOSE:
            ret_val = sys_milo_ipc_close(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_MILO_SHM_CREATE:
            ret_val = sys_milo_shm_create(cpu.get_syscall_arg(ctx, 0U),
                                          static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_SHM_MAP:
            ret_val = sys_milo_shm_map(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                cpu.get_syscall_arg(ctx, 3U), cpu.get_syscall_arg(ctx, 4U));
            break;

        case SYS_MILO_SHM_UNMAP:
            ret_val = sys_milo_shm_unmap(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                         cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_MILO_SHM_GRANT:
            ret_val = sys_milo_shm_grant(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)),
                static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)));
            break;

        case SYS_MILO_SHM_ATTACH:
            ret_val = sys_milo_shm_attach(cpu.get_syscall_arg(ctx, 0U),
                                          static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_SHM_STAT:
            ret_val = sys_milo_shm_stat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_DEV_GRANT:
            ret_val = sys_milo_dev_grant(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U)),
                                         static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_DEV_CLAIM:
            ret_val = sys_milo_dev_claim(cpu.get_syscall_arg(ctx, 0U),
                                         static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_DEV_MAP_MMIO:
            ret_val = sys_milo_dev_map_mmio(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)), cpu.get_syscall_arg(ctx, 2U),
                cpu.get_syscall_arg(ctx, 3U), cpu.get_syscall_arg(ctx, 4U));
            break;

        case SYS_MILO_DEV_IRQ_WAIT:
            ret_val = sys_milo_dev_irq_wait(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                cpu.get_syscall_arg(ctx, 1U));
            break;

        case SYS_MILO_DEV_IRQ_ACK:
            ret_val = sys_milo_dev_irq_ack(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))));
            break;

        case SYS_MILO_DEV_STAT:
            ret_val = sys_milo_dev_stat(
                static_cast<int32_t>(static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 0U))),
                static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_DEV_REVOKE:
            ret_val = sys_milo_dev_revoke(cpu.get_syscall_arg(ctx, 0U));
            break;

        case SYS_MILO_SVC_REGISTER:
            ret_val = sys_milo_svc_register(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_MILO_SVC_UNREGISTER:
            ret_val = sys_milo_svc_unregister(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        case SYS_MILO_SVC_LOOKUP:
            ret_val = sys_milo_svc_lookup(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                          static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_SVC_STAT:
            ret_val = sys_milo_svc_stat(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                        static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)));
            break;

        case SYS_MILO_SVC_SPAWN:
            ret_val = sys_milo_svc_spawn(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)),
                                         static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 1U)),
                                         static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 2U)),
                                         static_cast<uint32_t>(cpu.get_syscall_arg(ctx, 3U)));
            break;

        case SYS_MILO_SVC_ROUTE:
            ret_val = sys_milo_svc_route(static_cast<uintptr_t>(cpu.get_syscall_arg(ctx, 0U)));
            break;

        default: {
            const uint64_t args[6] = {
                cpu.get_syscall_arg(ctx, 0U), cpu.get_syscall_arg(ctx, 1U),
                cpu.get_syscall_arg(ctx, 2U), cpu.get_syscall_arg(ctx, 3U),
                cpu.get_syscall_arg(ctx, 4U), cpu.get_syscall_arg(ctx, 5U),
            };
            if (SyscallRouter::dispatch_extended(syscall_num, args, ret_val)) {
                break;
            }
            Kernel::Log::debug("sys", "ENOSYS nr={} a0={:x} a1={:x} a2={:x}", syscall_num,
                               Kernel::Log::hex(args[0]), Kernel::Log::hex(args[1]),
                               Kernel::Log::hex(args[2]));
            ret_val = ERR_ENOSYS;
            break;
        }
        }

        cpu.set_syscall_return(ctx, ret_val);
    }
};

constinit SyscallDispatcher global_syscall_dispatcher{};

} // namespace Kernel::Syscalls

namespace HAL {
TrapHandler& get_trap_dispatcher() noexcept {
    return Kernel::Syscalls::global_syscall_dispatcher;
}
} // namespace HAL