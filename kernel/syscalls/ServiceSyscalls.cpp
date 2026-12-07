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

    Kernel::FS::File* const ep_file = proc->fds().get_file(static_cast<uint64_t>(desc.endpoint_fd));
    if (ep_file == nullptr) {
        return ERR_EBADF;
    }
    auto* const ep = Kernel::IPC::Endpoint::from_file(ep_file);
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
        ((flags & Kernel::UAPI::SERVICE_FLAG_NONBLOCK) != 0U) ? Kernel::FS::kOpenNonBlock : 0U;

    Kernel::FS::File* ep_file = nullptr;
    const int64_t l_rc = Kernel::IPC::ServiceRegistry::lookup_file(name, open_flags, &ep_file);
    if (l_rc < 0 || ep_file == nullptr) {
        return (l_rc < 0) ? l_rc : ERR_ENOSYS;
    }

    const uint32_t fd_flags = ((flags & Kernel::UAPI::SERVICE_FLAG_CLOEXEC) != 0U)
                                  ? Kernel::Process::FD_FLAG_CLOEXEC
                                  : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), ep_file, fd_flags)) {
        (void)Kernel::FS::vfs_close(ep_file);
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

} // namespace Kernel::Syscalls
