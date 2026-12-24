<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 🛡️ Milo Documentation

**Milo** is a freestanding C++20 microkernel built for **AArch64** (`cortex-a53` / `cortex-a57`) on QEMU `virt`, pairing an architecture-agnostic Hardware Abstraction Layer (`kernel/hal/`) with a Linux AArch64 (`LP64`) syscall/ABI compatibility layer. It executes hardware-independent kernel subsystems natively on the host under `snitch` with ASan/UBSan and coverage instrumentation while also booting full `EL0` user-space binaries and shells on QEMU.

* **Source Repository:** [github.com/kernelite/milo](https://github.com/kernelite/milo)
* **License:** [GNU General Public License v3.0 (GPL-3.0)](https://github.com/kernelite/milo/blob/main/LICENSE)

## Architecture & Engineering Guides

| Guide | Topics Covered |
| :--- | :--- |
| [01 — Architecture Overview](01-architecture-overview.md) | Microkernel privilege boundaries (`EL1` vs. `EL0`), TCB scope, system block diagram, and directory-to-subsystem mapping. |
| [02 — Boot and Initialization](02-boot-and-initialization.md) | Step-by-step AArch64 boot flow, `kmain` bring-up sequence, initial `EL0` user-space execution, and boot sequence diagram. |
| [03 — Memory Management](03-memory-management.md) | Physical/virtual address ranges, `PageFrameAllocator`, `KernelHeap` slab/compound allocator, and `AddressSpace` paging, CoW, and `PageCache`. |
| [04 — Tasks and Scheduling](04-tasks-and-scheduling.md) | `Process` states, `Runqueue` and `WaitQueue` mechanics, preemptive timer scheduling, and `EL1`/`EL0` context switching. |
| [05 — IPC and Syscalls](05-ipc-and-syscalls.md) | AArch64 `svc #0` ABI, full syscall reference table (84 syscalls), `Pipe` ring buffers, and `AF_UNIX` stream/datagram sockets. |
| [06 — Hardware and Interrupts](06-hardware-and-interrupts.md) | Exception vectors, GICv2 interrupt routing, ARM Generic Timer, PL011 UART, `fw_cfg`/`ramfb`, and VirtIO-MMIO drivers. |
| [07 — Contributing and Debugging](07-contributing-and-debugging.md) | QEMU + GDB debugging workflow, panic/fault diagnostics, commit/license rules, and checklists for adding syscalls, drivers, or host tests. |
| [08 — Testing and CI](08-testing-and-ci.md) | Host `snitch` ASan/UBSan test harness, `gcovr` coverage, quality gates, on-target `milo>` tests, and GitHub Actions CI workflows. |
| [09 — Engineering Patterns & Best Practices](09-design-patterns-and-best-practices.md) | Freestanding C++20 patterns, RAII/Rule of Five, HAL & DDK isolation, dual-target testing, forensic logging, and quality gates. |
| [10 — Microkernel Boundary Audit](10-microkernel-boundary-audit.md) | Ring-0 vs. userspace subsystem classification across `kernel/`, direct coupling inventory, and build-target separation plan (Epic #307). |
| [11 — Linux AArch64 Syscall ABI Matrix](11-syscall-abi-matrix.md) | Verified Linux AArch64 (`asm-generic/unistd.h`) compatibility matrix (`169` Linux + `25` Milo + `15` routed socket syscalls) and intentional `-ENOSYS` microkernel boundaries. |
| [12 — Staged Stress-Testing Harness](12-stress-testing-harness.md) | Staged EL0 VM/IPC/signal/VFS/proc stressors (`stress_milo`), optional Debian `stress-ng` staging, parallel `make -j` build stress, and `bash` soak/triage runner. |
| [13 — QEMU Wayland ABI Validation](13-wayland-abi-validation.md) | Automated QEMU validation of precompiled Debian `arm64` Wayland clients (`wayland-info`, `weston-simple-shm`, `weston-simple-damage`) and syscall-gap triage. |
| [14 — Debian `arm64` Compatibility Matrix](14-debian-compatibility-matrix.md) | Verified Debian `arm64` binaries/workflows, required mounts/environment, `glibc` ABI coverage, and intentionally deferred kernel features. |
| [15 — Browser Syscall & Process Gap Audit](15-browser-gap-audit.md) | Chromium (`arm64`) ELF/PIE loading, VMA scaling, syscall audit, and runtime gap inventory (Issue #481). |
| [16 — Browser Compatibility Notes & Launch Flags](16-browser-compatibility-notes.md) | Reproducible QEMU Chromium setup, staged launch flags, verified capabilities, and deferred follow-up items (Issue #484). |
| [17 — SMP Architecture & Lock-Ordering Rules](17-smp-architecture-and-locking.md) | SMP boot flow (FDT/PSCI), `PerCpu` state, `IrqSpinLock` hierarchy, `IpiVector` SGIs, `QEMU_SMP=4`, and SMP stress verification. |
| [18 — Debian/Milo Preview Guide](18-debian-milo-preview.md) | Staging `build/debian-milo.img` from unmodified Debian Bookworm `arm64` `.deb`s, booting with `wl_compositor`, smoke gate, `dpkg`/`apt`, and clean shutdown (Epic #488). |
| [19 — PID 1 / `systemd` Desktop Prerequisites Audit](19-pid1-systemd-desktop-audit.md) | Syscall/fs audit for Debian `systemd`, `dbus-daemon`, and `udevd`; minimal `cgroup2` mount and `/run/dbus`/`/run/udev` readiness (#550). |
| [Subsystem Ownership & Interface Map](SUBSYSTEMS.md) | Subsystem boundaries, public headers, compile-time feature toggles, dependencies, and scoped `ai-dump` / `test-host-slice` workflows. |

## Reference & Architecture Decision Records

* [Milo Features, Repository Layout & Build Reference](reference.md) — Detailed feature summary, repository directory layout, toolchain/host prerequisites, build/shell commands, and roadmap.
* [ADR 0001: Host & Freestanding C++20 Unit Testing Framework (`snitch`)](adr/0001-unit-testing-framework.md) — Architectural decision record for the `snitch` host test runner, HAL mocks, and QEMU test coexistence.

## Quick Start

```bash
make -j"$(nproc)" all       # Build build/kernel.elf, build/kernel.bin, and initrds/busybox.cpio
make -j"$(nproc)" test-host # Run ASan/UBSan snitch host tests and gcovr reports
make -j"$(nproc)" quality   # Run format-check, license-check, lint-report, and test-host
make run                    # Build disk.img if needed and boot kernel.bin on QEMU virt (Ctrl+A then X to exit)
```

For full toolchain prerequisites, QEMU/GDB debugging workflows, and contribution rules, see [07 — Contributing and Debugging](07-contributing-and-debugging.md) and the [Build Reference](reference.md).
