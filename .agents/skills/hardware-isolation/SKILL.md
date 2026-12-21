---
name: hardware-isolation
description: >-
  Audit and refactor architecture-dependent code, inline assembly, and raw
  precompiled machine-code arrays out of arch-agnostic kernel/ and tests/host/
  directories into arch/<ARCH>/, kernel/hal/targets/<target>/, or user/ EL0
  binaries. Use when adding HAL/arch code, reviewing kernel/ changes, or
  eliminating raw opcode emitters from kernel/shell/tests/.
---

<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com> -->

# Hardware & Architecture Isolation Skill

Follow `.agents/rules/hardware-isolation.md` for allowed/restricted directories and forbidden constructs. Use this skill when auditing or refactoring violations.

## Audit Procedure

1. Scan `kernel/` (excluding `kernel/hal/targets/`) and `tests/host/` for:
   - Inline assembly: `asm`, `__asm__`, `asm volatile`.
   - Raw precompiled machine-code arrays / instruction emitters: `uint32_t` arrays or bit-packed AArch64 opcodes (e.g. `0xD4000001`, `0xD280`, `0xF940`, `0xAA00`).
   - Direct CPU system-register accesses or hardcoded MMIO literals.
2. Classify each finding:
   - **EL0 test payload** (e.g. `kernel/shell/tests/` opcode emitters) -> move to `user/*.c` or `user/*.s`, build in `Makefile`, and bundle into `initrds/busybox.cpio` and `initrds/bash.cpio`.
   - **Low-level CPU/MMU/trap test helper or kernel primitive** -> move behind a `kernel/hal/` interface in `arch/<ARCH>/` or `kernel/hal/targets/<target>/`.

## Refactoring Procedure

1. **EL0 test payloads**:
   - Create or reuse a `user/<test_name>.c` or `user/<test_name>.s` program.
   - Add its build target and initrd installation to `Makefile` (`SRCS_C`, `$(BUSYBOX_CPIO)`, `$(BASH_CPIO)`).
   - Update the kernel shell test in `kernel/shell/tests/` to `execve` / run the initrd ELF binary instead of mapping raw opcode arrays.
2. **Kernel/HAL primitives**:
   - Define the portable interface in `kernel/hal/*.hpp`.
   - Implement it in `arch/<ARCH>/` or `kernel/hal/targets/<target>/`.
3. **Verify**:
   - Run `make all && make quality` (0 formatting violations, 0 `clang-tidy` warnings, `make test-host` passes).
   - Boot QEMU (`make run`) and run `test all` to verify all kernel shell suites pass with zero leaked frames/PCBs.
