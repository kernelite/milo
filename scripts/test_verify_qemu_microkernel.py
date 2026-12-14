#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Unit tests for scripts/verify_qemu_microkernel.py."""

from __future__ import annotations

import os
import stat
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Iterable, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import verify_qemu_microkernel as vqm  # noqa: E402


def _build_cpio_newc(entries: Iterable[Tuple[str, int, bytes]]) -> bytes:
    chunks = []
    ino = 1
    for name, mode, data in entries:
        name_bytes = name.encode("utf-8") + b"\x00"
        header = (
            f"070701"
            f"{ino:08x}"
            f"{mode:08x}"
            f"{0:08x}{0:08x}"
            f"{1:08x}"
            f"{0:08x}"
            f"{len(data):08x}"
            f"{0:08x}{0:08x}{0:08x}{0:08x}"
            f"{len(name_bytes):08x}"
            f"{0:08x}"
        ).encode("ascii")
        chunks.append(header + name_bytes)
        name_pad = (-((110 + len(name_bytes)) % 4)) % 4
        chunks.append(b"\x00" * name_pad)
        chunks.append(data)
        data_pad = (-(len(data) % 4)) % 4
        chunks.append(b"\x00" * data_pad)
        ino += 1

    trailer = b"TRAILER!!!\x00"
    header = (
        f"070701"
        f"{0:08x}{0:08x}{0:08x}{0:08x}{1:08x}{0:08x}"
        f"{0:08x}{0:08x}{0:08x}{0:08x}{0:08x}"
        f"{len(trailer):08x}{0:08x}"
    ).encode("ascii")
    chunks.append(header + trailer)
    name_pad = (-((110 + len(trailer)) % 4)) % 4
    chunks.append(b"\x00" * name_pad)
    return b"".join(chunks)


def _minimal_debian_entries() -> list[Tuple[str, int, bytes]]:
    d = stat.S_IFDIR | 0o755
    f = stat.S_IFREG | 0o755
    l = stat.S_IFLNK | 0o777
    return [
        (".", d, b""),
        ("bin", d, b""),
        ("usr", d, b""),
        ("usr/bin", d, b""),
        ("lib", d, b""),
        ("lib/aarch64-linux-gnu", d, b""),
        ("etc", d, b""),
        ("dev", d, b""),
        ("proc", d, b""),
        ("run", d, b""),
        ("sys", d, b""),
        ("tmp", d, b""),
        ("var", d, b""),
        ("bin/bash", f, b"bash"),
        ("bin/sh", l, b"bash"),
        ("bin/ls", f, b"ls"),
        ("bin/cp", f, b"cp"),
        ("bin/mv", f, b"mv"),
        ("bin/mkdir", f, b"mkdir"),
        ("bin/cat", f, b"cat"),
        ("bin/rm", f, b"rm"),
        ("bin/mount", f, b"mount"),
        ("bin/umount", f, b"umount"),
        ("usr/bin/stat", f, b"stat"),
        ("bin/stat", l, b"/usr/bin/stat"),
        ("lib/aarch64-linux-gnu/ld-linux-aarch64.so.1", f, b"ldso"),
        ("lib/ld-linux-aarch64.so.1", l, b"aarch64-linux-gnu/ld-linux-aarch64.so.1"),
        ("lib/aarch64-linux-gnu/libc.so.6", f, b"libc"),
        ("lib/aarch64-linux-gnu/libgcc_s.so.1", f, b"libgcc_s"),
        ("lib/aarch64-linux-gnu/libtinfo.so.6.4", f, b"libtinfo"),
        ("lib/aarch64-linux-gnu/libtinfo.so.6", l, b"libtinfo.so.6.4"),
        ("etc/passwd", stat.S_IFREG | 0o644, b"root:x:0:0:root:/:/bin/bash\n"),
        ("etc/group", stat.S_IFREG | 0o644, b"root:x:0:\n"),
        ("etc/mtab", l, b"/proc/mounts"),
        ("etc/shells", stat.S_IFREG | 0o644, b"/bin/sh\n/bin/bash\n"),
        ("etc/hostname", stat.S_IFREG | 0o644, b"milo\n"),
        ("etc/hosts", stat.S_IFREG | 0o644, b"127.0.0.1 localhost milo\n"),
        ("etc/nsswitch.conf", stat.S_IFREG | 0o644, b"passwd: files\n"),
        ("etc/profile", stat.S_IFREG | 0o644, b"export TMPDIR=/tmp\n"),
    ]


