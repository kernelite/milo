#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Automated QEMU verification harness for Milo microkernel workloads.

Verifies:
  1. Minimal Ring-0 kernel boot (`build/minimal/kernel.bin`).
  2. Slimmed desktop kernel (`ENABLE_VIRTIO_NET=0 ENABLE_VIRTIO_BLK=0 ENABLE_EXT2=0`)
     running GNU bash, dynamic linking (`/bin/hello_dyn`, `test dyn_exec`),
     Wayland PoC/client (`test wayland`), `test svc_mgr`, and `test sys_route`.
  3. Full refactored kernel with `initrds/debian-bash.cpio` running GNU bash,
     `/bin/hello_dyn`, `test dyn_exec`, `test wayland`, and `test distro_abi`.
  4. Full refactored kernel with `initrds/busybox.cpio` running `test all`
     with zero failures.
"""

from __future__ import annotations

import argparse
import os
import pty
import select
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional, Sequence, Tuple


@dataclass
class Interaction:
    wait_for: bytes
    send: Optional[bytes] = None


def run_qemu_session(
    cmd: Sequence[str],
    interactions: Sequence[Interaction],
    timeout_s: float = 90.0,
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
    deadline = time.time() + timeout_s

    try:
        while time.time() < deadline and step < len(interactions):
            target = interactions[step].wait_for
            idx = buf.find(target, cursor)
            if idx != -1:
                cursor = idx + len(target)
                if interactions[step].send is not None:
                    os.write(master, interactions[step].send)
                step += 1
                continue

            ready, _, _ = select.select([master], [], [], 0.1)
            if ready:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                buf.extend(chunk)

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
        proc.terminate()
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3.0)
        os.close(master)

    return buf.decode("utf-8", errors="replace"), (step == len(interactions)), step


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


def verify_minimal(qemu: str, kernel_bin: Path, initrd: Optional[Path] = None) -> None:
    print(f"[QEMU][minimal] Booting {kernel_bin}...")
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
        if not ok_el0:
            raise RuntimeError(
                f"[minimal-el0] Failed at step {step_el0}; output tail:\n{out_el0[-1500:]}"
            )
        print("[QEMU][minimal-el0] PASS (bootstrapped /bin/root_vfs_server in EL0 without kernel/fs/)")


def verify_slim_desktop(qemu: str, kernel_bin: Path, debian_initrd: Path) -> None:
    print(f"[QEMU][slim-desktop] Booting {kernel_bin} (no VirtIO-Blk/Net/ext2)...")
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
    if not ok:
        raise RuntimeError(
            f"[slim-desktop] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
        )
    print(
        f"[QEMU][slim-desktop] PASS ({kernel_bin.stat().st_size // 1024} KiB: bash, hello_dyn, dyn_exec, wayland, svc_mgr, sys_route)"
    )


def build_full_qemu_cmd(
    qemu: str, kernel_bin: Path, initrd: Path, disk_img: str
) -> List[str]:
    return [
        qemu,
        "-M",
        "virt",
        "-cpu",
        "cortex-a57",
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


def verify_debian_bash(qemu: str, kernel_bin: Path, debian_initrd: Path) -> None:
    print(f"[QEMU][debian-bash] Booting {kernel_bin} with {debian_initrd}...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".img") as img:
        create_ext2_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name)
        interactions = [
            Interaction(b"milo> ", b"bash\r"),
            Interaction(b"milo-bash# ", b"echo BASH_ARITH=$((6 * 7))\r"),
            Interaction(b"BASH_ARITH=42"),
            Interaction(b"milo-bash# ", b"echo SUBSHELL=$(echo ok)\r"),
            Interaction(b"SUBSHELL=ok"),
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
        if not ok:
            raise RuntimeError(
                f"[debian-bash] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
    print(
        "[QEMU][debian-bash] PASS (glibc bash, /bin/hello_dyn, dyn_exec 4/4, wayland 11/11, distro_abi 19/19)"
    )


def verify_full_suite(qemu: str, kernel_bin: Path, busybox_initrd: Path) -> None:
    print(f"[QEMU][full-suite] Running `test all` on {kernel_bin} with {busybox_initrd}...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not busybox_initrd.is_file():
        raise RuntimeError(f"Missing BusyBox initrd: {busybox_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".img") as img:
        create_ext2_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, busybox_initrd, img.name)
        interactions = [
            Interaction(b"milo> ", b"test all\r"),
            Interaction(b"test summary (test all):"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=120.0)
        if not ok:
            raise RuntimeError(
                f"[full-suite] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )

        summary_idx = out.rfind("test summary (test all):")
        summary_line = out[summary_idx:].splitlines()[0].strip() if summary_idx != -1 else ""
        if "failed=0" not in summary_line:
            raise RuntimeError(f"[full-suite] Non-zero failures: {summary_line}\n{out[-2000:]}")
        print(f"[QEMU][full-suite] PASS ({summary_line})")


def verify_ext4(qemu: str, kernel_bin: Path, debian_initrd: Path) -> None:
    print(f"[QEMU][ext4] Verifying standard mkfs.ext4 image on {kernel_bin}...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".ext4.img") as img:
        create_ext4_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name)
        interactions = [
            Interaction(b"milo> ", b"bash\r"),
            Interaction(
                b"milo-bash# ",
                b"/bin/test_milo -q && mkdir -p /tmp/cu_work /mnt/disk/cu_dir && "
                b"echo ext4_cu_ok > /tmp/cu_work/src.txt && "
                b"cp /tmp/cu_work/src.txt /mnt/disk/cu_dir/a.txt && "
                b"mv /mnt/disk/cu_dir/a.txt /mnt/disk/cu_dir/b.txt && "
                b"ls /mnt/disk/cu_dir && stat /mnt/disk/cu_dir/b.txt && "
                b"cat /mnt/disk/cu_dir/b.txt && cat /proc/uptime && "
                b"rm /mnt/disk/cu_dir/b.txt /tmp/cu_work/src.txt && echo EXT4_CU_OK\r",
            ),
            Interaction(b"test_milo summary:"),
            Interaction(b"ext4_cu_ok"),
            Interaction(b"EXT4_CU_OK"),
            Interaction(b"milo-bash# ", b"exit\r"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=60.0)
        if not ok:
            raise RuntimeError(
                f"[ext4] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
        if "failed=0" not in out:
            raise RuntimeError(f"[ext4] test_milo reported failures:\n{out[-2000:]}")
        print("[QEMU][ext4] PASS (mkfs.ext4 + Debian coreutils ls/cp/mv/mkdir/stat/cat/rm + test_milo)")


def verify_vfat(qemu: str, kernel_bin: Path, debian_initrd: Path) -> None:
    print(f"[QEMU][vfat] Verifying FAT32 image with Debian coreutils on {kernel_bin}...")
    if not kernel_bin.is_file():
        raise RuntimeError(f"Missing kernel image: {kernel_bin}")
    if not debian_initrd.is_file():
        raise RuntimeError(f"Missing Debian bash initrd: {debian_initrd}")

    with tempfile.NamedTemporaryFile(suffix=".vfat.img") as img:
        create_fat32_image(img.name)
        cmd = build_full_qemu_cmd(qemu, kernel_bin, debian_initrd, img.name)
        interactions = [
            Interaction(b"milo> ", b"bash\r"),
            Interaction(
                b"milo-bash# ",
                b"mkdir -p /tmp/vfat_mnt && mount -t vfat /dev/vda /tmp/vfat_mnt && "
                b"mkdir -p /tmp/vfat_mnt/sub && echo vfat_cu_ok > /tmp/vfat_mnt/sub/a.txt && "
                b"cp /tmp/vfat_mnt/sub/a.txt /tmp/vfat_mnt/sub/b.txt && "
                b"mv /tmp/vfat_mnt/sub/b.txt /tmp/vfat_mnt/sub/c.txt && "
                b"ls /tmp/vfat_mnt/sub && stat /tmp/vfat_mnt/sub/c.txt && "
                b"cat /tmp/vfat_mnt/sub/c.txt && rm /tmp/vfat_mnt/sub/a.txt /tmp/vfat_mnt/sub/c.txt && "
                b"umount /tmp/vfat_mnt && echo VFAT_CU_OK\r",
            ),
            Interaction(b"vfat_cu_ok"),
            Interaction(b"VFAT_CU_OK"),
            Interaction(b"milo-bash# ", b"exit\r"),
            Interaction(b"milo> "),
        ]
        out, ok, step = run_qemu_session(cmd, interactions, timeout_s=60.0)
        if not ok:
            raise RuntimeError(
                f"[vfat] Failed at step {step}/{len(interactions)}; output tail:\n{out[-2000:]}"
            )
        print("[QEMU][vfat] PASS (FAT32 mount -t vfat + Debian coreutils verified)")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Automated QEMU verification for Milo microkernel workloads."
    )
    parser.add_argument(
        "--stage",
        choices=("all", "minimal", "slim-desktop", "debian-bash", "full-suite", "ext4", "vfat"),
        default="all",
        help="Verification stage to run (default: all).",
    )
    parser.add_argument("--qemu", default="qemu-system-aarch64", help="QEMU binary path.")
    parser.add_argument("--kernel", type=Path, default=Path("build/kernel.bin"))
    parser.add_argument("--minimal-kernel", type=Path, default=Path("build/minimal/kernel.bin"))
    parser.add_argument(
        "--slim-kernel", type=Path, default=Path("build/slim-desktop/kernel.bin")
    )
    parser.add_argument("--busybox-initrd", type=Path, default=Path("initrds/busybox.cpio"))
    parser.add_argument(
        "--debian-bash-initrd", type=Path, default=Path("initrds/debian-bash.cpio")
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    stages = (
        ("minimal", "slim-desktop", "debian-bash", "full-suite", "ext4", "vfat")
        if args.stage == "all"
        else (args.stage,)
    )

    try:
        for stage in stages:
            if stage == "minimal":
                verify_minimal(args.qemu, args.minimal_kernel, args.busybox_initrd)
            elif stage == "slim-desktop":
                verify_slim_desktop(args.qemu, args.slim_kernel, args.debian_bash_initrd)
            elif stage == "debian-bash":
                verify_debian_bash(args.qemu, args.kernel, args.debian_bash_initrd)
            elif stage == "full-suite":
                verify_full_suite(args.qemu, args.kernel, args.busybox_initrd)
            elif stage == "ext4":
                verify_ext4(args.qemu, args.kernel, args.debian_bash_initrd)
            elif stage == "vfat":
                verify_vfat(args.qemu, args.kernel, args.debian_bash_initrd)
    except Exception as exc:  # noqa: BLE001
        print(f"[QEMU] FAIL: {exc}", file=sys.stderr)
        return 1

    print("[QEMU] All requested microkernel verification stages PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
