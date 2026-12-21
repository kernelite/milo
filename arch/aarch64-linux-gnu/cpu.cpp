// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/cpu.hpp"

#include "boot/fdt.hpp"
#include "core/PerCpu.hpp"
#include "core/log.hpp"
#include "cpu_context.hpp"
#include "drivers/irq/gicv2.hpp"
#include "hal/platform.hpp"
#include "memory_config.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"

extern "C" {
void cpu_switch_context(HAL::KernelContext* prev, const HAL::KernelContext* next) noexcept;
void user_first_entry() noexcept;
void user_trap_exit() noexcept;
int64_t enter_user_mode(uintptr_t entry_point, uintptr_t user_sp);
int64_t enter_user_context(const HAL::CpuContext* ctx);
[[noreturn]] void return_to_kernel(int64_t exit_code);
void* memcpy(void* dest, const void* src, size_t count) noexcept;
void secondary_entry() noexcept;
void aarch64_activate_secondary_mmu() noexcept;
extern uint64_t g_secondary_stack_tops[Kernel::Core::MAX_CPUS];
extern uint8_t g_secondary_stacks[Kernel::Core::MAX_CPUS * 16384U];

[[noreturn]] void kthread_exit_trampoline() noexcept {
    Kernel::Process::exit_current_process(0);
}
}

namespace {

constexpr uint16_t ELF_MACHINE_AARCH64 = 183U;
constexpr uintptr_t AARCH64_HIGHER_HALF_OFFSET = 0xFFFF800000000000ULL;
constexpr uintptr_t AARCH64_USER_VA_LIMIT = 0x0000008000000000ULL;
constexpr uintptr_t AARCH64_USER_STACK_TOP = 0x000000003FFF0000ULL;
constexpr uintptr_t AARCH64_USER_BRK_BASE = 0x0000000010000000ULL;
constexpr uintptr_t AARCH64_USER_MMAP_BASE = 0x000000003F000000ULL;

constinit HAL::PlatformInfo g_platform_info{
    .ram_base = Arch::AArch64::RAM_BASE,
    .ram_size = 256UL * 1024UL * 1024UL,
    .max_ram_size = Arch::AArch64::MAX_RAM_SIZE,
    .page_size = Arch::AArch64::PAGE_SIZE,
    .higher_half_offset = AARCH64_HIGHER_HALF_OFFSET,
    .user_va_limit = AARCH64_USER_VA_LIMIT,
    .user_stack_top = AARCH64_USER_STACK_TOP,
    .user_brk_base = AARCH64_USER_BRK_BASE,
    .user_mmap_base = AARCH64_USER_MMAP_BASE,
    .elf_machine = ELF_MACHINE_AARCH64,
};

class AArch64CpuControl : public HAL::CpuControl {
  public:
    constexpr AArch64CpuControl() = default;

    void enable_interrupts() override { asm volatile("msr daifclr, #2" ::: "memory"); }
    void disable_interrupts() override { asm volatile("msr daifset, #2" ::: "memory"); }

    bool interrupts_enabled() const override {
        uint64_t daif = 0ULL;
        asm volatile("mrs %0, daif" : "=r"(daif));
        return (daif & (1U << 7U)) == 0U;
    }

    uint8_t current_el() const override {
        uint64_t elvl = 0ULL;
        asm volatile("mrs %0, CurrentEL" : "=r"(elvl));
        return static_cast<uint8_t>((elvl >> 2U) & 0x3U);
    }

    void halt() override { asm volatile("wfi"); }

    void switch_context(HAL::CpuContext** old_ctx, HAL::CpuContext* new_ctx) override {
        (void)old_ctx;
        (void)new_ctx;
    }

    void switch_kernel_context(HAL::KernelContext* prev,
                               const HAL::KernelContext* next) noexcept override {
        if (next != nullptr) {
            cpu_switch_context(prev, next);
        }
    }

    void init_user_kstack(HAL::KernelContext& kctx, uintptr_t kstack_top,
                          const HAL::CpuContext& user_ctx) const noexcept override {
        const uintptr_t frame_addr = kstack_top - sizeof(HAL::CpuContext);
        auto* const frame_ptr = reinterpret_cast<HAL::CpuContext*>(frame_addr);
        memcpy(frame_ptr, &user_ctx, sizeof(HAL::CpuContext));

        auto* const arch_kctx = reinterpret_cast<AArch64KernelContext*>(&kctx);
        arch_kctx->x19 = 0ULL;
        arch_kctx->x20 = 0ULL;
        arch_kctx->x21 = 0ULL;
        arch_kctx->x22 = 0ULL;
        arch_kctx->x23 = 0ULL;
        arch_kctx->x24 = 0ULL;
        arch_kctx->x25 = 0ULL;
        arch_kctx->x26 = 0ULL;
        arch_kctx->x27 = 0ULL;
        arch_kctx->x28 = 0ULL;
        arch_kctx->x29 = 0ULL;
        arch_kctx->x30 = reinterpret_cast<uintptr_t>(&user_first_entry);
        arch_kctx->sp = frame_addr;
        arch_kctx->_pad = 0ULL;
    }

