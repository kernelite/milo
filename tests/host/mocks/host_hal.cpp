// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "mocks/host_hal.hpp"

#include "drivers/video/framebuffer.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "hal/targets/qemu_virt/timer.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/scheduler.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sched.h>

namespace {

constexpr size_t CONSOLE_BUFFER_CAP = 8192U;
constexpr size_t MAX_MOCK_ROOTS = 16U;
constexpr size_t MAX_MOCK_MAPPINGS = 512U;
constexpr uint16_t ELF_MACHINE_AARCH64 = 183U;
constexpr uintptr_t AARCH64_USER_VA_LIMIT = 0x0000008000000000ULL;
constexpr uintptr_t AARCH64_USER_STACK_TOP = 0x000000003FFF0000ULL;
constexpr uintptr_t AARCH64_USER_BRK_BASE = 0x0000000010000000ULL;
constexpr uintptr_t AARCH64_USER_MMAP_BASE = 0x000000003FFE0000ULL;
constexpr uint64_t MOCK_COW_BIT = 1ULL << 63U;

alignas(Arch::AArch64::PAGE_SIZE) uint8_t g_sim_ram[HostTest::SIM_RAM_SIZE]{};

struct MockRootSlot {
    uintptr_t root_paddr{0U};
    bool in_use{false};
};

struct MockPageMapping {
    uintptr_t root_paddr{0U};
    uintptr_t vaddr{0U};
    uintptr_t paddr{0U};
    HAL::PageFlags flags{HAL::PageFlags::None};
    bool cow{false};
    bool shared{false};
    bool valid{false};
};

MockRootSlot g_roots[MAX_MOCK_ROOTS]{};
MockPageMapping g_mappings[MAX_MOCK_MAPPINGS]{};
uintptr_t g_current_root = 0U;
bool g_fail_create_root = false;
size_t g_map_calls_remaining = static_cast<size_t>(-1);
HostTest::MockStats g_stats{};
HAL::PlatformInfo g_platform_info{};
Kernel::Drivers::Video::Framebuffer* g_primary_fb = nullptr;
HostTest::SwitchCallbackFn g_switch_callback = nullptr;

void init_default_platform_info() noexcept {
    const uintptr_t sim_host_base = reinterpret_cast<uintptr_t>(g_sim_ram);
    g_platform_info = HAL::PlatformInfo{
        .ram_base = HostTest::SIM_RAM_BASE,
        .ram_size = HostTest::SIM_RAM_SIZE,
        .max_ram_size = Arch::AArch64::MAX_RAM_SIZE,
        .page_size = Arch::AArch64::PAGE_SIZE,
        .higher_half_offset = sim_host_base - HostTest::SIM_RAM_BASE,
        .user_va_limit = AARCH64_USER_VA_LIMIT,
        .user_stack_top = AARCH64_USER_STACK_TOP,
        .user_brk_base = AARCH64_USER_BRK_BASE,
        .user_mmap_base = AARCH64_USER_MMAP_BASE,
        .elf_machine = ELF_MACHINE_AARCH64,
    };
}

class HostConsole final : public HAL::Console {
  public:
    void init() override { reset(); }

    void putc(char chr) override {
        ++g_stats.console_bytes_written;
        if (m_len + 1U < CONSOLE_BUFFER_CAP) {
            m_buf[m_len++] = chr;
            m_buf[m_len] = '\0';
        }
    }

    uint8_t getc() override { return 0U; }

    void reset() noexcept {
        m_len = 0U;
        m_buf[0] = '\0';
    }

    const char* data() const noexcept { return m_buf; }

  private:
    char m_buf[CONSOLE_BUFFER_CAP]{};
    size_t m_len{0U};
};

class HostCpuControl final : public HAL::CpuControl {
  public:
    void enable_interrupts() override { tls_irq_enabled = true; }
    void disable_interrupts() override { tls_irq_enabled = false; }
    bool interrupts_enabled() const override { return tls_irq_enabled; }
    uint8_t current_el() const override { return 1U; }
    void halt() override {}

    void switch_context(HAL::CpuContext** old_ctx, HAL::CpuContext* new_ctx) override {
        (void)old_ctx;
        (void)new_ctx;
    }

    void switch_kernel_context(HAL::KernelContext* prev,
                               const HAL::KernelContext* next) noexcept override {
        (void)prev;
        (void)next;
        Kernel::Scheduler::finish_switch();
        if (g_switch_callback != nullptr) {
            g_switch_callback();
        }
    }

