<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 10 — Microkernel Boundary Audit (Ring 0 vs. Userspace)

**Tracking:** Epic [#307](https://github.com/kernelite/milo/issues/307) · Parent Issue [#308](https://github.com/kernelite/milo/issues/308) · Subissue [#309](https://github.com/kernelite/milo/issues/309)

This document inventories every directory and file currently linked into Milo's `EL1` kernel image (`build/kernel.elf` / `build/kernel.bin`, defined in [`kernel/kernel.mk`](../kernel/kernel.mk) and [`arch/aarch64-linux-gnu/arch.mk`](../arch/aarch64-linux-gnu/arch.mk)), classifies each subsystem as **Ring-0 Core**, **Split (Thin Ring-0 Bridge + Userspace Server)**, **Userspace Server / Module**, or **Optional Debug / Test Target**, and catalogues every direct Ring-0 compile-time coupling edge to remove in [#310](https://github.com/kernelite/milo/issues/310) and [#311](https://github.com/kernelite/milo/issues/311).

---

## 1. Classification Rule & Baseline Footprint

Per Epic [#307](https://github.com/kernelite/milo/issues/307), the Ring-0 (`EL1`) Trusted Computing Base (TCB) retains **only** the minimal hardware, protection, scheduling, and transport mechanisms required to isolate and connect unprivileged `EL0` servers and applications:

| Classification | Rule |
| :--- | :--- |
| **Ring-0 Core (`EL1`)** | Must execute privileged instructions, touch page tables (`TTBR0`/`TTBR1`), mask/route hardware interrupts, switch CPU contexts, allocate physical frames, or enforce capability/IPC isolation. |
| **Split (Thin Ring-0 + `EL0` Server)** | Keeps a minimal mechanism in Ring 0 (e.g., syscall trap entry, handle routing, capability/IRQ delegation, bootstrap loader) while policy, concrete protocols, or filesystem logic move to `EL0`. |
| **Userspace Server / Module (`EL0`)** | Concrete filesystems, peripheral device drivers, protocol stacks, input queues, and userland services that can run in isolated `EL0` address spaces using IPC, shared memory, and delegated MMIO/DMA/IRQ capabilities. |
| **Optional Debug / Test (`EL1` gated)** | Diagnostics shell and in-kernel test harnesses useful during bring-up, compiled out of minimal production microkernel builds via a build toggle. |

### Baseline Codebase Size (`kernel/` = 182 files, 39,876 lines)

| Category | Directories | Files | Lines | Share of `kernel/` |
| :--- | :--- | ---: | ---: | ---: |
| **Ring-0 Core (`EL1`)** | `boot/`, `core/`, `ddk/`, `loader/` *(bootstrap)*, `mm/`, `process/`, `runtime/`, `sync/`, `time/`, `uapi/`, `main.cpp`, `kernel.mk` | 63 | 10,803 | 27.1% |
| **Split (Thin Ring-0 + `EL0`)** | `hal/`, `ipc/`, `syscalls/` | 30 | 8,505 | 21.3% |
| **Extract to Userspace (`EL0`)** | `fs/`, `net/`, `drivers/` *(except `gicv2`/`pl011`)*, `input/` | 51 | 15,213 | 38.2% |
| **Optional Debug / Test** | `shell/` (`shell.cpp` + 49 `tests/*.cpp`) | 52 | 5,862 | 14.7% |

*(Note: `drivers/irq/gicv2.{hpp,cpp}` (465 lines) and `drivers/uart/pl011.{hpp,cpp}` (249 lines) remain in Ring 0 inside `kernel/drivers/`; removing all extractable subsystems plus optional `shell/` trims the minimal `EL1` core by over **50%** of `kernel/` lines.)*

---

## 2. Top-Level Directory Classification Table

| Path | Files | Lines | Classification | Target Destination | Rationale & Notes |
| :--- | ---: | ---: | :--- | :--- | :--- |
| `arch/aarch64-linux-gnu/` | 12 | 3,759 | **Ring-0 Core** | Stays in `EL1` | Exception vectors (`boot.s`), 4-level MMU (`mmu_aarch64.cpp`), trap dispatch (`trap_aarch64.cpp`), context switching, early PL011 boot console. (`arch_test.cpp` / `user_test.s` are optional test-only.) |
| `kernel/main.cpp` | 1 | 309 | **Split** | Slimmed `EL1` bootstrap | Keeps early boot (console, FDT, PFA, MMU, heap, GICv2, timer, scheduler) and spawns the initial `EL0` root/init server; removes direct VFS mounts, `ext2`, `fw_cfg`/`ramfb`, VirtIO driver init, and `milo>` shell invocation. |
| `kernel/boot/` | 2 | 1,016 | **Ring-0 Core** | Stays in `EL1` | `fdt.{hpp,cpp}` discovers RAM banks, `/memreserve/`, and initrd bounds pre-MMU. Peripheral DT node parsing (`virtio,mmio`, `qemu,fw-cfg-mmio`) can later be exposed to a userspace bus manager via read-only DTB mapping. |
| `kernel/core/` | 3 | 705 | **Ring-0 Core** | Stays in `EL1` | Freestanding type traits (`traits.hpp`) and leveled kernel logger (`log.{hpp,cpp}`). |
| `kernel/ddk/` | 2 | 223 | **Split** | `EL1` capability delegation | `KernelPlatformServices.{hpp,cpp}` already abstracts MMIO, DMA, IRQ, and events behind `include/ddk/`; evolves into the Ring-0 capability/resource delegation boundary for `EL0` driver servers. |
| `kernel/drivers/` | 25 | 5,989 | **Mostly Userspace** | `EL0` driver servers (`gicv2`/`pl011` stay `EL1`) | Only GICv2 IRQ routing and early PL011 debug UART belong in Ring 0; all VirtIO transport/devices, `fw_cfg`, `ramfb`, `framebuffer`, and `block_device` move to `EL0` servers/modules. See [§3.3](#33-kerneldrivers--kernelinput). |
| `kernel/fs/` | 20 | 7,608 | **Userspace** | `EL0` VFS & FS servers | Concrete filesystems (`ext2`, `tmpfs`, `devfs`, `rootfs`), `PageCache`, and VFS namespace routing move out of Ring 0; Ring 0 retains only an initrd bootstrap reader (or delegates `cpio` unpacking to the root server). See [§3.1](#31-kernelfs). |
| `kernel/hal/` | 16 | 919 | **Split** | Core HAL in `EL1`; device glue to `EL0` | `cpu.hpp`, `mmu.hpp`, `console.hpp`, `trap.hpp`, `timer.{hpp,cpp}`, `gicv2.hpp`, `platform_board.cpp` stay in `EL1`; `platform_{block,gpu,input,net}.cpp`, `fw_cfg.hpp`, and device accessors in `platform.hpp` move out. |
| `kernel/input/` | 3 | 245 | **Userspace** | `EL0` input / `evdev` server | `InputEvent.hpp` and `InputQueue.{hpp,cpp}` move with `virtio_input` into a userspace HID/`evdev` service. |
| `kernel/ipc/` | 4 | 1,265 | **Split** | Core IPC in `EL1`; POSIX facades optional | Ring-0 IPC evolves around synchronous/asynchronous endpoints, notification objects, and shared-memory grants; `Pipe` and `EventLoop` (`epoll`/`eventfd`/`timerfd`) remain thin kernel primitives or bridge over endpoint notifications. See [§3.4](#34-kernelipc). |
| `kernel/loader/` | 4 | 1,069 | **Split** | Minimal ELF boot loader in `EL1` | Keep minimal static `Elf64View` + `load_elf` in Ring 0 solely to launch the initial `EL0` root server; dynamic linking (`PT_INTERP`) and general `execve` ELF loading can move to a userspace process/exec server. |
| `kernel/mm/` | 6 | 2,306 | **Ring-0 Core** | Stays in `EL1` | `pfa.{hpp,cpp}`, `heap.{hpp,cpp}`, and `AddressSpace.{hpp,cpp}` stay in Ring 0. Remove direct `fs/PageCache.hpp` and `fs/Inode.hpp` coupling by introducing an abstract pager / memory-object handle. |
| `kernel/net/` | 3 | 1,371 | **Userspace** | `EL0` network & socket servers | `NetworkDevice.hpp` moves with `virtio_net` into an `EL0` NIC/TCP-IP stack; `af_unix.{hpp,cpp}` moves to a userspace IPC/socket broker or sits atop Ring-0 capability-passing endpoints. See [§3.2](#32-kernelnet). |
| `kernel/process/` | 15 | 2,708 | **Ring-0 Core** | Stays in `EL1` | `Process`, `scheduler`, `wait_queue`, `Signal`, `stack_builder`, `resource`, and `FdTable` (generalized to a capability/handle table) stay in Ring 0. Sever direct `fs/devfs` and `fs/File` coupling. |
| `kernel/runtime/` | 1 | 204 | **Ring-0 Core** | Stays in `EL1` | Freestanding C++20 ABI (`operator new`/`delete`, `__cxa_pure_virtual`, guard stubs). |
| `kernel/shell/` | 52 | 5,862 | **Optional Debug / Test** | Gated build target (`ENABLE_KERNEL_SHELL`) | Interactive `milo>` console (`shell.cpp`) and 49 on-target test suites (`tests/test_*.cpp`). Keep available for QEMU regression testing, but exclude from minimal Ring-0 builds. |
| `kernel/sync/` | 3 | 283 | **Ring-0 Core** | Stays in `EL1` | `IrqGuard.hpp` and physical-address-keyed `Futex.{hpp,cpp}` stay in Ring 0. |
| `kernel/syscalls/` | 10 | 6,321 | **Split** | Thin `EL1` dispatch + `EL0` server routing | `SyscallDispatcher.cpp`, `SyscallHelpers.cpp`, and core MM/Process/Signal/Time syscalls stay in `EL1`; `FileSyscalls.cpp` and `SocketSyscalls.cpp` become thin IPC forwarders to `EL0` VFS/network servers. See [§3.5](#35-kernelsyscalls). |
| `kernel/time/` | 1 | 87 | **Ring-0 Core** | Stays in `EL1` | `Duration.hpp` pure arithmetic/tick conversions. |
| `kernel/uapi/` | 10 | 1,314 | **Ring-0 Core** *(shared headers)* | Shared `EL1`/`EL0` ABI headers | Standard-layout `extern "C"` Linux AArch64 ABI definitions (`errno`, `event`, `fb`, `fs`, `input`, `signal`, `socket`, `sys`, `termios`, `time`) shared between Ring-0 trap boundary and `EL0` servers. |
| `include/ddk/` & `drivers/` | 9 | 867 | **Userspace / Module SDK** | `EL0` driver SDK | Already isolated from `kernel/` and `arch/` headers (`drivers/ddk.mk`); natural foundation for out-of-tree and userspace driver modules (`DummyDriver`). |

---

## 3. Detailed Subsystem Audits

### 3.1 `kernel/fs/` (20 files, 7,608 lines)

| File(s) | Lines | Classification | Target Owner | Notes & Decoupling Requirements |
| :--- | ---: | :--- | :--- | :--- |
| `Vfs.{hpp,cpp}`, `VfsTypes.hpp`, `Inode.hpp`, `Dentry.hpp`, `File.hpp`, `Mount.hpp`, `Superblock.hpp` | 2,126 | **Userspace** | `EL0` VFS Server | Path resolution (`vfs_namei`), mount table, and inode/dentry caches are policy-heavy and have zero hardware privilege requirements. Ring 0 replaces `File*` slots in `FdTable` with opaque IPC endpoint/handle references. |
| `PageCache.{hpp,cpp}` | 293 | **Userspace** *(with Ring-0 pager protocol)* | `EL0` VFS / Pager Server | `AddressSpace::resolve_file_backed_page()` currently calls `PageCache::instance()` directly. Replace with a Ring-0 memory-object / external-pager fault upcall or shared-memory region handle. |
| `cpio.{hpp,cpp}` | 355 | **Split** | Minimal `EL1` initrd reader → `EL0` root server | Only needed at boot to locate and load the initial `EL0` root/init server image from the bootloader-provided initrd physical span; full archive unpacking moves to `EL0`. |
| `rootfs/rootfs.{hpp,cpp}` | 482 | **Userspace** | `EL0` RootFS / Init Server | Read-only CPIO-backed root filesystem; trivial to run in `EL0` once the initrd physical region is mapped read-only into the root server. |
| `tmpfs/tmpfs.{hpp,cpp}` | 750 | **Userspace** | `EL0` Tmpfs / Shm Server | RAM-backed files and `memfd_create` pools; can be backed by Ring-0 anonymous shared-memory objects (`ShmObject`) mapped into both client and compositor (`MAP_SHARED`). |
| `devfs/devfs.{hpp,cpp}` | 1,464 | **Userspace** *(except early console)* | `EL0` Devfs / Device Manager | Hosts `/dev/null`, `/dev/zero`, `/dev/tty`, `/dev/console`, `/dev/fb0`, `/dev/input/event<N>`, and `/dev/shm`. Moves to `EL0` once console, framebuffer, and evdev drivers run as userspace endpoints; `Process.cpp` must drop its direct `console_set_foreground_pgid()` include. |
| `ext2/ext2.{hpp,cpp}` | 2,017 | **Userspace** | `EL0` Ext2 Server | Concrete disk filesystem talking to `BlockDevice`. Ideal first filesystem to extract because it depends solely on block sector I/O and VFS traits. |

### 3.2 `kernel/net/` (3 files, 1,371 lines)

| File(s) | Lines | Classification | Target Owner | Notes & Decoupling Requirements |
| :--- | ---: | :--- | :--- | :--- |
| `NetworkDevice.hpp` | 78 | **Userspace** | `EL0` Net Driver / Stack | Abstract NIC trait (`mac_address`, `tx`/`rx`); moves with `virtio_net` into the userspace networking server. |
| `af_unix.{hpp,cpp}` | 1,293 | **Userspace** *(or layered on Ring-0 IPC)* | `EL0` Local Socket / IPC Server | `SOCK_STREAM`/`SOCK_DGRAM` ring buffers, pathname binding (`S_IFSOCK`), and `SCM_RIGHTS` FD passing. Once Ring 0 provides native capability-passing IPC channels, `AF_UNIX` becomes a userspace library/server or thin compatibility shim rather than 1.3 KLOC of VFS-coupled Ring-0 code. |

*(Future `AF_INET`/`AF_NETLINK` TCP/IP protocol stacks tracked in Epic #265 Phase 5 will be built directly as optional `EL0` servers/modules rather than added to Ring 0.)*

### 3.3 `kernel/drivers/` (25 files, 5,989 lines) & `kernel/input/` (3 files, 245 lines)

| File(s) | Lines | Classification | Target Owner | Notes & Decoupling Requirements |
| :--- | ---: | :--- | :--- | :--- |
| `drivers/irq/gicv2.{hpp,cpp}` | 465 | **Ring-0 Core** | Stays in `EL1` | Interrupt controller dispatch, EOI, and IRQ enable/masking are strictly privileged. Evolves to forward delegated SPI IRQs to registered `EL0` driver notification handles. |
| `drivers/uart/pl011.{hpp,cpp}` | 249 | **Ring-0 Core** *(minimal boot/panic)* | Stays in `EL1` | Needed for pre-MMU boot diagnostics and panic output; interactive TTY line discipline moves to `EL0`. |
| `drivers/block/block_device.hpp` | 41 | **Userspace** | `EL0` Block Server | Interface between storage drivers and filesystems; moves to `EL0` with `virtio_blk` and `ext2`. |
| `drivers/firmware/fw_cfg.{hpp,cpp}` | 628 | **Userspace** | `EL0` Display / Firmware Server | QEMU `fw_cfg` MMIO/DMA interface; only used for `ramfb` fallback display. Delegatable via MMIO + DMA capability grants. |
| `drivers/video/framebuffer.{hpp,cpp}`, `ramfb.{hpp,cpp}` | 483 | **Userspace** | `EL0` Display / Framebuffer Server | Scanout buffer allocation, flush callbacks, and `ramfb` setup belong in a userspace display server exposing `/dev/fb0` (and feeding Wayland compositors directly). |
| `drivers/virtio/SplitVirtqueue.{hpp,cpp}`, `VirtioMmioTransport.{hpp,cpp}`, `VirtioMmioBus.{hpp,cpp}` | 1,357 | **Userspace** | `EL0` VirtIO Driver Library / Bus Server | Generic VirtIO-MMIO v1.0+ ring and bus code requires only delegated MMIO windows, contiguous DMA buffers, and IRQ notifications (exact primitives already modeled in `include/ddk/Services.hpp`). |
| `drivers/virtio/virtio_blk.{hpp,cpp}` | 526 | **Userspace** | `EL0` VirtIO-Blk Driver Server | Communicates with `ext2` server over shared-memory ring buffers + IPC. |
| `drivers/virtio/virtio_gpu.{hpp,cpp}` | 900 | **Userspace** | `EL0` VirtIO-GPU Driver Server | Owns 2D scanout resource and `TRANSFER_TO_HOST_2D`/`RESOURCE_FLUSH`; exposes framebuffer shared memory to compositors. |
| `drivers/virtio/virtio_input.{hpp,cpp}` + `kernel/input/*` | 834 | **Userspace** | `EL0` VirtIO-Input / `evdev` Server | Captures HID events via delegated IRQ + Virtqueue and serves `/dev/input/event<N>` streams to Wayland compositors. |
| `drivers/virtio/virtio_net.{hpp,cpp}` | 751 | **Userspace** | `EL0` VirtIO-Net Driver Server | Optional module; feeds the `EL0` TCP/IP server. Cleanly absent (`-ENETDOWN` / `-EAFNOSUPPORT`) when unstarted. |

### 3.4 `kernel/ipc/` (4 files, 1,265 lines)

| File(s) | Lines | Classification | Target Owner | Notes & Decoupling Requirements |
| :--- | ---: | :--- | :--- | :--- |
| *(New Ring-0 Core Primitive)* | — | **Ring-0 Core** | Stays in `EL1` | Structured IPC endpoints/ports, capability/handle transfer, shared-memory object grants, and IRQ/event notifications (tracked in Epic #307 Workstream 2). |
| `Pipe.{hpp,cpp}` | 408 | **Split** | Ring-0 IPC primitive or `EL0` IPC server | Currently couples to `fs/Vfs.hpp` (`vfs_alloc_inode`, `vfs_alloc_file`, `FileOperations`). Detach from VFS `Inode` by backing pipes directly with Ring-0 handle/endpoint ops (or hosting pipes in the `EL0` IPC/VFS server). |
| `EventLoop.{hpp,cpp}` | 857 | **Split** | Ring-0 readiness core + `EL0` handle polling | `EventFd`, `TimerFd`, and `EpollInstance` currently attach anonymous VFS `Inode`s and call `vfs_poll()`. Generalize `EpollInstance` to wait on generic kernel handle/endpoint readiness bits so both Ring-0 objects (`TimerFd`, `EventFd`, IPC endpoints) and `EL0` server handles work uniformly. |

### 3.5 `kernel/syscalls/` (10 files, 6,321 lines)

| File(s) | Lines | Classification | Target Owner | Notes & Decoupling Requirements |
| :--- | ---: | :--- | :--- | :--- |
| `SyscallDispatcher.cpp` | 736 | **Ring-0 Core** | Stays in `EL1` | Thin `svc #0` entry table routing 98 AArch64 syscalls either to Ring-0 core handlers or to the IPC server-bridge layer; unknown syscalls return `-ENOSYS`. |
| `SyscallHelpers.cpp`, `SyscallInternal.hpp` | 588 | **Split** | `EL1` user-copy helpers | `validate_user_*`, bounded string copy, and user-pointer helpers stay in `EL1`; remove `fs/Vfs.hpp` dependency from `SyscallInternal.hpp`. |
| `MemorySyscalls.cpp` | 408 | **Ring-0 Core** | Stays in `EL1` | `brk`, `mmap`, `munmap`, `mprotect` manipulate `AddressSpace` and page tables directly. File-backed `mmap` resolves backing memory objects via IPC/pager handles instead of raw `Inode*`. |
| `ProcessSyscalls.cpp` | 881 | **Split** | Mostly `EL1` (`execve` path via VFS IPC) | `clone`, `exit`, `exit_group`, `wait4`, `getpid`/`gettid`, `set_tid_address`, `prlimit64`, `setpgid`/`setsid`, `futex`/`tkill`/`tgkill` stay in `EL1`; `sys_execve` fetches executable bytes through the `EL0` VFS server instead of direct `vfs_open()`. |
| `SignalSyscalls.cpp` | 138 | **Ring-0 Core** | Stays in `EL1` | `rt_sigaction`, `rt_sigprocmask`, `rt_sigreturn`, `kill`/`tkill`/`tgkill` manipulate trap frames and `SignalTable` directly. |
| `TimeSyscalls.cpp` | 243 | **Ring-0 Core** | Stays in `EL1` | `clock_gettime`, `gettimeofday`, `nanosleep`, `times`, `getrusage`, `uname`, `sysinfo`, `getrandom`. |
| `EventSyscalls.cpp` | 358 | **Ring-0 Core** | Stays in `EL1` | `eventfd2`, `epoll_create1/ctl/pwait`, `timerfd_*`, `futex` operate directly on Ring-0 wait/notification primitives and handle readiness. |
| `FileSyscalls.cpp` | 1,702 | **Split → Thin IPC Proxy** | `EL1` proxy → `EL0` VFS Server | Largest single syscall file. Descriptor-table ops (`dup`, `dup3`, `close`, `fcntl` `F_GETFD`/`F_SETFD`) stay in `EL1`; path/FS/stat/read/write/ioctl ops forward over IPC + shared memory to the `EL0` VFS server (dropping direct `fs/devfs` and `fs/tmpfs` includes). |
| `SocketSyscalls.cpp` | 1,267 | **Split → Thin IPC Proxy** | `EL1` proxy → `EL0` Socket/Net Servers | Thin Ring-0 validation + capability marshaling (`SCM_RIGHTS` translates handle IDs across processes) forwarding socket lifecycle and I/O to `EL0` `AF_UNIX` / `AF_INET` servers (returning `-EAFNOSUPPORT` cleanly when optional net server is absent). |

---

## 4. Target Microkernel Architecture

```mermaid
flowchart TB
    subgraph EL0_APPS["Unprivileged User Applications (EL0)"]
        BASH["Shells & CLI (/bin/bash, BusyBox)"]
        WL["Wayland Compositor & wl_shm Clients"]
    end

    subgraph EL0_SERVERS["Modular Userspace Servers & Optional Modules (EL0)"]
        ROOT["Root / Init Server (cpio rootfs)"]
        VFS_SRV["VFS & FS Servers (tmpfs, ext2, devfs)"]
        DRV_SRV["Device Driver Servers (virtio-blk, virtio-gpu, virtio-input, ramfb)"]
        NET_SRV["Optional Network & Socket Servers (virtio-net, TCP/IP, AF_UNIX)"]
    end

    subgraph EL1["Minimal Ring-0 Microkernel Core (EL1 TCB)"]
        TRAP["Trap / Syscall Boundary (boot.s, trap_aarch64, SyscallDispatcher)"]
        SCHED["Process, Thread, Scheduler, Signal, Futex, HandleTable"]
        MM["PFA, KernelHeap, AddressSpace, Shared-Memory Objects"]
        IPC_CORE["Core IPC Endpoints, Capability Transfer, EventLoop"]
        DELEG["Hardware Delegation (GICv2 IRQ, Timer, Early PL011, MMIO/DMA Grants)"]
    end

    EL0_APPS -- "svc #0" --> TRAP
    TRAP -- "Core MM / Proc / Sig / Time / Futex" --> SCHED
    TRAP -- "Core mmap / brk" --> MM
    TRAP -- "Thin IPC Proxy (VFS / Socket / Device)" --> IPC_CORE

    IPC_CORE <--> ROOT
    IPC_CORE <--> VFS_SRV
    IPC_CORE <--> DRV_SRV
    IPC_CORE <--> NET_SRV

    MM <--> VFS_SRV
    MM <--> DRV_SRV
    DELEG -- "Delegated IRQs & MMIO/DMA (include/ddk)" --> DRV_SRV
    DELEG -- "Delegated NIC IRQ & DMA" --> NET_SRV
```

---

## 5. Direct Ring-0 Coupling Inventory (Tracked & Resolved in #310 / #311)

The following table tracks direct `#include` and call edges from non-test Ring-0 files into extractable subsystems (`fs/`, `drivers/`, `net/`, `input/`, `shell/`):

| Ring-0 Source File | Extractable Header(s) / Dependency | Status & Decoupling Mechanism |
| :--- | :--- | :--- |
| `kernel/main.cpp` | `drivers/*`, `fs/{devfs,ext2,rootfs,tmpfs}/*.hpp`, `shell/shell.hpp` | **Decoupled (#311):** Pure Ring-0 bootstrapper with zero subsystem includes; invokes staged hooks via `Kernel::Core::SubsystemRegistry`. All in-tree subsystem bring-up lives in `kernel/hal/targets/qemu_virt/in_tree_subsystems.cpp` (gated by `ENABLE_IN_TREE_BOOT`). |
| `kernel/hal/platform.hpp` | `drivers/block/block_device.hpp`, `drivers/video/framebuffer.hpp`, `net/NetworkDevice.hpp` *(plus `gicv2.hpp`, `pl011.hpp` which stay `EL1`)* | **Decoupled (#311):** Replaced concrete peripheral header includes with forward declarations; `primary_framebuffer()` moved into `platform_gpu.cpp`. |
| `kernel/hal/targets/qemu_virt/platform_{block,gpu,input,net}.cpp`, `in_tree_subsystems.cpp` & `fw_cfg.hpp` | `drivers/virtio/*`, `drivers/firmware/fw_cfg.hpp`, `fs/devfs/devfs.hpp` | **Separated (#310/#311):** Moved out of `KERNEL_RING0_*_SRCS` into `KERNEL_IN_TREE_MOD_TARGET_SRCS`, gated by `ENABLE_*` toggles and omitted from `kernel-minimal`. |
| `kernel/mm/AddressSpace.{hpp,cpp}` | `fs/PageCache.hpp` *(resolved)*; `fs/Inode.hpp` *(deferred)* | **Partially decoupled (#311):** Removed `fs/PageCache.hpp` include from `AddressSpace.cpp` via pluggable `AddressSpace::FilePageResolverFn` (self-registered by `PageCache.cpp`). Replacing `Inode*` in `Vma` with a generic `MemoryObject` / external-pager interface remains for Workstream 3. |
| `kernel/mm/heap.cpp` & `arch/aarch64-linux-gnu/{arch_test.cpp,user_test.s}` | Kernel-thread self-test harness (`HAL::Test`) | **Decoupled (#311):** Moved `kthread_exit_trampoline` to `arch/aarch64-linux-gnu/cpu.cpp`, gated `run_concurrent_refcount_test()` on `HOST_TEST || MILO_ENABLE_KERNEL_SHELL`, and gated `arch_test.cpp` / `user_test.s` on `ENABLE_KERNEL_SHELL=1`. |
| `kernel/process/Process.cpp` | `fs/devfs/devfs.hpp` (`console_{set,get}_foreground_pgid`, `devfs_open_console`) | **Decoupled (#311):** Foreground PGID state now lives in Ring-0 `Process.cpp` (`devfs` delegates to it), and stdio FD setup uses pluggable `Kernel::Process::StdioInitFn` self-registered by `devfs.cpp`. |
| `kernel/syscalls/SyscallDispatcher.cpp` | Direct calls into `SocketSyscalls.cpp` (`sys_socket`..`sys_recvmsg`) | **Decoupled (#311):** Socket syscalls dispatch via pluggable `Kernel::Syscalls::SyscallDomainHandler` (`register_socket_syscall_handler`), self-registered by `SocketSyscalls.cpp` when `ENABLE_AF_UNIX=1` and returning `ERR_ENOSYS` when omitted (`kernel-minimal`). |
| `kernel/process/FileDescriptor.hpp` & `FdTable.cpp` | `fs/File.hpp`, `fs/Inode.hpp`, `fs/Vfs.hpp` | **Decoupled (#329):** `FdTable` stores `Kernel::Core::KernelHandle*` and `AddressSpace` VMAs store `Kernel::MM::MemoryObject*`; Ring-0 IPC/Shm/Device/Pipe/Event/Proxy handles and `FS::File`/`FS::Inode` implement these interfaces without `kernel/fs/` coupling in Ring 0. |
| `kernel/ipc/Pipe.hpp`, `EventLoop.{hpp,cpp}` | `fs/Vfs.hpp`, `fs/File.hpp` | **Planned (Workstream 2/3):** Implement `Pipe`, `EventFd`, `TimerFd`, and `EpollInstance` directly on the generalized `KernelHandle` interface rather than allocating dummy VFS `Inode`s. |
| `kernel/syscalls/SyscallInternal.hpp` | `fs/Vfs.hpp` | **Planned (Workstream 2/3):** Remove VFS header dependency once handle abstractions replace `FS::File*` / `FS::Dentry*`. |
| `kernel/syscalls/FileSyscalls.cpp` | `fs/devfs/devfs.hpp`, `fs/tmpfs/tmpfs.hpp` (`tmpfs_create_anon_file`) | **Planned (Workstream 3):** Back `memfd_create` with a Ring-0 anonymous `ShmObject` rather than `tmpfs`, and route filesystem syscalls through an abstract `VfsBackend` / IPC proxy interface. |
| `kernel/syscalls/SocketSyscalls.cpp` | `net/af_unix.hpp` | **Planned (Workstream 4):** Transition `SocketSyscalls.cpp` from direct `af_unix.cpp` calls to an IPC proxy forwarding to an `EL0` socket/network server (`ENABLE_AF_UNIX=0` already compiles and links cleanly without it). |

---

## 6. Build-Target Separation (Implemented in #310 & #311)

In [`kernel/kernel.mk`](../kernel/kernel.mk) and [`Makefile`](../Makefile), compilation sources and targets are separated into distinct groups while preserving full `HOST_TEST` coverage:

1. **`KERNEL_RING0_CORE_SRCS` / `KERNEL_RING0_TARGET_SRCS`** *(always linked into `kernel.elf` and `kernel_host_tests`)*:
   - `kernel/boot/fdt.cpp`, `kernel/core/{log,subsystems}.cpp`, `kernel/ddk/KernelPlatformServices.cpp`
   - `kernel/drivers/irq/gicv2.cpp`, `kernel/drivers/uart/pl011.cpp`
   - `kernel/mm/{AddressSpace,heap,pfa}.cpp`
   - `kernel/process/{FdTable,Process,Signal,resource,scheduler,stack_builder,wait_queue}.cpp`
   - `kernel/sync/Futex.cpp`, `kernel/ipc/{EventLoop,Pipe}.cpp`, `kernel/loader/{elf64,elf_loader}.cpp`
   - `kernel/syscalls/{EventSyscalls,MemorySyscalls,SyscallHelpers}.cpp`
   - Plus target-only Ring-0 files: `arch/$(ARCH)/cpu.cpp`, `kernel/hal/targets/qemu_virt/{platform_board,timer}.cpp`, `kernel/main.cpp`, `kernel/runtime/cxx_abi.cpp`, `kernel/syscalls/{ProcessSyscalls,SignalSyscalls,SyscallDispatcher,TimeSyscalls}.cpp`.
2. **`KERNEL_MOD_*_SRCS`** *(transitional in-tree subsystems gated by `ENABLE_IN_TREE_BOOT`, `ENABLE_VFS`, `ENABLE_AF_UNIX`, `ENABLE_EXT2`, `ENABLE_VIRTIO_NET`, `ENABLE_VIRTIO_BLK`, `ENABLE_VIRTIO_GPU`, `ENABLE_VIRTIO_INPUT`, and derived `ENABLE_VIRTIO_BUS`)*:
   - `kernel/hal/targets/qemu_virt/in_tree_subsystems.cpp` *(staged boot hooks for transitional in-tree mounts, drivers, and shell)*
   - `kernel/fs/**`, `kernel/net/af_unix.cpp`, `kernel/input/InputQueue.cpp`
   - `kernel/drivers/{firmware,video,virtio}/**`, `kernel/hal/targets/qemu_virt/platform_{block,gpu,input,net}.cpp`
   - `kernel/syscalls/{FileSyscalls,SocketSyscalls}.cpp` *(shrinking into thin IPC proxies as servers move to `EL0`)*.
3. **Standalone Build Targets (`Makefile`)**:
   - `make kernel`: builds only `build/kernel.bin` (default full configuration).
   - `make kernel-minimal`: builds a slimmed Ring-0 image into `build/minimal/kernel.bin` with `ENABLE_KERNEL_SHELL=0 ENABLE_IN_TREE_BOOT=0 ENABLE_VFS=0 ENABLE_AF_UNIX=0 ENABLE_EXT2=0 ENABLE_VIRTIO_NET=0 ENABLE_VIRTIO_BLK=0 ENABLE_VIRTIO_GPU=0 ENABLE_VIRTIO_INPUT=0` (omits `kernel/fs/`, `DummyDriver`, `arch_test.cpp`, and `user_test.s` from `kernel.elf`, bootstrapping `/bin/root_vfs_server` in EL0 via `kernel/boot/initrd_cpio.cpp`).
   - `make modules`: exports the standalone DDK SDK (`build/ddk/`) and builds out-of-tree DDK module archives (`build/modules/dummy/libdummy_driver.a`) strictly against `-Ibuild/ddk/include`.
   - `make servers` / `make userspace`: builds `USERSPACE_SERVER_BINS` (`wl_compositor`, `unix_echo_server`) and `USERSPACE_APP_BINS` independently of `kernel.elf`.
4. **`KERNEL_SHELL_SRCS` / `KERNEL_SHELL_TEST_SRCS`** *(gated by `ENABLE_KERNEL_SHELL`, default `1`)*:
   - `kernel/shell/shell.cpp`, `kernel/shell/tests/*.cpp`, `arch/$(ARCH)/arch_test.cpp`, and `arch/$(ARCH)/user_test.s`, omitted when `ENABLE_KERNEL_SHELL=0`.

---

## 7. QEMU Verification Matrix & Remaining Extraction Gaps (#319)

Automated QEMU verification (`make verify-qemu` / [`scripts/verify_qemu_microkernel.py`](../scripts/verify_qemu_microkernel.py)) validates the refactored kernel across three build footprints:

| Profile | Build Target / Toggles | Image Size | Verified Workloads |
| :--- | :--- | ---: | :--- |
| **Ring-0 Minimal** | `make kernel-minimal` (all 9 `ENABLE_*=0`, zero `kernel/fs/`) | ~340 KiB | Clean AArch64 boot + bootstraps `/bin/root_vfs_server` in EL0 from initrd CPIO |
| **Slimmed Desktop** | `make kernel-slim-desktop` (`ENABLE_EXT2=0`, `ENABLE_VIRTIO_NET=0`, `ENABLE_VIRTIO_BLK=0`) | ~885 KiB | Debian arm64 glibc `/bin/bash`, `/bin/hello_dyn`, `test dyn_exec` (4/4), `test wayland` (11/11), `test svc_mgr` (6/6), `test sys_route` (6/6) with zero block/net hardware |
| **Full Parity** | `make all` (default) | ~932 KiB | Debian arm64 glibc `/bin/bash`, `/bin/hello_dyn`, `test dyn_exec` (4/4), `test wayland` (11/11), `test distro_abi` (19/19), and `test all` (301/301, `failed=0`) |

Standalone EL0 server binaries (`user/root_vfs_server.c` and `user/net_tcpip_server.c`, plus `user/wl_compositor.c` and `user/unix_echo_server.c`) are built via `make servers` and packaged into the initrds. Remaining post-#329 work is incremental migration of remaining QEMU tests and optional `EL0` block/ext2 drivers.
