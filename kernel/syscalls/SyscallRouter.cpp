// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "syscalls/SyscallRouter.hpp"

#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "sync/SpinLock.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/event.hpp"
#include "uapi/ipc.hpp"
#include "uapi/socket.hpp"

#include <atomic>
#include <cstring>
#include <new>

namespace Kernel::Syscalls {

namespace {

constinit Sync::IrqSpinLock g_syscall_router_lock{};

constexpr size_t kMaxDomainHandlers = 8U;
constexpr size_t kMaxSyscallRoutes = 32U;
constexpr size_t kMaxPathRoutes = 16U;
constexpr size_t kDomainNameMax = 32U;

// Linux AArch64 socket syscall numbers
constexpr uint64_t kSysSocket = 198U;
constexpr uint64_t kSysSocketpair = 199U;
constexpr uint64_t kSysBind = 200U;
constexpr uint64_t kSysListen = 201U;
constexpr uint64_t kSysAccept = 202U;
constexpr uint64_t kSysConnect = 203U;
constexpr uint64_t kSysGetsockname = 204U;
constexpr uint64_t kSysGetpeername = 205U;
constexpr uint64_t kSysSendto = 206U;
constexpr uint64_t kSysRecvfrom = 207U;
constexpr uint64_t kSysSetsockopt = 208U;
constexpr uint64_t kSysGetsockopt = 209U;
constexpr uint64_t kSysShutdown = 210U;
constexpr uint64_t kSysRecvmsg = 212U;
constexpr uint64_t kSysAccept4 = 242U;

constexpr uint32_t kSockNonblock = 0x800U;
constexpr uint32_t kSockCloexec = 0x80000U;
constexpr uint32_t kAllowedSocketCreateFlags = kSockNonblock | kSockCloexec;

struct DomainHandlerSlot {
    SyscallDomainHandler handler{nullptr};
    char name[kDomainNameMax]{};
    bool in_use{false};
};

struct SyscallRouteSlot {
    uint64_t syscall_num{0ULL};
    uint32_t owner_pid{0U};
    char service_name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    Kernel::UAPI::ServiceKind kind{Kernel::UAPI::ServiceKind::Generic};
    bool in_use{false};
};

struct PathRouteSlot {
    uint32_t owner_pid{0U};
    uint32_t prefix_len{0U};
    char prefix[Kernel::UAPI::SERVICE_ROUTE_PREFIX_MAX]{};
    char service_name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    Kernel::UAPI::ServiceKind kind{Kernel::UAPI::ServiceKind::Filesystem};
    bool in_use{false};
};

class ServerProxyHandle;

DomainHandlerSlot g_domain_handlers[kMaxDomainHandlers]{};
SyscallRouteSlot g_syscall_routes[kMaxSyscallRoutes]{};
PathRouteSlot g_path_routes[kMaxPathRoutes]{};
std::atomic<size_t> g_path_route_count{0U};
std::atomic<size_t> g_proxy_handle_count{0U};

[[nodiscard]] bool bounded_str_len(const char* str, size_t max_buf, size_t& out_len) noexcept {
    out_len = 0U;
    if (str == nullptr) {
        return false;
    }
    for (size_t idx = 0U; idx < max_buf; ++idx) {
        if (str[idx] == '\0') {
            out_len = idx;
            return idx > 0U;
        }
    }
    return false;
}

[[nodiscard]] bool bounded_str_eq(const char* lhs, const char* rhs, size_t max_buf) noexcept {
    if (lhs == nullptr || rhs == nullptr) {
        return false;
    }
    for (size_t idx = 0U; idx < max_buf; ++idx) {
        if (lhs[idx] != rhs[idx]) {
            return false;
        }
        if (lhs[idx] == '\0') {
            return true;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_path_prefix(const char* prefix, size_t& out_len) noexcept {
    if (!bounded_str_len(prefix, Kernel::UAPI::SERVICE_ROUTE_PREFIX_MAX, out_len)) {
        return false;
    }
    // Must start with '/', cannot hijack root "/", and must not end with '/'
    if (out_len < 2U || prefix[0] != '/' || prefix[out_len - 1U] == '/') {
        return false;
    }
    for (size_t idx = 0U; idx < out_len; ++idx) {
        if (prefix[idx] == '/' && (idx + 1U) < out_len && prefix[idx + 1U] == '/') {
            return false;
        }
        if (prefix[idx] == '.' && (idx + 1U) < out_len && prefix[idx + 1U] == '.') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool path_matches_prefix(const char* path, const char* prefix,
                                       size_t prefix_len) noexcept {
    if (path == nullptr || prefix == nullptr || prefix_len == 0U) {
        return false;
    }
    for (size_t idx = 0U; idx < prefix_len; ++idx) {
        if (path[idx] == '\0' || path[idx] != prefix[idx]) {
            return false;
        }
    }
    return path[prefix_len] == '\0' || path[prefix_len] == '/';
}

[[nodiscard]] uint32_t current_caller_pid() noexcept {
    const auto* const proc = Kernel::Process::Process::current();
    return (proc != nullptr) ? proc->tgid() : 0U;
}

[[nodiscard]] int64_t invoke_proxy_call(Kernel::IPC::Endpoint& ep, uint32_t opcode,
                                        const Kernel::UAPI::syscall_proxy_request& req,
                                        Kernel::UAPI::syscall_proxy_reply& out_reply) noexcept {
    if (req.data_len > Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    Kernel::UAPI::ipc_message ipc_req{};
    ipc_req.header.opcode = opcode;
    ipc_req.header.payload_len =
        static_cast<uint32_t>(Kernel::UAPI::SYSCALL_PROXY_REQ_HEADER_BYTES + req.data_len);
    std::memcpy(ipc_req.payload, &req, ipc_req.header.payload_len);

    Kernel::UAPI::ipc_message ipc_resp{};
    const int64_t call_rc = ep.call(ipc_req, ipc_resp, Kernel::UAPI::IPC_NO_TIMEOUT);
    if (call_rc < 0) {
        return call_rc;
    }

    out_reply = Kernel::UAPI::syscall_proxy_reply{};
    if (ipc_resp.header.payload_len < Kernel::UAPI::SYSCALL_PROXY_REPLY_HEADER_BYTES) {
        out_reply.result =
            (ipc_resp.header.status < 0) ? ipc_resp.header.status : Kernel::UAPI::ERR_EIO;
        return 0;
    }

    const size_t copy_len = (ipc_resp.header.payload_len <= sizeof(out_reply))
                                ? static_cast<size_t>(ipc_resp.header.payload_len)
                                : sizeof(out_reply);
    std::memcpy(&out_reply, ipc_resp.payload, copy_len);
    if (out_reply.data_len > Kernel::UAPI::SYSCALL_PROXY_MAX_REPLY_DATA) {
        out_reply.data_len = static_cast<uint32_t>(Kernel::UAPI::SYSCALL_PROXY_MAX_REPLY_DATA);
    }
    const size_t max_present = (copy_len >= Kernel::UAPI::SYSCALL_PROXY_REPLY_HEADER_BYTES)
                                   ? (copy_len - Kernel::UAPI::SYSCALL_PROXY_REPLY_HEADER_BYTES)
                                   : 0U;
    if (out_reply.data_len > max_present) {
        out_reply.data_len = static_cast<uint32_t>(max_present);
    }
    return 0;
}

class ServerProxyHandle final : public Kernel::Core::KernelHandle {
  public:
    ServerProxyHandle(Kernel::IPC::Endpoint* ep, uint64_t remote_handle, uint32_t open_flags,
                      bool is_socket) noexcept
        : m_endpoint(ep), m_remote_handle(remote_handle),
          m_open_flags(Kernel::Core::kHandleReadWrite |
                       (open_flags & Kernel::Core::kHandleNonBlock)),
          m_is_socket(is_socket) {
        if (m_endpoint != nullptr) {
            m_endpoint->retain();
        }
        g_proxy_handle_count.fetch_add(1U, std::memory_order_acq_rel);
    }

    ~ServerProxyHandle() noexcept override {
        if (m_endpoint != nullptr) {
            if (!m_endpoint->is_closed()) {
                Kernel::UAPI::syscall_proxy_request req{};
                req.remote_handle = m_remote_handle;
                req.caller_pid = current_caller_pid();

                Kernel::UAPI::ipc_message close_msg{};
                close_msg.header.opcode = Kernel::UAPI::SYSCALL_PROXY_OP_FD_CLOSE;
                close_msg.header.payload_len =
                    static_cast<uint32_t>(Kernel::UAPI::SYSCALL_PROXY_REQ_HEADER_BYTES);
                std::memcpy(close_msg.payload, &req, close_msg.header.payload_len);
                (void)m_endpoint->send(close_msg, Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE);
            }
            m_endpoint->release();
            m_endpoint = nullptr;
        }
        g_proxy_handle_count.fetch_sub(1U, std::memory_order_acq_rel);
    }

    ServerProxyHandle(const ServerProxyHandle&) = delete;
    ServerProxyHandle& operator=(const ServerProxyHandle&) = delete;
    ServerProxyHandle(ServerProxyHandle&&) = delete;
    ServerProxyHandle& operator=(ServerProxyHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::ServerProxy;
    }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return m_open_flags; }
    void set_status_flags(uint32_t status_flags) noexcept override {
        m_open_flags = (m_open_flags & ~Kernel::Core::kHandleNonBlock) |
                       (status_flags & Kernel::Core::kHandleNonBlock);
    }

    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override {
        if (count == 0U) {
            return 0;
        }
        if (buf == nullptr) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (m_endpoint == nullptr) {
            return Kernel::UAPI::ERR_EPIPE;
        }

        const size_t req_count = (count > Kernel::UAPI::SYSCALL_PROXY_MAX_REPLY_DATA)
                                     ? Kernel::UAPI::SYSCALL_PROXY_MAX_REPLY_DATA
                                     : count;

        Kernel::UAPI::syscall_proxy_request req{};
        req.remote_handle = m_remote_handle;
        req.args[0] = req_count;
        req.flags = ((m_open_flags & Kernel::Core::kHandleNonBlock) != 0U)
                        ? Kernel::UAPI::SYSCALL_PROXY_REQ_NONBLOCK
                        : 0U;
        req.caller_pid = current_caller_pid();

        Kernel::UAPI::syscall_proxy_reply reply{};
        const int64_t call_rc =
            invoke_proxy_call(*m_endpoint, Kernel::UAPI::SYSCALL_PROXY_OP_FD_READ, req, reply);
        if (call_rc < 0) {
            return call_rc;
        }
        if (reply.result <= 0) {
            return reply.result;
        }

        size_t nbytes = static_cast<size_t>(reply.result);
        if (nbytes > reply.data_len) {
            nbytes = reply.data_len;
        }
        if (nbytes > req_count) {
            nbytes = req_count;
        }
        if (nbytes > 0U) {
            std::memcpy(buf, reply.data, nbytes);
        }
        return static_cast<int64_t>(nbytes);
    }

    [[nodiscard]] int64_t write(const void* buf, size_t count) noexcept override {
        if (count == 0U) {
            return 0;
        }
        if (buf == nullptr) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (m_endpoint == nullptr) {
            return Kernel::UAPI::ERR_EPIPE;
        }

        const size_t send_count = (count > Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA)
                                      ? Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA
                                      : count;

        Kernel::UAPI::syscall_proxy_request req{};
        req.remote_handle = m_remote_handle;
        req.args[0] = send_count;
        req.data_len = static_cast<uint32_t>(send_count);
        req.flags = ((m_open_flags & Kernel::Core::kHandleNonBlock) != 0U)
                        ? Kernel::UAPI::SYSCALL_PROXY_REQ_NONBLOCK
                        : 0U;
        req.caller_pid = current_caller_pid();
        std::memcpy(req.data, buf, send_count);

        Kernel::UAPI::syscall_proxy_reply reply{};
        const int64_t call_rc =
            invoke_proxy_call(*m_endpoint, Kernel::UAPI::SYSCALL_PROXY_OP_FD_WRITE, req, reply);
        if (call_rc < 0) {
            return call_rc;
        }
        return reply.result;
    }

    [[nodiscard]] int64_t seek_raw(int64_t /*offset*/, int32_t /*whence*/) noexcept override {
        return m_is_socket ? Kernel::UAPI::ERR_ESPIPE : Kernel::UAPI::ERR_EINVAL;
    }

    [[nodiscard]] int32_t ioctl(uint64_t request, uint64_t arg) noexcept override {
        if (m_endpoint == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EPIPE);
        }

        Kernel::UAPI::syscall_proxy_request req{};
        req.remote_handle = m_remote_handle;
        req.args[0] = request;
        req.args[1] = arg;
        req.caller_pid = current_caller_pid();

        Kernel::UAPI::syscall_proxy_reply reply{};
        const int64_t call_rc =
            invoke_proxy_call(*m_endpoint, Kernel::UAPI::SYSCALL_PROXY_OP_FD_IOCTL, req, reply);
        if (call_rc < 0) {
            return static_cast<int32_t>(call_rc);
        }
        return static_cast<int32_t>(reply.result);
    }

    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        if (m_endpoint == nullptr || m_endpoint->is_closed()) {
            const uint32_t hup_err =
                static_cast<uint32_t>(static_cast<uint16_t>(Kernel::UAPI::POLLHUP)) |
                static_cast<uint32_t>(static_cast<uint16_t>(Kernel::UAPI::POLLERR));
            return static_cast<int16_t>(hup_err);
        }

        const uint32_t req_mask = static_cast<uint32_t>(static_cast<uint16_t>(events));
        const uint32_t ready_mask =
            static_cast<uint32_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN)) |
            static_cast<uint32_t>(static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM)) |
            static_cast<uint32_t>(static_cast<uint16_t>(Kernel::UAPI::POLLOUT)) |
            static_cast<uint32_t>(static_cast<uint16_t>(Kernel::UAPI::POLLWRNORM));
        return static_cast<int16_t>(req_mask & ready_mask);
    }

    [[nodiscard]] Kernel::IPC::Endpoint* endpoint() const noexcept { return m_endpoint; }
    [[nodiscard]] uint64_t remote_handle() const noexcept { return m_remote_handle; }
    [[nodiscard]] bool is_socket() const noexcept { return m_is_socket; }

  private:
    std::atomic<uint32_t> m_refs{1U};
    Kernel::IPC::Endpoint* m_endpoint{nullptr};
    uint64_t m_remote_handle{0ULL};
    uint32_t m_open_flags{Kernel::Core::kHandleReadWrite};
    bool m_is_socket{false};
};

[[nodiscard]] bool is_socket_syscall_num(uint64_t nr) noexcept {
    return (nr >= kSysSocket && nr <= kSysRecvmsg) || nr == kSysAccept4;
}

[[nodiscard]] int64_t copy_out_sockaddr_and_len(uintptr_t root_paddr, uintptr_t user_addr,
                                                uintptr_t user_addrlen, const uint8_t* addr_bytes,
                                                size_t avail_len, uint32_t full_len) noexcept {
    if (user_addrlen == 0U) {
        return 0;
    }
    linux_socklen_t caller_len = 0U;
    if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_addrlen, sizeof(caller_len)) < 0) {
        return Kernel::UAPI::ERR_EFAULT;
    }
    if (user_addr != 0U && caller_len > 0U && avail_len > 0U) {
        size_t copy_len = (static_cast<size_t>(caller_len) < avail_len)
                              ? static_cast<size_t>(caller_len)
                              : avail_len;
        if (Kernel::MM::copy_to_user(root_paddr, user_addr, addr_bytes, copy_len) < 0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
    }
    const auto reported_len =
        static_cast<linux_socklen_t>((full_len > 0U) ? full_len : static_cast<uint32_t>(avail_len));
    if (Kernel::MM::copy_to_user(root_paddr, user_addrlen, &reported_len, sizeof(reported_len)) <
        0) {
        return Kernel::UAPI::ERR_EFAULT;
    }
    return 0;
}

} // namespace

