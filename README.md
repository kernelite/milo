<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 🛡️ Milo — Bare-Metal C++20 Microkernel

[![Build & Test](https://github.com/kernelite/milo/actions/workflows/ci.yml/badge.svg)](https://github.com/kernelite/milo/actions/workflows/ci.yml)
[![Coverage Status](https://coveralls.io/repos/github/kernelite/milo/badge.svg?branch=main)](https://coveralls.io/github/kernelite/milo?branch=main)
[![Qlty Coverage](https://qlty.sh/gh/kernelite/projects/milo/coverage.svg)](https://qlty.sh/gh/kernelite/projects/milo)
[![Documentation](https://img.shields.io/badge/Docs-GitHub%20Pages-222222?style=flat-square&logo=githubpages&logoColor=white)](https://kernelite.github.io/milo/)
[![C++ Standard](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus&logoColor=white)](https://en.cppreference.com/w/cpp/20)
[![Architecture](https://img.shields.io/badge/Arch-AArch64%20%2F%20Arm64-0091BD?style=flat-square&logo=arm&logoColor=white)](https://developer.arm.com/documentation/102374/latest/)
[![Target Platform](https://img.shields.io/badge/Target-QEMU%20virt%20(Cortex--A53)-FF6600?style=flat-square&logo=qemu&logoColor=white)](https://www.qemu.org/docs/master/system/arm/virt.html)
[![Runtime Environment](https://img.shields.io/badge/Runtime-Freestanding-444444?style=flat-square)](https://en.cppreference.com/w/cpp/freestanding)
[![License](https://img.shields.io/badge/License-GPLv3-blue.svg?style=flat-square)](LICENSE)
[![Gemini](https://img.shields.io/badge/Built%20with-Gemini-4285F4?style=flat&logo=googlegemini&logoColor=white)](https://gemini.google.com/)
[![Antigravity](https://img.shields.io/badge/Powered%20by-Antigravity-0F172A?style=flat&logo=rocket&logoColor=38BDF8)](https://antigravity.google/)
![Vibe Coding](https://img.shields.io/badge/Vibe-Coding-8B5CF6?style=flat&logo=sparkles&logoColor=white)

Milo is a freestanding C++20 microkernel built for **AArch64** (`cortex-a53` / `cortex-a57`) on QEMU `virt`, pairing an architecture-agnostic HAL with a Linux AArch64 syscall/ABI compatibility layer. It executes hardware-independent kernel subsystems natively on the host under `snitch` with ASan/UBSan and coverage instrumentation while also booting full EL0 user-space binaries and shells on QEMU.

## Key Features

* **Freestanding C++20 Microkernel & HAL:** Compiled with `-std=c++20 -ffreestanding -fno-exceptions -fno-rtti` using RAII guards (`IrqGuard`, `RefPtr`), isolated `HAL` abstractions, and a QEMU `virt` target backend.
* **Virtual Memory, Demand Paging & CoW:** 4-level AArch64 page tables (`TTBR0_EL1` / `TTBR1_EL1`) with `W^X` and `PXN`/`UXN` enforcement, lazy demand-zero page faults, file-backed `PageCache` faults, and Copy-on-Write (`DESC_COW`) fork isolation.
* **Slab/Compound Heap & Atomic PFA:** FDT-driven `PageFrameAllocator` with atomic frame reference counting (`page_get` / `page_put`) paired with an 8-class slab allocator (`16 B`–`2048 B`) and multi-page compound allocator.
* **Linux AArch64 ABI, VFS & VirtIO Drivers:** `svc #0` syscall dispatcher supporting `clone`, `execve` (`PT_INTERP` + `AT_BASE` + `#!` shebangs), `wait4`, signals, `Pipe`s, `AF_UNIX` sockets, `rootfs` (CPIO `newc`), `tmpfs`, `devfs` (TTY/console/null, `/dev/fb0`, `/dev/input/event<N>`), `ext2`, `fw_cfg`/`ramfb`, and VirtIO-MMIO (`virtio_blk`, `virtio_gpu`, `virtio_input`, `virtio_net`).
* **Dual-Target Verification:** Native `snitch` host test binary (`make test-host`) with ASan/UBSan and `gcovr` reports alongside an interactive `milo>` kernel shell with 40+ diagnostic and EL0 test commands.

## Quick Start

### Toolchain & Host Prerequisites

* **AArch64 Cross-Toolchain:** `aarch64-linux-gnu-g++`, `aarch64-linux-gnu-as`, `aarch64-linux-gnu-ld`, `aarch64-linux-gnu-objcopy`.
* **User-Space Musl Toolchain (optional initrd EL0 C payloads):** `aarch64-linux-musl-gcc` / `/opt/aarch64-musl/bin/musl-gcc` and `aarch64-linux-musl-strip` (built via `make setup-musl` or `.devcontainer/Dockerfile`).
* **Host Test & Quality Tools:** `g++` (C++20), `snitch` (`-lsnitch`), `gcovr`, `python3`, `clang-format`, and `clang-tidy`.
* **Emulator & Debugger:** `qemu-system-aarch64` and `gdb-multiarch` (plus `dd` and `mkfs.ext2` for `disk.img`).

### Build, Test & Run Commands

```bash
make -j"$(nproc)" all       # Build build/kernel.elf, build/kernel.bin, and initrds/busybox.cpio
make -j"$(nproc)" test-host # Run ASan/UBSan snitch host tests and gcovr reports
make -j"$(nproc)" quality   # Run format-check, license-check, lint-report, and test-host
make run                    # Build disk.img if needed and boot kernel.bin on QEMU virt (Ctrl+A then X to exit)
```

## Repository Layout

```text
.
├── .devcontainer/          # Ubuntu 24.04 devcontainer Dockerfile, lockfile, and config
├── .githooks/              # Git pre-commit enforcement hook (requires make commit)
├── .github/                # PR/issue templates, security/CoC docs, and GitHub Actions CI workflows
├── arch/                   # Target memory config, test hooks, and arch/aarch64-linux-gnu/ boot, MMU, traps & asm
├── docs/                   # Architecture, onboarding, ADRs, and full reference docs
├── kernel/                 # Freestanding C++20 kernel: main.cpp, boot/FDT, mm, process, syscalls, fs, ipc, net, drivers, shell
├── scripts/                # AI dump, SPDX license header check/apply, SLOC counter, compile_commands.json & clang-tidy runner
├── tests/host/             # Host-compiled snitch unit tests, HAL mocks, and .clang-tidy rules
├── user/                   # EL0 user-space test/sample programs (assembly and C)
└── Makefile                # Top-level cross-build, QEMU run/debug, host test/coverage, and quality targets
```

## Documentation Index

Browse the documentation on [GitHub Pages](https://kernelite.github.io/milo/) or directly in [`docs/`](docs):

* [docs/01-architecture-overview.md](docs/01-architecture-overview.md) — Microkernel privilege boundaries, TCB scope, system block diagram, and directory-to-subsystem mapping.
* [docs/02-boot-and-initialization.md](docs/02-boot-and-initialization.md) — Step-by-step AArch64 boot flow, `kmain` bring-up sequence, initial EL0 user-space execution, and boot sequence diagram.
* [docs/03-memory-management.md](docs/03-memory-management.md) — Physical/virtual address ranges, `PageFrameAllocator`, `KernelHeap` slab/compound allocator, and `AddressSpace` paging/CoW/PageCache.
* [docs/04-tasks-and-scheduling.md](docs/04-tasks-and-scheduling.md) — `Process` states, `Runqueue` and `WaitQueue` mechanics, preemptive timer scheduling, and EL1/EL0 context switching.
* [docs/05-ipc-and-syscalls.md](docs/05-ipc-and-syscalls.md) — AArch64 `svc #0` ABI, full syscall reference table (84 syscalls), `Pipe` ring buffers, and `AF_UNIX` stream/datagram sockets.
* [docs/06-hardware-and-interrupts.md](docs/06-hardware-and-interrupts.md) — Exception vectors, GICv2 interrupt routing, ARM Generic Timer, PL011 UART, `fw_cfg`/`ramfb`, and VirtIO-MMIO drivers.
* [docs/07-contributing-and-debugging.md](docs/07-contributing-and-debugging.md) — QEMU + GDB debugging workflow, panic/fault diagnostics, commit/license rules, and checklists for adding syscalls, drivers, or host tests.
* [docs/08-testing-and-ci.md](docs/08-testing-and-ci.md) — Host `snitch` ASan/UBSan test harness, `gcovr` coverage, quality gates, on-target `milo>` tests, and GitHub Actions CI workflows.
* [docs/09-design-patterns-and-best-practices.md](docs/09-design-patterns-and-best-practices.md) — Freestanding C++20 patterns, RAII/Rule of Five, HAL & DDK isolation, dual-target testing, forensic logging, and quality gates with external references.
* [docs/10-microkernel-boundary-audit.md](docs/10-microkernel-boundary-audit.md) — Ring-0 vs. userspace subsystem classification across `kernel/`, direct coupling inventory, and build-target separation plan (Epic #307).
* [docs/SUBSYSTEMS.md](docs/SUBSYSTEMS.md) — Subsystem ownership, public headers, feature toggles, dependencies, and scoped `ai-dump` / `test-host-slice` workflows.
* [docs/reference.md](docs/reference.md) — Detailed feature summary, repository directory layout, toolchain/host prerequisites, build/shell commands, and roadmap.
* [docs/adr/0001-unit-testing-framework.md](docs/adr/0001-unit-testing-framework.md) — Architectural decision record for the `snitch` host test runner, HAL mocks, and QEMU test coexistence.

## License

Distributed under the **GNU General Public License v3.0 (GPL-3.0)**. See [`LICENSE`](LICENSE) for details.