    void flush_dcache_range(uintptr_t addr, size_t size) noexcept override {
        constexpr uintptr_t line_size = 64U;
        const uintptr_t end = addr + size;
        addr &= ~(line_size - 1U);
        for (; addr < end; addr += line_size) {
            asm volatile("dc civac, %0" ::"r"(addr) : "memory");
        }
        asm volatile("dsb sy" ::: "memory");
    }

    void invalidate_icache() noexcept override {
        asm volatile("dsb ish\n\t"
                     "ic ialluis\n\t"
                     "dsb ish\n\t"
                     "isb" ::
                         : "memory");
    }

    void init_user_context(HAL::CpuContext& ctx, uintptr_t entry_point, uintptr_t user_sp,
                           uint64_t arg0, uint64_t arg1) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        for (size_t idx = 0U; idx < 31U; ++idx) {
            arch_ctx->x[idx] = 0ULL;
        }
        arch_ctx->x[0] = arg0;
        arch_ctx->x[1] = arg1;
        arch_ctx->sp_el0 = user_sp;
        arch_ctx->elr_el1 = entry_point;
        arch_ctx->spsr_el1 = 0x00ULL; // EL0t mode with DAIF unmasked
        arch_ctx->tpidr_el0 = 0ULL;
        arch_ctx->fpcr = 0ULL;
        arch_ctx->fpsr = 0ULL;
        arch_ctx->_pad = 0ULL;
        for (size_t idx = 0U; idx < 32U; ++idx) {
            arch_ctx->q[idx][0] = 0ULL;
            arch_ctx->q[idx][1] = 0ULL;
        }
    }

