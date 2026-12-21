// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/PerCpu.hpp"
#include "core/log.hpp"
#include "cpu_context.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/targets/qemu_virt/gicv2.hpp"
#include "hal/targets/qemu_virt/timer.hpp"
#include "hal/trap.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>

extern "C" {
void aarch64_handle_sync_exception(HAL::CpuContext* ctx, uint64_t esr, uint64_t far) noexcept;
void aarch64_handle_irq_exception(HAL::CpuContext* ctx) noexcept;
void aarch64_handle_invalid_exception(HAL::CpuContext* ctx, uint64_t type) noexcept;
[[noreturn]] void return_to_kernel(int64_t exit_code) noexcept;
void* memcpy(void* dest, const void* src, size_t count) noexcept;
}

namespace {

constexpr bool ENABLE_REGISTER_DUMP = false;
constexpr uint64_t TABLE_ADDR_MASK = 0x000FFFFFFFFFF000ULL;
constexpr uint64_t DESC_UXN = 1ULL << 54U;
constexpr uint64_t DESC_COW = 1ULL << 55U;
constexpr uint64_t PTE_DEMAND_ZERO = 1ULL << 56U;
constexpr uint64_t PTE_DZ_FLAGS_SHIFT = 8U;
constexpr uint64_t PTE_DZ_FLAGS_MASK = 0xFFULL << PTE_DZ_FLAGS_SHIFT;

void print_str(const char* str) noexcept {
    size_t len = 0;
    while (str[len] != '\0') {
        len++;
    }
    HAL::get_console().write(str, len);
}

void print_hex64(uint64_t val) noexcept {
    char buf[19] = "0x0000000000000000";
    const char hex_chars[] = "0123456789ABCDEF";
    for (int i = 17; i >= 2; --i) {
        buf[i] = hex_chars[val & 0xFU];
        val >>= 4U;
    }
    print_str(buf);
}

void dump_registers(const AArch64CpuContext* arch_ctx) noexcept {
    if constexpr (!ENABLE_REGISTER_DUMP) {
        (void)arch_ctx;
        return;
    }

    if (arch_ctx == nullptr) {
        return;
    }

    print_str("\r\n================ CPU REGISTER DUMP ================\r\n");
    for (int i = 0; i < 31; i += 2) {
        print_str("  X");
        if (i < 10) {
            print_str("0");
        }
        HAL::get_console().putc(static_cast<char>('0' + (i % 10)));
        print_str(": ");
        print_hex64(arch_ctx->x[i]);
        print_str("   ");

        if (i + 1 < 31) {
            print_str("X");
            if (i + 1 < 10) {
                print_str("0");
            }
            HAL::get_console().putc(static_cast<char>('0' + ((i + 1) % 10)));
            print_str(": ");
            print_hex64(arch_ctx->x[i + 1]);
        }
        print_str("\r\n");
    }
    print_str("  SP_EL0  : ");
    print_hex64(arch_ctx->sp_el0);
    print_str("\r\n  ELR_EL1 : ");
    print_hex64(arch_ctx->elr_el1);
    print_str("\r\n  SPSR_EL1: ");
    print_hex64(arch_ctx->spsr_el1);
    print_str("\r\n===================================================\r\n");
}

} // namespace

