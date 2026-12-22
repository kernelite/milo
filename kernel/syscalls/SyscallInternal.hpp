// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "hal/mmu.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallRouter.hpp"
#include "time/Duration.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/signal.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"
#include "uapi/time.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::FS {
class Dentry;
class Inode;
} // namespace Kernel::FS

namespace Kernel::Syscalls {

using namespace Kernel::UAPI;

// Internal syscall buffer & arena limits
constexpr size_t EXEC_MAX_PATH_LEN = 256U;
constexpr size_t EXEC_MAX_ARGS = 512U;
constexpr size_t EXEC_MAX_ENVS = 512U;
constexpr size_t EXEC_SCRATCH_PAGES = 32U;

constexpr uintptr_t MMAP_ARENA_FLOOR = 0x0000000020000000ULL;

constexpr size_t READ_CHUNK_SIZE = 256U;
constexpr size_t WRITE_CHUNK_SIZE = 256U;

constexpr size_t MAX_FDSET_FDS = FD_SETSIZE;
constexpr size_t MAX_FDSET_WORDS = MAX_FDSET_FDS / 64U;

constexpr size_t POLL_STACK_THRESHOLD = 32U;

// Shared syscall helper functions
void wait_for_event_or_tick() noexcept;
[[nodiscard]] Kernel::Time::Duration monotonic_now() noexcept;
[[nodiscard]] uint64_t monotonic_now_ns() noexcept;

[[nodiscard]] size_t cstr_len(const char* str) noexcept;
void cstr_copy(char* dst, const char* src, size_t cap) noexcept;
[[nodiscard]] bool cstr_eq(const char* lhs, const char* rhs) noexcept;

[[nodiscard]] bool normalize_vfs_path(const char* base_dir, const char* input, char* out,
                                      size_t out_cap) noexcept;
[[nodiscard]] Kernel::Core::KernelHandle* get_proc_handle(Kernel::Process::Process* proc,
                                                          uint64_t raw_fd) noexcept;
[[nodiscard]] linux_stat inode_to_linux_stat(const Kernel::FS::Inode& inode) noexcept;

void unmap_and_free_range(Kernel::MM::AddressSpace& adrsp, uintptr_t start_vaddr,
                          uintptr_t end_vaddr, size_t page_size) noexcept;
[[nodiscard]] bool validate_user_range(uintptr_t root_paddr, uintptr_t user_buf, size_t count,
                                       HAL::PageFlags required_perm) noexcept;
[[nodiscard]] bool validate_user_read_range(uintptr_t root_paddr, uintptr_t user_buf,
                                            size_t count) noexcept;
[[nodiscard]] bool validate_user_write_range(uintptr_t root_paddr, uintptr_t user_buf,
                                             size_t count) noexcept;

[[nodiscard]] int64_t copy_user_cstring(uintptr_t root_paddr, uintptr_t user_str, char* dst,
                                        size_t max_len, size_t& out_len) noexcept;
[[nodiscard]] int64_t stage_user_string_array(uintptr_t root_paddr, uintptr_t user_array,
                                              const char** out_ptrs, size_t max_entries, char* pool,
                                              size_t pool_cap, size_t& pool_offset,
                                              int& out_count) noexcept;

[[nodiscard]] int64_t resolve_dirfd_dentry(Kernel::Process::Process& proc, int32_t dirfd,
                                           Kernel::FS::Dentry*& out_base) noexcept;
void build_dentry_path(const Kernel::FS::Dentry* target, char* out, size_t cap) noexcept;

// Pluggable socket syscall domain registration (delegates to SyscallRouter)
void register_socket_syscall_handler(SyscallDomainHandler handler) noexcept;
[[nodiscard]] SyscallDomainHandler socket_syscall_handler() noexcept;

// Pluggable VFS binary reader for sys_execve (falls back to Ring-0 initrd CPIO when null)
using ExecBinaryReaderFn = int64_t (*)(const char* path, size_t page_size, uintptr_t& out_buf_paddr,
                                       size_t& out_num_pages, size_t& out_file_size) noexcept;
void set_exec_binary_reader(ExecBinaryReaderFn reader) noexcept;
[[nodiscard]] ExecBinaryReaderFn exec_binary_reader() noexcept;

// Socket syscalls (SocketSyscalls.cpp)
[[nodiscard]] int64_t sys_socket(int32_t domain, int32_t raw_type, int32_t protocol) noexcept;
[[nodiscard]] int64_t sys_socketpair(int32_t domain, int32_t raw_type, int32_t protocol,
                                     uintptr_t user_sv) noexcept;
[[nodiscard]] int64_t sys_bind(uint64_t raw_fd, uintptr_t user_addr, uint64_t raw_addrlen) noexcept;
[[nodiscard]] int64_t sys_listen(uint64_t raw_fd, int32_t backlog) noexcept;
[[nodiscard]] int64_t sys_accept4(uint64_t raw_fd, uintptr_t user_addr, uintptr_t user_addrlen,
                                  int32_t flags) noexcept;
[[nodiscard]] int64_t sys_accept(uint64_t raw_fd, uintptr_t user_addr,
                                 uintptr_t user_addrlen) noexcept;
[[nodiscard]] int64_t sys_connect(uint64_t raw_fd, uintptr_t user_addr,
                                  uint64_t raw_addrlen) noexcept;
[[nodiscard]] int64_t sys_getsockname(uint64_t raw_fd, uintptr_t user_addr,
                                      uintptr_t user_addrlen) noexcept;
[[nodiscard]] int64_t sys_getpeername(uint64_t raw_fd, uintptr_t user_addr,
                                      uintptr_t user_addrlen) noexcept;
[[nodiscard]] int64_t sys_sendto(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_len,
                                 int32_t flags, uintptr_t user_dest_addr,
                                 uint64_t raw_addrlen) noexcept;
[[nodiscard]] int64_t sys_recvfrom(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_len,
                                   int32_t flags, uintptr_t user_src_addr,
                                   uintptr_t user_addrlen) noexcept;
[[nodiscard]] int64_t sys_setsockopt(uint64_t raw_fd, int32_t level, int32_t optname,
                                     uintptr_t user_optval, uint64_t raw_optlen) noexcept;
[[nodiscard]] int64_t sys_getsockopt(uint64_t raw_fd, int32_t level, int32_t optname,
                                     uintptr_t user_optval, uintptr_t user_optlen) noexcept;
[[nodiscard]] int64_t sys_shutdown(uint64_t raw_fd, int32_t how) noexcept;
[[nodiscard]] int64_t sys_sendmsg(uint64_t raw_fd, uintptr_t user_msg, int32_t flags) noexcept;
[[nodiscard]] int64_t sys_recvmsg(uint64_t raw_fd, uintptr_t user_msg, int32_t flags) noexcept;

// Memory management syscalls (MemorySyscalls.cpp)
[[nodiscard]] int64_t sys_brk(uintptr_t addr) noexcept;
[[nodiscard]] int64_t sys_mmap(uintptr_t addr, uint64_t length, uint64_t prot, uint64_t flags,
                               uint64_t raw_fd, uint64_t offset) noexcept;
[[nodiscard]] int64_t sys_munmap(uintptr_t addr, uint64_t length) noexcept;
[[nodiscard]] int64_t sys_mprotect(uintptr_t addr, uint64_t length, uint64_t prot) noexcept;
[[nodiscard]] int64_t sys_mremap(uintptr_t old_addr, uint64_t old_size, uint64_t new_size,
                                 uint64_t flags, uintptr_t new_addr) noexcept;
[[nodiscard]] int64_t sys_msync(uintptr_t addr, uint64_t length, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_mlock(uintptr_t addr, uint64_t length) noexcept;
[[nodiscard]] int64_t sys_munlock(uintptr_t addr, uint64_t length) noexcept;
[[nodiscard]] int64_t sys_mlockall(uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_munlockall() noexcept;
[[nodiscard]] int64_t sys_mincore(uintptr_t addr, uint64_t length, uintptr_t user_vec) noexcept;
[[nodiscard]] int64_t sys_madvise(uintptr_t addr, uint64_t length, uint64_t advice) noexcept;

// Time & system information syscalls (TimeSyscalls.cpp)
[[nodiscard]] int64_t sys_clock_gettime(uint64_t clk_id, uintptr_t user_tp) noexcept;
[[nodiscard]] int64_t sys_getitimer(int32_t which, uintptr_t user_curr_value) noexcept;
[[nodiscard]] int64_t sys_setitimer(int32_t which, uintptr_t user_new_value,
                                    uintptr_t user_old_value) noexcept;
[[nodiscard]] int64_t sys_timer_create(uint64_t clockid, uintptr_t user_sevp,
                                       uintptr_t user_timerid) noexcept;
[[nodiscard]] int64_t sys_timer_gettime(int32_t timerid, uintptr_t user_curr_value) noexcept;
[[nodiscard]] int64_t sys_timer_getoverrun(int32_t timerid) noexcept;
[[nodiscard]] int64_t sys_timer_settime(int32_t timerid, uint32_t flags, uintptr_t user_new_value,
                                        uintptr_t user_old_value) noexcept;
[[nodiscard]] int64_t sys_timer_delete(int32_t timerid) noexcept;
[[nodiscard]] int64_t sys_clock_getres(uint64_t clk_id, uintptr_t user_res) noexcept;
[[nodiscard]] int64_t sys_clock_nanosleep(uint64_t clk_id, uint32_t flags, uintptr_t user_req,
                                          uintptr_t user_rem) noexcept;
[[nodiscard]] int64_t sys_gettimeofday(uintptr_t user_tv, uintptr_t user_tz) noexcept;
[[nodiscard]] int64_t sys_nanosleep(uintptr_t user_req, uintptr_t user_rem) noexcept;
[[nodiscard]] int64_t sys_times(uintptr_t user_buf) noexcept;
[[nodiscard]] int64_t sys_getrusage(int32_t who, uintptr_t user_usage) noexcept;
[[nodiscard]] int64_t sys_sysinfo(uintptr_t user_info) noexcept;
[[nodiscard]] int64_t sys_getrandom(uintptr_t user_buf, uint64_t raw_buflen,
                                    uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_uname(uintptr_t user_buf) noexcept;

// Signal syscalls (SignalSyscalls.cpp)
[[nodiscard]] int64_t sys_rt_sigaction(uint64_t sig, uintptr_t user_act, uintptr_t user_oldact,
                                       uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_rt_sigprocmask(uint64_t how, uintptr_t user_set, uintptr_t user_oldset,
                                         uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_rt_sigreturn(HAL::CpuContext& ctx) noexcept;
[[nodiscard]] int64_t sys_sigaltstack(HAL::CpuContext& ctx, uintptr_t user_ss,
                                      uintptr_t user_old_ss) noexcept;
[[nodiscard]] int64_t sys_rt_sigsuspend(uintptr_t user_mask, uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_rt_sigpending(uintptr_t user_set, uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_rt_sigtimedwait(uintptr_t user_uthese, uintptr_t user_uinfo,
                                          uintptr_t user_uts, uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_rt_sigqueueinfo(int32_t tgid, uint64_t sig,
                                          uintptr_t user_uinfo) noexcept;
[[nodiscard]] int64_t sys_kill(int32_t pid, uint64_t sig) noexcept;

// Process lifecycle & job-control syscalls (ProcessSyscalls.cpp)
[[noreturn]] void sys_exit(uint64_t raw_status) noexcept;
[[noreturn]] void sys_exit_group(uint64_t raw_status) noexcept;
[[nodiscard]] int64_t sys_clone(HAL::CpuContext& parent_ctx, uint64_t flags, uintptr_t child_stack,
                                uintptr_t parent_tid, uint64_t tls, uintptr_t child_tid) noexcept;
[[nodiscard]] int64_t sys_clone3(HAL::CpuContext& parent_ctx, uintptr_t user_args,
                                 size_t size) noexcept;
[[nodiscard]] int64_t validate_and_decode_clone3_args(Kernel::MM::AddressSpace& as,
                                                      uintptr_t user_args, size_t size,
                                                      uint64_t& out_legacy_flags,
                                                      uintptr_t& out_child_stack,
                                                      uintptr_t& out_parent_tid, uint64_t& out_tls,
                                                      uintptr_t& out_child_tid) noexcept;
[[nodiscard]] int64_t sys_execve(HAL::CpuContext& ctx, uintptr_t user_pathname, uintptr_t user_argv,
                                 uintptr_t user_envp) noexcept;
[[nodiscard]] int64_t sys_wait4(int32_t target_pid, uintptr_t user_wstatus, uint64_t options,
                                uintptr_t user_rusage) noexcept;
[[nodiscard]] int64_t sys_getpid() noexcept;
[[nodiscard]] int64_t sys_gettid() noexcept;
[[nodiscard]] int64_t sys_getppid() noexcept;
[[nodiscard]] int64_t sys_tkill(int32_t tid, uint64_t sig) noexcept;
[[nodiscard]] int64_t sys_tgkill(int32_t tgid, int32_t tid, uint64_t sig) noexcept;
[[nodiscard]] int64_t sys_set_tid_address(uintptr_t tidptr) noexcept;
[[nodiscard]] int64_t sys_set_robust_list(uintptr_t head, size_t len) noexcept;
[[nodiscard]] int64_t sys_get_robust_list(int32_t pid, uintptr_t head_ptr,
                                          uintptr_t len_ptr) noexcept;
[[nodiscard]] int64_t sys_rseq(uintptr_t rseq, uint32_t rseq_len, int32_t flags,
                               uint32_t sig) noexcept;
[[nodiscard]] int64_t sys_setpgid(int32_t raw_pid, int32_t raw_pgid) noexcept;
[[nodiscard]] int64_t sys_getpgid(int32_t raw_pid) noexcept;
[[nodiscard]] int64_t sys_getsid(int32_t raw_pid) noexcept;
[[nodiscard]] int64_t sys_setsid() noexcept;
[[nodiscard]] int64_t sys_umask(uint64_t mask) noexcept;
[[nodiscard]] int64_t sys_prlimit64(int32_t pid, uint32_t resource, uintptr_t user_new_rlim,
                                    uintptr_t user_old_rlim) noexcept;
[[nodiscard]] int64_t sys_capget(uintptr_t user_hdr, uintptr_t user_datap) noexcept;
[[nodiscard]] int64_t sys_capset(uintptr_t user_hdr, uintptr_t user_datap) noexcept;
[[nodiscard]] int64_t sys_waitid(uint32_t idtype, uint64_t id, uintptr_t user_infop,
                                 uint64_t options, uintptr_t user_rusage) noexcept;
[[nodiscard]] int64_t sys_sched_setparam(int32_t pid, uintptr_t user_param) noexcept;
[[nodiscard]] int64_t sys_sched_setscheduler(int32_t pid, uint32_t policy,
                                             uintptr_t user_param) noexcept;
[[nodiscard]] int64_t sys_sched_getscheduler(int32_t pid) noexcept;
[[nodiscard]] int64_t sys_sched_getparam(int32_t pid, uintptr_t user_param) noexcept;
[[nodiscard]] int64_t sys_sched_setaffinity(int32_t pid, uint64_t cpusetsize,
                                            uintptr_t user_mask) noexcept;
[[nodiscard]] int64_t sys_sched_getaffinity(int32_t pid, uint64_t cpusetsize,
                                            uintptr_t user_mask) noexcept;
[[nodiscard]] int64_t sys_setpriority(uint32_t which, uint32_t who, int32_t niceval) noexcept;
[[nodiscard]] int64_t sys_getpriority(uint32_t which, uint32_t who) noexcept;
[[nodiscard]] int64_t sys_setresuid(uint32_t ruid, uint32_t euid, uint32_t suid) noexcept;
[[nodiscard]] int64_t sys_getresuid(uintptr_t user_ruid, uintptr_t user_euid,
                                    uintptr_t user_suid) noexcept;
[[nodiscard]] int64_t sys_setresgid(uint32_t rgid, uint32_t egid, uint32_t sgid) noexcept;
[[nodiscard]] int64_t sys_getresgid(uintptr_t user_rgid, uintptr_t user_egid,
                                    uintptr_t user_sgid) noexcept;
[[nodiscard]] int64_t sys_getgroups(int32_t size, uintptr_t user_list) noexcept;
[[nodiscard]] int64_t sys_setgroups(int32_t size, uintptr_t user_list) noexcept;
[[nodiscard]] int64_t sys_prctl(uint64_t option, uint64_t arg2, uint64_t arg3, uint64_t arg4,
                                uint64_t arg5) noexcept;

// VFS, directory, pipe, FD, TTY & I/O syscalls (FileSyscalls.cpp)
[[nodiscard]] int64_t sys_getcwd(uintptr_t user_buf, uint64_t size) noexcept;
[[nodiscard]] int64_t sys_chdir(uintptr_t user_path) noexcept;
[[nodiscard]] int64_t sys_fchdir(int32_t fd) noexcept;
[[nodiscard]] int64_t sys_openat(int32_t dirfd, uintptr_t user_pathname, uint64_t flags,
                                 uint64_t mode) noexcept;
[[nodiscard]] int64_t sys_mkdirat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode) noexcept;
[[nodiscard]] int64_t sys_unlinkat(int32_t dirfd, uintptr_t user_pathname, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_renameat2(int32_t olddirfd, uintptr_t user_oldpath, int32_t newdirfd,
                                    uintptr_t user_newpath, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_renameat(int32_t olddirfd, uintptr_t user_oldpath, int32_t newdirfd,
                                   uintptr_t user_newpath) noexcept;
[[nodiscard]] int64_t sys_ftruncate(uint64_t raw_fd, int64_t length) noexcept;
[[nodiscard]] int64_t sys_truncate(uintptr_t user_pathname, int64_t length) noexcept;
[[nodiscard]] int64_t sys_utimensat(int32_t dirfd, uintptr_t user_pathname, uintptr_t user_times,
                                    uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_fsync(uint64_t raw_fd, int32_t datasync) noexcept;
[[nodiscard]] int64_t sys_fchmod(uint64_t raw_fd, uint64_t mode) noexcept;
[[nodiscard]] int64_t sys_fchmodat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                                   uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_fchown(uint64_t raw_fd, uint32_t owner, uint32_t group) noexcept;
[[nodiscard]] int64_t sys_fchownat(int32_t dirfd, uintptr_t user_pathname, uint32_t owner,
                                   uint32_t group, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_close(uint64_t raw_fd) noexcept;
[[nodiscard]] int64_t sys_lseek(uint64_t raw_fd, int64_t offset, uint64_t whence) noexcept;
[[nodiscard]] int64_t sys_fstat(uint64_t raw_fd, uintptr_t user_statbuf) noexcept;
[[nodiscard]] int64_t sys_newfstatat(int32_t dirfd, uintptr_t user_pathname, uintptr_t user_statbuf,
                                     uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_mknodat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                                  uint64_t dev) noexcept;
[[nodiscard]] int64_t sys_symlinkat(uintptr_t user_target, int32_t newdirfd,
                                    uintptr_t user_linkpath) noexcept;
[[nodiscard]] int64_t sys_linkat(int32_t olddirfd, uintptr_t user_oldpath, int32_t newdirfd,
                                 uintptr_t user_newpath, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_statfs(uintptr_t user_pathname, uintptr_t user_buf) noexcept;
[[nodiscard]] int64_t sys_fstatfs(uint64_t raw_fd, uintptr_t user_buf) noexcept;
[[nodiscard]] int64_t sys_statx(int32_t dirfd, uintptr_t user_pathname, uint64_t flags,
                                uint32_t mask, uintptr_t user_statxbuf) noexcept;
[[nodiscard]] int64_t sys_flock(uint64_t raw_fd, uint32_t operation) noexcept;
[[nodiscard]] int64_t sys_fallocate(uint64_t raw_fd, uint32_t mode, int64_t offset,
                                    int64_t len) noexcept;
[[nodiscard]] int64_t sys_sendfile(uint64_t out_fd, uint64_t in_fd, uintptr_t user_offset,
                                   uint64_t count) noexcept;
[[nodiscard]] int64_t sys_splice(uint64_t fd_in, uintptr_t user_off_in, uint64_t fd_out,
                                 uintptr_t user_off_out, uint64_t len, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_sync() noexcept;
[[nodiscard]] int64_t sys_syncfs(uint64_t raw_fd) noexcept;
[[nodiscard]] int64_t sys_copy_file_range(uint64_t fd_in, uintptr_t user_off_in, uint64_t fd_out,
                                          uintptr_t user_off_out, uint64_t len,
                                          uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_setxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t user_value,
                                   uint64_t size, int32_t flags) noexcept;
[[nodiscard]] int64_t sys_lsetxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t user_value,
                                    uint64_t size, int32_t flags) noexcept;
[[nodiscard]] int64_t sys_fsetxattr(uint64_t raw_fd, uintptr_t user_name, uintptr_t user_value,
                                    uint64_t size, int32_t flags) noexcept;
[[nodiscard]] int64_t sys_getxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t user_value,
                                   uint64_t size) noexcept;
[[nodiscard]] int64_t sys_lgetxattr(uintptr_t user_path, uintptr_t user_name, uintptr_t user_value,
                                    uint64_t size) noexcept;
[[nodiscard]] int64_t sys_fgetxattr(uint64_t raw_fd, uintptr_t user_name, uintptr_t user_value,
                                    uint64_t size) noexcept;
[[nodiscard]] int64_t sys_listxattr(uintptr_t user_path, uintptr_t user_list,
                                    uint64_t size) noexcept;
[[nodiscard]] int64_t sys_llistxattr(uintptr_t user_path, uintptr_t user_list,
                                     uint64_t size) noexcept;
[[nodiscard]] int64_t sys_flistxattr(uint64_t raw_fd, uintptr_t user_list, uint64_t size) noexcept;
[[nodiscard]] int64_t sys_removexattr(uintptr_t user_path, uintptr_t user_name) noexcept;
[[nodiscard]] int64_t sys_lremovexattr(uintptr_t user_path, uintptr_t user_name) noexcept;
[[nodiscard]] int64_t sys_fremovexattr(uint64_t raw_fd, uintptr_t user_name) noexcept;
[[nodiscard]] int64_t sys_umount2(uintptr_t user_target, int32_t flags) noexcept;
[[nodiscard]] int64_t sys_mount(uintptr_t user_source, uintptr_t user_target, uintptr_t user_fstype,
                                uint64_t mount_flags, uintptr_t user_data) noexcept;
[[nodiscard]] int64_t sys_pivot_root(uintptr_t user_new_root, uintptr_t user_put_old) noexcept;
[[nodiscard]] int64_t sys_chroot(uintptr_t user_path) noexcept;
[[nodiscard]] int64_t sys_faccessat2(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                                     uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_faccessat(int32_t dirfd, uintptr_t user_pathname, uint64_t mode,
                                    uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_readlinkat(int32_t dirfd, uintptr_t user_pathname, uintptr_t user_buf,
                                     uint64_t bufsiz) noexcept;
[[nodiscard]] int64_t sys_getdents64(uint64_t raw_fd, uintptr_t user_dirp, uint64_t count) noexcept;
[[nodiscard]] int64_t sys_dup(uint64_t raw_oldfd) noexcept;
[[nodiscard]] int64_t sys_dup3(uint64_t raw_oldfd, uint64_t raw_newfd, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_fcntl(uint64_t raw_fd, uint64_t cmd, uint64_t arg) noexcept;
[[nodiscard]] int64_t sys_pipe2(uintptr_t user_pipefd, uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_ioctl(uint64_t raw_fd, uint64_t request, uintptr_t arg) noexcept;
[[nodiscard]] int64_t sys_read(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count) noexcept;
[[nodiscard]] int64_t sys_write(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count) noexcept;
[[nodiscard]] int64_t sys_readv(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt) noexcept;
[[nodiscard]] int64_t sys_writev(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt) noexcept;
[[nodiscard]] int64_t sys_pread64(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count,
                                  int64_t offset) noexcept;
[[nodiscard]] int64_t sys_pwrite64(uint64_t raw_fd, uintptr_t user_buf, uint64_t raw_count,
                                   int64_t offset) noexcept;
[[nodiscard]] int64_t sys_preadv(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                                 int64_t offset) noexcept;
[[nodiscard]] int64_t sys_pwritev(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                                  int64_t offset) noexcept;
[[nodiscard]] int64_t sys_preadv2(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                                  int64_t offset, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_pwritev2(uint64_t raw_fd, uintptr_t user_iov, uint64_t raw_iovcnt,
                                   int64_t offset, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_ppoll(uintptr_t user_fds, uint64_t nfds, uintptr_t user_tmo,
                                uintptr_t user_sigmask, uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_pselect6(int32_t nfds, uintptr_t user_rfds, uintptr_t user_wfds,
                                   uintptr_t user_efds, uintptr_t user_tmo,
                                   uintptr_t user_sigpack) noexcept;
[[nodiscard]] int64_t sys_memfd_create(uintptr_t user_name, uint32_t flags) noexcept;

// Event loop syscalls (EventSyscalls.cpp)
[[nodiscard]] int64_t sys_eventfd2(uint32_t initval, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_epoll_create1(uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_epoll_ctl(int32_t epfd, int32_t op, int32_t target_fd,
                                    uintptr_t user_event) noexcept;
[[nodiscard]] int64_t sys_epoll_pwait(int32_t epfd, uintptr_t user_events, int32_t maxevents,
                                      int32_t timeout_ms, uintptr_t user_sigmask,
                                      uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_epoll_pwait2(int32_t epfd, uintptr_t user_events, int32_t maxevents,
                                       uintptr_t user_timeout, uintptr_t user_sigmask,
                                       uint64_t sigsetsize) noexcept;
[[nodiscard]] int64_t sys_signalfd4(int32_t ufd, uintptr_t user_mask, uint64_t sizemask,
                                    uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_inotify_init1(uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_inotify_add_watch(int32_t fd, uintptr_t user_pathname,
                                            uint32_t mask) noexcept;
[[nodiscard]] int64_t sys_inotify_rm_watch(int32_t fd, int32_t wd) noexcept;
[[nodiscard]] int64_t sys_timerfd_create(int32_t clockid, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_timerfd_settime(int32_t fd, uint32_t flags, uintptr_t user_new_value,
                                          uintptr_t user_old_value) noexcept;
[[nodiscard]] int64_t sys_timerfd_gettime(int32_t fd, uintptr_t user_curr_value) noexcept;
[[nodiscard]] int64_t sys_futex(uintptr_t uaddr, uint32_t op, uint32_t val, uintptr_t user_timeout,
                                uintptr_t uaddr2, uint32_t val3) noexcept;

// Core microkernel IPC endpoint syscalls (IpcSyscalls.cpp)
[[nodiscard]] int64_t sys_milo_ipc_create(uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_ipc_send(int32_t fd, uintptr_t user_msg,
                                        uint64_t timeout_ns) noexcept;
[[nodiscard]] int64_t sys_milo_ipc_recv(int32_t fd, uintptr_t user_msg_out,
                                        uint64_t timeout_ns) noexcept;
[[nodiscard]] int64_t sys_milo_ipc_call(int32_t fd, uintptr_t user_req, uintptr_t user_resp_out,
                                        uint64_t timeout_ns) noexcept;
[[nodiscard]] int64_t sys_milo_ipc_reply(int32_t fd, uintptr_t user_reply) noexcept;
[[nodiscard]] int64_t sys_milo_ipc_close(int32_t fd) noexcept;

// Core microkernel shared-memory syscalls (ShmSyscalls.cpp)
[[nodiscard]] int64_t sys_milo_shm_create(uint64_t size_bytes, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_shm_map(int32_t fd, uintptr_t hint_vaddr, uint64_t prot,
                                       uint64_t offset, uint64_t length) noexcept;
[[nodiscard]] int64_t sys_milo_shm_unmap(uintptr_t vaddr, uint64_t length) noexcept;
[[nodiscard]] int64_t sys_milo_shm_grant(int32_t fd, uint32_t target_pid, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_shm_attach(uint64_t shm_id, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_shm_stat(int32_t fd, uintptr_t user_info) noexcept;

// Core microkernel device/IRQ/MMIO delegation syscalls (DeviceSyscalls.cpp)
[[nodiscard]] int64_t sys_milo_dev_grant(uint32_t target_pid, uintptr_t user_desc) noexcept;
[[nodiscard]] int64_t sys_milo_dev_claim(uint64_t grant_id, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_dev_map_mmio(int32_t fd, uintptr_t hint_vaddr, uint64_t prot,
                                            uint64_t offset, uint64_t length) noexcept;
[[nodiscard]] int64_t sys_milo_dev_irq_wait(int32_t fd, uint64_t timeout_ns) noexcept;
[[nodiscard]] int64_t sys_milo_dev_irq_ack(int32_t fd) noexcept;
[[nodiscard]] int64_t sys_milo_dev_stat(int32_t fd, uintptr_t user_info) noexcept;
[[nodiscard]] int64_t sys_milo_dev_revoke(uint64_t grant_id) noexcept;

// Core microkernel userspace server lifecycle syscalls (ServiceSyscalls.cpp)
[[nodiscard]] int64_t sys_milo_svc_register(uintptr_t user_desc) noexcept;
[[nodiscard]] int64_t sys_milo_svc_unregister(uintptr_t user_name) noexcept;
[[nodiscard]] int64_t sys_milo_svc_lookup(uintptr_t user_name, uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_svc_stat(uintptr_t user_name, uintptr_t user_info) noexcept;
[[nodiscard]] int64_t sys_milo_svc_spawn(uintptr_t user_path, uintptr_t user_name, uint32_t kind,
                                         uint32_t flags) noexcept;
[[nodiscard]] int64_t sys_milo_svc_route(uintptr_t user_route_desc) noexcept;

// Process inspection & ptrace syscalls (ProcessControlSyscalls.cpp)
[[nodiscard]] int64_t sys_process_vm_readv(int32_t pid, uintptr_t user_lvec, uint64_t liovcnt,
                                           uintptr_t user_rvec, uint64_t riovcnt,
                                           uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_process_vm_writev(int32_t pid, uintptr_t user_lvec, uint64_t liovcnt,
                                            uintptr_t user_rvec, uint64_t riovcnt,
                                            uint64_t flags) noexcept;
[[nodiscard]] int64_t sys_ptrace(uint64_t request, int32_t pid, uintptr_t addr,
                                 uintptr_t data) noexcept;

} // namespace Kernel::Syscalls