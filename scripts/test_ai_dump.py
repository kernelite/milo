#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ai_dump


class TestAiDump(unittest.TestCase):
    def test_resolve_default_paths(self) -> None:
        self.assertEqual(ai_dump.resolve_target_paths([], []), ai_dump.DEFAULT_PATHS)

    def test_resolve_subsystem_slice(self) -> None:
        paths = ai_dump.resolve_target_paths(["fs"], [])
        self.assertIn("kernel/fs", paths)
        self.assertIn("tests/host/vfs_test.cpp", paths)
        self.assertNotIn("kernel/net", paths)

    def test_unknown_subsystem_raises(self) -> None:
        with self.assertRaises(ValueError):
            ai_dump.resolve_target_paths(["nonexistent_subsystem"], [])

    def test_scoped_dump_writes_to_out_dir(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            rc = ai_dump.main(["--subsystem", "sync", "--out-dir", tmpdir])
            self.assertEqual(rc, 0)
            index_path = os.path.join(tmpdir, "dump-index.txt")
            chunk_path = os.path.join(tmpdir, "dump-for-ai-1.txt")
            self.assertTrue(os.path.isfile(index_path))
            self.assertTrue(os.path.isfile(chunk_path))
            with open(index_path, "r", encoding="utf-8") as f:
                idx = f.read()
            self.assertIn("kernel/sync", idx)
            self.assertNotIn("kernel/fs", idx)


if __name__ == "__main__":
    unittest.main()
