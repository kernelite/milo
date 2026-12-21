// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

.section .text.boot
.balign 4

// ==========================================================================
// Kernel Entry Point (Executed at 0x40080000)
// ==========================================================================
.global _start
_start:
    // 1. Enable SIMD / Floating-Point access in EL1 and EL0 (CPACR_EL1.FPEN = 0b11)
    mrs     x1, cpacr_el1
    orr     x1, x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb

    // 2. Install Exception Vector Table into VBAR_EL1
    adrp    x1, vector_table
    add     x1, x1, :lo12:vector_table
    msr     vbar_el1, x1
    isb

    // 3. Setup initial kernel stack pointer
    adrp    x1, boot_stack_top
    add     x1, x1, :lo12:boot_stack_top
    mov     sp, x1

    // 4. Pass DTB physical address (received in x0 from bootloader) to kmain
    bl      kmain

1:  wfe
    b       1b

// ==========================================================================
// Secondary CPU Entry Point (Invoked by PSCI CPU_ON with MMU off, x0 = cpu_id)
// ==========================================================================
.global secondary_entry
secondary_entry:
    // 1. Enable SIMD / Floating-Point access in EL1 and EL0 (CPACR_EL1.FPEN = 0b11)
    mrs     x1, cpacr_el1
    orr     x1, x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb

    // 2. Install Exception Vector Table into VBAR_EL1
    adrp    x1, vector_table
    add     x1, x1, :lo12:vector_table
    msr     vbar_el1, x1
    isb

    // 3. Load this CPU's dedicated physical boot stack from g_secondary_stack_tops[cpu_id]
    adrp    x1, g_secondary_stack_tops
    add     x1, x1, :lo12:g_secondary_stack_tops
    ldr     x2, [x1, x0, lsl #3]
    mov     sp, x2

    // 4. Enter C++ secondary CPU bring-up (x0 = cpu_id)
    bl      secondary_cpu_entry

2:  wfe
    b       2b

// ==========================================================================
// AArch64 Exception Vector Table
// ==========================================================================
.section .text.vectors
.balign 2048
.global vector_table
vector_table:
    // --- Current EL with SP0 ---
    .balign 128
    mov x9, #0; b trap_invalid_common
    .balign 128
    mov x9, #1; b trap_invalid_common
    .balign 128
    mov x9, #2; b trap_invalid_common
    .balign 128
    mov x9, #3; b trap_invalid_common

    // --- Current EL with SPx ---
    .balign 128
    b trap_sync_common
    .balign 128
    b trap_irq_common
    .balign 128
    mov x9, #6; b trap_invalid_common
    .balign 128
    mov x9, #7; b trap_invalid_common

    // --- Lower EL using AArch64 ---
    .balign 128
    b trap_sync_common
    .balign 128
    b trap_irq_common
    .balign 128
    mov x9, #10; b trap_invalid_common
    .balign 128
    mov x9, #11; b trap_invalid_common

    // --- Lower EL using AArch32 ---
    .balign 128
    mov x9, #12; b trap_invalid_common
    .balign 128
    mov x9, #13; b trap_invalid_common
    .balign 128
    mov x9, #14; b trap_invalid_common
    .balign 128
    mov x9, #15; b trap_invalid_common

// ==========================================================================
// Exception Trap Vector Common Dispatchers
// ==========================================================================
.text
.balign 4

.macro save_trap_frame
    sub     sp, sp, #816
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30,      [sp, #240]

    mrs     x0, sp_el0
    str     x0, [sp, #248]
    mrs     x1, elr_el1
    str     x1, [sp, #256]
    mrs     x2, spsr_el1
    str     x2, [sp, #264]
    mrs     x3, tpidr_el0
    str     x3, [sp, #272]
    mrs     x0, fpcr
    str     x0, [sp, #280]
    mrs     x1, fpsr
    str     x1, [sp, #288]

    stp     q0,  q1,  [sp, #304]
    stp     q2,  q3,  [sp, #336]
    stp     q4,  q5,  [sp, #368]
    stp     q6,  q7,  [sp, #400]
    stp     q8,  q9,  [sp, #432]
    stp     q10, q11, [sp, #464]
    stp     q12, q13, [sp, #496]
    stp     q14, q15, [sp, #528]
    stp     q16, q17, [sp, #560]
    stp     q18, q19, [sp, #592]
    stp     q20, q21, [sp, #624]
    stp     q22, q23, [sp, #656]
    stp     q24, q25, [sp, #688]
    stp     q26, q27, [sp, #720]
    stp     q28, q29, [sp, #752]
    stp     q30, q31, [sp, #784]
.endm

trap_sync_common:
    save_trap_frame

    mov     x0, sp              // arg1: HAL::CpuContext* ctx
    mrs     x1, esr_el1         // arg2: uint64_t esr
    mrs     x2, far_el1         // arg3: uint64_t far
    bl      aarch64_handle_sync_exception
    b       user_trap_exit

trap_irq_common:
    save_trap_frame

    mov     x0, sp              // arg1: HAL::CpuContext* ctx
    bl      aarch64_handle_irq_exception

.global user_trap_exit
user_trap_exit:
    ldp     q0,  q1,  [sp, #304]
    ldp     q2,  q3,  [sp, #336]
    ldp     q4,  q5,  [sp, #368]
    ldp     q6,  q7,  [sp, #400]
    ldp     q8,  q9,  [sp, #432]
    ldp     q10, q11, [sp, #464]
    ldp     q12, q13, [sp, #496]
    ldp     q14, q15, [sp, #528]
    ldp     q16, q17, [sp, #560]
    ldp     q18, q19, [sp, #592]
    ldp     q20, q21, [sp, #624]
    ldp     q22, q23, [sp, #656]
    ldp     q24, q25, [sp, #688]
    ldp     q26, q27, [sp, #720]
    ldp     q28, q29, [sp, #752]
    ldp     q30, q31, [sp, #784]

    ldr     x0, [sp, #280]
    msr     fpcr, x0
    ldr     x1, [sp, #288]
    msr     fpsr, x1
    ldr     x0, [sp, #248]
    msr     sp_el0, x0
    ldr     x1, [sp, #256]
    msr     elr_el1, x1
    ldr     x2, [sp, #264]
    msr     spsr_el1, x2
    ldr     x3, [sp, #272]
    msr     tpidr_el0, x3

    ldp     x0,  x1,  [sp, #0]
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30,      [sp, #240]
    add     sp, sp, #816
    eret

trap_invalid_common:
    save_trap_frame

    mov     x0, sp              // arg1: HAL::CpuContext* ctx
    mov     x1, x9              // arg2: uint64_t type
    bl      aarch64_handle_invalid_exception
    b       user_trap_exit

// ==========================================================================
// EL1 Kernel Context Switch: cpu_switch_context(KernelContext* prev, const KernelContext* next)
// ==========================================================================
.global cpu_switch_context
cpu_switch_context:
    cbz     x0, 1f
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    stp     x23, x24, [x0, #32]
    stp     x25, x26, [x0, #48]
    stp     x27, x28, [x0, #64]
    stp     x29, x30, [x0, #80]
    mov     x2, sp
    str     x2,       [x0, #96]
1:
    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]
    ldp     x27, x28, [x1, #64]
    ldp     x29, x30, [x1, #80]
    ldr     x2,       [x1, #96]
    mov     sp, x2
    ret

// ==========================================================================
// EL0 First-Entry Trampoline (releases scheduler lock held across switch)
// ==========================================================================
.global user_first_entry
user_first_entry:
    bl      scheduler_finish_switch
    b       user_trap_exit

// ==========================================================================
// EL1 Kernel Thread Bootstrap Trampoline
// Expects x19 = entry function pointer, x20 = uintptr_t argument
// ==========================================================================
.global kernel_thread_trampoline
kernel_thread_trampoline:
    bl      scheduler_finish_switch
    msr     daifclr, #2         // Unmask IRQs so timer ticks can preempt EL1 worker threads
    isb
    mov     x0, x20             // arg0 = uintptr_t arg
    blr     x19                 // Invoke entry(arg)
    bl      kthread_exit_trampoline

// ==========================================================================
// Legacy EL0 Context Transition Procedures (used by raw HAL::Test hooks)
// ==========================================================================

.global enter_user_mode
enter_user_mode:
    adrp    x2, kernel_ctx
    add     x2, x2, :lo12:kernel_ctx
    stp     x19, x20, [x2, #0]
    stp     x21, x22, [x2, #16]
    stp     x23, x24, [x2, #32]
    stp     x25, x26, [x2, #48]
    stp     x27, x28, [x2, #64]
    stp     x29, x30, [x2, #80]
    mov     x3, sp
    str     x3,       [x2, #96]

    msr     sp_el0, x1
    msr     elr_el1, x0
    mov     x2, #0x0            // EL0t mode
    msr     spsr_el1, x2
    msr     tpidr_el0, xzr

    mov     x0, #0
    mov     x1, #0
    isb
    eret

.global enter_user_context
enter_user_context:
    adrp    x2, kernel_ctx
    add     x2, x2, :lo12:kernel_ctx

    stp     x19, x20, [x2, #0]
    stp     x21, x22, [x2, #16]
    stp     x23, x24, [x2, #32]
    stp     x25, x26, [x2, #48]
    stp     x27, x28, [x2, #64]
    stp     x29, x30, [x2, #80]
    mov     x3, sp
    str     x3,       [x2, #96]

    mov     x9, x0

    ldr     x1, [x9, #248]
    msr     sp_el0, x1
    ldr     x1, [x9, #256]
    msr     elr_el1, x1
    ldr     x1, [x9, #264]
    msr     spsr_el1, x1
    ldr     x1, [x9, #272]
    msr     tpidr_el0, x1
    ldr     x1, [x9, #280]
    msr     fpcr, x1
    ldr     x1, [x9, #288]
    msr     fpsr, x1

    ldp     q0,  q1,  [x9, #304]
    ldp     q2,  q3,  [x9, #336]
    ldp     q4,  q5,  [x9, #368]
    ldp     q6,  q7,  [x9, #400]
    ldp     q8,  q9,  [x9, #432]
    ldp     q10, q11, [x9, #464]
    ldp     q12, q13, [x9, #496]
    ldp     q14, q15, [x9, #528]
    ldp     q16, q17, [x9, #560]
    ldp     q18, q19, [x9, #592]
    ldp     q20, q21, [x9, #624]
    ldp     q22, q23, [x9, #656]
    ldp     q24, q25, [x9, #688]
    ldp     q26, q27, [x9, #720]
    ldp     q28, q29, [x9, #752]
    ldp     q30, q31, [x9, #784]

    ldp     x0,  x1,  [x9, #0]
    ldp     x2,  x3,  [x9, #16]
    ldp     x4,  x5,  [x9, #32]
    ldp     x6,  x7,  [x9, #48]
    ldp     x10, x11, [x9, #80]
    ldp     x12, x13, [x9, #96]
    ldp     x14, x15, [x9, #112]
    ldp     x16, x17, [x9, #128]
    ldp     x18, x19, [x9, #144]
    ldp     x20, x21, [x9, #160]
    ldp     x22, x23, [x9, #176]
    ldp     x24, x25, [x9, #192]
    ldp     x26, x27, [x9, #208]
    ldp     x28, x29, [x9, #224]
    ldr     x30,      [x9, #240]
    ldp     x8,  x9,  [x9, #64]

    isb
    eret

.global return_to_kernel
return_to_kernel:
    adrp    x2, kernel_ctx
    add     x2, x2, :lo12:kernel_ctx
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]
    ldp     x27, x28, [x2, #64]
    ldp     x29, x30, [x2, #80]
    ldr     x3,       [x2, #96]
    mov     sp, x3
    ret

// ==========================================================================
// Test Helpers
// ==========================================================================

.global user_space_code
user_space_code:
    mov     x8, #93             // SYS_EXIT
    mov     x0, #0
    svc     #0

.global trigger_svc_test
trigger_svc_test:
    mov     x8, #93             // SYS_EXIT
    mov     x0, #0
    svc     #0

.global el0_sysreg_test_entry
el0_sysreg_test_entry:
    mrs     x0, sctlr_el1
    mov     x8, #93
    svc     #0

// ==========================================================================
// BSS Storage
// ==========================================================================

.section .bss
.balign 16

.global kernel_ctx
kernel_ctx:
    .skip 112

.balign 16
boot_stack_bottom:
    .skip 16384
boot_stack_top:

.balign 16
.global g_secondary_stack_tops
g_secondary_stack_tops:
    .skip 64                    // 8 x uint64_t stack tops (indexed by cpu_id 0..7)

.balign 16
.global g_secondary_stacks
g_secondary_stacks:
    .skip 131072                // 8 x 16 KiB per-CPU boot stacks