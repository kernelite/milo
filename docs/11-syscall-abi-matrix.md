<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 11 — Linux AArch64 Syscall ABI Compatibility Matrix

**Milo** implements the Linux AArch64 (`LP64`, `asm-generic/unistd.h`) system call ABI via `svc #0` (`x8` = syscall number, `x0`–`x5` = arguments, `x0` = return value or negated `errno`), paired with Milo's native microkernel syscalls (`512`–`536`) and `SyscallRouter::dispatch_extended` (`198`–`212`).

This matrix is verified directly against `kernel/syscalls/SyscallDispatcher.cpp` and `kernel/syscalls/SyscallRouter.cpp`.

## 1. Intentional `-ENOSYS` Microkernel Boundaries

The following Linux subsystems are intentionally out of scope for Milo's microkernel TCB and return `-ENOSYS` (`-38`) cleanly without panicking, corrupting trap state, or leaking memory (verified by `tests/host/enosys_boundary_test.cpp` and `user/test_milo.c`):

| Syscall # | Name (`asm-generic/unistd.h`) | Subsystem | Rationale / Microkernel Boundary |
| :---: | :--- | :--- | :--- |
| `97` | `unshare` | Linux Namespaces | Milo isolates services via capability/IPC boundaries rather than Linux namespace cloning. |
| `104` | `kexec_load` | Kernel Replacement | Hot-loading a new ring-1 kernel image is outside Milo's bootloader/EL1 TCB model. |
| `241` | `perf_event_open` | PMU / Perf Events | Hardware performance counter multiplexing is omitted from the minimal TCB. |
| `268` | `setns` | Linux Namespaces | Same as `unshare` (`97`): no Linux namespace tables in `Process`. |
| `280` | `bpf` | eBPF JIT / Verifier | In-kernel bytecode JIT/verification is excluded to keep `EL1` small and auditable. |
| `425` | `io_uring_setup` | `io_uring` | Asynchronous ring I/O uses Milo SHM rings + `epoll` / `poll` instead of `io_uring`. |
| `426` | `io_uring_enter` | `io_uring` | Excluded alongside `io_uring_setup` (`425`). |
| `427` | `io_uring_register` | `io_uring` | Excluded alongside `io_uring_setup` (`425`). |

## 2. Implemented Linux AArch64 Syscalls (`SyscallDispatcher.cpp`)

`SyscallDispatcher.cpp` directly dispatches **169** Linux AArch64 syscalls (`5`–`441`):

