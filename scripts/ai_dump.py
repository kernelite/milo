#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

import glob
import os
import sys

# ~100 KB per-attachment context extraction cap; 10 max attachments per prompt (1 index + 9 chunks)
MAX_CHUNK_SIZE = 90 * 1024  # 90 KB
MAX_CHUNKS = 9

DEFAULT_PATHS = [
    ".antigravity",
    ".devcontainer",
    ".githooks",
    ".github",
    "arch",
    "docs",
    "kernel",
    "scripts",
    "tests",
    "user",
    "Makefile",
]

IGNORED_DIRS = {
    ".git",
    "__pycache__",
    "build",
    "initrds",
}

EXCLUDED_EXTS = (
    ".o",
    ".d",
    ".elf",
    ".bin",
    ".cpio",
    ".gz",
    ".tar",
    ".xz",
    ".bz2",
    ".img",
    ".pyc",
    ".a",
    ".so",
)


def is_excluded_file(file_path: str) -> bool:
    base = os.path.basename(file_path)
    if base == "dump-index.txt":
        return True
    if base.startswith("dump-for-ai-") and base.endswith(".txt"):
        return True
    return file_path.lower().endswith(EXCLUDED_EXTS)


def is_binary(file_path: str) -> bool:
    try:
        with open(file_path, "rb") as raw_file:
            sample = raw_file.read(8192)
        if b"\x00" in sample:
            return True
        sample.decode("utf-8")
        return False
    except (OSError, UnicodeDecodeError):
        return True


def normalize_rel_path(file_path: str) -> str:
    norm = os.path.normpath(file_path).replace("\\", "/")
    if norm.startswith("./"):
        return norm[2:]
    return norm


def gather_files(paths: list[str]) -> list[str]:
    gathered: list[str] = []
    seen: set[str] = set()

    for raw_path in paths:
        if not os.path.exists(raw_path) or os.path.islink(raw_path):
            continue

        if os.path.isfile(raw_path):
            rel = normalize_rel_path(raw_path)
            if rel not in seen and not is_excluded_file(rel):
                seen.add(rel)
                gathered.append(rel)
        elif os.path.isdir(raw_path):
            for root, dirs, files in os.walk(raw_path):
                dirs[:] = sorted(
                    d
                    for d in dirs
                    if d not in IGNORED_DIRS and not os.path.islink(os.path.join(root, d))
                )
                for name in sorted(files):
                    full_path = os.path.join(root, name)
                    if os.path.islink(full_path):
                        continue
                    rel = normalize_rel_path(full_path)
                    if rel not in seen and not is_excluded_file(rel):
                        seen.add(rel)
                        gathered.append(rel)

    valid: list[str] = []
    for fpath in gathered:
        try:
            if os.path.getsize(fpath) > 0 and not is_binary(fpath):
                valid.append(fpath)
        except OSError:
            continue
    return valid


def main() -> None:
    args = sys.argv[1:] or DEFAULT_PATHS

    # Remove stale chunks from previous runs before scanning
    for old_chunk in glob.glob("dump-for-ai-*.txt"):
        try:
            os.remove(old_chunk)
        except OSError:
            pass

    valid_files = gather_files(args)

    index_rows: list[tuple[str, int, str]] = []
    chunk_count = 0

    if valid_files:
        chunk_count = 1
        current_chunk_size = 0
        current_file = open(f"dump-for-ai-{chunk_count}.txt", "w", encoding="utf-8")

        try:
            for path in valid_files:
                with open(path, "r", encoding="utf-8", errors="ignore") as infile:
                    content = infile.read()

                header = f"\n// {'=' * 74}\n// File: {path}\n// {'=' * 74}\n\n"
                entry = header + content
                entry_size = len(entry.encode("utf-8"))

                if current_chunk_size + entry_size > MAX_CHUNK_SIZE and current_chunk_size > 0:
                    current_file.close()
                    chunk_count += 1
                    current_file = open(f"dump-for-ai-{chunk_count}.txt", "w", encoding="utf-8")
                    current_chunk_size = 0

                chunk_name = f"dump-for-ai-{chunk_count}.txt"
                current_file.write(entry)
                current_chunk_size += entry_size
                index_rows.append((chunk_name, os.path.getsize(path), path))
        finally:
            if not current_file.closed:
                current_file.close()

    total_bytes = sum(size for _, size, _ in index_rows)
    with open("dump-index.txt", "w", encoding="utf-8") as index_file:
        index_file.write(
            f"Total files: {len(valid_files)} | Total source size: {total_bytes} bytes "
            f"| Chunks: {chunk_count} (max {MAX_CHUNK_SIZE // 1024} KB each)\n\n"
        )
        index_file.write(f"{'Chunk':<20} | {'Bytes':>8} | File Path\n")
        index_file.write("-" * 80 + "\n")
        for chunk_name, size, path in index_rows:
            index_file.write(f"{chunk_name:<20} | {size:>8} | {path}\n")

    print(
        f"[AI-DUMP] Generated dump-index.txt and {chunk_count} chunk(s) "
        f"({total_bytes / 1024:.1f} KB total)."
    )
    if chunk_count > MAX_CHUNKS:
        print(
            f"[AI-DUMP] Warning: Generated {chunk_count} chunks, exceeding the "
            f"{MAX_CHUNKS}-chunk single-prompt limit. Upload them across multiple prompts."
        )


if __name__ == "__main__":
    main()