    void init_user_kstack(HAL::KernelContext& kctx, uintptr_t kstack_top,
                          const HAL::CpuContext& user_ctx) const noexcept override {
        (void)kctx;
        (void)kstack_top;
        (void)user_ctx;
    }

    void flush_dcache_range(uintptr_t virt_addr, size_t size) noexcept override {
        (void)virt_addr;
        (void)size;
        ++g_stats.dcache_flushes;
    }

    void invalidate_icache() noexcept override { ++g_stats.icache_invalidations; }

    void init_user_context(HAL::CpuContext& ctx, uintptr_t entry_point, uintptr_t user_sp,
                           uint64_t arg0, uint64_t arg1) const noexcept override {
        (void)ctx;
        (void)entry_point;
        (void)user_sp;
        (void)arg0;
        (void)arg1;
    }

    int64_t enter_user_mode(uintptr_t entry_point, uintptr_t user_sp) noexcept override {
        (void)entry_point;
        (void)user_sp;
        return 0;
    }

    int64_t enter_user_context(const HAL::CpuContext& ctx) noexcept override {
        (void)ctx;
        return 0;
    }

    [[noreturn]] void return_to_kernel(int64_t exit_code) noexcept override {
        (void)exit_code;
        __builtin_trap();
    }

    uint64_t get_syscall_number(const HAL::CpuContext& ctx) const noexcept override {
        return ctx.opaque[8];
    }

    uint64_t get_syscall_arg(const HAL::CpuContext& ctx, size_t index) const noexcept override {
        return (index < 6U) ? ctx.opaque[index] : 0ULL;
    }

    void set_syscall_return(HAL::CpuContext& ctx, int64_t value) const noexcept override {
        ctx.opaque[0] = static_cast<uint64_t>(value);
    }

    void set_user_stack_pointer(HAL::CpuContext& ctx, uintptr_t user_sp) const noexcept override {
        ctx.opaque[31] = static_cast<uint64_t>(user_sp);
    }

    void set_user_tls_pointer(HAL::CpuContext& ctx, uintptr_t tls) const noexcept override {
        ctx.opaque[34] = static_cast<uint64_t>(tls);
    }

    uintptr_t get_user_tls_pointer(const HAL::CpuContext& ctx) const noexcept override {
        return static_cast<uintptr_t>(ctx.opaque[34]);
    }

    uint64_t get_reg(const HAL::CpuContext& ctx, size_t index) const noexcept override {
        return (index < 31U) ? ctx.opaque[index] : 0ULL;
    }

    void set_reg(HAL::CpuContext& ctx, size_t index, uint64_t value) const noexcept override {
        if (index < 31U) {
            ctx.opaque[index] = value;
        }
    }

    uintptr_t get_user_stack_pointer(const HAL::CpuContext& ctx) const noexcept override {
        return static_cast<uintptr_t>(ctx.opaque[31]);
    }

    uintptr_t get_user_pc(const HAL::CpuContext& ctx) const noexcept override {
        return static_cast<uintptr_t>(ctx.opaque[32]);
    }

    void set_user_pc(HAL::CpuContext& ctx, uintptr_t program_counter) const noexcept override {
        ctx.opaque[32] = static_cast<uint64_t>(program_counter);
    }

    uint64_t get_user_pstate(const HAL::CpuContext& ctx) const noexcept override {
        return ctx.opaque[33];
    }

    void set_user_pstate(HAL::CpuContext& ctx, uint64_t pstate) const noexcept override {
        ctx.opaque[33] = pstate;
    }

    uint64_t sanitize_user_pstate(uint64_t pstate) const noexcept override { return pstate; }

    void save_fp_state(const HAL::CpuContext& ctx, uint64_t& out_fpcr, uint64_t& out_fpsr,
                       uint64_t* out_q64) const noexcept override {
        out_fpcr = ctx.opaque[35];
        out_fpsr = ctx.opaque[36];
        if (out_q64 != nullptr) {
            for (size_t idx = 0U; idx < 64U; ++idx) {
                out_q64[idx] = ctx.opaque[38U + idx];
            }
        }
    }