    void set_user_tls_pointer(HAL::CpuContext& ctx, uintptr_t tls) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->tpidr_el0 = tls;
    }

    uintptr_t get_user_tls_pointer(const HAL::CpuContext& ctx) const noexcept override {
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return static_cast<uintptr_t>(arch_ctx->tpidr_el0);
    }

    int64_t enter_user_mode(uintptr_t entry_point, uintptr_t user_sp) noexcept override {
        return ::enter_user_mode(entry_point, user_sp);
    }

    int64_t enter_user_context(const HAL::CpuContext& ctx) noexcept override {
        return ::enter_user_context(&ctx);
    }

    [[noreturn]] void return_to_kernel(int64_t exit_code) noexcept override {
        ::return_to_kernel(exit_code);
    }

    uint64_t get_syscall_number(const HAL::CpuContext& ctx) const noexcept override {
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return arch_ctx->x[8];
    }

    uint64_t get_syscall_arg(const HAL::CpuContext& ctx, size_t index) const noexcept override {
        if (index >= 6U) {
            return 0ULL;
        }
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return arch_ctx->x[index];
    }

    void set_syscall_return(HAL::CpuContext& ctx, int64_t value) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->x[0] = static_cast<uint64_t>(value);
    }

    void set_user_stack_pointer(HAL::CpuContext& ctx, uintptr_t user_sp) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->sp_el0 = user_sp;
    }

    uint64_t get_reg(const HAL::CpuContext& ctx, size_t index) const noexcept override {
        if (index >= 31U) {
            return 0ULL;
        }
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return arch_ctx->x[index];
    }

    void set_reg(HAL::CpuContext& ctx, size_t index, uint64_t value) const noexcept override {
        if (index >= 31U) {
            return;
        }
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->x[index] = value;
    }

    uintptr_t get_user_stack_pointer(const HAL::CpuContext& ctx) const noexcept override {
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return static_cast<uintptr_t>(arch_ctx->sp_el0);
    }

    uintptr_t get_user_pc(const HAL::CpuContext& ctx) const noexcept override {
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return static_cast<uintptr_t>(arch_ctx->elr_el1);
    }

    void set_user_pc(HAL::CpuContext& ctx, uintptr_t program_counter) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->elr_el1 = program_counter;
    }

    uint64_t get_user_pstate(const HAL::CpuContext& ctx) const noexcept override {
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        return arch_ctx->spsr_el1;
    }

    void set_user_pstate(HAL::CpuContext& ctx, uint64_t pstate) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->spsr_el1 = pstate;
    }

    uint64_t sanitize_user_pstate(uint64_t pstate) const noexcept override {
        return pstate & ~0x1FULL; // Enforce EL0t mode
    }

    void save_fp_state(const HAL::CpuContext& ctx, uint64_t& out_fpcr, uint64_t& out_fpsr,
                       uint64_t* out_q64) const noexcept override {
        const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(&ctx);
        out_fpcr = arch_ctx->fpcr;
        out_fpsr = arch_ctx->fpsr;
        if (out_q64 != nullptr) {
            for (size_t idx = 0U; idx < 32U; ++idx) {
                out_q64[idx * 2U] = arch_ctx->q[idx][0];
                out_q64[(idx * 2U) + 1U] = arch_ctx->q[idx][1];
            }
        }
    }

    void restore_fp_state(HAL::CpuContext& ctx, uint64_t fpcr, uint64_t fpsr,
                          const uint64_t* in_q64) const noexcept override {
        auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(&ctx);
        arch_ctx->fpcr = fpcr;
        arch_ctx->fpsr = fpsr;
        if (in_q64 != nullptr) {
            for (size_t idx = 0U; idx < 32U; ++idx) {
                arch_ctx->q[idx][0] = in_q64[idx * 2U];
                arch_ctx->q[idx][1] = in_q64[(idx * 2U) + 1U];
            }
        }
    }

    void set_single_step(HAL::CpuContext& ctx, bool enable) const noexcept override {
        constexpr uint64_t kSpsrSsBit = 1ULL << 21U;
        constexpr uint64_t kMdscrSsBit = 1ULL << 0U;
        constexpr uint64_t kMdscrKdeBit = 1ULL << 13U;
        auto& arch_ctx = reinterpret_cast<AArch64CpuContext&>(ctx);
        uint64_t mdscr = 0ULL;
        asm volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
        if (enable) {
            arch_ctx.spsr_el1 |= kSpsrSsBit;
            mdscr |= (kMdscrSsBit | kMdscrKdeBit);
        } else {
            arch_ctx.spsr_el1 &= ~kSpsrSsBit;
            mdscr &= ~kMdscrSsBit;
        }
        asm volatile("msr mdscr_el1, %0\nisb" : : "r"(mdscr) : "memory");
    }

    void write_sigreturn_trampoline(uint32_t* dst_words, size_t max_words) const noexcept override {
        if (dst_words == nullptr || max_words < 2U) {
            return;
        }
        dst_words[0] = 0xD2801168U; // mov x8, #139 (SYS_RT_SIGRETURN)
        dst_words[1] = 0xD4000001U; // svc #0
    }

    void memory_barrier() const noexcept override { asm volatile("dmb ish" ::: "memory"); }
    void read_barrier() const noexcept override { asm volatile("dmb ishld" ::: "memory"); }
    void write_barrier() const noexcept override { asm volatile("dmb ishst" ::: "memory"); }
    void io_barrier() const noexcept override { asm volatile("dsb sy" ::: "memory"); }

    void poll_interrupts_once() noexcept override {
        asm volatile("msr daifclr, #2\n\t"
                     "isb\n\t"
                     "nop\n\t"
                     "msr daifset, #2\n\t"
                     "isb"
                     :
                     :
                     : "memory");
    }

    uint32_t cpu_id() const noexcept override {
        return static_cast<uint32_t>(hardware_cpu_id() & 0xFFULL);
    }

    uint64_t hardware_cpu_id() const noexcept override {
        uint64_t mpidr = 0ULL;
        asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        return mpidr & 0xFF00FFFFFFULL;
    }

    void set_per_cpu_pointer(uintptr_t ptr) noexcept override {
        asm volatile("msr tpidr_el1, %0\n\tisb" : : "r"(ptr) : "memory");
    }

    uintptr_t get_per_cpu_pointer() const noexcept override {
        uintptr_t ptr = 0U;
        asm volatile("mrs %0, tpidr_el1" : "=r"(ptr));
        return ptr;
    }

    void cpu_relax() const noexcept override { asm volatile("yield" ::: "memory"); }

    void send_event() const noexcept override { asm volatile("sev" ::: "memory"); }

    void send_ipi(uint32_t target_cpu_mask, HAL::IpiVector vector) noexcept override {
        Kernel::Drivers::IRQ::GicV2::send_sgi(static_cast<uint8_t>(vector),
                                              static_cast<uint8_t>(target_cpu_mask & 0xFFU));
    }
};

constinit AArch64CpuControl aarch64_cpu{};
} // namespace

