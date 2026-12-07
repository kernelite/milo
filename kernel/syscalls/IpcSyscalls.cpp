// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/Endpoint.hpp"
#include "mm/AddressSpace.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/ipc.hpp"

namespace Kernel::Syscalls {

namespace {

[[nodiscard]] int64_t lookup_endpoint(Kernel::Process::Process& proc, int32_t fd,
                                      Kernel::IPC::Endpoint*& out_ep,
                                      bool* out_nonblock = nullptr) noexcept {
    out_ep = nullptr;
    if (out_nonblock != nullptr) {
        *out_nonblock = false;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    Kernel::Core::KernelHandle* const handle = proc.fds().get_handle(static_cast<uint64_t>(fd));
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const ep = Kernel::IPC::Endpoint::from_handle(handle);
    if (ep == nullptr) {
        return ERR_EINVAL;
    }
    if (out_nonblock != nullptr) {
        *out_nonblock = (handle->open_flags() & Kernel::Core::kHandleNonBlock) != 0U;
    }
    ep->retain();
    out_ep = ep;
    return 0;
}

class ScopedEndpointRef final {
  public:
    explicit ScopedEndpointRef(Kernel::IPC::Endpoint* ep) noexcept : m_ep(ep) {}
    ~ScopedEndpointRef() noexcept {
        if (m_ep != nullptr) {
            m_ep->release();
        }
    }

    ScopedEndpointRef(const ScopedEndpointRef&) = delete;
    ScopedEndpointRef& operator=(const ScopedEndpointRef&) = delete;
    ScopedEndpointRef(ScopedEndpointRef&&) = delete;
    ScopedEndpointRef& operator=(ScopedEndpointRef&&) = delete;

  private:
    Kernel::IPC::Endpoint* m_ep{nullptr};
};

} // namespace

int64_t sys_milo_ipc_create(uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags =
        Kernel::UAPI::IPC_FLAG_NONBLOCK | Kernel::UAPI::IPC_FLAG_CLOEXEC;
    if ((flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags =
        ((flags & Kernel::UAPI::IPC_FLAG_NONBLOCK) != 0U) ? Kernel::Core::kHandleNonBlock : 0U;

    Kernel::Core::KernelHandle* ep_handle = nullptr;
    const int32_t rc = Kernel::IPC::Endpoint::create_handle(open_flags, proc->tgid(), &ep_handle);
    if (rc != 0 || ep_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::IPC_FLAG_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), ep_handle, fd_flags)) {
        ep_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_milo_ipc_send(int32_t fd, uintptr_t user_msg, uint64_t timeout_ns) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_msg == 0U) {
        return ERR_EFAULT;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    bool nonblock = false;
    const int64_t lrc = lookup_endpoint(*proc, fd, ep, &nonblock);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedEndpointRef ref_guard(ep);

    Kernel::UAPI::ipc_message msg{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &msg, user_msg, sizeof(msg)) < 0) {
        return ERR_EFAULT;
    }

    const uint64_t eff_timeout = nonblock ? Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE : timeout_ns;
    return ep->send(msg, eff_timeout);
}

int64_t sys_milo_ipc_recv(int32_t fd, uintptr_t user_msg_out, uint64_t timeout_ns) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_msg_out == 0U) {
        return ERR_EFAULT;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    bool nonblock = false;
    const int64_t lrc = lookup_endpoint(*proc, fd, ep, &nonblock);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedEndpointRef ref_guard(ep);

    if (!validate_user_write_range(proc->address_space().root_paddr(), user_msg_out,
                                   sizeof(Kernel::UAPI::ipc_message))) {
        return ERR_EFAULT;
    }

    Kernel::UAPI::ipc_message msg{};
    const uint64_t eff_timeout = nonblock ? Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE : timeout_ns;
    const int64_t rc = ep->recv(msg, eff_timeout);
    if (rc < 0) {
        return rc;
    }

    if (Kernel::MM::copy_to_user(proc->address_space(), user_msg_out, &msg, sizeof(msg)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_milo_ipc_call(int32_t fd, uintptr_t user_req, uintptr_t user_resp_out,
                          uint64_t timeout_ns) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_req == 0U || user_resp_out == 0U) {
        return ERR_EFAULT;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    bool nonblock = false;
    const int64_t lrc = lookup_endpoint(*proc, fd, ep, &nonblock);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedEndpointRef ref_guard(ep);

    if (!validate_user_write_range(proc->address_space().root_paddr(), user_resp_out,
                                   sizeof(Kernel::UAPI::ipc_message))) {
        return ERR_EFAULT;
    }

    Kernel::UAPI::ipc_message req{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &req, user_req, sizeof(req)) < 0) {
        return ERR_EFAULT;
    }

    Kernel::UAPI::ipc_message resp{};
    const uint64_t eff_timeout = nonblock ? Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE : timeout_ns;
    const int64_t rc = ep->call(req, resp, eff_timeout);
    if (rc < 0) {
        return rc;
    }

    if (Kernel::MM::copy_to_user(proc->address_space(), user_resp_out, &resp, sizeof(resp)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_milo_ipc_reply(int32_t fd, uintptr_t user_reply) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_reply == 0U) {
        return ERR_EFAULT;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    const int64_t lrc = lookup_endpoint(*proc, fd, ep);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedEndpointRef ref_guard(ep);

    Kernel::UAPI::ipc_message resp{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &resp, user_reply, sizeof(resp)) < 0) {
        return ERR_EFAULT;
    }

    return ep->reply(resp);
}

int64_t sys_milo_ipc_close(int32_t fd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::IPC::Endpoint* ep = nullptr;
    const int64_t lrc = lookup_endpoint(*proc, fd, ep);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedEndpointRef ref_guard(ep);

    if (ep->owner_pid() != 0U && ep->owner_pid() != proc->tgid()) {
        return ERR_EPERM;
    }

    ep->close();
    return 0;
}

} // namespace Kernel::Syscalls