    void restore_fp_state(HAL::CpuContext& ctx, uint64_t fpcr, uint64_t fpsr,
                          const uint64_t* in_q64) const noexcept override {
        ctx.opaque[35] = fpcr;
        ctx.opaque[36] = fpsr;
        if (in_q64 != nullptr) {
            for (size_t idx = 0U; idx < 64U; ++idx) {
                ctx.opaque[38U + idx] = in_q64[idx];
            }
        }
    }

    void set_single_step(HAL::CpuContext& ctx, bool enable) const noexcept override {
        constexpr uint64_t kSpsrSsBit = 1ULL << 21U;
        if (enable) {
            ctx.opaque[33] |= kSpsrSsBit;
        } else {
            ctx.opaque[33] &= ~kSpsrSsBit;
        }
    }

    void write_sigreturn_trampoline(uint32_t* dst_words, size_t max_words) const noexcept override {
        for (size_t idx = 0U; dst_words != nullptr && idx < max_words; ++idx) {
            dst_words[idx] = 0U;
        }
    }

    void memory_barrier() const noexcept override {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void read_barrier() const noexcept override {
        std::atomic_thread_fence(std::memory_order_acquire);
    }

    void write_barrier() const noexcept override {
        std::atomic_thread_fence(std::memory_order_release);
    }

    void io_barrier() const noexcept override {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void poll_interrupts_once() noexcept override {}

    uint32_t cpu_id() const noexcept override { return tls_cpu_id; }

    uint64_t hardware_cpu_id() const noexcept override { return static_cast<uint64_t>(tls_cpu_id); }

    void set_per_cpu_pointer(uintptr_t ptr) noexcept override { tls_per_cpu_ptr = ptr; }

    uintptr_t get_per_cpu_pointer() const noexcept override { return tls_per_cpu_ptr; }

    void cpu_relax() const noexcept override { (void)sched_yield(); }

    void send_event() const noexcept override {}

    void send_ipi(uint32_t target_cpu_mask, HAL::IpiVector vector) noexcept override {
        __atomic_add_fetch(&g_stats.ipis_sent, 1U, __ATOMIC_RELAXED);
        __atomic_store_n(&g_stats.last_ipi_mask, target_cpu_mask, __ATOMIC_RELAXED);
        __atomic_store_n(&g_stats.last_ipi_vector, static_cast<uint8_t>(vector), __ATOMIC_RELAXED);
    }

    static void set_thread_cpu_id(uint32_t cpu_id) noexcept { tls_cpu_id = cpu_id; }

    static void reset() noexcept {
        tls_irq_enabled = false;
        tls_cpu_id = 0U;
        tls_per_cpu_ptr = 0U;
    }

  private:
    static inline thread_local bool tls_irq_enabled{false};
    static inline thread_local uint32_t tls_cpu_id{0U};
    static inline thread_local uintptr_t tls_per_cpu_ptr{0U};
};

class HostMemoryControl final : public HAL::MemoryControl {
  public:
    bool map(uintptr_t virt_addr, uintptr_t phys_addr, HAL::PageFlags flags) override {
        (void)virt_addr;
        (void)phys_addr;
        (void)flags;
        return true;
    }

    bool unmap(uintptr_t virt_addr) override {
        (void)virt_addr;
        return true;
    }

    void activate() override {}

    HAL::MmuStatus status() const noexcept override {
        return HAL::MmuStatus{
            .mmu_enabled = true,
            .dcache_enabled = true,
            .icache_enabled = true,
            .raw_control_reg = 0ULL,
        };
    }
};

HostConsole g_console{};
HostCpuControl g_cpu{};
HostMemoryControl g_mmu{};

bool is_valid_root(uintptr_t root_paddr) noexcept {
    if (root_paddr == 0U) {
        return false;
    }
    return std::ranges::any_of(g_roots, [root_paddr](const MockRootSlot& slot) noexcept {
        return slot.in_use && slot.root_paddr == root_paddr;
    });
}

bool insert_mock_mapping(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t paddr,
                         HAL::PageFlags flags, bool mark_cow, bool allow_overwrite) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    if (!allow_overwrite) {
        if (g_map_calls_remaining == 0U) {
            return false;
        }
        if (g_map_calls_remaining != static_cast<size_t>(-1)) {
            --g_map_calls_remaining;
        }
    }

    const bool is_shared = HAL::has_flag(flags, HAL::PageFlags::Shared);
    const bool effective_cow = mark_cow && !is_shared;
    const HAL::PageFlags stored_flags = effective_cow ? (flags & ~HAL::PageFlags::Write) : flags;

    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            if (!allow_overwrite) {
                return false;
            }
            entry.paddr = paddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
            entry.flags = stored_flags;
            entry.cow = effective_cow;
            entry.shared = is_shared;
            return true;
        }
    }

