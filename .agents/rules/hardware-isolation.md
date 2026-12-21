<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com> -->

# Hardware & Architecture Isolation Rule

Keep architecture- and board/MMIO-specific code strictly inside:
- `arch/<ARCH>/` (CPU/MMU/trap/context-switch/assembly)
- `kernel/hal/targets/<target>/` (board/SoC MMIO, IRQ, target platform glue)

Forbidden outside those directories (all other `kernel/` and `tests/host/` files):
- Inline assembly (`asm`, `__asm__`).
- Raw machine-code/opcode arrays or instruction emitters.
- Direct CPU system-register accesses or hardcoded physical MMIO addresses.

Required alternatives:
- Expose capabilities via `kernel/hal/` interfaces implemented in `arch/<ARCH>/` or `kernel/hal/targets/<target>/`.
- Put EL0 test payloads in `user/*.c` or `user/*.s` (built via `Makefile` into `initrds/*.cpio`), or low-level fault-test stubs in `arch/<ARCH>/`.
- For audit/refactor procedures, use the `hardware-isolation` skill.
