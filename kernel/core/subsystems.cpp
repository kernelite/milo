// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/subsystems.hpp"

#include "core/log.hpp"

namespace Kernel::Core {

namespace {

struct BootHookEntry {
    bool active{false};
    BootStage stage{BootStage::EarlyVfs};
    const char* name{nullptr};
    BootHookFn fn{nullptr};
};

BootHookEntry g_boot_hooks[kMaxBootHooks]{};
size_t g_boot_hook_count = 0U;

} // namespace

bool SubsystemRegistry::register_boot_hook(BootStage stage, const char* name,
                                           BootHookFn fn) noexcept {
    if (fn == nullptr || name == nullptr) {
        return false;
    }
    for (size_t idx = 0U; idx < g_boot_hook_count; ++idx) {
        if (g_boot_hooks[idx].active && g_boot_hooks[idx].stage == stage &&
            g_boot_hooks[idx].fn == fn) {
            return true;
        }
    }
    if (g_boot_hook_count >= kMaxBootHooks) {
        return false;
    }
    g_boot_hooks[g_boot_hook_count++] = BootHookEntry{
        .active = true,
        .stage = stage,
        .name = name,
        .fn = fn,
    };
    return true;
}

void SubsystemRegistry::run_stage(BootStage stage, const BootContext& ctx) noexcept {
    for (size_t idx = 0U; idx < g_boot_hook_count; ++idx) {
        const auto& entry = g_boot_hooks[idx];
        if (!entry.active || entry.stage != stage || entry.fn == nullptr) {
            continue;
        }
        Kernel::Log::debug("boot", "Running subsystem hook '{}'", entry.name);
        entry.fn(ctx);
    }
}

bool SubsystemRegistry::has_hooks(BootStage stage) noexcept {
    for (size_t idx = 0U; idx < g_boot_hook_count; ++idx) {
        if (g_boot_hooks[idx].active && g_boot_hooks[idx].stage == stage &&
            g_boot_hooks[idx].fn != nullptr) {
            return true;
        }
    }
    return false;
}

size_t SubsystemRegistry::hook_count() noexcept {
    return g_boot_hook_count;
}

void SubsystemRegistry::reset() noexcept {
    for (auto& entry : g_boot_hooks) {
        entry = BootHookEntry{};
    }
    g_boot_hook_count = 0U;
}

} // namespace Kernel::Core