    for (auto& entry : g_mappings) {
        if (!entry.valid) {
            entry.valid = true;
            entry.root_paddr = root_paddr;
            entry.vaddr = aligned_vaddr;
            entry.paddr = paddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
            entry.flags = stored_flags;
            entry.cow = effective_cow;
            entry.shared = is_shared;
            ++g_stats.mapped_page_count;
            return true;
        }
    }
    return false;
}

} // namespace

namespace HAL {

Console& get_console() noexcept {
    return g_console;
}

CpuControl& get_cpu() noexcept {
    return g_cpu;
}

MemoryControl& get_mmu() noexcept {
    return g_mmu;
}

PlatformInfo get_platform_info() noexcept {
    if (g_platform_info.page_size == 0U) {
        init_default_platform_info();
    }
    return g_platform_info;
}

void set_platform_memory(uintptr_t ram_base, size_t ram_size) noexcept {
    if (g_platform_info.page_size == 0U) {
        init_default_platform_info();
    }
    g_platform_info.ram_base = ram_base;
    g_platform_info.ram_size = ram_size;
}

namespace Platform {

Kernel::Drivers::Video::Framebuffer* primary_framebuffer() noexcept {
    return g_primary_fb;
}

void set_primary_framebuffer(Kernel::Drivers::Video::Framebuffer* fb) noexcept {
    g_primary_fb = fb;
}

} // namespace Platform

uintptr_t AddressSpaceBackend::create_root() noexcept {
    if (g_fail_create_root) {
        return 0U;
    }
    for (size_t idx = 0U; idx < MAX_MOCK_ROOTS; ++idx) {
        if (!g_roots[idx].in_use) {
            g_roots[idx].in_use = true;
            g_roots[idx].root_paddr =
                HostTest::SIM_RAM_BASE + ((idx + 1U) * Arch::AArch64::PAGE_SIZE);
            ++g_stats.active_address_spaces;
            return g_roots[idx].root_paddr;
        }
    }
    return 0U;
}

bool AddressSpaceBackend::clone_user_space(uintptr_t src_root, uintptr_t dst_root) noexcept {
    if (!is_valid_root(src_root) || !is_valid_root(dst_root)) {
        return false;
    }
    for (size_t idx = 0U; idx < MAX_MOCK_MAPPINGS; ++idx) {
        if (g_mappings[idx].valid && g_mappings[idx].root_paddr == src_root) {
            const bool is_shared = g_mappings[idx].shared;
            if (!insert_mock_mapping(dst_root, g_mappings[idx].vaddr, g_mappings[idx].paddr,
                                     g_mappings[idx].flags, !is_shared && g_mappings[idx].cow,
                                     false)) {
                return false;
            }
            if (!is_shared) {
                for (auto& dst_entry : g_mappings) {
                    if (dst_entry.valid && dst_entry.root_paddr == dst_root &&
                        dst_entry.vaddr == g_mappings[idx].vaddr) {
                        if (has_flag(g_mappings[idx].flags, PageFlags::Write) ||
                            g_mappings[idx].cow) {
                            g_mappings[idx].cow = true;
                            g_mappings[idx].flags = g_mappings[idx].flags & ~PageFlags::Write;
                            dst_entry.cow = true;
                            dst_entry.flags = dst_entry.flags & ~PageFlags::Write;
                        }
                        break;
                    }
                }
            }
            if (g_mappings[idx].paddr != 0U) {
                Kernel::MM::page_get(g_mappings[idx].paddr);
            }
        }
    }
    return true;
}

bool AddressSpaceBackend::map_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t paddr,
                                        PageFlags flags) noexcept {
    return insert_mock_mapping(root_paddr, vaddr, paddr, flags, false, false);
}

bool AddressSpaceBackend::map_cow_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t paddr,
                                            PageFlags flags) noexcept {
    return insert_mock_mapping(root_paddr, vaddr, paddr, flags, true, false);
}

bool AddressSpaceBackend::map_demand_zero(uintptr_t root_paddr, uintptr_t vaddr,
                                          PageFlags expected_flags) noexcept {
    return map_user_page(root_paddr, vaddr, 0U, expected_flags);
}

