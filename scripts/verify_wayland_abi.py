#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Automated QEMU Wayland ABI verification and syscall-gap triage runner.

Boots Milo with `initrds/debian-wayland.cpio`, launches `/bin/wl_compositor`,
and validates unmodified precompiled Debian arm64 Wayland clients:
  1. `wayland-info` (`wl_display`, `wl_registry`, `wl_shm`, `wl_seat`, `xdg_wm_base`)
  2. `weston-simple-shm` (`xdg_toplevel`, `wl_shm` `SCM_RIGHTS` frames, `wl_callback.done`)
  3. `weston-simple-damage` (`wl_surface.damage_buffer` / `damage`, `wl_shm` frames)

Captures structured logs under `build/wayland-abi-logs/<timestamp>/` and flags
any `-ENOSYS`, `Data Abort`, dynamic-linker, or `libwayland` protocol errors.
"""

from __future__ import annotations

import argparse
import os
import pty
import re
import select
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import List, Tuple

TRIAGE_PATTERNS: List[Tuple[str, str]] = [
    ("syscall-abi", r"(?:ERR_ENOSYS|\bENOSYS\b)"),
    ("vm-paging", r"(?:Data Abort|Instruction Abort|Unhandled.*fault)"),
    ("dynamic-linker", r"error while loading shared libraries"),
    ("wayland-protocol", r"wl_display@\d+\.error\("),
    ("kernel-panic", r"(?:PANIC|Kernel panic)"),
]


def run_wayland_session(
    qemu: str,
    kernel_bin: Path,
    initrd: Path,
    timeout_s: float,
) -> Tuple[str, bool]:
    """Run all three Wayland client stages in a single QEMU session."""
    with tempfile.NamedTemporaryFile(suffix=".img") as disk:
        disk.truncate(4 * 1024 * 1024)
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
            str(initrd),
            "-global",
            "virtio-mmio.force-legacy=false",
            "-drive",
            f"file={disk.name},format=raw,if=none,id=hd0",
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

        master, slave = pty.openpty()
        proc = subprocess.Popen(cmd, stdin=slave, stdout=slave, stderr=slave, close_fds=True)
        os.close(slave)

        buf = bytearray()
        step = 0
        cursor = 0
        completed = False
        deadline = time.time() + timeout_s

        stages: List[Tuple[str, bytes]] = [
            ("milo>", b"bash\n"),
            ("milo-bash#", b"export XDG_RUNTIME_DIR=/run/user/0\n"),
            ("milo-bash#", b"/bin/wl_compositor --max-frames 3 --timeout-ms 8000 &\n"),
            (
                "Listening on /run/user/0/wayland-0",
                b"WAYLAND_DEBUG=1 /usr/bin/wayland-info; echo WL_INFO_RC=$?\n",
            ),
            ("WL_INFO_RC=0", b"WAYLAND_DEBUG=1 /usr/bin/weston-simple-shm; echo SIMPLE_SHM_DONE\n"),
            (
                "SIMPLE_SHM_DONE",
                b"rm -f /run/user/0/wayland-0; /bin/wl_compositor --max-frames 3 --timeout-ms 8000 &\n",
            ),
            (
                "Listening on /run/user/0/wayland-0",
                b"WAYLAND_DEBUG=1 /usr/bin/weston-simple-damage; echo SIMPLE_DMG_DONE\n",
            ),
            ("SIMPLE_DMG_DONE", b""),
        ]

        try:
            while time.time() < deadline:
                r, _, _ = select.select([master], [], [], 0.25)
                if r:
                    try:
                        chunk = os.read(master, 4096)
                    except OSError:
                        break
                    if not chunk:
                        break
                    buf.extend(chunk)
                    text = buf.decode("utf-8", errors="replace")
                    while step < len(stages):
                        marker, send_bytes = stages[step]
                        idx = text.find(marker, cursor)
                        if idx < 0:
                            break
                        cursor = idx + len(marker)
                        if send_bytes:
                            time.sleep(0.15)
                            os.write(master, send_bytes)
                        step += 1
                    if step >= len(stages):
                        completed = True
                        break
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
            os.close(master)

        return buf.decode("utf-8", errors="replace"), completed


def triage_log(text: str) -> List[str]:
    """Scan QEMU output for syscall, VM, linker, protocol, or panic markers."""
    hits: List[str] = []
    for line in text.splitlines():
        for bucket, pattern in TRIAGE_PATTERNS:
            if re.search(pattern, line):
                hits.append(f"[{bucket}] {line.strip()}")
    return hits


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Debian arm64 Wayland clients on Milo in QEMU.")
    parser.add_argument("--qemu", default="qemu-system-aarch64")
    parser.add_argument("--kernel", type=Path, default=Path("build/kernel.bin"))
    parser.add_argument("--initrd", type=Path, default=Path("initrds/debian-wayland.cpio"))
    parser.add_argument("--log-root", type=Path, default=Path("build/wayland-abi-logs"))
    parser.add_argument("--timeout", type=float, default=60.0)
    args = parser.parse_args()

    if not args.kernel.is_file():
        print(f"[WAYLAND-ABI] Missing kernel image: {args.kernel}", file=sys.stderr)
        return 1
    if not args.initrd.is_file():
        print(f"[WAYLAND-ABI] Missing initrd: {args.initrd}", file=sys.stderr)
        return 1

    ts = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    run_dir = args.log_root / ts
    run_dir.mkdir(parents=True, exist_ok=True)

    output, completed = run_wayland_session(args.qemu, args.kernel, args.initrd, args.timeout)
    (run_dir / "qemu.log").write_text(output, encoding="utf-8")

    hits = triage_log(output)
    checks = {
        "xdg-runtime-dir": "Listening on /run/user/0/wayland-0" in output,
        "wl-seat-input": bool(re.search(r"wl_seat@\d+\.capabilities\(3\)", output))
        and bool(re.search(r'wl_seat@\d+\.name\("seat0"\)', output)),
        "wayland-info": "WL_INFO_RC=0" in output and "interface: 'xdg_wm_base'" in output,
        "weston-simple-shm": "SIMPLE_SHM_DONE" in output and "Committed frame #3" in output,
        "weston-simple-damage": "SIMPLE_DMG_DONE" in output,
        "zero-triage-errors": len(hits) == 0,
    }

    summary_lines = [
        f"timestamp={ts}",
        f"kernel={args.kernel}",
        f"initrd={args.initrd}",
        f"completed={completed}",
    ]
    for name, ok in checks.items():
        summary_lines.append(f"[{'PASS' if ok else 'FAIL'}] {name}")
    if hits:
        summary_lines.append("--- Triage Findings ---")
        summary_lines.extend(hits)
    summary_text = "\n".join(summary_lines) + "\n"
    (run_dir / "summary.log").write_text(summary_text, encoding="utf-8")
    print(summary_text, end="")
    print(f"[WAYLAND-ABI] Logs written to {run_dir}")

    return 0 if (completed and all(checks.values())) else 1


if __name__ == "__main__":
    sys.exit(main())
