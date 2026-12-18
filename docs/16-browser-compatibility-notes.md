<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com> -->

# 16. Browser Compatibility Notes, Launch Flags & Known Limitations (Issue #484)

## 1. Purpose & Architectural Boundary

This document records the reproducible QEMU setup, required launch flags and environment variables, verified capabilities, and known/deferred limitations for running precompiled Debian Bookworm `arm64` Chromium (`150.0.7871.100`) on Milo (Epic #305, #481–#484).

All browser-specific rootfs staging and launch flags remain cleanly separated in userspace tooling (`scripts/setup_debian_chromium_disk.sh` and `Makefile` targets) rather than adding browser-specific workarounds to Ring-0 kernel code. Kernel additions made during bring-up are general-purpose POSIX/Linux ABI improvements:
- **512 GiB AArch64 user VA space, O(mapped) range scans & anonymous VMA coalescing** (`arch/aarch64-linux-gnu/mmu_aarch64.cpp`, `arch/aarch64-linux-gnu/cpu.cpp`, `kernel/mm/AddressSpace.cpp`, `kernel/mm/AddressSpace.hpp`, `kernel/syscalls/MemorySyscalls.cpp`)
- **High-VA PIE load bias, 4096-VMA table capacity & `MAP_ANONYMOUS` Linux fd semantics** (`kernel/loader/elf_loader.cpp`, `kernel/mm/AddressSpace.hpp`, `kernel/syscalls/MemorySyscalls.cpp`)
- **`SYS_FACCESSAT` 3-arg Linux ABI, `/proc/self/exe` preservation across `execve`, `/proc/<pid>/task` enumeration, and `sys_openat`/`sys_accept4` post-block FD slot allocation** (`kernel/syscalls/SyscallDispatcher.cpp`, `kernel/syscalls/ProcessSyscalls.cpp`, `kernel/syscalls/FileSyscalls.cpp`, `kernel/syscalls/SocketSyscalls.cpp`, `kernel/fs/procfs/procfs.cpp`)
- **AArch64 EL0 counter/cache access (`CNTKCTL_EL1.EL0PCTEN|EL0VCTEN`, `SCTLR_EL1.DZE|UCT|UCI`) and multi-block `ext4` extent reads** (`kernel/hal/targets/qemu_virt/timer.cpp`, `arch/aarch64-linux-gnu/mmu_aarch64.cpp`, `kernel/fs/ext2/ext2.cpp`)
- **`tmpfs` / VFS scale ceilings** (`kTmpfsMaxInodes = 512U`, `kTmpfsMaxPagesPerFile = 16384U` / 64 MiB per file, `kMaxFiles = 2048U`)
- **`AF_UNIX` `SOCK_SEQPACKET` & `SO_PASSCRED` / `SO_REUSEADDR` / `SO_KEEPALIVE`** (`kernel/uapi/socket.hpp`, `kernel/net/af_unix.cpp`, `kernel/syscalls/SocketSyscalls.cpp`)

## 2. Reproducible Disk Image & QEMU Launch Setup

### 2.1 Build & Stage Disk Image
```sh
make -j"$(nproc)" all
make setup-debian-chromium-disk
```
- `scripts/setup_debian_chromium_disk.sh` builds a `1280 MiB` `ext4` disk image (`build/debian-chromium.img`) containing Debian Bookworm `arm64` `chromium` and its transitive `Depends` + `Pre-Depends` (`249` packages).
- `make run-debian-chromium` boots `build/kernel.bin` with `initrds/debian-bash.cpio`, `build/debian-chromium.img`, and `QEMU_MEM=4096M`.

### 2.2 Quick Start (`enter-debian`)
Inside the `milo>` shell, start `bash` and use `/bin/enter-debian` (staged into `initrds/debian-bash.cpio`):
```sh
milo> bash
enter-debian                  # mounts /mnt, starts /bin/wl_compositor, drops into chroot /bin/bash
enter-debian --chromium       # mounts /mnt, starts /bin/wl_compositor, launches Chromium on Wayland
```
`enter-debian` is idempotent (safe to re-run when `/mnt` or `/bin/wl_compositor` is already active) and accepts `--chromium [URL]`, `--no-compositor`, `--device DEV`, `--mountpoint DIR`, or `-- COMMAND [ARGS...]`.

### 2.3 Manual Mounts & Wayland Compositor
Inside the `milo>` shell, start `bash` and mount the `ext4` disk image and virtual filesystems:
```sh
mkdir -p /mnt && mount -t ext4 /dev/vda /mnt
mount -t devfs devfs /mnt/dev
mount -t proc proc /mnt/proc
mount -t sysfs sysfs /mnt/sys
mount -t tmpfs tmpfs /mnt/tmp
mkdir -p /mnt/run/user/0

# Start Milo's Wayland compositor so the socket is visible inside the chroot
XDG_RUNTIME_DIR=/mnt/run/user/0 /bin/wl_compositor --max-frames 5 --timeout-ms 210000 &
```

### 2.3 Staged Launch Flags & Environment Variables
```sh
printf '<html><body><h1>Hello Milo</h1></body></html>' > /mnt/tmp/test.html

/mnt/usr/sbin/chroot /mnt /usr/bin/env \
  HOME=/root \
  LC_ALL=C.UTF-8 \
  LANG=C.UTF-8 \
  LANGUAGE=en_US:en \
  XDG_RUNTIME_DIR=/run/user/0 \
  WAYLAND_DISPLAY=wayland-0 \
  WAYLAND_DEBUG=1 \
  DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent \
  /usr/lib/chromium/chromium \
  --no-sandbox \
  --ozone-platform=wayland \
  --disable-gpu \
  --disable-gpu-compositing \
  --in-process-gpu \
  --disable-dev-shm-usage \
  --password-store=basic \
  --no-zygote \
  --no-first-run \
  --no-default-browser-check \
  --disable-extensions \
  --disable-background-networking \
  --disable-component-update \
  --disable-default-apps \
  --disable-sync \
  --renderer-process-limit=1 \
  --user-data-dir=/tmp/chrome-prof \
  --lang=en-US \
  --enable-logging=stderr \
  file:///tmp/test.html
```

| Flag / Env Var | Reason Required on Milo |
| --- | --- |
| `--no-sandbox` | Seccomp-BPF (`PR_SET_SECCOMP` / `SYS_SECCOMP`) and user/PID namespaces (`CLONE_NEWUSER` / `CLONE_NEWPID`) are not implemented in Ring-0. |
| `--ozone-platform=wayland` | Targets Milo's `/bin/wl_compositor` (`wl_compositor`, `wl_shm`, `wl_seat`, `xdg_wm_base`, `wl_output`, `wl_subcompositor`) without an X11 server. |
| `--disable-gpu --disable-gpu-compositing` | No DRM render node (`/dev/dri/renderD*`) is exposed (`drmGetDevices2()` reports `ENOENT`); runs Viz software compositing (`WaylandCanvasSurface` -> `wl_shm`). Note: avoid `--use-gl=disabled` on Ozone/Wayland. |
| `--single-process` (or `--in-process-gpu --no-zygote --renderer-process-limit=1`) | `--single-process` boots in ~24s on single-core QEMU TCG and commits double-buffered `1050x780` `wl_shm` frames directly to `/bin/wl_compositor` (`/dev/fb0`) and renders `--headless=new --screenshot` PNGs in ~39s; multi-process mode also boots cleanly under `QEMU_MEM=4096M`. |
| `--disable-dev-shm-usage` | Routes temporary shared-memory buffers to `tmpfs` `/tmp` (`/dev/shm` `tmpfs` itself also supports up to 64 MiB per file). |
| `--password-store=basic` + `DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent` | Avoids D-Bus autolaunch and keyring stalls when no session bus daemon is running. |
| `LC_ALL=C.UTF-8 LANG=C.UTF-8` | `build/debian-chromium.img` strips `/usr/share/locale` and ships `/usr/lib/locale/C.utf8`. |

## 3. Verified Capabilities

- **Dynamic Linking & Large PIE Loading:** `chromium --version` executes cleanly and outputs `Chromium 150.0.7871.100`; multi-block `ext4` extent reads cut cold 264 MiB binary load time from ~25s to ~11s in QEMU TCG.
- **Large Physical RAM VMs (`>= 4 GiB`):** User `TTBR0` shares only `KERNEL_RAM_L1_IDX` (`0x40000000..0x7FFFFFFF`) while kernel RAM accesses use `TTBR1`; `boot lazy_mm` (`9/9`) and `test all` pass at `2048M` and `4096M` RAM (`8192M` boots cleanly with `boot lazy_mm` `9/9`).
- **Virtual Memory, PartitionAlloc & `madvise`:** 512 GiB user VA space (`USER_SPACE_MAX_VA = 0x0000008000000000ULL`), 4096-VMA table capacity with anonymous VMA coalescing on `mprotect`, `MAP_ANONYMOUS` Linux fd semantics, and O(mapped) `is_range_mapped()` / `discard_anon_range()` (`MADV_DONTNEED`) allow Chromium's multi-GiB PartitionAlloc GigaCage and GWP-ASan to run cleanly.
- **Live Chromium Software Frame Rendering onto `/dev/fb0`:** Under `QEMU_MEM=4096M`, precompiled Debian `arm64` Chromium (`150.0.7871.100`) completes full Ozone/Wayland and GTK3/GDK handshakes against `/bin/wl_compositor` (`wl_compositor`, `wl_shm` + `wl_shm_pool.resize`, `wl_seat`, `xdg_wm_base`, `wl_output` v3 `1280x800`, `wl_subcompositor` v1), creates `wl_surface` + `xdg_surface` + `xdg_toplevel` (`chromium-browser`), receives `wl_surface.enter` and activated `xdg_toplevel.configure`, sends `xdg_surface.ack_configure`, renders `file:///tmp/test.html` in Blink/V8/Skia/Viz, updates the Wayland window title to `"test.html - Chromium"`, maps double-buffered `1050x780` (`3,276,000`-byte `ARGB8888`) `wl_shm_pool` buffers plus `10x16` cursor buffers via `SCM_RIGHTS`, and commits live `wl_surface` frames (`frames > 16` in ~24s) onto `/dev/fb0` (and writes valid `--headless=new --screenshot` PNGs in ~39s).
- **Shared Memory, Futex, MM & IPC Scale:** `/dev/shm` (`01777` `tmpfs`) supports 64 MiB files (`kTmpfsMaxPagesPerFile = 16384U`), `kMaxFiles = 2048U`, `>8 MiB` `memfd_create` (`MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL | MFD_EXEC`) with `fcntl` `F_ADD_SEALS`/`F_GET_SEALS`, `SCM_RIGHTS` FD passing, `epoll` (`kEpollMaxWatches = 256U`) with inbound `event_epoch()` tracking and targeted `wake_poll_waiters_for()` wakeups, `kMaxFutexWaiters = 512U` with `Blocked` scheduler sleep queues and atomic `IrqGuard` sleep transitions in `Futex` and `EventFd`, `mprotect(PROT_READ)` clearing `DESC_COW` on AArch64 PTEs for Chromium `base::ProtectedMemory`, `BRK64` `force_sig(SIGTRAP)` semantics, `AF_UNIX` `SOCK_SEQPACKET`, and `SO_PASSCRED` (`tests/host/browser_shm_ipc_scale_test.cpp`, `tests/host/browser_wayland_bringup_test.cpp`).
- **Wayland ABI Baseline:** Precompiled Debian `arm64` Wayland clients (`wayland-info`, `weston-simple-shm`, `weston-simple-damage`) pass against `/bin/wl_compositor` (`scripts/verify_wayland_abi.py`, `wayland 11/11`).

## 4. Known Limitations & Deferred Follow-Up Items

1. **Multi-Process `--in-process-gpu` TCG Latency & Out-of-Process GPU Process:**
   - `--single-process` commits live `wl_shm` frames in ~24s; multi-process mode (`--no-zygote --in-process-gpu`) loads `test.html` and updates `xdg_toplevel.set_title` cleanly, while spawning multiple 264 MiB `chromium` subprocesses without `--single-process` remains slow on single-core QEMU TCG.
2. **Crashpad Handler Subprocess Spawn:**
   - `posix_spawn /usr/lib/chromium/chrome_crashpad_handler` fails with `Invalid argument (22)` (`EINVAL`); Chromium logs a non-fatal warning and continues.
3. **Synchronous `execve` Staging Buffer:**
   - `vfs_exec_binary_reader()` reads the full 264 MiB `chromium` ELF into a contiguous physical allocation per `execve`; demand-paged `PT_LOAD` execution is deferred (mitigated by multi-block `ext4` extent reads and `QEMU_MEM=4096M` via `make run-debian-chromium`).
4. **Sandboxing & Kernel ABI Syscalls:**
   - Landlock (`ENOSYS nr=444`), seccomp-BPF, user/PID/network namespaces, `/proc/<pid>/{oom_score_adj,uid_map,gid_map}`, and `/sys/class/drm` are deferred.
5. **Wayland Compositor Extensions for Full Browser UI:**
   - `/bin/wl_compositor` advertises `wl_compositor`, `wl_shm` (with `resize`), `wl_seat`, `xdg_wm_base`, `wl_output` v3, and `wl_subcompositor` v1; `wp_viewporter`, `text-input-v3`, clipboard (`wl_data_device_manager`), and interactive resize/decorations remain future work.