bool AddressSpaceBackend::resolve_cow_page(uintptr_t root_paddr, uintptr_t vaddr,
                                           uintptr_t& out_paddr) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    const uintptr_t page_offset = vaddr & (Arch::AArch64::PAGE_SIZE - 1U);

    for (auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            if (!entry.cow || entry.shared) {
                return false;
            }
            const uintptr_t old_paddr = entry.paddr;
            Kernel::MM::Page* const page = Kernel::MM::page_from_paddr(old_paddr);
            const PageFlags rw_flags =
                entry.flags | PageFlags::User | PageFlags::Read | PageFlags::Write;

            if (page != nullptr && page->has_shared_refs()) {
                const uintptr_t new_paddr = Kernel::MM::alloc_frame();
                if (new_paddr == 0U) {
                    return false;
                }
                std::memcpy(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(new_paddr)),
                            reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(old_paddr)),
                            Arch::AArch64::PAGE_SIZE);
                entry.paddr = new_paddr;
                entry.flags = rw_flags;
                entry.cow = false;
                Kernel::MM::page_put(old_paddr);
                out_paddr = new_paddr | page_offset;
                return true;
            }

            entry.flags = rw_flags;
            entry.cow = false;
            out_paddr = old_paddr | page_offset;
            return true;
        }
    }
    return false;
}

bool AddressSpaceBackend::resolve_demand_zero_page(uintptr_t root_paddr, uintptr_t vaddr,
                                                   bool require_write,
                                                   uintptr_t& out_paddr) noexcept {
    (void)require_write;
    PageFlags flags = PageFlags::None;
    return query_user_page(root_paddr, vaddr, out_paddr, flags);
}

bool AddressSpaceBackend::unmap_user_page(uintptr_t root_paddr, uintptr_t vaddr) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            entry.valid = false;
            entry.cow = false;
            entry.shared = false;
            if (g_stats.mapped_page_count > 0U) {
                --g_stats.mapped_page_count;
            }
            return true;
        }
    }
    return false;
}

bool AddressSpaceBackend::protect_user_page(uintptr_t root_paddr, uintptr_t vaddr,
                                            PageFlags flags) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            entry.flags = flags | (entry.shared ? PageFlags::Shared : PageFlags::None);
            if (!has_flag(flags, PageFlags::Write)) {
                entry.cow = false;
            }
            return true;
        }
    }
    return false;
}

bool AddressSpaceBackend::query_user_page(uintptr_t root_paddr, uintptr_t vaddr,
                                          uintptr_t& out_paddr, PageFlags& out_flags) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (const auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            out_paddr = entry.paddr | (vaddr & (Arch::AArch64::PAGE_SIZE - 1U));
            out_flags = entry.flags | (entry.shared ? PageFlags::Shared : PageFlags::None);
            return true;
        }
    }
    return false;
}

bool AddressSpaceBackend::query_pte_flags(uintptr_t root_paddr, uintptr_t vaddr,
                                          uint64_t& out_raw_pte) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (const auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            out_raw_pte = static_cast<uint64_t>(entry.flags) | (entry.cow ? MOCK_COW_BIT : 0ULL);
            return true;
        }
    }
    return false;
}

uintptr_t AddressSpaceBackend::next_mapped_vaddr(uintptr_t root_paddr, uintptr_t start_vaddr,
                                                 uintptr_t end_vaddr) noexcept {
    if (!is_valid_root(root_paddr) || start_vaddr >= end_vaddr) {
        return end_vaddr;
    }
    const uintptr_t aligned_start = start_vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    uintptr_t best = end_vaddr;
    for (const auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr >= aligned_start &&
            entry.vaddr < best) {
            best = entry.vaddr;
        }
    }
    return best;
}

bool AddressSpaceBackend::query_demand_zero_page(uintptr_t root_paddr, uintptr_t vaddr,
                                                 PageFlags& out_expected_flags) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (const auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr &&
            entry.paddr == 0U) {
            out_expected_flags = entry.flags | (entry.shared ? PageFlags::Shared : PageFlags::None);
            return true;
        }
    }
    return false;
}

bool AddressSpaceBackend::is_cow_page(uintptr_t root_paddr, uintptr_t vaddr) noexcept {
    if (!is_valid_root(root_paddr)) {
        return false;
    }
    const uintptr_t aligned_vaddr = vaddr & ~(Arch::AArch64::PAGE_SIZE - 1U);
    for (const auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr && entry.vaddr == aligned_vaddr) {
            return entry.cow;
        }
    }
    return false;
}

