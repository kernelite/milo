#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
"""Launch Milo in QEMU and automatically hand off into Debian/Milo via enter-debian.

Supports both interactive sessions (default, used by `make run-debian-milo`)
and automated verification (`--smoke`). Leaves `make run` and the fallback
`milo>` kernel shell completely unchanged.
"""

import argparse
import os
import pty
import select
import subprocess
import sys
import termios
import time
import tty


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default="qemu-system-aarch64")
    parser.add_argument("--kernel", default="build/kernel.bin")
    parser.add_argument("--initrd", default="initrds/debian-bash.cpio")
    parser.add_argument("--disk", default="build/debian-milo.img")
    parser.add_argument("--mem", default="2048M")
    parser.add_argument("--smp", default="1")
    parser.add_argument("--no-compositor", action="store_true")
    parser.add_argument(
        "--smoke",
        action="store_true",
        help="Verify Debian/Milo reaches root@milo:/# prompt, run sync, and exit.",
    )
    parser.add_argument("--timeout", type=float, default=60.0)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    cmd = [
        args.qemu,
        "-M", "virt",
        "-cpu", "cortex-a57",
        "-smp", str(args.smp),
        "-m", str(args.mem),
        "-kernel", args.kernel,
        "-initrd", args.initrd,
        "-global", "virtio-mmio.force-legacy=false",
        "-drive", f"file={args.disk},format=raw,if=none,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-netdev", "user,id=net0",
        "-device", "virtio-net-device,netdev=net0",
        "-device", "virtio-gpu-device",
        "-device", "virtio-keyboard-device",
        "-device", "virtio-tablet-device",
        "-nographic",
    ]

    enter_cmd = "enter-debian --no-compositor\n" if args.no_compositor else "enter-debian\n"

    master, slave = pty.openpty()
    proc = subprocess.Popen(cmd, stdin=slave, stdout=slave, stderr=slave, close_fds=True)
    os.close(slave)

    buf = bytearray()
    sent_bash = False
    sent_enter = False
    reached_debian = False
    deadline = time.time() + args.timeout

    try:
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.25)
            if not r:
                if proc.poll() is not None:
                    break
                continue
            try:
                chunk = os.read(master, 4096)
            except OSError:
                break
            if not chunk:
                break
            buf.extend(chunk)
            if not args.smoke:
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
            text = buf.decode("utf-8", errors="replace")
            if not sent_bash and "milo>" in text:
                os.write(master, b"bash\n")
                sent_bash = True
            elif sent_bash and not sent_enter and "milo-bash" in text:
                time.sleep(0.15)
                os.write(master, enter_cmd.encode("utf-8"))
                sent_enter = True
            elif sent_enter and "root@milo:/#" in text:
                reached_debian = True
                break

        if not reached_debian:
            if args.smoke:
                sys.stdout.write(buf.decode("utf-8", errors="replace"))
            sys.stderr.write("[boot_debian_milo] ERROR: timed out waiting for root@milo:/#\n")
            return 124

        if args.smoke:
            wayland_check = "" if args.no_compositor else "test -S /run/user/0/wayland-0 && echo MILO_WL_OK && "
            os.write(
                master,
                (
                    f"{wayland_check}"
                    "echo DEBIAN_MILO_WRITE_TEST > /root/.milo_smoke_test && "
                    "cp /root/.milo_smoke_test /root/.milo_smoke_copy && "
                    "cat /root/.milo_smoke_copy && "
                    "rm -f /root/.milo_smoke_test /root/.milo_smoke_copy && "
                    "echo MILO_COREUTILS_OK && "
                    "dpkg --force-depends -i /var/cache/apt/archives/hello_arm64.deb && "
                    "hello && "
                    "dpkg --force-depends -r hello && "
                    "echo MILO_DPKG_OK && "
                    "echo DEBIAN_MILO_BOOT_OK; exit\n"
                ).encode("utf-8"),
            )
            smoke_buf = bytearray()
            smoke_deadline = time.time() + 90.0
            while time.time() < smoke_deadline:
                r, _, _ = select.select([master], [], [], 0.25)
                if not r:
                    continue
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                smoke_buf.extend(chunk)
                if b"DEBIAN_MILO_BOOT_OK" in smoke_buf and b"milo-bash" in smoke_buf:
                    break
            full = (buf + smoke_buf).decode("utf-8", errors="replace")
            sys.stdout.write(full)
            required = ["DEBIAN_MILO_BOOT_OK", "MILO_COREUTILS_OK", "MILO_DPKG_OK", "Hello, world!"]
            if not args.no_compositor:
                required.append("MILO_WL_OK")
            if "PANIC" in full or any(tok not in full for tok in required):
                return 1
            return 0

        # Interactive handoff: relay user tty <-> QEMU PTY until exit.
        stdin_fd = sys.stdin.fileno()
        is_tty = os.isatty(stdin_fd)
        old_attrs = termios.tcgetattr(stdin_fd) if is_tty else None
        try:
            if is_tty:
                tty.setraw(stdin_fd)
            while proc.poll() is None:
                r, _, _ = select.select([master, stdin_fd], [], [], 0.25)
                if master in r:
                    try:
                        data = os.read(master, 4096)
                    except OSError:
                        break
                    if not data:
                        break
                    os.write(sys.stdout.fileno(), data)
                if stdin_fd in r:
                    try:
                        data = os.read(stdin_fd, 4096)
                    except OSError:
                        break
                    if not data:
                        break
                    os.write(master, data)
        finally:
            if old_attrs is not None:
                termios.tcsetattr(stdin_fd, termios.TCSADRAIN, old_attrs)
        return proc.returncode or 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
        os.close(master)


if __name__ == "__main__":
    raise SystemExit(main())
