// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once
#include <cstddef>
#include <cstdint>

namespace HAL {

// Opaque 816-byte architecture trap/execution register frame (GPRs + sysregs + FP/SIMD).
struct alignas(16) CpuContext {
    uint64_t opaque[102];
};
static_assert(sizeof(CpuContext) == 816U, "CpuContext must be 816 bytes");

// Opaque 112-byte EL1 callee-saved kernel thread context (x19..x30 + sp).
struct alignas(16) KernelContext {
    uint64_t opaque[14];
};
static_assert(sizeof(KernelContext) == 112U, "KernelContext must be 112 bytes");

enum class IpiVector : uint8_t {
    Reschedule = 0U,
    TlbShootdown = 1U,
    Stop = 2U,
    CallFunction = 3U,
};

struct PlatformInfo {
    uintptr_t ram_base;
    size_t ram_size;
    size_t max_ram_size;
    size_t page_size;
    uintptr_t higher_half_offset;
    uintptr_t user_va_limit;
    uintptr_t user_stack_top;
    uintptr_t user_brk_base;
    uintptr_t user_mmap_base;
    uint16_t elf_machine;
};

class CpuControl {
  public:
    constexpr CpuControl() = default;
    virtual ~CpuControl() = default;

    CpuControl(const CpuControl&) = delete;
    CpuControl& operator=(const CpuControl&) = delete;
    CpuControl(CpuControl&&) = delete;
    CpuControl& operator=(CpuControl&&) = delete;

    virtual void enable_interrupts() = 0;
    virtual void disable_interrupts() = 0;
    virtual bool interrupts_enabled() const = 0;

    virtual uint8_t current_el() const = 0;
    virtual void halt() = 0;

    virtual void switch_context(CpuContext** old_ctx, CpuContext* new_ctx) = 0;
    virtual void switch_kernel_context(KernelContext* prev, const KernelContext* next) noexcept = 0;
    virtual void init_user_kstack(KernelContext& kctx, uintptr_t kstack_top,
                                  const CpuContext& user_ctx) const noexcept = 0;

    // --- Cache Operations ---
    virtual void flush_dcache_range(uintptr_t virt_addr, size_t size) noexcept = 0;
    virtual void invalidate_icache() noexcept = 0;

    // --- Execution Context & ABI Register Accessors ---
    virtual void init_user_context(CpuContext& ctx, uintptr_t entry_point, uintptr_t user_sp,
                                   uint64_t arg0, uint64_t arg1) const noexcept = 0;
    virtual int64_t enter_user_mode(uintptr_t entry_point, uintptr_t user_sp) noexcept = 0;
    virtual int64_t enter_user_context(const CpuContext& ctx) noexcept = 0;
    [[noreturn]] virtual void return_to_kernel(int64_t exit_code) noexcept = 0;

    virtual uint64_t get_syscall_number(const CpuContext& ctx) const noexcept = 0;
    virtual uint64_t get_syscall_arg(const CpuContext& ctx, size_t index) const noexcept = 0;
    virtual void set_syscall_return(CpuContext& ctx, int64_t value) const noexcept = 0;
    virtual void set_user_stack_pointer(CpuContext& ctx, uintptr_t user_sp) const noexcept = 0;
    virtual void set_user_tls_pointer(CpuContext& ctx, uintptr_t tls) const noexcept = 0;
    virtual uintptr_t get_user_tls_pointer(const CpuContext& ctx) const noexcept = 0;

    // --- Signal Frame & Register Accessors ---
    virtual uint64_t get_reg(const CpuContext& ctx, size_t index) const noexcept = 0;
    virtual void set_reg(CpuContext& ctx, size_t index, uint64_t value) const noexcept = 0;
    virtual uintptr_t get_user_stack_pointer(const CpuContext& ctx) const noexcept = 0;
    virtual uintptr_t get_user_pc(const CpuContext& ctx) const noexcept = 0;
    virtual void set_user_pc(CpuContext& ctx, uintptr_t program_counter) const noexcept = 0;
    virtual uint64_t get_user_pstate(const CpuContext& ctx) const noexcept = 0;
    virtual void set_user_pstate(CpuContext& ctx, uint64_t pstate) const noexcept = 0;
    virtual uint64_t sanitize_user_pstate(uint64_t pstate) const noexcept = 0;
    virtual void save_fp_state(const CpuContext& ctx, uint64_t& out_fpcr, uint64_t& out_fpsr,
                               uint64_t* out_q64) const noexcept = 0;
    virtual void restore_fp_state(CpuContext& ctx, uint64_t fpcr, uint64_t fpsr,
                                  const uint64_t* in_q64) const noexcept = 0;
    virtual void set_single_step(CpuContext& ctx, bool enable) const noexcept = 0;
    virtual void write_sigreturn_trampoline(uint32_t* dst_words,
                                            size_t max_words) const noexcept = 0;

    // --- Memory Barriers & IRQ Polling ---
    virtual void memory_barrier() const noexcept = 0;
    virtual void read_barrier() const noexcept = 0;
    virtual void write_barrier() const noexcept = 0;
    virtual void io_barrier() const noexcept = 0;
    virtual void poll_interrupts_once() noexcept = 0;

    // --- SMP & Per-CPU Primitives ---
    virtual uint32_t cpu_id() const noexcept = 0;
    virtual uint64_t hardware_cpu_id() const noexcept = 0;
    virtual void set_per_cpu_pointer(uintptr_t ptr) noexcept = 0;
    virtual uintptr_t get_per_cpu_pointer() const noexcept = 0;
    virtual void cpu_relax() const noexcept = 0;
    virtual void send_event() const noexcept = 0;
    virtual void send_ipi(uint32_t target_cpu_mask, IpiVector vector) noexcept = 0;
};

CpuControl& get_cpu() noexcept;
PlatformInfo get_platform_info() noexcept;
void set_platform_memory(uintptr_t ram_base, size_t ram_size) noexcept;

} // namespace HAL