// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "boot/fdt.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Core {

enum class BootStage : uint8_t {
    EarlyVfs = 0U,
    PlatformDevices = 1U,
    LateMounts = 2U,
    InteractiveShell = 3U,
};

struct BootContext {
    uintptr_t dtb_paddr{0U};
    const Kernel::Boot::InitrdLocation* initrd{nullptr};
};

using BootHookFn = void (*)(const BootContext& ctx) noexcept;

inline constexpr size_t kMaxBootHooks = 16U;

class SubsystemRegistry final {
  public:
    SubsystemRegistry() = delete;

    static bool register_boot_hook(BootStage stage, const char* name, BootHookFn fn) noexcept;
    static void run_stage(BootStage stage, const BootContext& ctx) noexcept;
    [[nodiscard]] static bool has_hooks(BootStage stage) noexcept;
    [[nodiscard]] static size_t hook_count() noexcept;
    static void reset() noexcept;
};

struct BootHookRegistrar final {
    BootHookRegistrar(BootStage stage, const char* name, BootHookFn fn) noexcept {
        (void)SubsystemRegistry::register_boot_hook(stage, name, fn);
    }
    ~BootHookRegistrar() noexcept = default;

    BootHookRegistrar(const BootHookRegistrar&) = delete;
    BootHookRegistrar& operator=(const BootHookRegistrar&) = delete;
    BootHookRegistrar(BootHookRegistrar&&) = delete;
    BootHookRegistrar& operator=(BootHookRegistrar&&) = delete;
};

} // namespace Kernel::Core