bool SyscallRouter::register_domain_handler(const char* name,
                                            SyscallDomainHandler handler) noexcept {
    size_t name_len = 0U;
    if (handler == nullptr || !bounded_str_len(name, kDomainNameMax, name_len)) {
        return false;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    size_t free_idx = kMaxDomainHandlers;
    for (size_t idx = 0U; idx < kMaxDomainHandlers; ++idx) {
        if (g_domain_handlers[idx].in_use &&
            bounded_str_eq(g_domain_handlers[idx].name, name, kDomainNameMax)) {
            g_domain_handlers[idx].handler = handler;
            return true;
        }
        if (!g_domain_handlers[idx].in_use && free_idx == kMaxDomainHandlers) {
            free_idx = idx;
        }
    }
    if (free_idx == kMaxDomainHandlers) {
        return false;
    }

    auto& slot = g_domain_handlers[free_idx];
    slot.in_use = true;
    slot.handler = handler;
    std::memset(slot.name, 0, sizeof(slot.name));
    std::memcpy(slot.name, name, name_len);
    return true;
}

void SyscallRouter::unregister_domain_handler(const char* name) noexcept {
    size_t name_len = 0U;
    if (!bounded_str_len(name, kDomainNameMax, name_len)) {
        return;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    for (auto& slot : g_domain_handlers) {
        if (slot.in_use && bounded_str_eq(slot.name, name, kDomainNameMax)) {
            slot.in_use = false;
            slot.handler = nullptr;
            std::memset(slot.name, 0, sizeof(slot.name));
            return;
        }
    }
}

size_t SyscallRouter::domain_handler_count() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    size_t count = 0U;
    for (const auto& slot : g_domain_handlers) {
        if (slot.in_use) {
            ++count;
        }
    }
    return count;
}

bool SyscallRouter::is_ring0_core_syscall(uint64_t syscall_num) noexcept {
    // Milo-native Ring-0 IPC, SHM, DeviceGrant, and Service lifecycle syscalls (512..536)
    if (syscall_num >= Kernel::UAPI::SYS_MILO_IPC_CREATE &&
        syscall_num <= Kernel::UAPI::SYS_MILO_SVC_ROUTE) {
        return true;
    }

    // Core Linux AArch64 Ring-0 primitives (MM, process, signal, time, event, FD table)
    switch (syscall_num) {
    case 19U:  // eventfd2
    case 20U:  // epoll_create1
    case 21U:  // epoll_ctl
    case 22U:  // epoll_pwait
    case 23U:  // dup
    case 24U:  // dup3
    case 25U:  // fcntl
    case 29U:  // ioctl
    case 56U:  // openat
    case 57U:  // close
    case 59U:  // pipe2
    case 62U:  // lseek
    case 63U:  // read
    case 64U:  // write
    case 66U:  // writev
    case 72U:  // pselect6
    case 73U:  // ppoll
    case 85U:  // timerfd_create
    case 86U:  // timerfd_settime
    case 87U:  // timerfd_gettime
    case 93U:  // exit
    case 94U:  // exit_group
    case 96U:  // set_tid_address
    case 98U:  // futex
    case 99U:  // set_robust_list
    case 101U: // nanosleep
    case 113U: // clock_gettime
    case 124U: // sched_yield
    case 129U: // kill
    case 130U: // tkill
    case 131U: // tgkill
    case 134U: // rt_sigaction
    case 135U: // rt_sigprocmask
    case 139U: // rt_sigreturn
    case 153U: // times
    case 154U: // setpgid
    case 155U: // getpgid
    case 156U: // getsid
    case 157U: // setsid
    case 160U: // uname
    case 165U: // getrusage
    case 166U: // umask
    case 169U: // gettimeofday
    case 172U: // getpid
    case 173U: // getppid
    case 174U: // getuid
    case 175U: // geteuid
    case 176U: // getgid
    case 177U: // getegid
    case 178U: // gettid
    case 179U: // sysinfo
    case 214U: // brk
    case 215U: // munmap
    case 220U: // clone
    case 221U: // execve
    case 222U: // mmap
    case 226U: // mprotect
    case 260U: // wait4
    case 261U: // prlimit64
    case 278U: // getrandom
    case 279U: // memfd_create
        return true;
    default:
        return false;
    }
}

int64_t SyscallRouter::register_syscall_route(uint64_t syscall_num, const char* service_name,
                                              Kernel::UAPI::ServiceKind kind,
                                              uint32_t owner_pid) noexcept {
    size_t svc_len = 0U;
    if (!bounded_str_len(service_name, Kernel::UAPI::SERVICE_NAME_MAX, svc_len)) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if (is_ring0_core_syscall(syscall_num)) {
        return Kernel::UAPI::ERR_EPERM;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    size_t free_idx = kMaxSyscallRoutes;
    for (size_t idx = 0U; idx < kMaxSyscallRoutes; ++idx) {
        if (g_syscall_routes[idx].in_use && g_syscall_routes[idx].syscall_num == syscall_num) {
            if (g_syscall_routes[idx].owner_pid != 0U && owner_pid != 0U &&
                g_syscall_routes[idx].owner_pid != owner_pid) {
                return Kernel::UAPI::ERR_EEXIST;
            }
            auto& existing = g_syscall_routes[idx];
            existing.owner_pid = owner_pid;
            existing.kind = kind;
            std::memset(existing.service_name, 0, sizeof(existing.service_name));
            std::memcpy(existing.service_name, service_name, svc_len);
            return 0;
        }
        if (!g_syscall_routes[idx].in_use && free_idx == kMaxSyscallRoutes) {
            free_idx = idx;
        }
    }
    if (free_idx == kMaxSyscallRoutes) {
        return Kernel::UAPI::ERR_ENOSPC;
    }

    auto& slot = g_syscall_routes[free_idx];
    slot.in_use = true;
    slot.syscall_num = syscall_num;
    slot.owner_pid = owner_pid;
    slot.kind = kind;
    std::memset(slot.service_name, 0, sizeof(slot.service_name));
    std::memcpy(slot.service_name, service_name, svc_len);
    return 0;
}

int64_t SyscallRouter::unregister_syscall_route(uint64_t syscall_num,
                                                uint32_t caller_pid) noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    for (auto& slot : g_syscall_routes) {
        if (slot.in_use && slot.syscall_num == syscall_num) {
            if (slot.owner_pid != 0U && caller_pid != 0U && slot.owner_pid != caller_pid) {
                return Kernel::UAPI::ERR_EPERM;
            }
            slot = SyscallRouteSlot{};
            return 0;
        }
    }
    return Kernel::UAPI::ERR_ENOENT;
}

int64_t SyscallRouter::register_path_route(const char* prefix, const char* service_name,
                                           Kernel::UAPI::ServiceKind kind,
                                           uint32_t owner_pid) noexcept {
    size_t prefix_len = 0U;
    size_t svc_len = 0U;
    if (!is_valid_path_prefix(prefix, prefix_len) ||
        !bounded_str_len(service_name, Kernel::UAPI::SERVICE_NAME_MAX, svc_len)) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    size_t free_idx = kMaxPathRoutes;
    for (size_t idx = 0U; idx < kMaxPathRoutes; ++idx) {
        if (g_path_routes[idx].in_use && bounded_str_eq(g_path_routes[idx].prefix, prefix,
                                                        Kernel::UAPI::SERVICE_ROUTE_PREFIX_MAX)) {
            if (g_path_routes[idx].owner_pid != 0U && owner_pid != 0U &&
                g_path_routes[idx].owner_pid != owner_pid) {
                return Kernel::UAPI::ERR_EEXIST;
            }
            auto& existing = g_path_routes[idx];
            existing.owner_pid = owner_pid;
            existing.kind = kind;
            std::memset(existing.service_name, 0, sizeof(existing.service_name));
            std::memcpy(existing.service_name, service_name, svc_len);
            return 0;
        }
        if (!g_path_routes[idx].in_use && free_idx == kMaxPathRoutes) {
            free_idx = idx;
        }
    }
    if (free_idx == kMaxPathRoutes) {
        return Kernel::UAPI::ERR_ENOSPC;
    }

    auto& slot = g_path_routes[free_idx];
    slot.in_use = true;
    slot.owner_pid = owner_pid;
    slot.prefix_len = static_cast<uint32_t>(prefix_len);
    slot.kind = kind;
    std::memset(slot.prefix, 0, sizeof(slot.prefix));
    std::memcpy(slot.prefix, prefix, prefix_len);
    std::memset(slot.service_name, 0, sizeof(slot.service_name));
    std::memcpy(slot.service_name, service_name, svc_len);
    g_path_route_count.fetch_add(1U, std::memory_order_acq_rel);
    return 0;
}

int64_t SyscallRouter::unregister_path_route(const char* prefix, uint32_t caller_pid) noexcept {
    size_t prefix_len = 0U;
    if (!is_valid_path_prefix(prefix, prefix_len)) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    for (auto& slot : g_path_routes) {
        if (slot.in_use &&
            bounded_str_eq(slot.prefix, prefix, Kernel::UAPI::SERVICE_ROUTE_PREFIX_MAX)) {
            if (slot.owner_pid != 0U && caller_pid != 0U && slot.owner_pid != caller_pid) {
                return Kernel::UAPI::ERR_EPERM;
            }
            slot = PathRouteSlot{};
            g_path_route_count.fetch_sub(1U, std::memory_order_acq_rel);
            return 0;
        }
    }
    return Kernel::UAPI::ERR_ENOENT;
}

bool SyscallRouter::has_path_routes() noexcept {
    return g_path_route_count.load(std::memory_order_acquire) > 0U;
}

bool SyscallRouter::try_route_openat(Kernel::Process::Process& proc, const char* normalized_path,
                                     uint32_t vfs_flags, uint32_t mode, uint32_t fd_flags,
                                     int64_t& out_ret) noexcept {
    if (normalized_path == nullptr || !has_path_routes()) {
        return false;
    }

    char matched_service[Kernel::UAPI::SERVICE_NAME_MAX]{};
    auto matched_kind = Kernel::UAPI::ServiceKind::Filesystem;
    bool matched = false;
    uint32_t best_len = 0U;

    {
        const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
        for (const auto& slot : g_path_routes) {
            if (!slot.in_use) {
                continue;
            }
            if (slot.prefix_len > best_len &&
                path_matches_prefix(normalized_path, slot.prefix, slot.prefix_len)) {
                best_len = slot.prefix_len;
                matched_kind = slot.kind;
                std::memcpy(matched_service, slot.service_name, sizeof(matched_service));
                matched = true;
            }
        }
    }

    if (!matched) {
        return false;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    const int64_t lookup_rc =
        Kernel::IPC::ServiceRegistry::lookup_endpoint(matched_service, ep, matched_kind);
    if (lookup_rc < 0 || ep == nullptr) {
        out_ret = (lookup_rc < 0) ? lookup_rc : Kernel::UAPI::ERR_ENOSYS;
        return true;
    }

    size_t path_len = 0U;
    if (!bounded_str_len(normalized_path, Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA - 1U,
                         path_len)) {
        ep->release();
        out_ret = Kernel::UAPI::ERR_ENAMETOOLONG;
        return true;
    }

    Kernel::UAPI::syscall_proxy_request req{};
    req.syscall_num = 56U; // SYS_OPENAT
    req.args[0] = vfs_flags;
    req.args[1] = mode;
    req.data_len = static_cast<uint32_t>(path_len + 1U);
    req.caller_pid = proc.tgid();
    std::memcpy(req.data, normalized_path, path_len + 1U);

    Kernel::UAPI::syscall_proxy_reply reply{};
    const int64_t call_rc = invoke_proxy_call(*ep, Kernel::UAPI::SYSCALL_PROXY_OP_OPEN, req, reply);
    if (call_rc < 0) {
        ep->release();
        out_ret = call_rc;
        return true;
    }
    if (reply.result < 0) {
        ep->release();
        out_ret = reply.result;
        return true;
    }

    if ((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_CREATE_FD) != 0U) {
        const bool is_sock = (reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_IS_SOCKET) != 0U;
        uint32_t eff_open_flags = vfs_flags;
        if ((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_NONBLOCK) != 0U) {
            eff_open_flags |= Kernel::Core::kHandleNonBlock;
        }
        uint32_t eff_fd_flags = fd_flags;
        if ((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_CLOEXEC) != 0U) {
            eff_fd_flags |= Kernel::Process::FD_FLAG_CLOEXEC;
        }
        out_ret =
            create_proxy_fd(proc, ep, reply.remote_handle, eff_open_flags, eff_fd_flags, is_sock);
    } else {
        out_ret = reply.result;
    }
    ep->release();
    return true;
}

int64_t SyscallRouter::create_proxy_fd(Kernel::Process::Process& proc, Kernel::IPC::Endpoint* ep,
                                       uint64_t remote_handle, uint32_t open_flags,
                                       uint32_t fd_flags, bool is_socket) noexcept {
    if (ep == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const int slot = proc.fds().allocate(proc.rlim_nofile().rlim_cur, 0U);
    if (slot < 0) {
        return slot;
    }

    auto* const handle =
        new (std::nothrow) ServerProxyHandle(ep, remote_handle, open_flags, is_socket);
    if (handle == nullptr) {
        return Kernel::UAPI::ERR_ENOMEM;
    }

    if (!proc.fds().install(static_cast<size_t>(slot), handle, fd_flags)) {
        handle->release();
        return Kernel::UAPI::ERR_ENOMEM;
    }
    return slot;
}

bool SyscallRouter::is_proxy_handle(const Kernel::Core::KernelHandle* handle) noexcept {
    return handle != nullptr && handle->handle_kind() == Kernel::Core::HandleKind::ServerProxy;
}

bool SyscallRouter::is_proxy_socket(const Kernel::Core::KernelHandle* handle) noexcept {
    if (!is_proxy_handle(handle)) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    return static_cast<const ServerProxyHandle*>(handle)->is_socket();
}

size_t SyscallRouter::active_proxy_handle_count() noexcept {
    return g_proxy_handle_count.load(std::memory_order_acquire);
}

int64_t SyscallRouter::route_socket_create(Kernel::Process::Process& proc, int32_t domain,
                                           int32_t raw_type, int32_t protocol) noexcept {
    if (domain != Kernel::UAPI::AF_INET && domain != Kernel::UAPI::AF_INET6) {
        return Kernel::UAPI::ERR_EAFNOSUPPORT;
    }

    const auto net_state =
        Kernel::IPC::ServiceRegistry::query_state(Kernel::UAPI::SVC_NAME_NET_TCPIP);
    if (net_state == Kernel::UAPI::ServiceState::Absent) {
        return Kernel::UAPI::ERR_EAFNOSUPPORT;
    }
    if (net_state == Kernel::UAPI::ServiceState::Starting ||
        net_state == Kernel::UAPI::ServiceState::Stopped) {
        return Kernel::UAPI::ERR_ENETDOWN;
    }

    const uint32_t raw_u = static_cast<uint32_t>(raw_type);
    const uint32_t type_mask = static_cast<uint32_t>(Kernel::UAPI::SOCK_TYPE_MASK);
    const uint32_t extra_flags = raw_u & ~type_mask;
    if ((extra_flags & ~kAllowedSocketCreateFlags) != 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    const auto base_type = static_cast<int32_t>(raw_u & type_mask);
    if (base_type != Kernel::UAPI::SOCK_STREAM && base_type != Kernel::UAPI::SOCK_DGRAM) {
        return Kernel::UAPI::ERR_EPROTONOSUPPORT;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    const int64_t lookup_rc = Kernel::IPC::ServiceRegistry::lookup_endpoint(
        Kernel::UAPI::SVC_NAME_NET_TCPIP, ep, Kernel::UAPI::ServiceKind::NetStack);
    if (lookup_rc < 0 || ep == nullptr) {
        return (lookup_rc < 0) ? lookup_rc : Kernel::UAPI::ERR_ENETDOWN;
    }

    Kernel::UAPI::syscall_proxy_request req{};
    req.syscall_num = kSysSocket;
    req.args[0] = static_cast<uint64_t>(static_cast<uint32_t>(domain));
    req.args[1] = static_cast<uint64_t>(static_cast<uint32_t>(base_type));
    req.args[2] = static_cast<uint64_t>(static_cast<uint32_t>(protocol));
    req.flags =
        ((extra_flags & kSockNonblock) != 0U) ? Kernel::UAPI::SYSCALL_PROXY_REQ_NONBLOCK : 0U;
    req.caller_pid = proc.tgid();

    Kernel::UAPI::syscall_proxy_reply reply{};
    const int64_t call_rc =
        invoke_proxy_call(*ep, Kernel::UAPI::SYSCALL_PROXY_OP_SOCK_OP, req, reply);
    if (call_rc < 0) {
        ep->release();
        return (call_rc == Kernel::UAPI::ERR_EPIPE) ? Kernel::UAPI::ERR_ENETDOWN : call_rc;
    }
    if (reply.result < 0) {
        ep->release();
        return reply.result;
    }
    if ((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_CREATE_FD) == 0U) {
        ep->release();
        return Kernel::UAPI::ERR_EIO;
    }

    const uint32_t open_flags =
        Kernel::Core::kHandleReadWrite |
        (((extra_flags & kSockNonblock) != 0U) ? Kernel::Core::kHandleNonBlock : 0U);
    const uint32_t fd_flags =
        ((extra_flags & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

    const int64_t fd = create_proxy_fd(proc, ep, reply.remote_handle, open_flags, fd_flags, true);
    ep->release();
    return fd;
}

int64_t SyscallRouter::route_socket_fd_op(Kernel::Process::Process& proc, uint64_t raw_fd,
                                          uint64_t syscall_num, const uint64_t args[6]) noexcept {
    const auto* const desc = proc.fds().at(static_cast<size_t>(raw_fd));
    if (desc == nullptr || !desc->is_open() || desc->handle() == nullptr) {
        return Kernel::UAPI::ERR_EBADF;
    }
    Kernel::Core::KernelHandle* const raw_handle = desc->handle();
    if (!is_proxy_socket(raw_handle)) {
        return Kernel::UAPI::ERR_ENOTSOCK;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    auto* const handle = static_cast<ServerProxyHandle*>(raw_handle);
    if (handle->endpoint() == nullptr) {
        return Kernel::UAPI::ERR_EPIPE;
    }

    const uintptr_t root_paddr = proc.address_space().root_paddr();
    Kernel::UAPI::syscall_proxy_request req{};
    req.syscall_num = syscall_num;
    req.remote_handle = handle->remote_handle();
    req.caller_pid = proc.tgid();
    req.flags = ((raw_handle->open_flags() & Kernel::Core::kHandleNonBlock) != 0U)
                    ? Kernel::UAPI::SYSCALL_PROXY_REQ_NONBLOCK
                    : 0U;

    switch (syscall_num) {
    case kSysBind:
    case kSysConnect: {
        const auto user_addr = static_cast<uintptr_t>(args[1]);
        const uint64_t raw_addrlen = args[2];
        if (user_addr == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (raw_addrlen == 0U || raw_addrlen > Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        if (Kernel::MM::copy_from_user(root_paddr, req.data, user_addr,
                                       static_cast<size_t>(raw_addrlen)) < 0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        req.args[0] = raw_addrlen;
        req.data_len = static_cast<uint32_t>(raw_addrlen);
        break;
    }

    case kSysListen:
    case kSysShutdown:
        req.args[0] = args[1];
        break;

    case kSysAccept:
    case kSysAccept4: {
        const uint32_t accept_flags =
            (syscall_num == kSysAccept4) ? static_cast<uint32_t>(args[3]) : 0U;
        if ((accept_flags & ~kAllowedSocketCreateFlags) != 0U) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        req.args[0] = accept_flags;
        break;
    }

    case kSysGetsockname:
    case kSysGetpeername: {
        const auto user_addrlen = static_cast<uintptr_t>(args[2]);
        if (user_addrlen == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        linux_socklen_t caller_len = 0U;
        if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_addrlen, sizeof(caller_len)) <
            0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        req.args[0] = caller_len;
        break;
    }

    case kSysSendto: {
        const auto user_buf = static_cast<uintptr_t>(args[1]);
        const uint64_t raw_len = args[2];
        const auto msg_flags = static_cast<uint32_t>(args[3]);
        const auto user_dest = static_cast<uintptr_t>(args[4]);
        const uint64_t raw_addrlen = args[5];

        if (raw_len > 0U && user_buf == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (raw_addrlen > 0U && user_dest == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (raw_addrlen > Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA) {
            return Kernel::UAPI::ERR_EINVAL;
        }

        const size_t max_msg_space =
            Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA - static_cast<size_t>(raw_addrlen);
        const size_t send_len =
            (raw_len > max_msg_space) ? max_msg_space : static_cast<size_t>(raw_len);
        if (send_len > 0U &&
            Kernel::MM::copy_from_user(root_paddr, req.data, user_buf, send_len) < 0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (raw_addrlen > 0U &&
            Kernel::MM::copy_from_user(root_paddr, req.data + send_len, user_dest,
                                       static_cast<size_t>(raw_addrlen)) < 0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        req.args[0] = send_len;
        req.args[1] = msg_flags;
        req.args[2] = raw_addrlen;
        req.data_len = static_cast<uint32_t>(send_len + static_cast<size_t>(raw_addrlen));
        break;
    }

    case kSysRecvfrom: {
        const auto user_buf = static_cast<uintptr_t>(args[1]);
        const uint64_t raw_len = args[2];
        const auto msg_flags = static_cast<uint32_t>(args[3]);
        if (raw_len > 0U && user_buf == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        const size_t req_len = (raw_len > Kernel::UAPI::SYSCALL_PROXY_MAX_REPLY_DATA)
                                   ? Kernel::UAPI::SYSCALL_PROXY_MAX_REPLY_DATA
                                   : static_cast<size_t>(raw_len);
        req.args[0] = req_len;
        req.args[1] = msg_flags;
        break;
    }

    case kSysSetsockopt: {
        const auto user_optval = static_cast<uintptr_t>(args[3]);
        const uint64_t raw_optlen = args[4];
        if (raw_optlen > 0U && user_optval == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (raw_optlen > Kernel::UAPI::SYSCALL_PROXY_MAX_REQ_DATA) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        if (raw_optlen > 0U && Kernel::MM::copy_from_user(root_paddr, req.data, user_optval,
                                                          static_cast<size_t>(raw_optlen)) < 0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        req.args[0] = args[1]; // level
        req.args[1] = args[2]; // optname
        req.args[2] = raw_optlen;
        req.data_len = static_cast<uint32_t>(raw_optlen);
        break;
    }

    case kSysGetsockopt: {
        const auto user_optlen = static_cast<uintptr_t>(args[4]);
        if (user_optlen == 0U) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        linux_socklen_t caller_len = 0U;
        if (Kernel::MM::copy_from_user(root_paddr, &caller_len, user_optlen, sizeof(caller_len)) <
            0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        req.args[0] = args[1]; // level
        req.args[1] = args[2]; // optname
        req.args[2] = caller_len;
        break;
    }

    default:
        return Kernel::UAPI::ERR_ENOSYS;
    }

    Kernel::UAPI::syscall_proxy_reply reply{};
    const int64_t call_rc =
        invoke_proxy_call(*handle->endpoint(), Kernel::UAPI::SYSCALL_PROXY_OP_SOCK_OP, req, reply);
    if (call_rc < 0) {
        return call_rc;
    }
    if (reply.result < 0) {
        return reply.result;
    }

    switch (syscall_num) {
    case kSysAccept:
    case kSysAccept4: {
        if ((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_CREATE_FD) == 0U) {
            return Kernel::UAPI::ERR_EIO;
        }
        const uint32_t accept_flags =
            (syscall_num == kSysAccept4) ? static_cast<uint32_t>(args[3]) : 0U;
        const uint32_t open_flags =
            Kernel::Core::kHandleReadWrite |
            (((accept_flags & kSockNonblock) != 0U) ? Kernel::Core::kHandleNonBlock : 0U);
        const uint32_t fd_flags =
            ((accept_flags & kSockCloexec) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;

        const int64_t new_fd = create_proxy_fd(proc, handle->endpoint(), reply.remote_handle,
                                               open_flags, fd_flags, true);
        if (new_fd < 0) {
            return new_fd;
        }
        if (args[2] != 0U) {
            const int64_t cpy_rc = copy_out_sockaddr_and_len(
                root_paddr, static_cast<uintptr_t>(args[1]), static_cast<uintptr_t>(args[2]),
                reply.data, reply.data_len, reply.aux);
            if (cpy_rc < 0) {
                return cpy_rc;
            }
        }
        return new_fd;
    }

    case kSysGetsockname:
    case kSysGetpeername:
        return copy_out_sockaddr_and_len(root_paddr, static_cast<uintptr_t>(args[1]),
                                         static_cast<uintptr_t>(args[2]), reply.data,
                                         reply.data_len, reply.aux);

    case kSysRecvfrom: {
        const size_t max_user_len = static_cast<size_t>(args[2]);
        size_t msg_len = static_cast<size_t>(reply.result);
        if (msg_len > reply.data_len) {
            msg_len = reply.data_len;
        }
        if (msg_len > max_user_len) {
            msg_len = max_user_len;
        }
        if (msg_len > 0U && Kernel::MM::copy_to_user(root_paddr, static_cast<uintptr_t>(args[1]),
                                                     reply.data, msg_len) < 0) {
            return Kernel::UAPI::ERR_EFAULT;
        }
        if (args[5] != 0U && reply.aux > 0U && msg_len <= reply.data_len) {
            const size_t avail_addr = reply.data_len - msg_len;
            const int64_t cpy_rc = copy_out_sockaddr_and_len(
                root_paddr, static_cast<uintptr_t>(args[4]), static_cast<uintptr_t>(args[5]),
                reply.data + msg_len, avail_addr, reply.aux);
            if (cpy_rc < 0) {
                return cpy_rc;
            }
        }
        return static_cast<int64_t>(msg_len);
    }

    case kSysGetsockopt:
        return copy_out_sockaddr_and_len(root_paddr, static_cast<uintptr_t>(args[3]),
                                         static_cast<uintptr_t>(args[4]), reply.data,
                                         reply.data_len, reply.aux);

    default:
        return reply.result;
    }
}

bool SyscallRouter::dispatch_extended(uint64_t syscall_num, const uint64_t args[6],
                                      int64_t& out_ret) noexcept {
    // 1) Try pluggable in-tree domain handlers (e.g., AF_UNIX when compiled in)
    SyscallDomainHandler handlers[kMaxDomainHandlers]{};
    size_t handler_count = 0U;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
        for (const auto& slot : g_domain_handlers) {
            if (slot.in_use && slot.handler != nullptr) {
                handlers[handler_count] = slot.handler;
                ++handler_count;
            }
        }
    }
    for (size_t idx = 0U; idx < handler_count; ++idx) {
        if (handlers[idx](syscall_num, args, out_ret)) {
            return true;
        }
    }

    // 2) Built-in server-backed socket routing fallback (handles AF_INET/AF_INET6 and proxy
    // sockets cleanly even in kernel-minimal builds where ENABLE_AF_UNIX=0)
    if (is_socket_syscall_num(syscall_num)) {
        auto* const proc = Kernel::Process::Process::current();
        if (proc == nullptr) {
            out_ret = Kernel::UAPI::ERR_EINVAL;
            return true;
        }
        if (syscall_num == kSysSocket) {
            out_ret =
                route_socket_create(*proc, static_cast<int32_t>(static_cast<uint32_t>(args[0])),
                                    static_cast<int32_t>(static_cast<uint32_t>(args[1])),
                                    static_cast<int32_t>(static_cast<uint32_t>(args[2])));
            return true;
        }
        if (syscall_num == kSysSocketpair) {
            const auto domain = static_cast<int32_t>(static_cast<uint32_t>(args[0]));
            if (domain == Kernel::UAPI::AF_INET || domain == Kernel::UAPI::AF_INET6) {
                const auto st =
                    Kernel::IPC::ServiceRegistry::query_state(Kernel::UAPI::SVC_NAME_NET_TCPIP);
                out_ret = (st == Kernel::UAPI::ServiceState::Starting ||
                           st == Kernel::UAPI::ServiceState::Stopped)
                              ? Kernel::UAPI::ERR_ENETDOWN
                              : Kernel::UAPI::ERR_EAFNOSUPPORT;
            } else {
                out_ret = Kernel::UAPI::ERR_EAFNOSUPPORT;
            }
            return true;
        }
        out_ret = route_socket_fd_op(*proc, args[0], syscall_num, args);
        return true;
    }

    // 3) Registered userspace server syscall-number routes
    char svc_name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    auto svc_kind = Kernel::UAPI::ServiceKind::Generic;
    bool found_route = false;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
        for (const auto& slot : g_syscall_routes) {
            if (slot.in_use && slot.syscall_num == syscall_num) {
                std::memcpy(svc_name, slot.service_name, sizeof(svc_name));
                svc_kind = slot.kind;
                found_route = true;
                break;
            }
        }
    }
    if (!found_route) {
        return false;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    const int64_t lookup_rc = Kernel::IPC::ServiceRegistry::lookup_endpoint(svc_name, ep, svc_kind);
    if (lookup_rc < 0 || ep == nullptr) {
        out_ret = (lookup_rc < 0) ? lookup_rc : Kernel::UAPI::ERR_ENOSYS;
        return true;
    }

    Kernel::UAPI::syscall_proxy_request req{};
    req.syscall_num = syscall_num;
    for (size_t idx = 0U; idx < 6U; ++idx) {
        req.args[idx] = args[idx];
    }
    req.caller_pid = current_caller_pid();

    Kernel::UAPI::syscall_proxy_reply reply{};
    const int64_t call_rc =
        invoke_proxy_call(*ep, Kernel::UAPI::SYSCALL_PROXY_OP_DISPATCH, req, reply);
    if (call_rc < 0) {
        ep->release();
        out_ret = call_rc;
        return true;
    }

    if (reply.result >= 0 && (reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_CREATE_FD) != 0U) {
        auto* const proc = Kernel::Process::Process::current();
        if (proc == nullptr) {
            ep->release();
            out_ret = Kernel::UAPI::ERR_EINVAL;
            return true;
        }
        const bool is_sock = (reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_IS_SOCKET) != 0U;
        const uint32_t open_flags =
            Kernel::Core::kHandleReadWrite |
            (((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_NONBLOCK) != 0U)
                 ? Kernel::Core::kHandleNonBlock
                 : 0U);
        const uint32_t fd_flags = ((reply.flags & Kernel::UAPI::SYSCALL_PROXY_REPLY_CLOEXEC) != 0U)
                                      ? Kernel::Process::FD_FLAG_CLOEXEC
                                      : 0U;
        out_ret = create_proxy_fd(*proc, ep, reply.remote_handle, open_flags, fd_flags, is_sock);
    } else {
        out_ret = reply.result;
    }
    ep->release();
    return true;
}

size_t SyscallRouter::syscall_route_count() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    size_t count = 0U;
    for (const auto& slot : g_syscall_routes) {
        if (slot.in_use) {
            ++count;
        }
    }
    return count;
}

size_t SyscallRouter::path_route_count() noexcept {
    return g_path_route_count.load(std::memory_order_acquire);
}

void SyscallRouter::on_process_exit(uint32_t tgid) noexcept {
    if (tgid == 0U) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    for (auto& slot : g_syscall_routes) {
        if (!slot.in_use || slot.owner_pid != tgid) {
            continue;
        }
        const auto st = Kernel::IPC::ServiceRegistry::query_state(slot.service_name);
        if (st == Kernel::UAPI::ServiceState::Stopped) {
            // Keep route pointing at the stopped optional service so callers receive its fallback
            // errno; release owner_pid so a restarted server instance can reclaim it.
            slot.owner_pid = 0U;
        } else {
            slot = SyscallRouteSlot{};
        }
    }
    for (auto& slot : g_path_routes) {
        if (!slot.in_use || slot.owner_pid != tgid) {
            continue;
        }
        const auto st = Kernel::IPC::ServiceRegistry::query_state(slot.service_name);
        if (st == Kernel::UAPI::ServiceState::Stopped) {
            slot.owner_pid = 0U;
        } else {
            slot = PathRouteSlot{};
            g_path_route_count.fetch_sub(1U, std::memory_order_acq_rel);
        }
    }
}

void SyscallRouter::reset() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_syscall_router_lock);
    for (auto& slot : g_syscall_routes) {
        slot = SyscallRouteSlot{};
    }
    for (auto& slot : g_path_routes) {
        slot = PathRouteSlot{};
    }
    g_path_route_count.store(0U, std::memory_order_release);
}

} // namespace Kernel::Syscalls
