// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/Endpoint.hpp"
#include "ipc/ServiceRegistry.hpp"
#include "mm/AddressSpace.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/service.hpp"

namespace Kernel::Syscalls {

int64_t sys_milo_svc_register(uintptr_t user_desc) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_desc == 0U) {
        return ERR_EFAULT;
    }

    Kernel::UAPI::service_desc desc{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &desc, user_desc, sizeof(desc)) < 0) {
        return ERR_EFAULT;
    }
    if (desc.endpoint_fd < 0) {
        return ERR_EBADF;
    }

    Kernel::Core::KernelHandle* const ep_handle =
        proc->fds().get_handle(static_cast<uint64_t>(desc.endpoint_fd));
    if (ep_handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const ep = Kernel::IPC::Endpoint::from_handle(ep_handle);
    if (ep == nullptr) {
        return ERR_EINVAL;
    }

    return Kernel::IPC::ServiceRegistry::register_service(desc, proc->tgid(), ep);
}

int64_t sys_milo_svc_unregister(uintptr_t user_name) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    size_t name_len = 0U;
    const int64_t c_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name, name,
                                           sizeof(name), name_len);
    if (c_rc < 0) {
        return (c_rc == ERR_E2BIG) ? ERR_ENAMETOOLONG : c_rc;
    }

    return Kernel::IPC::ServiceRegistry::unregister_service(name, proc->tgid());
}

int64_t sys_milo_svc_lookup(uintptr_t user_name, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedLookupFlags =
        Kernel::UAPI::SERVICE_FLAG_CLOEXEC | Kernel::UAPI::SERVICE_FLAG_NONBLOCK;
    if ((flags & ~kAllowedLookupFlags) != 0U) {
        return ERR_EINVAL;
    }

    char name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    size_t name_len = 0U;
    const int64_t c_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name, name,
                                           sizeof(name), name_len);
    if (c_rc < 0) {
        return (c_rc == ERR_E2BIG) ? ERR_ENAMETOOLONG : c_rc;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags =
        ((flags & Kernel::UAPI::SERVICE_FLAG_NONBLOCK) != 0U) ? Kernel::Core::kHandleNonBlock : 0U;

    Kernel::Core::KernelHandle* ep_handle = nullptr;
    const int64_t l_rc = Kernel::IPC::ServiceRegistry::lookup_handle(name, open_flags, &ep_handle);
    if (l_rc < 0 || ep_handle == nullptr) {
        return (l_rc < 0) ? l_rc : ERR_ENOSYS;
    }

    const uint32_t fd_flags = ((flags & Kernel::UAPI::SERVICE_FLAG_CLOEXEC) != 0U)
                                  ? Kernel::Process::FD_FLAG_CLOEXEC
                                  : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), ep_handle, fd_flags)) {
        ep_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_milo_svc_stat(uintptr_t user_name, uintptr_t user_info) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_info == 0U) {
        return ERR_EFAULT;
    }

    char name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    size_t name_len = 0U;
    const int64_t c_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name, name,
                                           sizeof(name), name_len);
    if (c_rc < 0) {
        return (c_rc == ERR_E2BIG) ? ERR_ENAMETOOLONG : c_rc;
    }

    Kernel::UAPI::service_info info{};
    const int64_t s_rc = Kernel::IPC::ServiceRegistry::stat_service(name, info);
    if (s_rc < 0) {
        return s_rc;
    }

    if (Kernel::MM::copy_to_user(proc->address_space(), user_info, &info, sizeof(info)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_milo_svc_spawn(uintptr_t user_path, uintptr_t user_name, uint32_t kind,
                           uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    char path[EXEC_MAX_PATH_LEN]{};
    size_t path_len = 0U;
    const int64_t p_rc = copy_user_cstring(proc->address_space().root_paddr(), user_path, path,
                                           sizeof(path), path_len);
    if (p_rc < 0) {
        return (p_rc == ERR_E2BIG) ? ERR_ENAMETOOLONG : p_rc;
    }

    char name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    size_t name_len = 0U;
    const int64_t n_rc = copy_user_cstring(proc->address_space().root_paddr(), user_name, name,
                                           sizeof(name), name_len);
    if (n_rc < 0) {
        return (n_rc == ERR_E2BIG) ? ERR_ENAMETOOLONG : n_rc;
    }

    uint32_t child_pid = 0U;
    return Kernel::IPC::ServiceRegistry::spawn_server(
        path, name, static_cast<Kernel::UAPI::ServiceKind>(kind), flags, proc->tgid(), child_pid);
}

int64_t sys_milo_svc_route(uintptr_t user_route_desc) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_route_desc == 0U) {
        return ERR_EFAULT;
    }

    Kernel::UAPI::service_route_desc desc{};
    if (Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &desc, user_route_desc,
                                   sizeof(desc)) < 0) {
        return ERR_EFAULT;
    }
    desc.service_name[Kernel::UAPI::SERVICE_NAME_MAX - 1U] = '\0';
    desc.path_prefix[Kernel::UAPI::SERVICE_ROUTE_PREFIX_MAX - 1U] = '\0';

    constexpr uint32_t kAllowedFlags = Kernel::UAPI::SERVICE_ROUTE_FLAG_UNREGISTER;
    if ((desc.flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    const bool unregister = (desc.flags & Kernel::UAPI::SERVICE_ROUTE_FLAG_UNREGISTER) != 0U;
    if (desc.route_type == static_cast<uint32_t>(Kernel::UAPI::ServiceRouteType::SyscallNumber)) {
        if (unregister) {
            return SyscallRouter::unregister_syscall_route(desc.syscall_num, proc->tgid());
        }
        Kernel::UAPI::service_info info{};
        const int64_t st_rc = Kernel::IPC::ServiceRegistry::stat_service(desc.service_name, info);
        if (st_rc < 0) {
            return st_rc;
        }
        if (info.owner_pid != proc->tgid()) {
            return ERR_EPERM;
        }
        return SyscallRouter::register_syscall_route(
            desc.syscall_num, desc.service_name, static_cast<Kernel::UAPI::ServiceKind>(info.kind),
            proc->tgid());
    }

    if (desc.route_type == static_cast<uint32_t>(Kernel::UAPI::ServiceRouteType::PathPrefix)) {
        if (unregister) {
            return SyscallRouter::unregister_path_route(desc.path_prefix, proc->tgid());
        }
        Kernel::UAPI::service_info info{};
        const int64_t st_rc = Kernel::IPC::ServiceRegistry::stat_service(desc.service_name, info);
        if (st_rc < 0) {
            return st_rc;
        }
        if (info.owner_pid != proc->tgid()) {
            return ERR_EPERM;
        }
        return SyscallRouter::register_path_route(desc.path_prefix, desc.service_name,
                                                  static_cast<Kernel::UAPI::ServiceKind>(info.kind),
                                                  proc->tgid());
    }

    return ERR_EINVAL;
}

} // namespace Kernel::Syscalls