### Extended Attributes & Filesystem Metadata
| # | Constant | ABI / Implementation Notes |
| :---: | :--- | :--- |
| `5` | `SYS_SETXATTR` | Extended attribute write by path (`FileSyscalls.cpp`) |
| `6` | `SYS_LSETXATTR` | Extended attribute write without following final symlink |
| `7` | `SYS_FSETXATTR` | Extended attribute write by FD |
| `8` | `SYS_GETXATTR` | Extended attribute read by path |
| `9` | `SYS_LGETXATTR` | Extended attribute read without following final symlink |
| `10` | `SYS_FGETXATTR` | Extended attribute read by FD |
| `11` | `SYS_LISTXATTR` | List extended attribute keys by path |
| `12` | `SYS_LLISTXATTR` | List extended attribute keys without following final symlink |
| `13` | `SYS_FLISTXATTR` | List extended attribute keys by FD |
| `14` | `SYS_REMOVEXATTR` | Remove extended attribute by path |
| `15` | `SYS_LREMOVEXATTR` | Remove extended attribute without following final symlink |
| `16` | `SYS_FREMOVEXATTR` | Remove extended attribute by FD |
| `17` | `SYS_GETCWD` | Writes NUL-terminated working directory; returns length or `-ERANGE` |
| `33` | `SYS_MKNODAT` | Create device/FIFO node relative to `dirfd` |
| `34` | `SYS_MKDIRAT` | Create directory relative to `dirfd` |
| `35` | `SYS_UNLINKAT` | Unlink file or remove directory (`AT_REMOVEDIR`) |
| `36` | `SYS_SYMLINKAT` | Create symbolic link |
| `37` | `SYS_LINKAT` | Create hard link |
| `38` | `SYS_RENAMEAT` | Rename path (`AT_FDCWD` supported) |
| `39` | `SYS_UMOUNT2` | Unmount VFS filesystem |
| `40` | `SYS_MOUNT` | Mount VFS filesystem (`tmpfs`, `ext2`, `devfs`, etc.) |
| `41` | `SYS_PIVOT_ROOT` | Pivot root filesystem |
| `43` | `SYS_STATFS` | Filesystem statistics by path |
| `44` | `SYS_FSTATFS` | Filesystem statistics by FD |
| `45` | `SYS_TRUNCATE` | Truncate file by path |
| `46` | `SYS_FTRUNCATE` | Truncate file by FD |
| `47` | `SYS_FALLOCATE` | Preallocate/zero file range |
| `48` | `SYS_FACCESSAT` | Check file accessibility |
| `49` | `SYS_CHDIR` | Change current working directory |
| `51` | `SYS_CHROOT` | Change process root directory |
| `52` | `SYS_FCHMOD` | Update mode bits by FD |
| `53` | `SYS_FCHMODAT` | Update mode bits relative to `dirfd` |
| `54` | `SYS_FCHOWNAT` | Update owner/group relative to `dirfd` |
| `55` | `SYS_FCHOWN` | Update owner/group by FD |
| `78` | `SYS_READLINKAT` | Read symlink target |
| `79` | `SYS_NEWFSTATAT` | `stat` / `lstat` / `fstatat` (`linux_stat` layout) |
| `80` | `SYS_FSTAT` | `stat` by FD |
| `81` | `SYS_SYNC` | Flush VFS/page cache dirty state |
| `82` | `SYS_FSYNC` | Synchronize file data and metadata |
| `83` | `SYS_FDATASYNC` | Synchronize file data (`sys_fsync` with `datasync = 1`) |
| `88` | `SYS_UTIMENSAT` | Update nanosecond timestamps |
| `267` | `SYS_SYNCFS` | Synchronize filesystem containing FD |
| `276` | `SYS_RENAMEAT2` | Rename with `RENAME_NOREPLACE` / `RENAME_EXCHANGE` flags |
| `291` | `SYS_STATX` | Extended `struct statx` metadata |
| `439` | `SYS_FACCESSAT2` | `faccessat` with flags (`AT_EACCESS`, `AT_SYMLINK_NOFOLLOW`) |

