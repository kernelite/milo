<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 14 — Debian `arm64` Compatibility Matrix

This document summarizes Milo's verified Debian `arm64` (`glibc`) userland compatibility, required runtime/mount configuration, and intentionally deferred Linux kernel features.

---

## Verified Binaries & Workflows

| Category | Verified Binaries / Tools | Verification Target |
| :--- | :--- | :--- |
| **Dynamic Linker & `glibc` ABI** | `/lib/ld-linux-aarch64.so.1`, `libc.so.6`, `libm.so.6`, `libgcc_s.so.1`, `/bin/glibc_abi_test` | `make verify-qemu` (`debian-bash`) |
| **Shells** | Debian `arm64` `/bin/bash`, `/bin/sh` (symlink), arithmetic, subshells, pipelines | `make verify-qemu` (`debian-bash`) |
| **Coreutils** | `ls`, `cp`, `mv`, `mkdir`, `stat`, `cat`, `rm`, `mount`, `umount` across `tmpfs`, `ext4`, `vfat` | `make verify-qemu` (`debian-bash`, `ext4`, `vfat`) |
| **Wayland & Graphics** | `wayland-info`, `weston-simple-shm`, `weston-simple-damage` against `/bin/wl_compositor` | `make verify-wayland-abi` |
| **Linker Diagnostics** | `LD_TRACE_LOADED_OBJECTS=1 /bin/bash`, `/lib/ld-linux-aarch64.so.1 --list` | `make verify-qemu` (`debian-bash`) |
| **Package Management (`dpkg` / `apt`)** | Unmodified Debian Bookworm `arm64` `dpkg -i/-l/-r` (`hello`, `zlib1g`, `libgcc-s1`) and `apt-get update` HTTP/DNS over VirtIO-Net | `make setup-debian-milo-disk && make run-debian-milo` |

### `glibc` Runtime Coverage (`/bin/glibc_abi_test`)

- `ld-linux` startup, ELF `auxv` (`AT_PAGESZ`, `AT_BASE`, `AT_PHDR`, `AT_ENTRY`), `.init_array`, `dlopen`/`dlsym`.
- Multi-threaded TLS (`TPIDR_EL0`, `CLONE_THREAD | CLONE_SETTLS`), `futex` (`FUTEX_WAIT_BITSET`, `FUTEX_CMP_REQUEUE`), robust mutexes (`set_robust_list`, `get_robust_list`, `EOWNERDEAD`), and 300+ sequential `pthread` create/join waves.
- Signals (`SA_SIGINFO | SA_ONSTACK`, `sigaltstack`, `sigqueue`, `ucontext_t`, NEON `q0..q31` + `fpcr`/`fpsr` + signal mask restoration across `rt_sigreturn`).
- `poll`, `ppoll`, `epoll_create1`, `epoll_ctl` (including FD-reuse watch eviction), `epoll_pwait`, `ioctl` (`FIONREAD`, `TCGETS`, `ENOTTY`, `EBADF`), and Linux AArch64 `errno`/struct layout `_Static_assert`s.

---

## Required Environment & Mount Configuration

- **Dynamic linker**: `/lib/ld-linux-aarch64.so.1` and shared libraries under `/lib` (staged by `make setup-debian-bash` and `make setup-debian-wayland`).
- **Pseudo-filesystems**:
  - `/proc`: `self`, `meminfo`, `cpuinfo`, `uptime`, `mounts`, `<pid>/{exe,fd,maps,stat,status}`.
  - `/sys`: `class/{drm,input,net,graphics}`, `block/` (`vda/size` when VirtIO-Blk is attached), `devices/{platform,virtual}`.
  - `/dev`: `null`, `zero`, `console`, `fb0`, `input/event*`.
- **Writable `tmpfs` mounts**: `/tmp`, `/var/tmp`, `/run/user/0`, `/dev/shm`.
- **Environment**: `XDG_RUNTIME_DIR=/run/user/0` (or `/tmp` when launching `wl_compositor` in standalone Wayland verification).

---

## Intentionally Deferred Kernel Features & Known Limitations

- **No `systemd`, `cgroups`, or Linux namespaces**: PID/mount/network/user namespaces and `cgroupfs` are out of scope for Milo's microkernel TCB; initrd sessions launch `/bin/bash` or Wayland compositors directly.
- **Read-only `rootfs`**: `mkdir` on `/` (`rootfs`) returns `-ENOSYS` (`Function not implemented`). Create directories inside mounted `tmpfs`, `ext2`/`ext4`, or `vfat` filesystems directly (avoid `mkdir -p` walking `/` parent entries).
- **`/usr/bin/ldd` wrapper**: Not staged in `debian-bash.cpio`; use `LD_TRACE_LOADED_OBJECTS=1 <bin>` or `/lib/ld-linux-aarch64.so.1 --list <bin>`.
- **Specialized hardware drivers**: Only QEMU `virt` devices (`PL011`, `GICv2`, `fw_cfg`/`ramfb`, `VirtIO-MMIO` blk/net/gpu/input) are supported.

---

## Package Management (`apt-get` Online & Offline Fallback)

### Online (`apt-get update` over VirtIO-Net)
Tested inside Debian/Milo (`build/debian-milo.img`) with QEMU user-mode networking (`-netdev user,id=net0`, `nameserver 10.0.2.3`, `deb [trusted=yes] http://deb.debian.org/debian bookworm main`):

- **Working:** DNS resolution (`deb.debian.org`), TCP connection, and HTTP/1.1 downloads (`HTTP/1.1 200 OK`) work end-to-end:
  - `Get:1 http://deb.debian.org/debian bookworm InRelease [151 kB]` (completed at ~`22.8 kB/s`).
  - `Get:2 http://deb.debian.org/debian bookworm/main arm64 Packages [8689 kB]` (streamed at ~`28.1 kB/s`).
- **Known limitations:**
  - `InRelease` reports `Ign:1` when `gpgv` is not installed (`[trusted=yes]` is configured in `/etc/apt/sources.list`).
  - Downloading the full `8.7 MiB` `Packages` index at ~`28 kB/s` under QEMU TCG takes ~5 minutes (timed out in the 120s automated probe at 2% of `Packages`).

### Offline Local `.deb` Fallback (Deterministic)
For fast, reproducible package installs without waiting on `Packages` index downloads, stage unmodified Debian Bookworm `arm64` `.deb` archives under `/var/cache/apt/archives/` (done automatically by `make setup-debian-milo-disk` for `hello`, `libgcc-s1`, and `zlib1g`):

```bash
dpkg --force-depends -i /var/cache/apt/archives/hello_arm64.deb
dpkg --force-depends -i /var/cache/apt/archives/zlib1g_arm64.deb
dpkg --force-depends -i /var/cache/apt/archives/libgcc-s1_arm64.deb
dpkg -l hello zlib1g libgcc-s1
hello
dpkg --force-depends -r hello
```

`enter-debian` exports `PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin` (so `dpkg` finds `ldconfig` and `start-stop-daemon`), `PAGER=cat`, and flushes dirty buffers with `sync` on exit (`e2fsck -fn build/debian-milo.img` reports zero errors).
