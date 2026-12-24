<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 12 — Staged Stress-Testing Harness

Milo's staged stress-testing workflow combines an in-repo static `aarch64-linux-musl` EL0 stress binary (`user/stress_milo.c`), an optional Debian Bookworm `arm64` `stress-ng`/`make` staging script (`scripts/setup_debian_stress.sh`), and a repeatable `bash` soak and log-capture runner (`scripts/stress_harness.sh`).

## 1. Staged Command Set

| Stage | Purpose | Command |
| :--- | :--- | :--- |
| **Stage 1 — Targeted Stressors** | Isolate VM, IPC, signal, VFS, or process lifecycle stressors in QEMU EL0 before multi-stressor soak runs. | `make stress-vm` or `bash scripts/stress_harness.sh --stage <vm\|ipc\|signal\|vfs\|proc\|all> --iters 32 --jobs 4` |
| **Stage 1b — Debian `stress-ng` (Optional)** | Stage unmodified Debian `arm64` `stress-ng` and `make` into a rootfs when testing external glibc binaries. | `bash scripts/setup_debian_stress.sh build/debian-stress-debs build/debian-stress-rootfs` |
| **Stage 2 — Parallel Build Workload** | Stress parallel `make -j` compilation alongside multi-worker `fork`/`mmap`/`_exit` EL0 lifecycle waves. | `make stress-build` or `bash scripts/stress_harness.sh --stage build --jobs "$(nproc)"` |
| **Stage 3 — Soak Loop & Log Capture** | Loop full EL0 stress suites with per-run timeouts, panic detection, and structured triage logs. | `make stress-soak` or `bash scripts/stress_harness.sh --stage soak --iterations 5 --timeout 90` |
| **Stage 4 — 15-Minute Full-Subsystem Suite (#534)** | Time-bounded (`timeout -k 15s <budget>`) suite replacing all native GCC build runs: `boot lazy_mm` gate, VM, process/sched/IPC/SMP, VFS/block/clock, out-of-tree mini C compiler proxy (`-j1`/`-j4`), Wayland/net/device liveness, and pre/post leak gate. | `make stress-15m` or `bash scripts/stress-milo-15m.sh` (`--quick` for fast smoke) |

## 2. Structured Log Output

Each invocation creates `build/stress-logs/<timestamp>-<stage>/` containing:
- `metadata.txt`: timestamp, git branch/SHA, stage, iteration count, inner stressor iterations, parallel jobs, timeout, and exact reproduction command.
- `iter-<k>.log`: full QEMU serial console / build output for iteration `k`.
- `summary.log`: per-iteration `[PASS]` / `[FAIL]` line with duration, exit status, and triage bucket.

## 3. Baseline Pass/Fail Criteria & Triage Buckets

A run **passes** only when every iteration exits `0`, prints `[STRESS] summary: ... failed=0`, and emits zero kernel panic or abort markers.

Failures are automatically classified into one of the standard triage buckets:
1. **`syscall-abi`**: Unexpected `ENOSYS` / `ERR_ENOSYS` or Linux ABI mismatch.
2. **`vm-paging`**: `Data Abort`, `Instruction Abort`, page fault, or `mmap`/`mprotect` mismatch.
3. **`ipc-scheduler`**: Timeout/hang (`rc=124`), deadlock, `poll`/`pipe2`/socket stall, or signal delivery loss.
4. **`vfs-lifecycle`**: `fork`/`waitpid`/`execve` mismatch, VFS `open`/`rename`/`unlink` failure, or `PANIC`.