### File Descriptors, Event Multiplexing, & I/O
| # | Constant | ABI / Implementation Notes |
| :---: | :--- | :--- |
| `19` | `SYS_EVENTFD2` | Event counter FD (`EFD_CLOEXEC`, `EFD_NONBLOCK`, `EFD_SEMAPHORE`) |
| `20` | `SYS_EPOLL_CREATE1` | Create `epoll` instance (`EPOLL_CLOEXEC`) |
| `21` | `SYS_EPOLL_CTL` | `EPOLL_CTL_ADD` / `MOD` / `DEL` |
| `22` | `SYS_EPOLL_PWAIT` | Wait for `epoll` events with optional signal mask |
| `23` | `SYS_DUP` | Duplicate FD (clears `FD_CLOEXEC`) |
| `24` | `SYS_DUP3` | Duplicate FD to `newfd` with `O_CLOEXEC` |
| `25` | `SYS_FCNTL` | `F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`/`SETFD`, `F_GETFL`/`SETFL` |
| `26` | `SYS_INOTIFY_INIT1` | Create `inotify` FD (`IN_CLOEXEC`, `IN_NONBLOCK`) |
| `27` | `SYS_INOTIFY_ADD_WATCH` | Add/update path watch on `inotify` FD |
| `28` | `SYS_INOTIFY_RM_WATCH` | Remove watch descriptor |
| `29` | `SYS_IOCTL` | 32-bit narrowed `request` (`termios`, `fb0`, `evdev`, `FIONREAD`, etc.) |
| `32` | `SYS_FLOCK` | Advisory FD locking |
| `56` | `SYS_OPENAT` | Open/create file relative to `dirfd` |
| `57` | `SYS_CLOSE` | Close FD |
| `59` | `SYS_PIPE2` | Anonymous pipe (`O_CLOEXEC`, `O_NONBLOCK`) |
| `61` | `SYS_GETDENTS64` | Read `linux_dirent64` directory entries |
| `62` | `SYS_LSEEK` | Reposition FD offset (`SEEK_SET`, `SEEK_CUR`, `SEEK_END`) |
| `63` | `SYS_READ` | Read from FD |
| `64` | `SYS_WRITE` | Write to FD |
| `65` | `SYS_READV` | Vectored read (`iovec`) |
| `66` | `SYS_WRITEV` | Vectored write (`iovec`) |
| `67` | `SYS_PREAD64` | Positional read without modifying FD offset |
| `68` | `SYS_PWRITE64` | Positional write without modifying FD offset |
| `69` | `SYS_PREADV` | Positional vectored read |
| `70` | `SYS_PWRITEV` | Positional vectored write |
| `71` | `SYS_SENDFILE` | Kernel-assisted FD-to-FD copy |
| `72` | `SYS_PSELECT6` | `select` / `pselect6` readiness wait |
| `73` | `SYS_PPOLL` | `poll` / `ppoll` readiness wait |
| `74` | `SYS_SIGNALFD4` | Signal delivery over FD |
| `76` | `SYS_SPLICE` | Pipe-backed zero/low-copy transfer |
| `85` | `SYS_TIMERFD_CREATE` | Create timer FD |
| `86` | `SYS_TIMERFD_SETTIME` | Arm/disarm timer FD |
| `87` | `SYS_TIMERFD_GETTIME` | Query timer FD |
| `279` | `SYS_MEMFD_CREATE` | Anonymous RAM-backed FD (`MFD_CLOEXEC`, etc.) |
| `285` | `SYS_COPY_FILE_RANGE` | Range copy between FDs |
| `286` | `SYS_PREADV2` | Positional vectored read with flags (`RWF_*`) |
| `287` | `SYS_PWRITEV2` | Positional vectored write with flags (`RWF_*`) |
| `441` | `SYS_EPOLL_PWAIT2` | `epoll_pwait` with `timespec` nanosecond timeout |

