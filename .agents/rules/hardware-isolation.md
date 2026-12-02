<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com> -->

# Hardware & Architecture Isolation Rule

Keep all architecture-specific and board/MMIO-specific code strictly inside the designated hardware-dependent directories:

- **Allowed hardware-dependent directories**:
  - `arch/<ARCH>/` (e.g. `arch/aarch64-linux-gnu/`): CPU exception/trap handling, MMU/page-table primitives, context switching, cache/barrier ops, and assembly helpers.
  - `kernel/hal/targets/<target>/` (e.g. `kernel/hal/targets/qemu_virt/`): target-specific platform wiring, GIC/timer/MMIO base addresses, and device discovery glue.

- **Forbidden outside those directories** (all other `kernel/` and `tests/host/` files):
  - Inline assembly (`asm`, `__asm__`).
  - Raw precompiled machine-code arrays or hand-encoded instruction emitters (e.g., `uint32_t` opcode arrays emitting `svc #0`, `mov`, `ldr`, `b`, etc.).
  - Direct CPU system register accesses or hardcoded physical MMIO base addresses.

- **Required alternatives**:
  - Expose CPU/MMU/platform capabilities through `kernel/hal/` interfaces implemented in `arch/<ARCH>/` or `kernel/hal/targets/<target>/`.
  - Write EL0 test payloads as standalone `user/*.c` or `user/*.s` programs built by `Makefile` and bundled in `initrds/*.cpio` (or place low-level EL0/EL1 fault-test stubs in `arch/<ARCH>/`).
