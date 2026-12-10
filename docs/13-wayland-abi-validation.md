<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 13 — QEMU Wayland Client & Syscall ABI Validation

Milo validates unmodified precompiled Debian Bookworm `arm64` Wayland clients inside QEMU against `/bin/wl_compositor` (`user/wl_compositor.c`) to verify dynamic linking, `AF_UNIX` `SCM_RIGHTS` FD passing, `wl_shm` shared-memory frame rendering, and `xdg_wm_base` protocol compliance.

## 1. Automated Command

```bash
make -j"$(nproc)" verify-wayland-abi
```

This builds `build/kernel.bin` and `initrds/debian-wayland.cpio` (via `scripts/setup_debian_wayland.sh`), boots QEMU, launches `/bin/wl_compositor` under Debian `bash`, and runs three precompiled clients with `WAYLAND_DEBUG=1`:

1. **`/usr/bin/wayland-info`**: Verifies `wl_display`, `wl_registry`, `wl_compositor`, `wl_shm`, `wl_seat`, and `xdg_wm_base` global enumeration.
2. **`/usr/bin/weston-simple-shm`**: Verifies `xdg_surface` / `xdg_toplevel` configure handshake, `wl_shm_pool` `SCM_RIGHTS` FD passing, and 3 committed `wl_shm` frames with `wl_buffer.release` and `wl_callback.done`.
3. **`/usr/bin/weston-simple-damage`**: Exercises `wl_surface.damage_buffer` / `damage` frame updates on a second graphical client.

## 2. Structured Logs & Syscall-Gap Triage

Each run writes structured logs under `build/wayland-abi-logs/<timestamp>/`:
- `qemu.log`: Complete QEMU serial console and `WAYLAND_DEBUG=1` protocol trace.
- `summary.log`: Per-client `[PASS]`/`[FAIL]` results plus automatic triage hits for:
  - `syscall-abi` (`ENOSYS` / `ERR_ENOSYS`)
  - `vm-paging` (`Data Abort`, `Instruction Abort`, unhandled faults)
  - `dynamic-linker` (`error while loading shared libraries`)
  - `wayland-protocol` (`wl_display@*.error(...)`)
  - `kernel-panic` (`PANIC` / `Kernel panic`)