namespace HAL {
CpuControl& get_cpu() noexcept {
    return aarch64_cpu;
}

PlatformInfo get_platform_info() noexcept {
    return g_platform_info;
}

void set_platform_memory(uintptr_t ram_base, size_t ram_size) noexcept {
    g_platform_info.ram_base = ram_base;
    g_platform_info.ram_size = ram_size;
}
} // namespace HAL

namespace {

constexpr uint64_t PSCI_0_2_FN64_CPU_ON = 0xC4000003ULL;
constexpr size_t SECONDARY_STACK_SIZE = 16384U;

int64_t psci_cpu_on(Kernel::Boot::PsciMethod method, uint64_t target_mpidr, uintptr_t entry_paddr,
                    uint64_t context_id) noexcept {
    register uint64_t x0 asm("x0") = PSCI_0_2_FN64_CPU_ON;
    register uint64_t x1 asm("x1") = target_mpidr;
    register uint64_t x2 asm("x2") = static_cast<uint64_t>(entry_paddr);
    register uint64_t x3 asm("x3") = context_id;
    if (method == Kernel::Boot::PsciMethod::Smc) {
        asm volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    } else {
        asm volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    }
    return static_cast<int64_t>(x0);
}

} // namespace

extern "C" [[noreturn]] void secondary_cpu_entry(uint32_t cpu_id) noexcept {
    aarch64_activate_secondary_mmu();

    const uint64_t hw_mpidr = HAL::get_cpu().hardware_cpu_id();
    const uintptr_t stack_top = static_cast<uintptr_t>(g_secondary_stack_tops[cpu_id]);
    Kernel::Core::PerCpu* const slot =
        Kernel::Core::PerCpu::init_secondary(cpu_id, hw_mpidr, stack_top);
    if (slot != nullptr) {
        Kernel::Core::PerCpu::bind_current(slot);
    }

    Kernel::Drivers::IRQ::GicV2::init_secondary_cpu();
    HAL::Platform::init_periodic_timer(100U);
    HAL::Platform::enable_timer_irq();
    Kernel::Scheduler::secondary_idle_loop();
}

namespace HAL::Platform {

size_t boot_secondary_cpus(const Kernel::Boot::CpuTopology& topo) noexcept {
    if (topo.count <= 1U || topo.psci_method == Kernel::Boot::PsciMethod::None) {
        return Kernel::Core::PerCpu::online_count();
    }

    const uint64_t bsp_mpidr = HAL::get_cpu().hardware_cpu_id();
    const uintptr_t entry_paddr = reinterpret_cast<uintptr_t>(&secondary_entry);
    uint32_t next_cpu_id = 1U;

    for (size_t i = 0U; i < topo.count && next_cpu_id < Kernel::Core::MAX_CPUS; ++i) {
        const uint64_t target_mpidr = topo.mpidrs[i];
        if (target_mpidr == bsp_mpidr) {
            continue;
        }

        const uint32_t cpu_id = next_cpu_id++;
        const uintptr_t stack_top =
            reinterpret_cast<uintptr_t>(&g_secondary_stacks[(cpu_id + 1U) * SECONDARY_STACK_SIZE]);
        g_secondary_stack_tops[cpu_id] = static_cast<uint64_t>(stack_top);
        HAL::get_cpu().flush_dcache_range(
            reinterpret_cast<uintptr_t>(&g_secondary_stack_tops[cpu_id]), sizeof(uint64_t));
        HAL::get_cpu().io_barrier();

        const int64_t rc = psci_cpu_on(topo.psci_method, target_mpidr, entry_paddr, cpu_id);
        if (rc != 0) {
            Kernel::Log::warn("smp", "PSCI CPU_ON failed for cpu={} mpidr={:x} rc={}", cpu_id,
                              Kernel::Log::hex(target_mpidr), rc);
            continue;
        }

        // Wait bounded cycles for secondary core to enable MMU and mark itself online
        const auto* const slot = Kernel::Core::PerCpu::by_id(cpu_id);
        for (uint32_t spin = 0U; spin < 5000000U; ++spin) {
            if (slot != nullptr && slot->is_online()) {
                break;
            }
            HAL::get_cpu().cpu_relax();
        }
        if (slot != nullptr && slot->is_online()) {
            Kernel::Log::info("smp", "CPU {} online (mpidr={:x})", cpu_id,
                              Kernel::Log::hex(target_mpidr));
        } else {
            Kernel::Log::warn("smp", "Timed out waiting for CPU {} (mpidr={:x})", cpu_id,
                              Kernel::Log::hex(target_mpidr));
        }
    }

    return Kernel::Core::PerCpu::online_count();
}

} // namespace HAL::Platform