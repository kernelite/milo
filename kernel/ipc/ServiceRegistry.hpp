// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "boot/fdt.hpp"
#include "core/KernelHandle.hpp"
#include "ipc/Endpoint.hpp"
#include "uapi/service.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::IPC {

class ServiceRegistry final {
  public:
    ServiceRegistry() = delete;

    [[nodiscard]] static int64_t default_fallback_errno(Kernel::UAPI::ServiceKind kind,
                                                        Kernel::UAPI::ServiceState state) noexcept;

    [[nodiscard]] static int64_t register_service(const Kernel::UAPI::service_desc& desc,
                                                  uint32_t owner_pid, Endpoint* endpoint) noexcept;
    [[nodiscard]] static int64_t unregister_service(const char* name, uint32_t caller_pid) noexcept;

    [[nodiscard]] static int64_t lookup_endpoint(
        const char* name, Endpoint*& out_endpoint,
        Kernel::UAPI::ServiceKind default_kind = Kernel::UAPI::ServiceKind::Generic) noexcept;
    [[nodiscard]] static int64_t lookup_handle(
        const char* name, uint32_t open_flags, Kernel::Core::KernelHandle** out_handle,
        Kernel::UAPI::ServiceKind default_kind = Kernel::UAPI::ServiceKind::Generic) noexcept;

    [[nodiscard]] static int64_t mark_starting(const char* name, Kernel::UAPI::ServiceKind kind,
                                               uint32_t flags, int32_t fallback_errno,
                                               uint32_t owner_pid) noexcept;
    [[nodiscard]] static int64_t spawn_server(const char* elf_path, const char* service_name,
                                              Kernel::UAPI::ServiceKind kind, uint32_t flags,
                                              uint32_t parent_pid, uint32_t& out_pid) noexcept;

    [[nodiscard]] static int64_t stat_service(const char* name,
                                              Kernel::UAPI::service_info& out_info) noexcept;
    [[nodiscard]] static Kernel::UAPI::ServiceState query_state(const char* name) noexcept;
    [[nodiscard]] static size_t active_service_count() noexcept;

    using ElfReaderFn = int64_t (*)(const char* path, size_t max_bytes, uint8_t*& out_buf,
                                    size_t& out_len) noexcept;
    static void set_elf_reader(ElfReaderFn reader) noexcept;
    static void set_initrd(const Kernel::Boot::InitrdLocation* initrd) noexcept;
    [[nodiscard]] static const Kernel::Boot::InitrdLocation* get_initrd() noexcept;

    static void on_process_exit(uint32_t tgid) noexcept;
    static void reset() noexcept;
};

} // namespace Kernel::IPC
