<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 17 — SMP Architecture & Lock-Ordering Rules

Milo supports symmetric multiprocessing (SMP) up to `Kernel::Core::MAX_CPUS = 8U` cores on AArch64 (`virt`, `cortex-a57` / `cortex-a53`) via FDT CPU/PSCI discovery, GICv2 Software Generated Interrupts (SGIs), per-CPU state, and an `IrqSpinLock`-synchronized scheduler and kernel core.

---

## 1. SMP Boot Flow

1. **Bootstrap Processor (BSP, `cpu_id = 0`):**
   * `kmain` parses the DTB via `Kernel::Boot::parse_fdt()` to extract `CpuTopology` (`mpidrs[MAX_CPUS]`, `count`, and `PsciMethod::Hvc` / `Smc`).
   * `Kernel::Core::PerCpu::init_bsp(bsp_mpidr)` initializes slot `0`, marks it online, and binds `TPIDR_EL1` to `&g_per_cpu[0]`.
   * Stage 7 initializes `GicV2`, the 100 Hz ARM Generic Timer (PPI 30), and `Kernel::Scheduler::init()`.
   * `HAL::Platform::boot_secondary_cpus(cpu_topo)` allocates a 16 KiB boot stack (`g_secondary_stacks`) per secondary core, flushes `g_secondary_stack_tops[cpu_id]` to PoC, and invokes PSCI `CPU_ON` (`0xC4000003`) with physical entry `secondary_entry` (`arch/aarch64-linux-gnu/boot.s`).

2. **Secondary Cores (`cpu_id = 1..N-1`):**
   * `secondary_entry` enables FP/SIMD (`CPACR_EL1.FPEN = 0b11`), installs `VBAR_EL1`, loads `g_secondary_stack_tops[cpu_id]`, and branches to `secondary_cpu_entry(cpu_id)` (`arch/aarch64-linux-gnu/cpu.cpp`).
   * `aarch64_activate_secondary_mmu()` enables the MMU sharing the kernel's `g_ttbr0_l0` and `g_ttbr1_l0` tables.
   * `PerCpu::init_secondary(cpu_id, hw_mpidr, stack_top)` marks the core online (with acquire/release ordering) and binds `TPIDR_EL1`.
   * `GicV2::init_secondary_cpu()` enables the core's GICC interface, SGIs `0..15`, and Timer PPI 30.
   * The core enables its per-CPU 100 Hz timer and enters `Kernel::Scheduler::secondary_idle_loop()`.

---

## 2. `PerCpu` Execution State

`Kernel::Core::PerCpu` (`kernel/core/PerCpu.hpp`) is 64-byte cache-line-aligned and indexed by `TPIDR_EL1` on AArch64 (or a `thread_local` pointer in `tests/host/mocks/host_hal.cpp`):

| Field | Purpose |
| :--- | :--- |
| `m_cpu_id`, `m_mpidr` | Logical CPU index (`0..MAX_CPUS-1`) and hardware `MPIDR_EL1`. |
| `m_online`, `m_is_idle` | Atomic online/idle flags used by PSCI bring-up and reschedule IPIs. |
| `m_current_process` | Currently running `Process*` on this core (`Process::current()`). |
| `m_prev_switched_out` | Outgoing `Process*` whose `m_on_cpu` flag is cleared in `finish_switch()`. |
| `m_in_schedule`, `m_holds_sched_lock` | Per-CPU scheduler re-entrancy guard and post-switch lock handoff state. |
| `m_timer_ticks`, `m_ipi_count` | Atomic per-CPU timer and SGI counters exposed in `/proc/stat`. |

---

## 3. Lock Hierarchy & Concurrency Rules

All spinlocks live in `kernel/sync/SpinLock.hpp`:
* `Kernel::Sync::SpinLock`: fair FIFO ticket spinlock using `__atomic_*` builtins and `cpu_relax()` / `send_event()` (`yield` / `sev` on AArch64).
* `Kernel::Sync::IrqSpinLock` / `IrqSpinLockGuard`: masks local IRQs (`DAIF.I`) before acquiring `SpinLock` and restores prior IRQ state on release.

### Mandatory Invariants
1. **Always use `IrqSpinLock`** for any lock that may be acquired in an interrupt handler or syscall/IRQ-shared path.
2. **Outer-to-inner lock order (never acquire an outer lock while holding an inner lock):**
   `Process / VFS / FdTable` → `AddressSpace / PageCache` → `Scheduler (g_sched_lock) / WaitQueue` → `PFA / KernelHeap` → `Console / GICv2 / Drivers`
3. **Strictly non-recursive:** re-acquiring a ticket `SpinLock` on the same CPU deadlocks; use internal `*_locked` helpers when composing locked operations.
4. **Never sleep or call `Scheduler::schedule()` while holding a spinlock:** `WaitQueue::sleep()`, `WaitQueue::sleep_if()`, `Pipe`, `Futex`, `InputQueue`, and `VirtioBlkDevice` drop their locks before calling `schedule()` or `wake_*()`.
5. **Post-switch stack handoff:** `Scheduler::schedule()` holds `g_sched_lock` across `cpu_switch_context()` and keeps `prev->is_on_cpu() == true` until `Scheduler::finish_switch()` runs on the *next* stack (`user_first_entry`, `kernel_thread_trampoline`, or `schedule()` return), preventing another CPU from resuming or freeing a stack still in use.

---

## 4. IPI Vectors & TLB Shootdown

`HAL::IpiVector` (`kernel/hal/cpu.hpp`) maps directly to GICv2 SGIs `0..3` (`GicV2::send_sgi()`):

| Vector | Value | Purpose |
| :--- | :---: | :--- |
| `IpiVector::Reschedule` | `0` | Sent by `Scheduler::enqueue()` when another online CPU is idle (`m_is_idle`). |
| `IpiVector::TlbShootdown` | `1` | Reserved SGI vector for software TLB shootdowns (AArch64 uses hardware `tlbi vaae1is` / `vmalle1is` + `dsb ish`). |
| `IpiVector::Stop` | `2` | Sent by `Scheduler::stop_other_cpus()` on fatal kernel panics/traps to halt secondary cores cleanly. |
| `IpiVector::CallFunction` | `3` | Reserved for cross-CPU synchronous function calls. |

---

## 5. Userspace Visibility & `QEMU_SMP` Usage

* **`/proc/cpuinfo` & `/proc/stat`:** `kernel/fs/procfs/procfs.cpp` enumerates all `PerCpu::online_count()` CPUs and reports per-CPU timer ticks (`cpu0..cpuN`).
* **`sched_getaffinity` / `sched_setaffinity`:** `kernel/syscalls/ProcessControlSyscalls.cpp` returns the live online CPU bitmask (`0xF` for 4 CPUs), enabling `nproc` and `make -j4`.
* **Running QEMU with multiple cores:**
  ```bash
  make run QEMU_SMP=4
  ```
* **Automated SMP verification:**
  ```bash
  # Run the dedicated 4-core SMP stage (test cpu, /proc/cpuinfo, stress_milo --stage smp, glibc_abi_test, parallel subshells)
  python3 scripts/verify_qemu_microkernel.py --stage smp

  # Run the full QEMU verification suite with 4 vCPUs
  python3 scripts/verify_qemu_microkernel.py --smp 4
  ```