class VerifyQemuMicrokernelTest(unittest.TestCase):
    def test_verify_debian_cpio_valid(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            cpio_path = Path(tmpdir) / "debian-bash.cpio"
            cpio_path.write_bytes(_build_cpio_newc(_minimal_debian_entries()))
            res = vqm.verify_debian_cpio(cpio_path, require_wayland=False)
            self.assertEqual(res.symlink_count, 5)
            self.assertEqual(res.elf_count, 0)

    def test_verify_debian_cpio_detects_broken_symlink(self) -> None:
        entries = _minimal_debian_entries()
        entries.append(("bin/broken", stat.S_IFLNK | 0o777, b"does_not_exist"))
        with tempfile.TemporaryDirectory() as tmpdir:
            cpio_path = Path(tmpdir) / "broken.cpio"
            cpio_path.write_bytes(_build_cpio_newc(entries))
            with self.assertRaisesRegex(RuntimeError, "Broken or cyclic symlink"):
                vqm.verify_debian_cpio(cpio_path)

    def test_verify_debian_cpio_detects_cyclic_symlink(self) -> None:
        entries = _minimal_debian_entries()
        l = stat.S_IFLNK | 0o777
        entries.append(("bin/loop_a", l, b"loop_b"))
        entries.append(("bin/loop_b", l, b"loop_a"))
        with tempfile.TemporaryDirectory() as tmpdir:
            cpio_path = Path(tmpdir) / "cycle.cpio"
            cpio_path.write_bytes(_build_cpio_newc(entries))
            with self.assertRaisesRegex(RuntimeError, "Broken or cyclic symlink"):
                vqm.verify_debian_cpio(cpio_path)

    def test_verify_debian_cpio_detects_missing_required_file(self) -> None:
        entries = [e for e in _minimal_debian_entries() if e[0] != "lib/ld-linux-aarch64.so.1"]
        with tempfile.TemporaryDirectory() as tmpdir:
            cpio_path = Path(tmpdir) / "missing.cpio"
            cpio_path.write_bytes(_build_cpio_newc(entries))
            with self.assertRaisesRegex(RuntimeError, "Missing required rootfs entry"):
                vqm.verify_debian_cpio(cpio_path)

    def test_run_qemu_session_aborts_immediately_on_panic(self) -> None:
        out, ok, _ = vqm.run_qemu_session(
            ["python3", "-c", "print('[PANIC] Kernel heap OOM', flush=True); import time; time.sleep(5)"],
            [vqm.Interaction(b"milo> ")],
            timeout_s=5.0,
        )
        self.assertFalse(ok)
        self.assertIn("[PANIC]", out)

    def test_run_qemu_session_exits_cleanly_on_eof(self) -> None:
        out, ok, step = vqm.run_qemu_session(
            ["python3", "-c", "import sys; sys.stdout.write('milo> '); sys.stdout.flush(); line = sys.stdin.readline(); print('GOT:' + line.strip(), flush=True)"],
            [vqm.Interaction(b"milo> ", b"hello\n"), vqm.Interaction(b"GOT:hello")],
            timeout_s=5.0,
        )
        self.assertTrue(ok)
        self.assertEqual(step, 2)
        self.assertIn("GOT:hello", out)


if __name__ == "__main__":
    unittest.main()