bool AddressSpaceBackend::remap_user_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t paddr,
                                          PageFlags flags) noexcept {
    return insert_mock_mapping(root_paddr, vaddr, paddr, flags, false, true);
}

void AddressSpaceBackend::activate_root(uintptr_t root_paddr) noexcept {
    g_current_root = root_paddr;
}

uintptr_t AddressSpaceBackend::current_root_paddr() noexcept {
    return g_current_root;
}

void AddressSpaceBackend::destroy_root(uintptr_t root_paddr) noexcept {
    for (auto& entry : g_mappings) {
        if (entry.valid && entry.root_paddr == root_paddr) {
            entry.valid = false;
            entry.cow = false;
            entry.shared = false;
            if (g_stats.mapped_page_count > 0U) {
                --g_stats.mapped_page_count;
            }
        }
    }
    for (auto& slot : g_roots) {
        if (slot.in_use && slot.root_paddr == root_paddr) {
            slot.in_use = false;
            slot.root_paddr = 0U;
            if (g_stats.active_address_spaces > 0U) {
                --g_stats.active_address_spaces;
            }
        }
    }
    if (g_current_root == root_paddr) {
        g_current_root = 0U;
    }
}

} // namespace HAL

namespace {
uint64_t g_mock_timer_ticks = 0ULL;

struct MockIrqSlot {
    bool registered{false};
    bool enabled{false};
    Kernel::Drivers::IRQ::IrqHandler handler{nullptr};
    void* context{nullptr};
};

bool g_mock_irq_enabled = false;
MockIrqSlot g_mock_irqs[Kernel::Drivers::IRQ::MAX_IRQ_LINES]{};
} // namespace

namespace HAL::Platform {

uint64_t timer_frequency_hz() noexcept {
    return 62500000ULL;
}

uint64_t timer_counter_ticks() noexcept {
    return g_mock_timer_ticks;
}

void init_irq_controller() noexcept {}

bool irq_is_initialized() noexcept {
    return true;
}

void irq_enable(uint32_t irq) noexcept {
    if (g_mock_irq_enabled && irq < Kernel::Drivers::IRQ::MAX_IRQ_LINES) {
        g_mock_irqs[irq].enabled = true;
    }
}

void irq_disable(uint32_t irq) noexcept {
    if (g_mock_irq_enabled && irq < Kernel::Drivers::IRQ::MAX_IRQ_LINES) {
        g_mock_irqs[irq].enabled = false;
    }
}

bool irq_is_enabled(uint32_t irq) noexcept {
    return g_mock_irq_enabled && irq < Kernel::Drivers::IRQ::MAX_IRQ_LINES &&
           g_mock_irqs[irq].enabled;
}

bool irq_has_handler(uint32_t irq) noexcept {
    return g_mock_irq_enabled && irq < Kernel::Drivers::IRQ::MAX_IRQ_LINES &&
           g_mock_irqs[irq].registered;
}

bool irq_register_handler(uint32_t irq, Kernel::Drivers::IRQ::IrqHandler handler, void* context,
                          Kernel::Drivers::IRQ::IrqTriggerMode /*mode*/) noexcept {
    if (!g_mock_irq_enabled || handler == nullptr || irq < Kernel::Drivers::IRQ::MIN_SPI_IRQ ||
        irq >= Kernel::Drivers::IRQ::MAX_IRQ_LINES || g_mock_irqs[irq].registered) {
        return false;
    }
    g_mock_irqs[irq] = MockIrqSlot{
        .registered = true,
        .enabled = true,
        .handler = handler,
        .context = context,
    };
    return true;
}

bool irq_unregister_handler(uint32_t irq) noexcept {
    if (!g_mock_irq_enabled || irq >= Kernel::Drivers::IRQ::MAX_IRQ_LINES ||
        !g_mock_irqs[irq].registered) {
        return false;
    }
    g_mock_irqs[irq] = MockIrqSlot{};
    return true;
}

bool irq_dispatch(uint32_t irq) noexcept {
    if (!g_mock_irq_enabled || irq >= Kernel::Drivers::IRQ::MAX_IRQ_LINES ||
        !g_mock_irqs[irq].registered || !g_mock_irqs[irq].enabled ||
        g_mock_irqs[irq].handler == nullptr) {
        return false;
    }
    g_mock_irqs[irq].handler(irq, g_mock_irqs[irq].context);
    return true;
}

bool is_delegatable_mmio_range(uintptr_t paddr, size_t size) noexcept {
    if (paddr == 0U || size == 0U || size > (UINTPTR_MAX - paddr)) {
        return false;
    }
    const uintptr_t end = paddr + size;
    constexpr uintptr_t kVirtioBase = 0x0A000000ULL;
    constexpr uintptr_t kVirtioEnd = 0x0A004000ULL;
    constexpr uintptr_t kFwCfgBase = 0x09020000ULL;
    constexpr uintptr_t kFwCfgEnd = 0x09021000ULL;
    return (paddr >= kVirtioBase && end <= kVirtioEnd) || (paddr >= kFwCfgBase && end <= kFwCfgEnd);
}

uint32_t timer_irq_id() noexcept {
    return 30U;
}

uint32_t probe_spi_irq_id() noexcept {
    return 96U;
}

void enable_timer_irq() noexcept {}

void disable_timer_irq() noexcept {}

void init_periodic_timer(uint32_t /*hz*/) noexcept {}

void disable_periodic_timer() noexcept {}

size_t boot_secondary_cpus(const Kernel::Boot::CpuTopology& topo) noexcept {
    (void)topo;
    return 1U;
}

void default_fw_cfg_mmio(uintptr_t& out_base_paddr, size_t& out_size) noexcept {
    out_base_paddr = 0U;
    out_size = 0U;
}

void default_virtio_mmio_layout(size_t& out_slot_count, uintptr_t& out_base_paddr,
                                size_t& out_stride, uint32_t& out_first_spi_irq) noexcept {
    out_slot_count = 0U;
    out_base_paddr = 0U;
    out_stride = 0U;
    out_first_spi_irq = 0U;
}

Kernel::Drivers::Block::BlockDevice* primary_block_device() noexcept {
    return nullptr;
}

} // namespace HAL::Platform