extern "C" {

void aarch64_handle_irq_exception(HAL::CpuContext* ctx) noexcept {
    const uint32_t raw_iar = HAL::QemuVirt::GicV2::acknowledge_irq_raw();
    const uint32_t irq = raw_iar & 0x3FFU;
    if (irq >= Kernel::Drivers::IRQ::SPURIOUS_IRQ_THRESHOLD) {
        return; // Spurious interrupt (1020..1023) — must not write EOIR
    }

    auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(ctx);
    const bool from_user = (arch_ctx != nullptr) && ((arch_ctx->spsr_el1 & 0x0FU) == 0U);
    auto& per_cpu = Kernel::Core::PerCpu::current();

    if (irq < 16U) {
        per_cpu.inc_ipi_count();
        HAL::QemuVirt::GicV2::end_of_interrupt_raw(raw_iar);
        if (irq == static_cast<uint32_t>(HAL::IpiVector::Stop)) {
            HAL::get_cpu().disable_interrupts();
            while (true) {
                HAL::get_cpu().halt();
            }
        }
        (void)Kernel::Drivers::IRQ::GicV2::dispatch_irq(irq);
        return;
    }

    if (irq == HAL::QemuVirt::TIMER_PPI_IRQ) {
        HAL::QemuVirt::GenericTimer::reload();
        HAL::QemuVirt::GicV2::end_of_interrupt_raw(raw_iar);
        per_cpu.inc_timer_ticks();
        if (per_cpu.cpu_id() == 0U && from_user) {
            const uint64_t tk = Kernel::Scheduler::timer_ticks();
            if (tk >= 4500ULL && tk <= 4600ULL && (tk % 10ULL) == 0ULL) {
                const auto* const cur = Kernel::Process::Process::current();
                if (cur != nullptr) {
                    Kernel::Log::info("prof", "t={} pid={} comm={} elr={:x} lr={:x}", tk,
                                      cur->pid(), cur->comm(), Kernel::Log::hex(arch_ctx->elr_el1),
                                      Kernel::Log::hex(arch_ctx->x[30]));
                }
            }
        }
        Kernel::Scheduler::on_timer_tick(from_user);
        return;
    }

    (void)Kernel::Drivers::IRQ::GicV2::dispatch_irq(irq);

    if (from_user) {
        Kernel::Process::deliver_pending_signals(*ctx);
    }

    HAL::QemuVirt::GicV2::end_of_interrupt_raw(raw_iar);
}

void aarch64_handle_sync_exception(HAL::CpuContext* ctx, uint64_t esr, uint64_t far) noexcept {
    const uint32_t eclass = static_cast<uint32_t>((esr >> 26U) & 0x3FU); // Exception Class (EC)
    auto* const arch_ctx = reinterpret_cast<AArch64CpuContext*>(ctx);

    switch (eclass) {
    case 0x15U: { // SVC in AArch64
        HAL::TrapFrame frame{.type = HAL::TrapType::Syscall, .error_code = esr, .context = ctx};
        HAL::get_trap_dispatcher().handle_trap(frame);
        if (ctx != nullptr) {
            Kernel::Process::deliver_pending_signals(*ctx);
        }
        return;
    }

    case 0x20U: // Instruction Abort from Lower EL
    case 0x21U: // Instruction Abort from Current EL
    case 0x24U: // Data Abort from Lower EL
    case 0x25U: // Data Abort from Current EL
    {
        if (eclass == 0x24U || eclass == 0x20U) {
            const uint32_t fsc = static_cast<uint32_t>(esr & 0x3FU);
            const bool is_translation_fault = (fsc & 0x3CU) == 0x04U; // Levels 0..3 (0x04..0x07)
            const bool is_perm_fault = (fsc & 0x3CU) == 0x0CU;        // Levels 0..3 (0x0C..0x0F)
            const bool is_write = (esr & (1ULL << 6U)) != 0ULL;       // WnR bit
            const bool far_valid = (esr & (1ULL << 10U)) == 0ULL;     // FnV == 0

            if (far_valid &&
                (is_translation_fault || (eclass == 0x24U && is_perm_fault && is_write))) {
                struct OptionalVmLockGuard {
                    Kernel::Sync::IrqSpinLock* lock{nullptr};
                    bool irq_was_enabled{false};
                    OptionalVmLockGuard(Kernel::Process::Process* proc,
                                        uintptr_t current_root) noexcept {
                        if (proc != nullptr && proc->address_space().root_paddr() == current_root) {
                            lock = &proc->vm_lock();
                            irq_was_enabled = lock->lock_irqsave();
                        }
                    }
                    ~OptionalVmLockGuard() noexcept {
                        if (lock != nullptr) {
                            lock->unlock_irqrestore(irq_was_enabled);
                        }
                    }
                    OptionalVmLockGuard(const OptionalVmLockGuard&) = delete;
                    OptionalVmLockGuard& operator=(const OptionalVmLockGuard&) = delete;
                    OptionalVmLockGuard(OptionalVmLockGuard&&) = delete;
                    OptionalVmLockGuard& operator=(OptionalVmLockGuard&&) = delete;
                };

                const uintptr_t current_root = HAL::AddressSpaceBackend::current_root_paddr();
                auto* const cur_proc = Kernel::Process::Process::current();
                const OptionalVmLockGuard vm_guard(cur_proc, current_root);

                // 1. Lazy Demand-Zero & File-Backed Translation Fault Resolution
                if (is_translation_fault) {
                    uint64_t raw_pte = 0ULL;
                    HAL::PageFlags intended_flags = HAL::PageFlags::None;
                    bool is_demand_zero = false;
                    bool is_file_backed = false;

                    const bool has_pte =
                        HAL::AddressSpaceBackend::query_pte_flags(current_root, far, raw_pte);
                    if (has_pte && (raw_pte & 1ULL) != 0ULL) {
                        // Another thread in this process already mapped the page under vm_lock.
                        const bool write_ok = !is_write || ((raw_pte & (1ULL << 7U)) == 0ULL);
                        const bool exec_ok = (eclass != 0x20U) || ((raw_pte & DESC_UXN) == 0ULL);
                        if (write_ok && exec_ok) {
                            asm volatile("dsb ish\n\tisb" ::: "memory");
                            return;
                        }
                    } else if (has_pte && ((raw_pte & PTE_DEMAND_ZERO) != 0ULL)) {
                        intended_flags = static_cast<HAL::PageFlags>(
                            (raw_pte & PTE_DZ_FLAGS_MASK) >> PTE_DZ_FLAGS_SHIFT);
                        is_demand_zero = true;
                    } else if (cur_proc != nullptr &&
                               cur_proc->address_space().root_paddr() == current_root) {
                        const Kernel::MM::Vma* const vma = cur_proc->address_space().find_vma(far);
                        if (vma != nullptr && vma->is_anonymous()) {
                            intended_flags = vma->page_flags;
                            is_demand_zero = true;
                        } else if (vma != nullptr && vma->is_file_backed()) {
                            is_file_backed = true;
                        }
                    }

                    if (is_demand_zero) {
                        const bool perm_ok =
                            HAL::has_flag(intended_flags, HAL::PageFlags::User) &&
                            (eclass != 0x20U ||
                             HAL::has_flag(intended_flags, HAL::PageFlags::Execute)) &&
                            (!is_write || HAL::has_flag(intended_flags, HAL::PageFlags::Write));

                        if (perm_ok) {
                            const uintptr_t new_paddr = Kernel::MM::alloc_frame();
                            if (new_paddr != 0U) {
                                auto* const dst_kva =
                                    reinterpret_cast<void*>(Kernel::MM::phys_to_virt(new_paddr));
                                __builtin_memset(dst_kva, 0, Arch::AArch64::PAGE_SIZE);
                                HAL::get_cpu().flush_dcache_range(
                                    reinterpret_cast<uintptr_t>(dst_kva), Arch::AArch64::PAGE_SIZE);

                                if (HAL::AddressSpaceBackend::map_user_page(
                                        current_root, far, new_paddr, intended_flags)) {
                                    if (HAL::has_flag(intended_flags, HAL::PageFlags::Execute)) {
                                        HAL::get_cpu().invalidate_icache();
                                    }
                                    return; // Resume user execution; faulting instruction retries
                                }
                                Kernel::MM::free_frame(new_paddr);
                            }
                        }
                    } else if (is_file_backed) {
                        uintptr_t resolved_paddr = 0U;
                        if (Kernel::MM::AddressSpace::resolve_file_backed_page(
                                current_root, far, is_write, eclass == 0x20U, resolved_paddr)) {
                            return; // Resume user execution; faulting instruction retries
                        }
                    }
                }

                // 2. Copy-on-Write (CoW) Write Permission Fault Resolution
                if (eclass == 0x24U && is_write && (is_perm_fault || is_translation_fault)) {
                    uint64_t raw_pte = 0ULL;

                    if (HAL::AddressSpaceBackend::query_pte_flags(current_root, far, raw_pte)) {
                        if ((raw_pte & 1ULL) != 0ULL && (raw_pte & (1ULL << 7U)) == 0ULL &&
                            (raw_pte & DESC_COW) == 0ULL) {
                            // Another thread already resolved CoW to writable.
                            asm volatile("dsb ish\n\tisb" ::: "memory");
                            return;
                        }
                        if ((raw_pte & DESC_COW) != 0ULL) {
                            const uintptr_t fault_paddr = raw_pte & TABLE_ADDR_MASK;
                            Kernel::MM::Page* const page = Kernel::MM::page_from_paddr(fault_paddr);

                            if (page != nullptr) {
                                HAL::PageFlags user_rw_flags = HAL::PageFlags::User |
                                                               HAL::PageFlags::Read |
                                                               HAL::PageFlags::Write;
                                if ((raw_pte & DESC_UXN) == 0ULL) {
                                    user_rw_flags |= HAL::PageFlags::Execute;
                                }
                                if (((raw_pte >> 2U) & 0x7ULL) == 0ULL) {
                                    user_rw_flags |= HAL::PageFlags::Device;
                                } else {
                                    user_rw_flags |= HAL::PageFlags::Cacheable;
                                }

                                bool cow_resolved = false;
                                if (page->has_shared_refs()) {
                                    const uintptr_t new_paddr = Kernel::MM::alloc_frame();
                                    if (new_paddr != 0U) {
                                        auto* const dst_kva = reinterpret_cast<void*>(
                                            Kernel::MM::phys_to_virt(new_paddr));
                                        const auto* const src_kva = reinterpret_cast<const void*>(
                                            Kernel::MM::phys_to_virt(fault_paddr));
                                        memcpy(dst_kva, src_kva, Arch::AArch64::PAGE_SIZE);
                                        HAL::get_cpu().flush_dcache_range(
                                            reinterpret_cast<uintptr_t>(dst_kva),
                                            Arch::AArch64::PAGE_SIZE);

                                        if (HAL::AddressSpaceBackend::remap_user_page(
                                                current_root, far, new_paddr, user_rw_flags)) {
                                            Kernel::MM::page_put(fault_paddr);
                                            cow_resolved = true;
                                        } else {
                                            Kernel::MM::free_frame(new_paddr);
                                        }
                                    }
                                } else {
                                    cow_resolved = HAL::AddressSpaceBackend::remap_user_page(
                                        current_root, far, fault_paddr, user_rw_flags);
                                }

                                if (cow_resolved) {
                                    asm volatile("dsb ish\n\t"
                                                 "tlbi vaae1is, %0\n\t"
                                                 "dsb ish\n\t"
                                                 "isb" ::"r"(far >> 12U)
                                                 : "memory");
                                    if (HAL::has_flag(user_rw_flags, HAL::PageFlags::Execute)) {
                                        HAL::get_cpu().invalidate_icache();
                                    }
                                    return; // Resume user execution; faulting instruction retries
                                }
                            }
                        }
                    }
                }
            }
        }

        Kernel::Log::warn(
            "trap",
            "Data/Instruction Abort Trap Captured! FAR={:x} ESR={:x} ELR={:x} LR={:x} PID={}",
            Kernel::Log::hex(far), Kernel::Log::hex(esr),
            Kernel::Log::hex(arch_ctx != nullptr ? arch_ctx->elr_el1 : 0ULL),
            Kernel::Log::hex(arch_ctx != nullptr ? arch_ctx->x[30] : 0ULL),
            Kernel::Process::Process::current() != nullptr
                ? Kernel::Process::Process::current()->pid()
                : 0U);

        if (!Kernel::Log::is_console_muted()) {
            dump_registers(arch_ctx);
        }

        if (arch_ctx != nullptr && (arch_ctx->spsr_el1 & 0x0FU) == 0U) {
            Kernel::Log::warn("trap", "Terminating faulting EL0 process.");
            if (Kernel::Process::Process::current() != nullptr) {
                Kernel::Process::exit_current_process(-1);
            }
            return_to_kernel(-1);
        }

        if (arch_ctx != nullptr) {
            if (eclass == 0x21U) {
                Kernel::Log::warn("trap",
                                  "EL1 Instruction Fault detected! Returning to caller via LR...");
                arch_ctx->elr_el1 = arch_ctx->x[30];
                return;
            }

            Kernel::Log::warn("trap",
                              "EL1 Fault detected! Advancing ELR_EL1 past faulting instruction...");
            arch_ctx->elr_el1 += 4U;
        }
        return;
    }
    case 0x32U:   // Software Step from lower EL (AArch64)
    case 0x3CU: { // BRK instruction in AArch64
        if (ctx != nullptr) {
            HAL::get_cpu().set_single_step(*ctx, false);
            if (auto* const cur = Kernel::Process::Process::current(); cur != nullptr) {
                const uint64_t trap_bit = 1ULL << (Kernel::Process::SIG_TRAP - 1U);
                const bool blocked = (cur->signals().blocked() & trap_bit) != 0ULL;
                const uint64_t handler = cur->signals().action(Kernel::Process::SIG_TRAP).handler;
                if (eclass == 0x3CU && (blocked || handler == Kernel::Process::KERNEL_SIG_IGN)) {
                    // Match Linux force_sig(SIGTRAP): a blocked or ignored EL0 BRK must
                    // terminate instead of re-executing at the same ELR_EL1 indefinitely.
                    cur->signals().unblock(trap_bit);
                    Kernel::Process::SigAction dfl{};
                    dfl.handler = Kernel::Process::KERNEL_SIG_DFL;
                    (void)cur->signals().set_action(Kernel::Process::SIG_TRAP, dfl);
                }
                Kernel::Process::send_signal(*cur, Kernel::Process::SIG_TRAP);
                Kernel::Process::deliver_pending_signals(*ctx);
            }
        }
        return;
    }
    default: {
        print_str("\r\n[PANIC] Unhandled Synchronous Exception! EC=");
        print_hex64(eclass);
        print_str(" ESR_EL1=");
        print_hex64(esr);
        print_str(" FAR_EL1=");
        print_hex64(far);
        print_str(" ELR_EL1=");
        print_hex64(arch_ctx != nullptr ? arch_ctx->elr_el1 : 0ULL);
        print_str(" CPU=");
        print_hex64(Kernel::Core::PerCpu::current_cpu_id());
        print_str("\r\n");

        dump_registers(arch_ctx);

        if (arch_ctx != nullptr && (arch_ctx->spsr_el1 & 0x0FU) == 0U) {
            print_str("[TRAP] Terminating faulting EL0 process.\r\n");
            if (Kernel::Process::Process::current() != nullptr) {
                Kernel::Process::exit_current_process(-1);
            }
            return_to_kernel(-1);
        }

        while (true) {
            HAL::get_cpu().halt();
        }
    }
    }
}

void aarch64_handle_invalid_exception(HAL::CpuContext* ctx, uint64_t type) noexcept {
    constexpr const char* type_names[] = {"Unknown",
                                          "Current EL SP0 IRQ",
                                          "Current EL SP0 FIQ",
                                          "Current EL SP0 SError",
                                          "Unknown",
                                          "Current EL SPx IRQ",
                                          "Current EL SPx FIQ",
                                          "Current EL SPx SError",
                                          "Unknown",
                                          "Lower EL AArch64 IRQ",
                                          "Lower EL AArch64 FIQ",
                                          "Lower EL AArch64 SError",
                                          "Lower EL AArch32 Sync",
                                          "Lower EL AArch32 IRQ",
                                          "Lower EL AArch32 FIQ",
                                          "Lower EL AArch32 SError"};

    const auto* const arch_ctx = reinterpret_cast<const AArch64CpuContext*>(ctx);

    print_str("\r\n[PANIC] Invalid/Async Trap Captured: ");
    if (type < 16U) {
        print_str(type_names[type]);
    } else {
        print_hex64(type);
    }
    print_str("\r\n");

    dump_registers(arch_ctx);

    if (arch_ctx != nullptr && (arch_ctx->spsr_el1 & 0x0FU) == 0U) {
        print_str("[TRAP] Terminating faulting EL0 process.\r\n");
        if (Kernel::Process::Process::current() != nullptr) {
            Kernel::Process::exit_current_process(-3);
        }
        return_to_kernel(-3);
    }

    Kernel::Scheduler::stop_other_cpus();
    while (true) {
        HAL::get_cpu().halt();
    }
}

} // extern "C"