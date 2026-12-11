<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# Milo Subsystem Ownership & Interface Map

This document defines Milo's subsystem boundaries, public interfaces, compile-time feature toggles, and focused context/test slices for rapid feature iteration.

## Focused Iteration Workflow

Instead of dumping or testing the entire repository on every change:

- **Scoped AI context dump**:
  ```bash
  make ai-dump SUBSYSTEM=fs
  # or multiple subsystems / explicit paths:
  python3 scripts/ai_dump.py --subsystem fs --subsystem syscalls
  python3 scripts/ai_dump.py kernel/fs/vfat tests/host/vfat_test.cpp
  ```
- **Targeted host test slice**:
  ```bash
  make test-host-slice SUBSYSTEM=fs
  make test-host-slice HOST_TEST_FILTER="*[ext4]*"
  ```
- **Slimmed kernel build profiles**:
  - `make kernel-minimal`: Ring-0 core without `kernel/fs/`, `net`, `virtio_*`, `shell`, or in-tree boot.
  - `make kernel-slim-desktop`: Desktop/Wayland profile without `ext2`, `virtio_blk`, or `virtio_net`.

## Subsystem Map

| Subsystem | Responsibility | Key Public Headers / Entry Points | Feature Flags | Dependencies |
| --- | --- | --- | --- | --- |
| `arch` | AArch64 boot, MMU, traps, CPU, HAL targets | `kernel/hal/*.hpp`, `arch/aarch64-linux-gnu/` | `ARCH` | None |
| `mm` | Physical frame allocator, heap, `AddressSpace`, VMAs | `kernel/mm/{pfa,heap,AddressSpace,MemoryObject}.hpp` | — | `arch` |
| `process` | `Process`, scheduler, `FdTable`, signals, wait queues | `kernel/process/{Process,scheduler,FdTable,Signal}.hpp` | — | `mm`, `sync`, `arch` |
| `sync` | `IrqGuard`, `Futex` | `kernel/sync/{IrqGuard,Futex}.hpp` | — | `arch` |
| `ipc` | `Endpoint`, `Pipe`, `EventLoop`, `ShmRegion`, `Inotify`, `ServiceRegistry` | `kernel/ipc/*.hpp` | — | `mm`, `process`, `sync` |
| `fs` | VFS (`Vfs`, `Inode`, `Dentry`, `File`, `Superblock`, `PageCache`) + `rootfs`, `tmpfs`, `devfs`, `procfs`, `sysfs`, `ext2`/`ext4`, `vfat` | `kernel/fs/Vfs.hpp`, `kernel/fs/*/*.hpp` | `ENABLE_VFS`, `ENABLE_EXT2`, `ENABLE_VIRTIO_BLK` | `mm`, `drivers` (block) |
| `net` | `af_unix`, `Ipv4Stack`, `InetSocket`, `NetlinkSocket` | `kernel/net/*.hpp` | `ENABLE_AF_UNIX`, `ENABLE_VIRTIO_NET` | `ipc`, `drivers` (net) |
| `drivers` | VirtIO MMIO bus/transport/ring, `virtio_{blk,net,gpu,input}`, PL011, GICv2, fw_cfg, ramfb, DDK | `kernel/drivers/**/*.hpp`, `include/ddk/*.hpp` | `ENABLE_VIRTIO_{BUS,BLK,NET,GPU,INPUT}` | `arch`, `mm`, `sync` |
| `syscalls` | Linux AArch64 syscall dispatch, routing, and handlers | `kernel/syscalls/Syscall{Dispatcher,Router,Internal}.hpp` | `ENABLE_VFS`, `ENABLE_AF_UNIX` | `process`, `mm`, `fs`, `ipc`, `net` |
| `shell` | Interactive Ring-0 kernel shell and in-kernel test suites | `kernel/shell/shell.hpp`, `kernel/shell/tests/shell_tests.hpp` | `ENABLE_KERNEL_SHELL` | `fs`, `process`, `drivers` |
| `user` | EL0 test binaries, musl/glibc smoke tests, Wayland compositor/client, EL0 servers | `user/*.c`, `user/wl_proto.h` | — | `kernel/uapi/*.hpp` |
