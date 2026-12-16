<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com> -->

# 16. Browser Compatibility Notes, Launch Flags & Known Limitations (Issue #484)

## 1. Purpose & Architectural Boundary

This document records the reproducible QEMU setup, required launch flags and environment variables, verified capabilities, and known/deferred limitations for running precompiled Debian Bookworm `arm64` Chromium (`150.0.7871.100`) on Milo (Epic #305, #481–#484).

All browser-specific rootfs staging and launch flags remain cleanly separated in userspace tooling (`scripts/setup_debian_chromium_disk.sh` and `Makefile` targets) rather than adding browser-specific workarounds to Ring-0 kernel code. Kernel additions made during bring-up are general-purpose POSIX/Linux ABI improvements:
- **512 GiB AArch64 user VA space & O(mapped) range scans** (`arch/aarch64-linux-gnu/mmu_aarch64.cpp`, `arch/aarch64-linux-gnu/cpu.cpp`, `kernel/mm/AddressSpace.cpp`, `kernel/syscalls/MemorySyscalls.cpp`)
- **High-VA PIE load bias & 1024-VMA table capacity** (`kernel/loader/elf_loader.cpp`, `kernel/mm/AddressSpace.hpp`)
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
mkdir -p /mnt/run/user/0

# Start Milo's Wayland compositor so the socket is visible inside the chroot
XDG_RUNTIME_DIR=/mnt/run/user/0 /bin/wl_compositor --max-frames 5 --timeout-ms 90000 &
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
  /usr/lib/chromium/chromium \
  --no-sandbox \
  --ozone-platform=wayland \
  --disable-gpu \
  --disable-dev-shm-usage \
  --single-process \
  --no-zygote \
  --lang=en-US \
  --enable-logging=stderr \
  --v=1 \
  file:///tmp/test.html
```

| Flag / Env Var | Reason Required on Milo |
| --- | --- |
| `--no-sandbox` | Seccomp-BPF (`PR_SET_SECCOMP` / `SYS_SECCOMP`) and user/PID namespaces (`CLONE_NEWUSER` / `CLONE_NEWPID`) are not implemented in Ring-0. |
| `--ozone-platform=wayland` | Targets Milo's `/bin/wl_compositor` (`wl_shm` + `xdg_wm_base` + `wl_seat`) without an X11 server. |
| `--disable-gpu` | No DRM render node (`/dev/dri/renderD*`) is exposed (`drmGetDevices2()` reports `ENOENT`); forces software rendering. |
| `--single-process --no-zygote` | Under `QEMU_MEM=1024M`, `vfs_exec_binary_reader` allocates a contiguous 264 MiB ELF staging buffer per `execve`, so multi-process spawning exhausts physical RAM. |
| `--disable-dev-shm-usage` | Optional fallback to `/tmp` when running memory-constrained under `1024M` RAM (`/dev/shm` `tmpfs` itself supports up to 64 MiB per file). |
| `LC_ALL=C.UTF-8 LANG=C.UTF-8` | `build/debian-chromium.img` strips `/usr/share/locale` and ships `/usr/lib/locale/C.utf8`. |

## 3. Verified Capabilities

- **Dynamic Linking & Large PIE Loading:** `chromium --version` executes cleanly and outputs `Chromium 150.0.7871.100`.
- **Large Physical RAM VMs (`>= 4 GiB`):** User `TTBR0` shares only `KERNEL_RAM_L1_IDX` (`0x40000000..0x7FFFFFFF`) while kernel RAM accesses use `TTBR1`; `boot lazy_mm` (`9/9`) and `test all` pass at `2048M` and `4096M` RAM (`8192M` boots cleanly with `boot lazy_mm` `9/9`).
- **Virtual Memory & PartitionAlloc:** 512 GiB user VA space (`USER_SPACE_MAX_VA = 0x0000008000000000ULL`) and O(mapped) `next_mapped_vaddr` VMA/PTE scans allow Chromium's 32 GiB `PROT_NONE` PartitionAlloc GigaCage reservation, `munmap`, and `mprotect` to succeed with zero PFA leaks.
- **Shared Memory & IPC Scale:** `/dev/shm` (`01777` `tmpfs`) supports 64 MiB files (`kTmpfsMaxPagesPerFile = 16384U`), `kMaxFiles = 2048U`, `>8 MiB` `memfd_create` `MAP_SHARED` cross-process sharing, `SCM_RIGHTS` FD passing + `epoll` + `eventfd`, `AF_UNIX` `SOCK_SEQPACKET`, and `SO_PASSCRED` (`tests/host/browser_shm_ipc_scale_test.cpp`, `tests/host/browser_wayland_bringup_test.cpp`).
- **Wayland ABI Baseline:** Precompiled Debian `arm64` Wayland clients (`wayland-info`, `weston-simple-shm`, `weston-simple-damage`) pass against `/bin/wl_compositor` (`scripts/verify_wayland_abi.py`, `wayland 11/11`).

## 4. Known Limitations & Deferred Follow-Up Items

1. **Chromium `ResourceBundle` / Locale Initialization (`#483` follow-up):**
   - Full browser startup currently progresses past `socketpair(AF_UNIX, SOCK_SEQPACKET)`, `setsockopt(SO_PASSCRED)`, `sandbox_ipc_linux`, policy, and variations initialization, then stops in `ChromeBrowserMainParts::InitResourceBundleAndDetermineLocale` (`locale_file_path.empty() for locale `, `BRK` `SIGTRAP` exit `133`) before creating an Ozone/Wayland window.
2. **Crashpad Handler Subprocess Spawn:**
   - `posix_spawn /usr/lib/chromium/chrome_crashpad_handler` fails with `Invalid argument (22)` (`EINVAL`).
3. **Synchronous `execve` Staging Buffer:**
   - `vfs_exec_binary_reader()` reads the full 264 MiB `chromium` ELF into a contiguous physical allocation per `execve`; demand-paged `PT_LOAD` execution is deferred (mitigated by booting with `QEMU_MEM=4096M` via `make run-debian-chromium`).
4. **Sandboxing & Kernel ABI Syscalls:**
   - Landlock (`ENOSYS nr=444`), seccomp-BPF, user/PID/network namespaces, `/proc/<pid>/{oom_score_adj,task,uid_map,gid_map}`, and `/sys/class/drm` are deferred.
5. **Wayland Compositor Extensions for Full Browser UI:**
   - `/bin/wl_compositor` advertises `wl_compositor`, `wl_shm`, `wl_seat`, and `xdg_wm_base`; `wl_output` and full `xdg_toplevel` interactive resize/clipboard extensions remain future work once Chromium reaches Ozone/Wayland UI init.