### Processes, Threads, Scheduling, Credentials, & Inspection
| # | Constant | ABI / Implementation Notes |
| :---: | :--- | :--- |
| `90` | `SYS_CAPGET` | Query POSIX capability sets |
| `91` | `SYS_CAPSET` | Update POSIX capability sets |
| `93` | `SYS_EXIT` | Terminate calling thread/process (`[[noreturn]]`) |
| `94` | `SYS_EXIT_GROUP` | Terminate thread group |
| `95` | `SYS_WAITID` | Wait for child state changes (`P_PID`, `P_PGID`, `P_ALL`) |
| `96` | `SYS_SET_TID_ADDRESS` | Set `clear_child_tid` pointer; returns TID |
| `98` | `SYS_FUTEX` | `FUTEX_WAIT`, `FUTEX_WAKE`, `FUTEX_REQUEUE`, `FUTEX_CMP_REQUEUE` |
| `99` | `SYS_SET_ROBUST_LIST` | Register robust futex list head |
| `100` | `SYS_GET_ROBUST_LIST` | Query robust futex list head |
| `117` | `SYS_PTRACE` | `TRACEME`, `ATTACH`, `DETACH`, `PEEKDATA`, `POKEDATA`, `GETREGSET`/`SETREGSET` (`NT_PRSTATUS`), `CONT`, `SINGLESTEP`, `KILL` |
| `118` | `SYS_SCHED_SETPARAM` | Set scheduling parameters |
| `119` | `SYS_SCHED_SETSCHEDULER` | Set scheduling policy & parameters |
| `120` | `SYS_SCHED_GETSCHEDULER` | Query scheduling policy |
| `121` | `SYS_SCHED_GETPARAM` | Query scheduling parameters |
| `122` | `SYS_SCHED_SETAFFINITY` | Set CPU affinity mask |
| `123` | `SYS_SCHED_GETAFFINITY` | Query CPU affinity mask |
| `124` | `SYS_SCHED_YIELD` | Voluntarily yield CPU |
| `140` | `SYS_SETPRIORITY` | Set nice/priority value |
| `141` | `SYS_GETPRIORITY` | Query nice/priority value |
| `147` | `SYS_SETRESUID` | Set real/effective/saved UID |
| `148` | `SYS_GETRESUID` | Get real/effective/saved UID |
| `149` | `SYS_SETRESGID` | Set real/effective/saved GID |
| `150` | `SYS_GETRESGID` | Get real/effective/saved GID |
| `154` | `SYS_SETPGID` | Set process group ID |
| `155` | `SYS_GETPGID` | Get process group ID |
| `156` | `SYS_GETSID` | Get session ID |
| `157` | `SYS_SETSID` | Create new session |
| `158` | `SYS_GETGROUPS` | Query supplementary GIDs |
| `159` | `SYS_SETGROUPS` | Set supplementary GIDs |
| `166` | `SYS_UMASK` | Set file mode creation mask |
| `167` | `SYS_PRCTL` | Process control (`PR_SET_NAME`, `PR_GET_NAME`, etc.) |
| `172` | `SYS_GETPID` | Return PID/TGID |
| `173` | `SYS_GETPPID` | Return parent PID |
| `174` | `SYS_GETUID` | Return real UID |
| `175` | `SYS_GETEUID` | Return effective UID |
| `176` | `SYS_GETGID` | Return real GID |
| `177` | `SYS_GETEGID` | Return effective GID |
| `178` | `SYS_GETTID` | Return thread ID |
| `220` | `SYS_CLONE` | Fork/thread creation (`CLONE_VM`, `CLONE_THREAD`, `CLONE_SETTLS`, etc.) |
| `221` | `SYS_EXECVE` | Load ELF64 binary / dynamic interpreter (`PT_INTERP`) |
| `260` | `SYS_WAIT4` | Wait for child exit/stop/continue (`WNOHANG`, `WUNTRACED`, `WCONTINUED`) |
| `261` | `SYS_PRLIMIT64` | Query/update `rlimit64` bounds |
| `270` | `SYS_PROCESS_VM_READV` | Cross-process `iovec` memory read |
| `271` | `SYS_PROCESS_VM_WRITEV` | Cross-process `iovec` memory write |
| `278` | `SYS_GETRANDOM` | Fill user buffer with kernel entropy |
| `293` | `SYS_RSEQ` | Restartable sequence registration (minimal stub/validation) |
| `435` | `SYS_CLONE3` | Extensible `clone_args` process/thread creation |

### Signals, Clocks, Timers, & System Info
| # | Constant | ABI / Implementation Notes |
| :---: | :--- | :--- |
| `101` | `SYS_NANOSLEEP` | High-resolution sleep |
| `102` | `SYS_GETITIMER` | Query interval timer |
| `103` | `SYS_SETITIMER` | Arm interval timer |
| `107` | `SYS_TIMER_CREATE` | Create POSIX per-process timer |
| `108` | `SYS_TIMER_GETTIME` | Query POSIX timer |
| `109` | `SYS_TIMER_GETOVERRUN` | Query POSIX timer overrun count |
| `110` | `SYS_TIMER_SETTIME` | Arm/disarm POSIX timer |
| `111` | `SYS_TIMER_DELETE` | Delete POSIX timer |
| `113` | `SYS_CLOCK_GETTIME` | Read `CLOCK_REALTIME` / `CLOCK_MONOTONIC` |
| `114` | `SYS_CLOCK_GETRES` | Query clock resolution |
| `115` | `SYS_CLOCK_NANOSLEEP` | Absolute/relative sleep against clock |
| `129` | `SYS_KILL` | Send signal to PID / process group |
| `130` | `SYS_TKILL` | Send signal to TID |
| `131` | `SYS_TGKILL` | Send signal to `(tgid, tid)` |
| `132` | `SYS_SIGALTSTACK` | Register alternate signal stack |
| `133` | `SYS_RT_SIGSUSPEND` | Atomically replace signal mask and suspend |
| `134` | `SYS_RT_SIGACTION` | Install/query `sigaction` handler (`SA_SIGINFO`, `SA_RESTORER`) |
| `135` | `SYS_RT_SIGPROCMASK` | Block/unblock signal mask (`SIG_BLOCK`, `SIG_UNBLOCK`, `SIG_SETMASK`) |
| `136` | `SYS_RT_SIGPENDING` | Query pending blocked signals |
| `137` | `SYS_RT_SIGTIMEDWAIT` | Synchronously wait for queued signal |
| `138` | `SYS_RT_SIGQUEUEINFO` | Queue signal with `siginfo_t` |
| `139` | `SYS_RT_SIGRETURN` | Restore `linux_rt_sigframe` (`320` bytes) after signal handler |
| `153` | `SYS_TIMES` | Process CPU time accounting |
| `160` | `SYS_UNAME` | Fill `utsname` (`Linux` / `aarch64` compatibility strings) |
| `165` | `SYS_GETRUSAGE` | Resource usage statistics |
| `169` | `SYS_GETTIMEOFDAY` | Wall-clock `timeval` |
| `179` | `SYS_SYSINFO` | Memory and uptime summary |

