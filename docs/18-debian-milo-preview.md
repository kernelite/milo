<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 18 — Debian/Milo Preview Guide

**Debian/Milo** is a desktop-oriented preview rootfs built directly from unmodified upstream Debian Bookworm `arm64` `.deb` archives (Epic **#488**). It reuses Milo's `wl_compositor` Wayland server, `debian-bash` initrd launcher, and a clean `ext4` disk image (`build/debian-milo.img`).

---

## 1. Stage the Preview Image

Build the 512 MiB `ext4` preview rootfs from cached Debian Bookworm `arm64` `.deb` packages:

```bash
make setup-debian-bash
make setup-debian-milo-disk
```

This invokes `scripts/setup_debian_milo_disk.sh`, which:

- Reuses `scripts/lib/debian_stage.sh` with cached `.deb` downloads (no distro packages compiled from source).
- Seeds `/etc/apt/sources.list`, `/etc/apt/apt.conf.d/99milo`, `/etc/hostname`, `/etc/hosts`, `/etc/resolv.conf`, `/etc/passwd`, `/etc/group`, `/var/lib/dpkg/status`, and runtime directories (`/tmp`, `/dev/shm` mode `1777`, `/run/user/0`, `/root`).
- Stages unmodified offline `.deb` archives (`hello`, `libgcc-s1`, `zlib1g`) under `/var/cache/apt/archives/`.
- Disables `metadata_csum` (`-O ^metadata_csum`) pending #551 and verifies the output image with `e2fsck -fn`.

---

## 2. Boot Debian/Milo

```bash
make run-debian-milo
```

This runs `scripts/boot_debian_milo.py`, which boots QEMU with `build/kernel.bin`, `initrds/debian-bash.cpio`, and `build/debian-milo.img`, automatically runs `bash` → `enter-debian`, initializes `/dev/fb0 1280x800` and `/bin/wl_compositor` on `/mnt/run/user/0/wayland-0`, and hands off interactively at `root@milo:/#`.

- Existing `make run` and the `milo>` kernel shell fallback remain unchanged.
- To run headless without starting `wl_compositor`, pass `--no-compositor` to `scripts/boot_debian_milo.py`.
- For VNC desktop sessions (e.g., Chromium), see [16 — Browser Compatibility Notes & Launch Flags](16-browser-compatibility-notes.md).

---

## 3. Automated Smoke Gate

Verify boot, Wayland socket readiness, `coreutils`, `dpkg -i` / `hello` / `dpkg -r`, clean compositor shutdown, and `ext4` integrity in one bounded run:

```bash
python3 scripts/boot_debian_milo.py --smoke --timeout 60
e2fsck -fn build/debian-milo.img
```

For full microkernel and Wayland client regression checks (`wayland-info`, `weston-simple-shm`, `weston-simple-damage`), run:

```bash
python3 scripts/verify_qemu_microkernel.py
make verify-wayland-abi
```

---

## 4. Package Installation (`dpkg` Offline & `apt-get` Online)

### Deterministic Offline `.deb` Workflow

```bash
dpkg --force-depends -i /var/cache/apt/archives/hello_arm64.deb
dpkg --force-depends -i /var/cache/apt/archives/zlib1g_arm64.deb
dpkg --force-depends -i /var/cache/apt/archives/libgcc-s1_arm64.deb
dpkg -l hello zlib1g libgcc-s1
hello
dpkg --force-depends -r hello
```

`enter-debian` exports `PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin` and `PAGER=cat` so `dpkg` finds `ldconfig` / `start-stop-daemon` and `dpkg -l` runs cleanly without `pager`.

### Online `apt-get update` (VirtIO-Net)

With QEMU user-mode networking (`-netdev user,id=net0`, `nameserver 10.0.2.3`), DNS, TCP, and HTTP/1.1 `200 OK` work end-to-end (`InRelease` 151 kB completes at ~22.8 kB/s; `Packages` 8.7 MiB streams at ~28.1 kB/s under TCG, ~5 minutes total). See [14 — Debian `arm64` Compatibility Matrix](14-debian-compatibility-matrix.md) for full details.

---

## 5. Clean Shutdown

Type `exit` at the `root@milo:/#` prompt. `enter-debian`'s `EXIT`/`INT`/`TERM` cleanup trap shuts down `/bin/wl_compositor`, removes its socket/PID file, and runs `sync` so dirty `ext4` buffers are flushed (`ext2_destroy_inode` sets `i_dtime` on unlinked inodes, keeping `e2fsck -fn build/debian-milo.img` clean).

---

## 6. Known Limitations & Planned Desktop Prerequisites

- **GPT partition tables (#549):** Milo currently mounts a raw unpartitioned `/dev/vda` filesystem; GPT parsing and `/dev/vdaN` nodes are tracked in #549.
- **`ext4` `metadata_csum` (#551):** `build/debian-milo.img` uses `-O ^metadata_csum` until CRC32C checksum support lands in `kernel/fs/ext2/ext2.cpp`.
- **PID 1 / `systemd` desktop stack (#550):** Debian/Milo boots into `/bin/bash` via `enter-debian`; staged `cgroup2`, namespace, `udevd`, and `dbus-daemon` support is tracked in #550.