namespace HAL::QemuVirt {

uint64_t GenericTimer::frequency_hz() noexcept {
    return 62500000ULL;
}

uint64_t GenericTimer::counter_ticks() noexcept {
    return g_mock_timer_ticks;
}

} // namespace HAL::QemuVirt

namespace HostTest {

void reset_host_hal() noexcept {
    init_default_platform_info();
    g_primary_fb = nullptr;
    g_switch_callback = nullptr;
    for (size_t idx = 0U; idx < SIM_RAM_SIZE; ++idx) {
        g_sim_ram[idx] = 0U;
    }
    for (auto& slot : g_roots) {
        slot = MockRootSlot{};
    }
    for (auto& entry : g_mappings) {
        entry = MockPageMapping{};
    }
    g_current_root = 0U;
    g_mock_timer_ticks = 0ULL;
    g_mock_irq_enabled = false;
    for (auto& irq_slot : g_mock_irqs) {
        irq_slot = MockIrqSlot{};
    }
    g_fail_create_root = false;
    g_map_calls_remaining = static_cast<size_t>(-1);
    g_stats = MockStats{};
    g_console.reset();
    HostCpuControl::reset();
}

void set_fail_create_root(bool should_fail) noexcept {
    g_fail_create_root = should_fail;
}

void set_fail_map_after(size_t successful_maps_before_failure) noexcept {
    g_map_calls_remaining = successful_maps_before_failure;
}

void advance_timer_ticks(uint64_t ticks) noexcept {
    g_mock_timer_ticks += ticks;
}

void enable_mock_irq_controller(bool enabled) noexcept {
    g_mock_irq_enabled = enabled;
    for (auto& irq_slot : g_mock_irqs) {
        irq_slot = MockIrqSlot{};
    }
}

void set_switch_callback(SwitchCallbackFn cb) noexcept {
    g_switch_callback = cb;
}

void set_mock_cpu_id(uint32_t cpu_id) noexcept {
    HostCpuControl::set_thread_cpu_id(cpu_id);
}

MockStats get_mock_stats() noexcept {
    return g_stats;
}

const char* get_captured_console_output() noexcept {
    return g_console.data();
}

bool lookup_mapped_page(uintptr_t root_paddr, uintptr_t vaddr, uintptr_t& out_paddr,
                        HAL::PageFlags& out_flags) noexcept {
    return HAL::AddressSpaceBackend::query_user_page(root_paddr, vaddr, out_paddr, out_flags);
}

} // namespace HostTest