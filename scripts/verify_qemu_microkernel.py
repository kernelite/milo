#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Automated QEMU and rootfs/CPIO verification harness for Milo workloads.

Verifies:
  1. Debian arm64 rootfs/CPIO integrity (`debian-rootfs`): required binaries,
     symlinks, glibc dynamic linker, and ELF `PT_INTERP` / `DT_NEEDED` closure.
  2. Minimal Ring-0 kernel boot (`build/minimal/kernel.bin`).
  3. Slimmed desktop kernel (`ENABLE_VIRTIO_NET=0 ENABLE_VIRTIO_BLK=0 ENABLE_EXT2=0`)
     running GNU bash, dynamic linking (`/bin/hello_dyn`, `test dyn_exec`),
     Wayland PoC/client (`test wayland`), `test svc_mgr`, and `test sys_route`.
  4. Full refactored kernel with `initrds/debian-bash.cpio` running GNU bash,
     `/bin/sh`, Debian coreutils, `/bin/hello_dyn`, `test dyn_exec`,
     `test wayland`, and `test distro_abi`.
  5. Full refactored kernel with `initrds/busybox.cpio` running `test all`
     with zero failures.
  6. Persistent `ext4` and FAT32 (`vfat`) mounts exercised with Debian coreutils.
"""

from __future__ import annotations

import argparse
import os
import posixpath
import pty
import re
import select
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple


DEFAULT_ABORT_PATTERNS: Tuple[bytes, ...] = (
    b"[PANIC] ",
    b"error while loading shared libraries",
)


@dataclass
class Interaction:
    wait_for: bytes
    send: Optional[bytes] = None


@dataclass
class CpioEntry:
    path: str
    mode: int
    data: bytes

    @property
    def is_dir(self) -> bool:
        return stat.S_ISDIR(self.mode)

    @property
    def is_symlink(self) -> bool:
        return stat.S_ISLNK(self.mode)

    @property
    def is_file(self) -> bool:
        return stat.S_ISREG(self.mode)

    @property
    def link_target(self) -> str:
        return self.data.decode("utf-8", errors="replace")


@dataclass
class CpioAuditResult:
    total_entries: int
    symlink_count: int
    elf_count: int


def _normalize_cpio_path(raw: str) -> str:
    stripped = raw.strip("/")
    if stripped.startswith("./"):
        stripped = stripped[2:]
    if stripped in ("", "."):
        return "."
    return posixpath.normpath(stripped)


def parse_cpio_newc(cpio_path: Path) -> Dict[str, CpioEntry]:
    """Parse an SVR4 CPIO `newc` archive into normalized path -> CpioEntry."""
    blob = cpio_path.read_bytes()
    offset = 0
    total = len(blob)
    entries: Dict[str, CpioEntry] = {}

    while offset + 110 <= total:
        magic = blob[offset : offset + 6]
        if magic not in (b"070701", b"070702"):
            raise RuntimeError(
                f"Invalid CPIO header magic {magic!r} at offset {offset} in {cpio_path}"
            )

        mode = int(blob[offset + 14 : offset + 22], 16)
        filesize = int(blob[offset + 54 : offset + 62], 16)
        namesize = int(blob[offset + 94 : offset + 102], 16)

        name_start = offset + 110
        name_end = name_start + namesize
        if name_end > total:
            raise RuntimeError(f"Truncated CPIO filename in {cpio_path}")

        raw_name = blob[name_start : name_end - 1].decode("utf-8", errors="replace")
        data_start = (name_end + 3) & ~3
        data_end = data_start + filesize
        if data_end > total:
            raise RuntimeError(f"Truncated CPIO data for {raw_name!r} in {cpio_path}")

        if raw_name == "TRAILER!!!":
            break

        norm = _normalize_cpio_path(raw_name)
        entries[norm] = CpioEntry(path=norm, mode=mode, data=blob[data_start:data_end])
        offset = (data_end + 3) & ~3

    return entries


RUNTIME_PSEUDO_SYMLINK_TARGETS = frozenset({"proc/mounts", "proc/self/mounts"})


def resolve_cpio_symlink(
    entries: Dict[str, CpioEntry],
    path: str,
    max_hops: int = 16,
    allow_runtime_pseudo: bool = False,
) -> Optional[CpioEntry]:
    """Resolve a path inside a parsed CPIO archive, following symlinks."""
    cur = _normalize_cpio_path(path)
    for _ in range(max_hops):
        if allow_runtime_pseudo and cur in RUNTIME_PSEUDO_SYMLINK_TARGETS:
            mount_root = cur.split("/", 1)[0]
            if mount_root in entries and entries[mount_root].is_dir:
                return entries[mount_root]
            return None
        entry = entries.get(cur)
        if entry is None:
            return None
        if not entry.is_symlink:
            return entry

        target = entry.link_target
        if target.startswith("/"):
            cur = _normalize_cpio_path(target)
        else:
            parent = posixpath.dirname(cur)
            joined = posixpath.join(parent, target) if parent and parent != "." else target
            cur = _normalize_cpio_path(joined)
    return None


def verify_debian_cpio(
    cpio_path: Path,
    require_wayland: bool = False,
    readelf_bin: str = "aarch64-linux-gnu-readelf",
) -> CpioAuditResult:
    """Validate staged Debian rootfs CPIO entries, symlinks, and ELF library closure."""
    if not cpio_path.is_file() or cpio_path.stat().st_size == 0:
        raise RuntimeError(f"Missing or empty CPIO archive: {cpio_path}")

    entries = parse_cpio_newc(cpio_path)
    required_paths = [
        "bin/bash",
        "bin/sh",
        "bin/ls",
        "bin/cp",
        "bin/mv",
        "bin/mkdir",
        "bin/stat",
        "bin/cat",
        "bin/rm",
        "bin/mount",
        "bin/umount",
        "usr/bin/stat",
        "lib/ld-linux-aarch64.so.1",
        "lib/aarch64-linux-gnu/ld-linux-aarch64.so.1",
        "lib/aarch64-linux-gnu/libc.so.6",
        "lib/aarch64-linux-gnu/libgcc_s.so.1",
        "lib/aarch64-linux-gnu/libtinfo.so.6",
        "etc/passwd",
        "etc/group",
        "etc/mtab",
        "etc/shells",
        "etc/hostname",
        "etc/hosts",
        "etc/nsswitch.conf",
        "etc/profile",
        "dev",
        "proc",
        "run",
        "sys",
        "tmp",
        "var",
    ]
    if require_wayland:
        required_paths.extend(
            [
                "usr/bin/wayland-info",
                "usr/bin/weston-simple-shm",
                "usr/bin/weston-simple-damage",
                "usr/lib/aarch64-linux-gnu/libwayland-client.so.0",
                "usr/lib/aarch64-linux-gnu/libffi.so.8",
                "usr/lib/aarch64-linux-gnu/libdrm.so.2",
            ]
        )

    for req in required_paths:
        resolved = resolve_cpio_symlink(entries, req, allow_runtime_pseudo=True)
        if resolved is None:
            raise RuntimeError(f"[{cpio_path.name}] Missing required rootfs entry: /{req}")

    symlink_count = 0
    for path, entry in sorted(entries.items()):
        if entry.is_symlink:
            symlink_count += 1
            if resolve_cpio_symlink(entries, path, allow_runtime_pseudo=True) is None:
                raise RuntimeError(
                    f"[{cpio_path.name}] Broken or cyclic symlink: /{path} -> {entry.link_target}"
                )

    lib_dirs = (
        "lib",
        "lib/aarch64-linux-gnu",
        "usr/lib",
        "usr/lib/aarch64-linux-gnu",
    )
    elf_entries = [
        e for e in entries.values() if e.is_file and e.data.startswith(b"\x7fELF")
    ]
    readelf_path = shutil.which(readelf_bin)
    if readelf_path and elf_entries:
        with tempfile.TemporaryDirectory(prefix="milo_cpio_elf_") as tmpdir:
            for idx, entry in enumerate(elf_entries):
                elf_file = Path(tmpdir) / f"elf_{idx}"
                elf_file.write_bytes(entry.data)
                res = subprocess.run(
                    [readelf_path, "-d", "-l", str(elf_file)],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                for line in res.stdout.splitlines():
                    if "Requesting program interpreter:" in line:
                        interp = line.split(":")[-1].strip().rstrip("]")
                        if resolve_cpio_symlink(entries, interp) is None:
                            raise RuntimeError(
                                f"[{cpio_path.name}] /{entry.path} missing PT_INTERP {interp}"
                            )
                    elif "(NEEDED)" in line:
                        soname = line.split("[")[-1].rstrip("]")
                        found = any(
                            resolve_cpio_symlink(entries, f"{d}/{soname}") is not None
                            for d in lib_dirs
                        )
                        if not found:
                            raise RuntimeError(
                                f"[{cpio_path.name}] /{entry.path} missing DT_NEEDED {soname}"
                            )

    return CpioAuditResult(
        total_entries=len(entries),
        symlink_count=symlink_count,
        elf_count=len(elf_entries),
    )


def write_pty_chunked(
    fd: int,
    data: bytes,
    chunk_size: int = 64,
    delay_s: float = 0.005,
) -> None:
    """Write bytes to PTY in paced chunks to avoid overflowing the 256B kernel TTY RX ring."""
    view = memoryview(data)
    offset = 0
    while offset < len(view):
        end = min(offset + chunk_size, len(view))
        written = os.write(fd, view[offset:end])
        if written <= 0:
            raise OSError("Short/zero write on QEMU PTY master")
        offset += written
        if offset < len(view) and delay_s > 0:
            time.sleep(delay_s)


def run_qemu_session(
    cmd: Sequence[str],
    interactions: Sequence[Interaction],
    timeout_s: float = 90.0,
    abort_patterns: Sequence[bytes] = DEFAULT_ABORT_PATTERNS,
) -> Tuple[str, bool, int]:
    master, slave = pty.openpty()
    proc = subprocess.Popen(
        list(cmd),
        stdin=slave,
        stdout=slave,
        stderr=slave,
        close_fds=True,
    )
    os.close(slave)

    buf = bytearray()
    step = 0
    cursor = 0
    deadline = time.monotonic() + timeout_s
    aborted = False

    try:
        while time.monotonic() < deadline and step < len(interactions):
            target = interactions[step].wait_for
            idx = buf.find(target, cursor)
            if idx != -1:
                cursor = idx + len(target)
                if interactions[step].send is not None:
                    write_pty_chunked(master, interactions[step].send)
                step += 1
                continue

            for pattern in abort_patterns:
                if pattern in buf:
                    aborted = True
                    break
            if aborted:
                break

            ready, _, _ = select.select([master], [], [], 0.1)
            if ready:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                buf.extend(chunk)
            elif proc.poll() is not None:
                break

        # Drain trailing UART bytes briefly so summary lines complete
        time.sleep(0.15)
        while True:
            ready, _, _ = select.select([master], [], [], 0.05)
            if not ready:
                break
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            buf.extend(chunk)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3.0)
        os.close(master)

    return (
        buf.decode("utf-8", errors="replace"),
        (not aborted and step == len(interactions)),
        step,
    )


def _write_stage_log(log_dir: Optional[Path], stage_name: str, output: str) -> None:
    if log_dir is None:
        return
    log_dir.mkdir(parents=True, exist_ok=True)
    (log_dir / f"{stage_name}.log").write_text(output, encoding="utf-8")


def create_ext2_image(path: str, size_mb: int = 4) -> None:
    subprocess.run(
        ["dd", "if=/dev/zero", f"of={path}", "bs=1M", f"count={size_mb}"],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["mkfs.ext2", "-F", "-q", "-b", "1024", path],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def create_ext4_image(path: str, size_mb: int = 16) -> None:
    subprocess.run(
        ["dd", "if=/dev/zero", f"of={path}", "bs=1M", f"count={size_mb}"],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["mkfs.ext4", "-F", "-q", path],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def create_fat32_image(path: str, total_sectors: int = 2048) -> None:
    import struct

    buf = bytearray(total_sectors * 512)
    struct.pack_into("<3s8s", buf, 0, b"\xEB\x58\x90", b"MILO_FAT")
    struct.pack_into("<HBHBHHBHHHII", buf, 11,
                     512, 1, 32, 2, 0, 0, 0xF8, 0, 0, 0, 0, total_sectors)
    struct.pack_into("<IHHIHH", buf, 36, 16, 0, 0, 2, 1, 6)
    buf[66] = 0x29
    struct.pack_into("<I11s8s", buf, 67, 0x12345678, b"NO NAME    ", b"FAT32   ")
    struct.pack_into("<H", buf, 510, 0xAA55)
    for fat_sec in (32, 48):
        base = fat_sec * 512
        struct.pack_into("<III", buf, base, 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF)
    with open(path, "wb") as f:
        f.write(buf)


def verify_debian_rootfs_stage(
    debian_bash_initrd: Path,
    debian_wayland_initrd: Path,
    require_wayland: bool = False,
) -> None:
    print(f"[QEMU][debian-rootfs] Auditing {debian_bash_initrd}...")
    bash_audit = verify_debian_cpio(debian_bash_initrd, require_wayland=False)
    msg = (
        f"[QEMU][debian-rootfs] PASS ({debian_bash_initrd.name}: "
        f"{bash_audit.total_entries} entries, {bash_audit.symlink_count} symlinks, "
        f"{bash_audit.elf_count} ELFs)"
    )
    if require_wayland or debian_wayland_initrd.is_file():
        wl_audit = verify_debian_cpio(debian_wayland_initrd, require_wayland=True)
        msg += (
            f"; ({debian_wayland_initrd.name}: "
            f"{wl_audit.total_entries} entries, {wl_audit.symlink_count} symlinks, "
            f"{wl_audit.elf_count} ELFs)"
        )
    print(msg)


def verify_minimal(
    qemu: str,
    kernel_bin: Path,
    initrd: Optional[Path] = None,
    log_dir: Optional[Path] = None,
    smp: int = 1,
) -> None:
    print(f"[QEMU][minimal] Booting {kernel_bin} (smp={smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing minimal kernel image: {kernel_bin}")

    minimal_fs_dir = kernel_bin.parent / "kernel" / "fs"
    if minimal_fs_dir.exists():
        raise RuntimeError(f"[minimal] Unexpected kernel/fs objects in minimal build: {minimal_fs_dir}")

    cmd = [
        qemu,
        "-M",
        "virt",
        "-cpu",
        "cortex-a57",
        "-smp",
        str(smp),
        "-m",
        "256M",
        "-nographic",
        "-kernel",
        str(kernel_bin),
    ]
    out, ok, step = run_qemu_session(
        cmd,
        [Interaction(b"Minimal Ring-0 kernel ready (no interactive shell registered).")],
        timeout_s=20.0,
    )
    _write_stage_log(log_dir, "minimal", out)
    if not ok:
        raise RuntimeError(
            f"[minimal] Failed at step {step}; output tail:\n{out[-1500:]}"
        )
    print(
        f"[QEMU][minimal] PASS ({kernel_bin.stat().st_size // 1024} KiB, Ring-0 ready banner verified)"
    )

    if initrd is not None and initrd.is_file():
        print(f"[QEMU][minimal-el0] Booting {kernel_bin} with initrd {initrd} (/bin/root_vfs_server)...")
        cmd_el0 = cmd + ["-initrd", str(initrd)]
        out_el0, ok_el0, step_el0 = run_qemu_session(
            cmd_el0,
            [
                Interaction(b"[root_vfs_server] Ready in EL0"),
                Interaction(b"Minimal Ring-0 kernel ready (no interactive shell registered)."),
            ],
            timeout_s=20.0,
        )
        _write_stage_log(log_dir, "minimal-el0", out_el0)
        if not ok_el0:
            raise RuntimeError(
                f"[minimal-el0] Failed at step {step_el0}; output tail:\n{out_el0[-1500:]}"
            )
        print("[QEMU][minimal-el0] PASS (bootstrapped /bin/root_vfs_server in EL0 without kernel/fs/)")


def verify_slim_desktop(
    qemu: str,
    kernel_bin: Path,
    debian_initrd: Path,
    log_dir: Optional[Path] = None,
    smp: int = 1,
) -> None:
    print(f"[QEMU][slim-desktop] Booting {kernel_bin} (no VirtIO-Blk/Net/ext2, smp={smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing slimmed kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    cmd = [
        qemu,
        "-M",
        "virt",
        "-cpu",
        "cortex-a57",
        "-smp",
        str(smp),
        "-m",
        "256M",
        "-kernel",
        str(kernel_bin),
        "-initrd",
        str(debian_initrd),
        "-global",
        "virtio-mmio.force-legacy=false",
        "-device",
        "virtio-gpu-device",
        "-device",
        "virtio-keyboard-device",
        "-device",
        "virtio-tablet-device",
        "-nographic",
    ]
    interactions = [
        Interaction(b"milo> ", b"bash\r"),
        Interaction(b"milo-bash# ", b"echo SLIM_OK=$((21 + 21))\r"),
        Interaction(b"SLIM_OK=42"),
        Interaction(b"milo-bash# ", b"/bin/hello_dyn\r"),
        Interaction(b"Dynamic linked C binary OK"),
        Interaction(b"milo-bash# ", b"exit 0\r"),
        Interaction(b"milo> ", b"test dyn_exec -v\r"),
        Interaction(b"test summary (test dyn_exec): passed=4 failed=0"),
        Interaction(b"milo> ", b"test wayland -v\r"),
        Interaction(b"test summary (test wayland): passed=11 failed=0"),
        Interaction(b"milo> ", b"test svc_mgr -v\r"),
        Interaction(b"test summary (test svc_mgr): passed=6 failed=0"),
        Interaction(b"milo> ", b"test sys_route -v\r"),
        Interaction(b"test summary (test sys_route): passed=6 failed=0"),
        Interaction(b"milo> "),
    ]
    out, ok, step = run_qemu_session(cmd, interactions, timeout_s=90.0)
    _write_stage_log(log_dir, "slim-desktop", out)
    if not ok:
        raise RuntimeError(
            f"[slim-desktop] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
        )
    print(
        f"[QEMU][slim-desktop] PASS ({kernel_bin.stat().st_size // 1024} KiB: bash, hello_dyn, dyn_exec, wayland, svc_mgr, sys_route)"
    )


def build_full_qemu_cmd(
    qemu: str, kernel_bin: Path, initrd: Path, disk_img: str, smp: int = 1
) -> List[str]:
    return [
        qemu,
        "-M",
        "virt",
        "-cpu",
        "cortex-a57",
        "-smp",
        str(smp),
        "-m",
        "256M",
        "-kernel",
        str(kernel_bin),
        "-initrd",
        str(initrd),
        "-global",
        "virtio-mmio.force-legacy=false",
        "-drive",
        f"file={disk_img},format=raw,if=none,id=hd0",
        "-device",
        "virtio-blk-device,drive=hd0",
        "-netdev",
        "user,id=net0",
        "-device",
        "virtio-net-device,netdev=net0",
        "-device",
        "virtio-gpu-device",
        "-device",
        "virtio-keyboard-device",
        "-device",
        "virtio-tablet-device",
        "-nographic",
    ]


def verify_debian_bash(
    qemu: str,
    kernel_bin: Path,
    debian_initrd: Path,
    log_dir: Optional[Path] = None,
    smp: int = 1,
) -> None:
    print(f"[QEMU][debian-bash] Booting {kernel_bin} with {debian_initrd} (smp={smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".img") as img:
        create_ext2_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name, smp=smp)
        interactions = [
            Interaction(b"milo> ", b"bash\r"),
            Interaction(b"milo-bash# ", b"echo BASH_ARITH=$((6 * 7))\r"),
            Interaction(b"BASH_ARITH=42"),
            Interaction(b"milo-bash# ", b"echo SUBSHELL=$(echo ok)\r"),
            Interaction(b"SUBSHELL=ok"),
            Interaction(
                b"milo-bash# ",
                b"/bin/sh -c 'printf \"SH_LINK_%d_OK\\n\" 1'\r",
            ),
            Interaction(b"SH_LINK_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"ls /lib/ld-linux-aarch64.so.1 >/dev/null && "
                b"stat /bin/bash >/dev/null && printf 'CU_STAGE_%d_OK\\n' 1\r",
            ),
            Interaction(b"CU_STAGE_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"cat /etc/mtab >/dev/null && "
                b"test -d /etc && test -d /var/tmp && test -d /run/user/0 && "
                b"test -d /dev/shm && test -d /sys/class && "
                b"printf 'MOUNTS_%s_%d_OK\\n' \"$XDG_RUNTIME_DIR\" 1\r",
            ),
            Interaction(b"MOUNTS_/run/user/0_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"echo ok > /run/user/0/probe && echo ok > /var/tmp/probe && "
                b"cat /var/run/user/0/probe >/dev/null && "
                b"rm /run/user/0/probe /var/tmp/probe && "
                b"printf 'RW_MOUNTS_%d_OK\\n' 1\r",
            ),
            Interaction(b"RW_MOUNTS_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"ldd /bin/bash >/dev/null && "
                b"LD_TRACE_LOADED_OBJECTS=1 /bin/bash >/dev/null && "
                b"/lib/ld-linux-aarch64.so.1 --list /bin/glibc_abi_test >/dev/null && "
                b"cat /proc/meminfo /proc/cpuinfo /proc/cmdline /proc/version /proc/stat >/dev/null && "
                b"cat /proc/self/maps /proc/self/status /proc/self/cmdline /proc/self/environ /proc/self/auxv >/dev/null && "
                b"ls /sys/class /sys/devices >/dev/null && "
                b"! cat /proc/nonexistent_entry 2>/dev/null && "
                b"! cat /sys/nonexistent_entry 2>/dev/null && "
                b"printf 'LDD_PROC_SYS_%d_OK\\n' 1\r",
            ),
            Interaction(b"LDD_PROC_SYS_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"mkdir -p /tmp/cu_tmpfs/sub && "
                b"echo alpha > /tmp/cu_tmpfs/sub/a.txt && "
                b"echo beta >> /tmp/cu_tmpfs/sub/a.txt && "
                b"cp /tmp/cu_tmpfs/sub/a.txt /tmp/cu_tmpfs/sub/b.txt && "
                b"mv /tmp/cu_tmpfs/sub/b.txt /tmp/cu_tmpfs/sub/c.txt && "
                b"ls -la /tmp/cu_tmpfs/sub >/dev/null && "
                b"test \"$(stat -c %s /tmp/cu_tmpfs/sub/c.txt)\" = 11 && "
                b"cat /tmp/cu_tmpfs/sub/c.txt && "
                b"! cat /tmp/cu_tmpfs/missing 2>/dev/null && "
                b"! mkdir /tmp/cu_tmpfs/sub 2>/dev/null && "
                b"rm -r /tmp/cu_tmpfs && printf 'TMPFS_CU_%d_OK\\n' 1\r",
            ),
            Interaction(b"alpha\r\nbeta"),
            Interaction(b"TMPFS_CU_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"/bin/glibc_abi_test && printf 'GLIBC_ABI_%d_OK\\n' 1\r",
            ),
            Interaction(b"PASS: ld-linux startup & auxv"),
            Interaction(b"PASS: TLS (TPIDR_EL0) & CLONE_THREAD/CLONE_SETTLS"),
            Interaction(b"PASS: futex mutex, condvar broadcast & barrier"),
            Interaction(b"PASS: futex FUTEX_WAIT_BITSET timedwait ETIMEDOUT"),
            Interaction(b"PASS: set_robust_list/get_robust_list & contended EOWNERDEAD recovery"),
            Interaction(b"PASS: ld-linux dlopen/dlsym"),
            Interaction(b"PASS: SA_SIGINFO, sigaltstack SS_ONSTACK, ucontext & NEON rt_sigreturn"),
            Interaction(b"PASS: poll, ppoll, epoll_pwait, ioctl FIONREAD/ENOTTY & errno parity"),
            Interaction(b"GLIBC_ABI_1_OK"),
            Interaction(b"milo-bash# ", b"/bin/hello_dyn\r"),
            Interaction(b"Dynamic linked C binary OK"),
            Interaction(b"milo-bash# ", b"exit 0\r"),
            Interaction(b"milo> ", b"test dyn_exec -v\r"),
            Interaction(b"test summary (test dyn_exec): passed=4 failed=0"),
            Interaction(b"milo> ", b"test wayland -v\r"),
            Interaction(b"test summary (test wayland): passed=11 failed=0"),
            Interaction(b"milo> ", b"test distro_abi -v\r"),
            Interaction(b"test summary (test distro_abi): passed=19 failed=0"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=90.0)
        _write_stage_log(log_dir, "debian-bash", out)
        if not ok:
            raise RuntimeError(
                f"[debian-bash] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
    print(
        "[QEMU][debian-bash] PASS (glibc bash, /bin/sh, coreutils, /bin/hello_dyn, dyn_exec 4/4, wayland 11/11, distro_abi 19/19)"
    )


def verify_full_suite(
    qemu: str,
    kernel_bin: Path,
    busybox_initrd: Path,
    log_dir: Optional[Path] = None,
    smp: int = 1,
) -> None:
    print(f"[QEMU][full-suite] Running `test all` on {kernel_bin} with {busybox_initrd} (smp={smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not busybox_initrd.is_file():
        raise RuntimeError(f"Missing BusyBox initrd: {busybox_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".img") as img:
        create_ext2_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, busybox_initrd, img.name, smp=smp)
        interactions = [
            Interaction(b"milo> ", b"test all\r"),
            Interaction(b"test summary (test all):"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=120.0)
        _write_stage_log(log_dir, "full-suite", out)
        if not ok:
            raise RuntimeError(
                f"[full-suite] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )

        summary_idx = out.rfind("test summary (test all):")
        summary_line = out[summary_idx:].splitlines()[0].strip() if summary_idx != -1 else ""
        if "failed=0" not in summary_line:
            raise RuntimeError(f"[full-suite] Non-zero failures: {summary_line}\n{out[-2000:]}")
        print(f"[QEMU][full-suite] PASS ({summary_line})")


def verify_ext4(
    qemu: str,
    kernel_bin: Path,
    debian_initrd: Path,
    log_dir: Optional[Path] = None,
    smp: int = 1,
) -> None:
    print(f"[QEMU][ext4] Verifying standard mkfs.ext4 image on {kernel_bin} (smp={smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".ext4.img") as img:
        create_ext4_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name, smp=smp)
        interactions = [
            Interaction(b"milo> ", b"bash\r"),
            Interaction(b"milo-bash# ", b"/bin/test_milo -q\r"),
            Interaction(b"test_milo summary:"),
            Interaction(
                b"milo-bash# ",
                b"mkdir -p /tmp/cu_work /mnt/disk/cu_dir && "
                b"echo ext4_cu_ok > /tmp/cu_work/src.txt && "
                b"echo ext4_off >> /tmp/cu_work/src.txt && "
                b"cp /tmp/cu_work/src.txt /mnt/disk/cu_dir/a.txt && "
                b"mv /mnt/disk/cu_dir/a.txt /mnt/disk/cu_dir/b.txt && "
                b"printf 'EXT4_PREP_%d_OK\\n' 1\r",
            ),
            Interaction(b"EXT4_PREP_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"ls -la /mnt/disk/cu_dir >/dev/null && "
                b"test \"$(stat -c %s /mnt/disk/cu_dir/b.txt)\" = 20 && "
                b"cat /mnt/disk/cu_dir/b.txt && cat /proc/uptime >/dev/null && "
                b"! cat /mnt/disk/cu_dir/missing 2>/dev/null && "
                b"! mkdir /mnt/disk/cu_dir 2>/dev/null && "
                b"rm /mnt/disk/cu_dir/b.txt /tmp/cu_work/src.txt && "
                b"rm -r /mnt/disk/cu_dir /tmp/cu_work && "
                b"printf 'EXT4_CU_%d_OK\\n' 1\r",
            ),
            Interaction(b"ext4_cu_ok\r\next4_off"),
            Interaction(b"EXT4_CU_1_OK"),
            Interaction(b"milo-bash# ", b"exit\r"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=60.0)
        _write_stage_log(log_dir, "ext4", out)
        if not ok:
            raise RuntimeError(
                f"[ext4] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
        if not re.search(r"test_milo summary:[^\n]*failed=0\b", out):
            raise RuntimeError(f"[ext4] test_milo reported failures:\n{out[-2000:]}")
        print("[QEMU][ext4] PASS (mkfs.ext4 + Debian coreutils ls/cp/mv/mkdir/stat/cat/rm + test_milo)")


def verify_vfat(
    qemu: str,
    kernel_bin: Path,
    debian_initrd: Path,
    log_dir: Optional[Path] = None,
    smp: int = 1,
) -> None:
    print(f"[QEMU][vfat] Verifying FAT32 image with Debian coreutils on {kernel_bin} (smp={smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".vfat.img") as img:
        create_fat32_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name, smp=smp)
        interactions = [
            Interaction(b"milo> ", b"bash\r"),
            Interaction(
                b"milo-bash# ",
                b"mkdir -p /tmp/vfat_mnt && mount -t vfat /dev/vda /tmp/vfat_mnt && "
                b"mkdir -p /tmp/vfat_mnt/sub && echo vfat_cu_ok > /tmp/vfat_mnt/sub/a.txt && "
                b"echo vfat_off >> /tmp/vfat_mnt/sub/a.txt && "
                b"cp /tmp/vfat_mnt/sub/a.txt /tmp/vfat_mnt/sub/b.txt && "
                b"printf 'VFAT_PREP_%d_OK\\n' 1\r",
            ),
            Interaction(b"VFAT_PREP_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"mv /tmp/vfat_mnt/sub/b.txt /tmp/vfat_mnt/sub/c.txt && "
                b"ls -la /tmp/vfat_mnt/sub >/dev/null && "
                b"test \"$(stat -c %s /tmp/vfat_mnt/sub/c.txt)\" = 20 && "
                b"cat /tmp/vfat_mnt/sub/c.txt && "
                b"! cat /tmp/vfat_mnt/sub/missing 2>/dev/null && "
                b"! mkdir /tmp/vfat_mnt/sub 2>/dev/null && "
                b"rm /tmp/vfat_mnt/sub/a.txt /tmp/vfat_mnt/sub/c.txt && "
                b"umount /tmp/vfat_mnt && printf 'VFAT_CU_%d_OK\\n' 1\r",
            ),
            Interaction(b"\nvfat_cu_ok\r\nvfat_off"),
            Interaction(b"VFAT_CU_1_OK"),
            Interaction(b"milo-bash# ", b"exit\r"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=60.0)
        _write_stage_log(log_dir, "vfat", out)
        if not ok:
            raise RuntimeError(
                f"[vfat] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
        print("[QEMU][vfat] PASS (FAT32 mount -t vfat + Debian coreutils verified)")


def verify_smp(
    qemu: str,
    kernel_bin: Path,
    debian_initrd: Path,
    log_dir: Optional[Path] = None,
    smp: int = 4,
) -> None:
    target_smp = max(4, smp)
    print(f"[QEMU][smp] Verifying 4-core SMP scheduler & stress on {kernel_bin} (smp={target_smp})...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".img") as img:
        create_ext2_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name, smp=target_smp)
        interactions = [
            Interaction(b"milo> ", b"test cpu -v\r"),
            Interaction(b"test summary (test cpu): passed=7 failed=0"),
            Interaction(b"milo> ", b"bash\r"),
            Interaction(
                b"milo-bash# ",
                b"cat /proc/cpuinfo && cat /proc/stat && printf 'SMP_PROC_%d_OK\\n' 1\r",
            ),
            Interaction(b"processor\t: 3"),
            Interaction(b"cpu3 "),
            Interaction(b"SMP_PROC_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"/bin/stress_milo --stage smp --iters 8 --jobs 4 && printf 'SMP_STRESS_%d_OK\\n' 1\r",
            ),
            Interaction(b"[STRESS] summary: passed=1 failed=0"),
            Interaction(b"SMP_STRESS_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"/bin/glibc_abi_test && printf 'SMP_GLIBC_%d_OK\\n' 1\r",
            ),
            Interaction(b"PASS: TLS (TPIDR_EL0) & CLONE_THREAD/CLONE_SETTLS"),
            Interaction(b"PASS: futex mutex, condvar broadcast & barrier"),
            Interaction(b"SMP_GLIBC_1_OK"),
            Interaction(
                b"milo-bash# ",
                b"for j in 1 2 3 4; do (echo PAR_JOB_$j) & done; wait && printf 'SMP_PAR_%d_OK\\n' 1\r",
            ),
            Interaction(b"SMP_PAR_1_OK"),
            Interaction(b"milo-bash# ", b"exit 0\r"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=90.0)
        _write_stage_log(log_dir, "smp", out)
        if not ok:
            raise RuntimeError(
                f"[smp] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
    print(
        f"[QEMU][smp] PASS (smp={target_smp}: test cpu 7/7, /proc/cpuinfo+/proc/stat 4 CPUs, stress_milo --stage smp, glibc_abi_test, parallel subshells)"
    )


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Automated QEMU verification for Milo microkernel workloads."
    )
    parser.add_argument(
        "--stage",
        choices=(
            "all",
            "debian-rootfs",
            "minimal",
            "slim-desktop",
            "debian-bash",
            "full-suite",
            "ext4",
            "vfat",
            "smp",
        ),
        default="all",
        help="Verification stage to run (default: all).",
    )
    parser.add_argument("--qemu", default="qemu-system-aarch64", help="QEMU binary path.")
    parser.add_argument(
        "--smp",
        type=int,
        default=max(1, int(os.environ.get("QEMU_SMP", "1"))),
        help="Number of QEMU vCPUs (default: QEMU_SMP env var or 1).",
    )
    parser.add_argument("--kernel", type=Path, default=Path("build/kernel.bin"))
    parser.add_argument("--minimal-kernel", type=Path, default=Path("build/minimal/kernel.bin"))
    parser.add_argument(
        "--slim-kernel", type=Path, default=Path("build/slim-desktop/kernel.bin")
    )
    parser.add_argument("--busybox-initrd", type=Path, default=Path("initrds/busybox.cpio"))
    parser.add_argument(
        "--debian-bash-initrd", type=Path, default=Path("initrds/debian-bash.cpio")
    )
    parser.add_argument(
        "--debian-wayland-initrd", type=Path, default=Path("initrds/debian-wayland.cpio")
    )
    parser.add_argument(
        "--log-root",
        type=Path,
        default=Path("build/qemu-verify-logs"),
        help="Directory for per-stage QEMU serial/console logs.",
    )
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    stages = (
        ("debian-rootfs", "minimal", "slim-desktop", "debian-bash", "full-suite", "ext4", "vfat", "smp")
        if args.stage == "all"
        else (args.stage,)
    )
    ts = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    run_log_dir = args.log_root / ts if args.log_root else None
    summary_lines: List[str] = [f"timestamp={ts}", f"stage={args.stage}"]

    try:
        for stage in stages:
            if stage == "debian-rootfs":
                verify_debian_rootfs_stage(
                    args.debian_bash_initrd,
                    args.debian_wayland_initrd,
                    require_wayland=(args.stage == "debian-rootfs" and args.debian_wayland_initrd.is_file()),
                )
            elif stage == "minimal":
                verify_minimal(
                    args.qemu, args.minimal_kernel, args.busybox_initrd, run_log_dir, smp=args.smp
                )
            elif stage == "slim-desktop":
                verify_slim_desktop(
                    args.qemu, args.slim_kernel, args.debian_bash_initrd, run_log_dir, smp=args.smp
                )
            elif stage == "debian-bash":
                verify_debian_bash(
                    args.qemu, args.kernel, args.debian_bash_initrd, run_log_dir, smp=args.smp
                )
            elif stage == "full-suite":
                verify_full_suite(
                    args.qemu, args.kernel, args.busybox_initrd, run_log_dir, smp=args.smp
                )
            elif stage == "ext4":
                verify_ext4(
                    args.qemu, args.kernel, args.debian_bash_initrd, run_log_dir, smp=args.smp
                )
            elif stage == "vfat":
                verify_vfat(
                    args.qemu, args.kernel, args.debian_bash_initrd, run_log_dir, smp=args.smp
                )
            elif stage == "smp":
                verify_smp(
                    args.qemu, args.kernel, args.debian_bash_initrd, run_log_dir, smp=args.smp
                )
            summary_lines.append(f"[PASS] {stage}")
    except Exception as exc:  # noqa: BLE001
        summary_lines.append(f"[FAIL] {exc}")
        if run_log_dir is not None:
            run_log_dir.mkdir(parents=True, exist_ok=True)
            (run_log_dir / "summary.log").write_text(
                "\n".join(summary_lines) + "\n", encoding="utf-8"
            )
            print(f"[QEMU] Serial logs written to {run_log_dir}", file=sys.stderr)
        print(f"[QEMU] FAIL: {exc}", file=sys.stderr)
        return 1

    if run_log_dir is not None and run_log_dir.exists():
        (run_log_dir / "summary.log").write_text(
            "\n".join(summary_lines) + "\n", encoding="utf-8"
        )
        print(f"[QEMU] Serial logs written to {run_log_dir}")

    print("[QEMU] All requested microkernel verification stages PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
