#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Count non-empty, non-comment lines of code split into Core Code, Tests, and Total."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path

SKIP_DIRS = {".git", "build", "initrds", ".vscode", ".devcontainer", "__pycache__"}

CODE_EXTS = {".cpp", ".hpp", ".c", ".h", ".s", ".ld", ".py", ".sh"}
BUILD_NAMES = {"Makefile"}
BUILD_EXTS = {".mk"}


@dataclass
class CategoryStats:
    files: int = 0
    physical_lines: int = 0
    sloc: int = 0  # Non-blank, non-comment lines


def classify_path(rel_path: Path) -> str | None:
    parts = rel_path.parts
    name = rel_path.name
    suffix = rel_path.suffix.lower()

    if suffix not in CODE_EXTS and suffix not in BUILD_EXTS and name not in BUILD_NAMES:
        return None

    # Exclude generated arch/memory_config.hpp copy if present
    if rel_path.as_posix() == "arch/memory_config.hpp":
        return None

    is_test = (
        parts[0] == "tests"
        or (len(parts) >= 3 and parts[0] == "kernel" and parts[1] == "shell" and parts[2] == "tests")
        or name in {"arch_test.cpp", "arch_test.hpp", "test_hooks.hpp", "user_test.s"}
    )
    return "tests" if is_test else "code"


def count_file_lines(path: Path) -> tuple[int, int]:
    """Return (physical_lines, sloc) stripping blank lines and //, /* */, # comments."""
    raw_lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    physical = len(raw_lines)
    sloc = 0
    in_block_comment = False

    is_hash_comment_file = path.suffix.lower() in {".py", ".sh", ".mk"} or path.name == "Makefile"

    for line in raw_lines:
        stripped = line.strip()
        if not stripped:
            continue

        if is_hash_comment_file:
            if stripped.startswith("#"):
                continue
            sloc += 1
            continue

        # C / C++ / Assembly / Linker script comment handling
        idx = 0
        has_code = False
        n = len(stripped)
        while idx < n:
            if in_block_comment:
                end_idx = stripped.find("*/", idx)
                if end_idx == -1:
                    idx = n
                else:
                    in_block_comment = False
                    idx = end_idx + 2
            else:
                if stripped.startswith("//", idx):
                    break
                if stripped.startswith("/*", idx):
                    in_block_comment = True
                    idx += 2
                else:
                    if not stripped[idx].isspace():
                        has_code = True
                    idx += 1

        if has_code:
            sloc += 1

    return physical, sloc


def scan_repo(root: Path, include_build_scripts: bool) -> dict[str, CategoryStats]:
    stats = {"code": CategoryStats(), "tests": CategoryStats()}

    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(root)
        if any(part in SKIP_DIRS for part in rel.parts):
            continue

        if not include_build_scripts and (
            rel.parts[0] == "scripts" or path.suffix.lower() in BUILD_EXTS or path.name in BUILD_NAMES
        ):
            continue

        category = classify_path(rel)
        if category is None:
            continue

        physical, sloc = count_file_lines(path)
        bucket = stats[category]
        bucket.files += 1
        bucket.physical_lines += physical
        bucket.sloc += sloc

    return stats


def main() -> int:
    parser = argparse.ArgumentParser(description="Count lines of code in the milo repository.")
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="Repository root directory (defaults to parent of scripts/)",
    )
    parser.add_argument(
        "--include-scripts",
        action="store_true",
        help="Include Makefile, *.mk, and scripts/*.py in the Code totals",
    )
    args = parser.parse_args()

    stats = scan_repo(args.root.resolve(), include_build_scripts=args.include_scripts)
    code = stats["code"]
    tests = stats["tests"]
    total_files = code.files + tests.files
    total_sloc = code.sloc + tests.sloc
    total_phys = code.physical_lines + tests.physical_lines

    print(f"{'Category':<12} {'Files':>8} {'SLOC':>10} {'Total Lines':>13}")
    print("-" * 46)
    print(f"{'Code':<12} {code.files:>8} {code.sloc:>10} {code.physical_lines:>13}")
    print(f"{'Tests':<12} {tests.files:>8} {tests.sloc:>10} {tests.physical_lines:>13}")
    print("-" * 46)
    print(f"{'Total':<12} {total_files:>8} {total_sloc:>10} {total_phys:>13}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())