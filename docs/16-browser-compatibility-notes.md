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

### 2.2 In-Guest Mounts & Wayland Compositor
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
| `--disable-gpu --disable-gpu-compositing --in-process-gpu` | No DRM render node (`/dev/dri/renderD*`) is exposed (`drmGetDevices2()` reports `ENOENT`); runs Viz in-process for software rendering. |
| `--no-zygote --renderer-process-limit=1` | Uses direct `fork()`/`execve("/proc/self/exe")` subprocess spawning under `QEMU_MEM=4096M` (note: upstream Chromium 150 `--single-process` hits a null `DiscardableMemoryAllocator` dereference in Skia). |
| `--disable-dev-shm-usage` | Routes temporary shared-memory buffers to `tmpfs` `/tmp` (`/dev/shm` `tmpfs` itself also supports up to 64 MiB per file). |
| `--password-store=basic` + `DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent` | Avoids D-Bus autolaunch and keyring stalls when no session bus daemon is running. |
| `LC_ALL=C.UTF-8 LANG=C.UTF-8` | `build/debian-chromium.img` strips `/usr/share/locale` and ships `/usr/lib/locale/C.utf8`. |

## 3. Verified Capabilities

- **Dynamic Linking & Large PIE Loading:** `chromium --version` executes cleanly and outputs `Chromium 150.0.7871.100`; multi-block `ext4` extent reads cut cold 264 MiB binary load time from ~25s to ~11s in QEMU TCG.
- **Large Physical RAM VMs (`>= 4 GiB`):** User `TTBR0` shares only `KERNEL_RAM_L1_IDX` (`0x40000000..0x7FFFFFFF`) while kernel RAM accesses use `TTBR1`; `boot lazy_mm` (`9/9`) and `test all` pass at `2048M` and `4096M` RAM (`8192M` boots cleanly with `boot lazy_mm` `9/9`).
- **Virtual Memory, PartitionAlloc & `madvise`:** 512 GiB user VA space (`USER_SPACE_MAX_VA = 0x0000008000000000ULL`), 4096-VMA table capacity with anonymous VMA coalescing on `mprotect`, `MAP_ANONYMOUS` Linux fd semantics, and O(mapped) `is_range_mapped()` / `discard_anon_range()` (`MADV_DONTNEED`) allow Chromium's multi-GiB PartitionAlloc GigaCage and GWP-ASan to run cleanly.
- **Multi-Process Chromium & Wayland Windowing:** Under `QEMU_MEM=4096M`, precompiled Debian `arm64` Chromium (`150.0.7871.100`) completes full Ozone/Wayland and GTK3/GDK handshakes against `/bin/wl_compositor` (`wl_compositor`, `wl_shm` + `wl_shm_pool.resize`, `wl_seat`, `xdg_wm_base`, `wl_output` v3 `1280x800`, `wl_subcompositor` v1), creates `wl_surface` + `xdg_surface` + `xdg_toplevel` (`chromium-browser`), receives `wl_surface.enter` and activated `xdg_toplevel.configure`, sends `xdg_surface.ack_configure`, spawns `StorageService`, `NetworkService`, and `Renderer` subprocesses via `fork()` + `execve("/proc/self/exe")` with zero kernel traps, parses `file:///tmp/test.html` in Blink/V8, and updates the Wayland window title to `"test.html - Chromium"`.
- **Shared Memory, Futex & IPC Scale:** `/dev/shm` (`01777` `tmpfs`) supports 64 MiB files (`kTmpfsMaxPagesPerFile = 16384U`), `kMaxFiles = 2048U`, `>8 MiB` `memfd_create` `MAP_SHARED` cross-process sharing, `SCM_RIGHTS` FD passing, `epoll` (`kEpollMaxWatches = 256U`) with inbound `event_epoch()` tracking so `EPOLLET` never drops edges across rapid drain-and-refill, `kMaxFutexWaiters = 512U` with atomic `IrqGuard` sleep transitions in `Futex` and `EventFd`, `AF_UNIX` `SOCK_SEQPACKET`, and `SO_PASSCRED` (`tests/host/browser_shm_ipc_scale_test.cpp`, `tests/host/browser_wayland_bringup_test.cpp`).
- **Wayland ABI Baseline:** Precompiled Debian `arm64` Wayland clients (`wayland-info`, `weston-simple-shm`, `weston-simple-damage`) pass against `/bin/wl_compositor` (`scripts/verify_wayland_abi.py`, `wayland 11/11`).

## 4. Known Limitations & Deferred Follow-Up Items

1. **Chromium Viz / `WaylandCanvasSurface` Frame Presentation:**
   - Chromium completes full `xdg_toplevel` configuration (`ack_configure`), spawns `Chrome_InProcGp` / `Chrome_ChildIOT` / `VizCompositorTh` cleanly with zero syscall errors, and loads `file:///tmp/test.html` (`set_title("test.html")`), but Viz has not yet received `CreateFrameSinkManager` / `CreateRootCompositorFrameSink` (`VizCompositorTh` remains idle in `MessagePumpDefault::Run()`, `frames=0` in both Wayland and `--headless=new --screenshot` modes, and out-of-process `gpu-process` exceeds single-core TCG timeouts). Investigating why `BrowserMain` / `GpuProcessHost` never activates `VizCompositorTh` under `--in-process-gpu` (or accelerating multi-process TCG startup for out-of-process `gpu-process`) remains follow-up work.
2. **Crashpad Handler Subprocess Spawn:**
   - `posix_spawn /usr/lib/chromium/chrome_crashpad_handler` fails with `Invalid argument (22)` (`EINVAL`); Chromium logs a non-fatal warning and continues.
3. **Synchronous `execve` Staging Buffer:**
   - `vfs_exec_binary_reader()` reads the full 264 MiB `chromium` ELF into a contiguous physical allocation per `execve`; demand-paged `PT_LOAD` execution is deferred (mitigated by multi-block `ext4` extent reads and `QEMU_MEM=4096M` via `make run-debian-chromium`).
4. **Sandboxing & Kernel ABI Syscalls:**
   - Landlock (`ENOSYS nr=444`), seccomp-BPF, user/PID/network namespaces, `/proc/<pid>/{oom_score_adj,uid_map,gid_map}`, and `/sys/class/drm` are deferred.
5. **Wayland Compositor Extensions for Full Browser UI:**
   - `/bin/wl_compositor` advertises `wl_compositor`, `wl_shm` (with `resize`), `wl_seat`, `xdg_wm_base`, `wl_output` v3, and `wl_subcompositor` v1; `wp_viewporter`, `text-input-v3`, clipboard (`wl_data_device_manager`), and interactive resize/decorations remain future work.
