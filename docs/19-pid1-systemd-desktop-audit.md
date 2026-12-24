<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 19 — PID 1 / `systemd` Desktop Prerequisites Audit

This document audits the syscall and virtual-filesystem surface probed by unmodified Debian Bookworm `arm64` `systemd`, `dbus-daemon`, and `udevd`, tracks what is already implemented in Milo, what was added in **#550** and **#564** (**#567**–**#570**), and what remains intentionally deferred.

---

## 1. Syscall & Filesystem Compatibility Matrix

| Feature / Syscall | Consumer | Status in Milo | Notes |
| :--- | :--- | :--- | :--- |
| `eventfd2` (`19`), `epoll_create1`/`ctl`/`pwait` (`20`–`22`) | `systemd`, `dbus-daemon`, `udevd` | **Supported** | Used by event loops and `wl_compositor`. |
| `timerfd_create`/`settime`/`gettime` (`85`–`87`) | `systemd`, `dbus-daemon` | **Supported** | Used for timers and watchdogs. |
| `signalfd4` (`74`) | `systemd`, `udevd` | **Supported** | Dispatched via `sys_signalfd4`. |
| `inotify_init1`/`add_watch`/`rm_watch` (`26`–`28`) | `systemd`, `udevd`, desktop apps | **Supported** | Dispatched via `sys_inotify_*`. |
| `mount` (`40`), `umount2` (`39`), `pivot_root` (`41`) | `systemd`, `enter-debian` | **Supported** | Includes GPT `/dev/vdaN` resolution (#549). |
| `capget` (`90`), `capset` (`91`) | `systemd`, `dbus-daemon` | **Supported** | Dispatched via `sys_capget` / `sys_capset`. |
| `prctl` (`167`) | `dbus-daemon`, `systemd` | **Supported (partial, #568)** | Handles `PR_GET_KEEPCAPS` (`7`), `PR_SET_KEEPCAPS` (`8`), `PR_CAPBSET_READ` (`23`), `PR_CAPBSET_DROP` (`24`), and `PR_CAP_AMBIENT` (`47`, `PR_CAP_AMBIENT_CLEAR_ALL`). |
| `clone3` (`435`) | `systemd`, `glibc` | **Supported** | Dispatched via `sys_clone3`. |
| `cgroup2` mount (`/sys/fs/cgroup`) | `systemd` (unified hierarchy) | **Supported (#550, #567)** | `sysfs` exposes `/sys/fs/cgroup`; `enter-debian` mounts `cgroup2` automatically (`cgroup.controllers`, `cgroup.subtree_control`, `cgroup.procs`, `cgroup.threads`). |
| `/run/dbus`, `/run/udev` runtime dirs | `dbus-daemon`, `udevd`, Wayland | **Verified (#550, #568)** | Created automatically by `enter-debian`. Unmodified Debian `dbus-daemon --system --nofork` starts and creates `/run/dbus/system_bus_socket`. |
| `unshare` / `setns` / PID & mount namespaces | `systemd` service sandboxing | **Deferred (`-ENOSYS`)** | Container/sandboxing isolation deferred for microkernel TCB simplicity. |
| `bpf` (`280`), `seccomp` (`277`) | `systemd` unit filtering | **Deferred (`-ENOSYS`)** | Optional hardening; desktop sessions do not require eBPF/seccomp. |
| Full `cgroup2` resource controllers (`cpu`, `memory`, `io`) | `systemd` slices | **Deferred** | Unified directory tree and control files are writable; kernel resource enforcement is deferred. |
| `netlink` `NETLINK_KOBJECT_UEVENT` hotplug broadcast | `udevd` | **Supported (minimal, #569)** | `AF_NETLINK` + `NETLINK_KOBJECT_UEVENT` bind/poll/multicast + `broadcast_device_uevent()` helper formatting standard null-delimited `add@` uevents. |

---

## 2. Verification of Staged Prerequisites

### `cgroup2` Unified Hierarchy

`/sys/fs/cgroup` is exposed directly by `sysfs` (**#567**), and `enter-debian` mounts `cgroup2` there automatically:

```bash
ls /sys/fs/cgroup
# cgroup.controllers  cgroup.procs  cgroup.subtree_control  cgroup.threads
mkdir /sys/fs/cgroup/system.slice
```

### Runtime Directories

`enter-debian` prepares:

- `/run/user/0` (Wayland socket `wayland-0`)
- `/run/dbus` (D-Bus system bus socket directory)
- `/run/udev` (`udevd` runtime state directory)
- `/sys/fs/cgroup` (mounted `cgroup2` unified hierarchy)

---

## 3. Live `systemd` Runtime Probe Results (#570)

Probed unmodified Debian Bookworm `arm64` `systemd` (`252.39-1~deb12u2`, staged with its runtime shared libraries) inside Debian/Milo QEMU (`enter-debian --no-compositor`):

- **`/lib/systemd/systemd --version`** → **`RC_VER=0`**:
  - Output: `systemd 252 (252.39-1~deb12u2) ... +PAM +AUDIT +SELINUX +APPARMOR +IMA +SMACK +SECCOMP +GCRYPT -GNUTLS +OPENSSL +ACL +BLKID +CURL +ELFUTILS +FIDO2 +IDN2 -IDN +IPTC +KMOD +LIBCRYPTSETUP +LIBFDISK +PCRE2 -PWQUALITY +P11KIT +QRENCODE +TPM2 +BZIP2 +LZ4 +XZ +ZLIB +ZSTD -BPF_FRAMEWORK -XKBCOMMON +UTMP +SYSVINIT default-hierarchy=unified`
  - All shared libraries loaded and executed with zero crashes or missing symbols.
- **`/lib/systemd/systemd --test --system --log-level=info`** → **`RC_TEST=1`**: `Don't run test mode as root.` (expected upstream `systemd` guard).
- **`/lib/systemd/systemd --system --log-level=info --log-target=console`** → **`RC_SYS=1`**: `Can't run system mode unless PID 1.` (expected upstream guard — confirms the next milestone is true PID 1 `execve` handoff rather than running under `milo-bash` / `enter-debian`).
- **`/lib/systemd/systemd-udevd`** is packaged in the separate `udev` `.deb` (not `systemd`).

---

## 4. Keeping Existing Boot Paths Working

The existing `make run`, `milo>` kernel shell, and `make run-debian-milo` (`enter-debian` → `/bin/bash`) boot paths remain unchanged and continue to pass all smoke and regression gates throughout the transition toward a full desktop PID 1.