### Virtual Memory Management
| # | Constant | ABI / Implementation Notes |
| :---: | :--- | :--- |
| `214` | `SYS_BRK` | Adjust program heap break |
| `215` | `SYS_MUNMAP` | Unmap virtual memory range |
| `216` | `SYS_MREMAP` | Resize/relocate existing mapping |
| `222` | `SYS_MMAP` | Anonymous & file-backed mappings (`MAP_PRIVATE`, `MAP_SHARED`, `MAP_FIXED`) |
| `226` | `SYS_MPROTECT` | Update page protections (`PROT_READ`/`WRITE`/`EXEC`) |
| `227` | `SYS_MSYNC` | Synchronize mapped file pages |
| `228` | `SYS_MLOCK` | Lock pages in RAM |
| `229` | `SYS_MUNLOCK` | Unlock pages |
| `230` | `SYS_MLOCKALL` | Lock all process mappings |
| `231` | `SYS_MUNLOCKALL` | Unlock all process mappings |
| `232` | `SYS_MINCORE` | Query page residency |
| `233` | `SYS_MADVISE` | Memory usage hints (`MADV_DONTNEED`, etc.) |

## 3. Extended Socket Routing (`SyscallRouter::dispatch_extended`)

When a syscall falls through to `default:` in `SyscallDispatcher.cpp`, `SyscallRouter::dispatch_extended` (`kernel/syscalls/SyscallRouter.cpp`) routes the **15** BSD socket syscalls (`198`–`212`) to the active network/Unix-domain service (or returns `-ENOSYS` / `-EAFNOSUPPORT` / `-ENETDOWN` when the optional service is absent):

`198` `socket`, `199` `socketpair`, `200` `bind`, `201` `listen`, `202` `accept`, `203` `connect`, `204` `getsockname`, `205` `getpeername`, `206` `sendto`, `207` `recvfrom`, `208` `setsockopt`, `209` `getsockopt`, `210` `shutdown`, `211` `sendmsg`, `212` `recvmsg`.

## 4. Milo Native Microkernel Syscalls (`512`–`536`)

`SyscallDispatcher.cpp` also dispatches **25** Milo-specific microkernel syscalls outside Linux's syscall range:

| Range | Constants | Subsystem |
| :---: | :--- | :--- |
| `512`–`517` | `SYS_MILO_IPC_{CREATE,SEND,RECV,CALL,REPLY,CLOSE}` | Synchronous/asynchronous IPC endpoints (`IpcSyscalls.cpp`) |
| `518`–`523` | `SYS_MILO_SHM_{CREATE,MAP,UNMAP,GRANT,ATTACH,STAT}` | Shared memory regions (`ShmSyscalls.cpp`) |
| `524`–`530` | `SYS_MILO_DEV_{GRANT,CLAIM,MAP_MMIO,IRQ_WAIT,IRQ_ACK,STAT,REVOKE}` | User-space MMIO & IRQ device delegation (`DeviceSyscalls.cpp`) |
| `531`–`536` | `SYS_MILO_SVC_{REGISTER,UNREGISTER,LOOKUP,STAT,SPAWN,ROUTE}` | User-space service registry & syscall proxy (`ServiceSyscalls.cpp`) |
