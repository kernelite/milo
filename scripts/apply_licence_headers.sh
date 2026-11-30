#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
cd "$REPO_ROOT"

mkdir -p scripts

cat <<'EOF' > scripts/check_license_headers.py
#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Apply and verify standardized SPDX-License-Identifier and copyright headers."""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path
from typing import Iterable

DEFAULT_COPYRIGHT = "Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>"

SPDX_RE = re.compile(r"SPDX-License-Identifier:\s*([A-Za-z0-9.\-+]+)")
COPYRIGHT_RE = re.compile(r"Copyright\s+(?:\(c\)|©)\s*\d{4}", re.IGNORECASE)

# Files/paths that never receive headers
EXCLUDED_EXACT = {
    "LICENSE",
    "LICENSE.txt",
    "LICENSE.md",
    "COPYING",
    "compile_commands.json",
    "arch/memory_config.hpp",
}

EXCLUDED_PREFIXES = (
    "build/",
    "initrds/",
    ".git/",
)

STRICT_NO_COMMENT_EXTS = {
    ".json",
    ".bin",
    ".elf",
    ".o",
    ".d",
    ".a",
    ".so",
    ".cpio",
    ".img",
    ".png",
    ".jpg",
    ".jpeg",
    ".gif",
    ".ico",
    ".woff",
    ".woff2",
    ".ttf",
    ".pdf",
    ".gz",
    ".xz",
    ".bz2",
    ".zip",
    ".tar",
}


def detect_spdx_identifier(repo_root: Path) -> str:
    """Infer SPDX identifier from root LICENSE if present, defaulting to MIT."""
    spdx_id = "MIT"

    for candidate in ("LICENSE", "LICENSE.md", "LICENSE.txt", "COPYING"):
        lic_path = repo_root / candidate
        if not lic_path.is_file():
            continue
        text = lic_path.read_text(encoding="utf-8", errors="replace")

        spdx_match = SPDX_RE.search(text)
        if spdx_match:
            spdx_id = spdx_match.group(1)
        elif "Permission is hereby granted, free of charge" in text:
            spdx_id = "MIT"
        elif "Apache License" in text and "Version 2.0" in text:
            spdx_id = "Apache-2.0"
        elif "GNU GENERAL PUBLIC LICENSE" in text:
            if "Version 3" in text:
                spdx_id = "GPL-3.0-only"
            elif "Version 2" in text:
                spdx_id = "GPL-2.0-only"
        elif "Redistribution and use in source and binary forms" in text:
            if "Neither the name of" in text:
                spdx_id = "BSD-3-Clause"
            else:
                spdx_id = "BSD-2-Clause"
        elif "Mozilla Public License Version 2.0" in text:
            spdx_id = "MPL-2.0"
        elif "Permission to use, copy, modify, and/or distribute this software" in text:
            spdx_id = "ISC"
        elif "This is free and unencumbered software released into the public domain" in text:
            spdx_id = "Unlicense"
        break

    return spdx_id


def classify_comment_style(rel_path: str, first_line: str) -> str | None:
    """Return comment style ('cpp', 'c_block', 'hash', 'html') or None if unsupported."""
    norm = rel_path.replace("\\", "/")
    if norm in EXCLUDED_EXACT or any(norm.startswith(p) for p in EXCLUDED_PREFIXES):
        return None

    p = Path(norm)
    name = p.name
    ext = p.suffix.lower()

    if ext in STRICT_NO_COMMENT_EXTS:
        return None

    # Exact filenames
    if name in ("Makefile", "GNUmakefile", "Dockerfile", "CMakeLists.txt"):
        return "hash"
    if name in (".clang-format", ".clang-tidy", ".gitignore", ".gitattributes", ".editorconfig"):
        return "hash"
    if norm.startswith(".githooks/"):
        return "hash"

    # Extension-based mapping
    if ext in (".c", ".h", ".cpp", ".hpp", ".cc", ".hh", ".cxx", ".hxx", ".s"):
        return "cpp"
    if ext in (".ld", ".lds", ".css"):
        return "c_block"
    if ext in (".mk", ".py", ".sh", ".bash", ".zsh", ".yml", ".yaml", ".toml", ".cmake", ".cfg", ".ini"):
        return "hash"
    if ext in (".md", ".markdown", ".html", ".xml"):
        return "html"

    # Extensionless script with shebang
    if first_line.startswith("#!"):
        return "hash"

    return None


def is_binary_bytes(raw: bytes) -> bool:
    return b"\x00" in raw[:8192]


def format_header_block(style: str, spdx_id: str, copyright_line: str) -> str:
    if style == "cpp":
        return f"// SPDX-License-Identifier: {spdx_id}\n// {copyright_line}\n"
    if style == "c_block":
        return f"/*\n * SPDX-License-Identifier: {spdx_id}\n * {copyright_line}\n */\n"
    if style == "hash":
        return f"# SPDX-License-Identifier: {spdx_id}\n# {copyright_line}\n"
    if style == "html":
        return f"<!--\n  SPDX-License-Identifier: {spdx_id}\n  {copyright_line}\n-->\n"
    raise ValueError(f"Unsupported comment style: {style}")


def has_valid_header(text: str) -> bool:
    lines = text.splitlines()
    if not lines:
        return False
    # Inspect the top 12 lines (handles shebang on line 1 or YAML frontmatter)
    head = "\n".join(lines[:12])
    return bool(SPDX_RE.search(head) and COPYRIGHT_RE.search(head))


def inject_header(text: str, style: str, spdx_id: str, copyright_line: str) -> str:
    newline = "\r\n" if "\r\n" in text else "\n"
    header = format_header_block(style, spdx_id, copyright_line).replace("\n", newline)

    # Preserve UTF-8 BOM if present
    bom = ""
    if text.startswith("\ufeff"):
        bom = "\ufeff"
        text = text[1:]

    lines = text.splitlines(keepends=True)

    # 1. Preserve shebang strictly on line 1
    if lines and lines[0].startswith("#!"):
        shebang = lines[0]
        rest = "".join(lines[1:])
        sep = "" if rest.startswith(("\n", "\r\n")) or not rest else newline
        return f"{bom}{shebang}{header}{sep}{rest}"

    # 2. Preserve YAML frontmatter on Markdown files
    if style == "html" and lines and lines[0].strip() == "---":
        for idx in range(1, len(lines)):
            if lines[idx].strip() == "---":
                frontmatter = "".join(lines[: idx + 1])
                rest = "".join(lines[idx + 1 :])
                sep = "" if rest.startswith(("\n", "\r\n")) or not rest else newline
                return f"{bom}{frontmatter}{newline}{header}{sep}{rest}"

    # 3. Standard top-of-file insertion with blank line separation so clang-format
    #    never attaches the license notice as a doc-comment to #pragma once / declarations
    stripped_body = text.lstrip("\r\n")
    if not stripped_body:
        return f"{bom}{header}"
    return f"{bom}{header}{newline}{stripped_body}"


def iter_tracked_files(repo_root: Path) -> Iterable[str]:
    res = subprocess.run(
        ["git", "ls-files", "-z"],
        cwd=repo_root,
        capture_output=True,
        check=True,
    )
    for raw_path in res.stdout.split(b"\x00"):
        if raw_path:
            yield raw_path.decode("utf-8", errors="surrogateescape")


def main() -> int:
    parser = argparse.ArgumentParser(description="Check or apply SPDX + copyright headers.")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="Verify headers and fail if missing.")
    mode.add_argument("--apply", action="store_true", help="Insert missing headers in-place.")
    parser.add_argument("--spdx", default=None, help="Override SPDX-License-Identifier value.")
    parser.add_argument(
        "--copyright",
        default=DEFAULT_COPYRIGHT,
        help="Override copyright notice string.",
    )
    args = parser.parse_args()

    repo_root = Path.cwd()
    spdx_id = args.spdx or detect_spdx_identifier(repo_root)
    copyright_line = args.copyright

    missing: list[str] = []
    updated: list[str] = []

    for rel_path in iter_tracked_files(repo_root):
        full_path = repo_root / rel_path
        if not full_path.is_file() or full_path.is_symlink():
            continue

        raw = full_path.read_bytes()
        if is_binary_bytes(raw):
            continue

        text = raw.decode("utf-8")
        first_line = text.splitlines()[0] if text else ""
        style = classify_comment_style(rel_path, first_line)
        if style is None:
            continue

        if not has_valid_header(text):
            if args.check:
                missing.append(rel_path)
            elif args.apply:
                new_text = inject_header(text, style, spdx_id, copyright_line)
                full_path.write_bytes(new_text.encode("utf-8"))
                updated.append(rel_path)

    if args.apply:
        print(f"[LICENSE-HEADER] Applied '{spdx_id}' + '{copyright_line}' to {len(updated)} file(s).")
        for path in updated:
            print(f"  + {path}")
        return 0

    if missing:
        print(
            f"[LICENSE-HEADER] ERROR: {len(missing)} file(s) missing SPDX/copyright header:",
            file=sys.stderr,
        )
        for path in missing:
            print(f"  - {path}", file=sys.stderr)
        print(
            "Run 'python3 scripts/check_license_headers.py --apply' to populate headers.",
            file=sys.stderr,
        )
        return 1

    print("[LICENSE-HEADER] All tracked comment-capable files contain valid SPDX/copyright headers.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
EOF

chmod +x scripts/check_license_headers.py

# Stage scripts/check_license_headers.py so `git ls-files` includes it in checks
git add scripts/check_license_headers.py

# Wire `license-check` into Makefile and the `quality` gate if not already present
python3 - <<'PY'
from pathlib import Path

makefile = Path("Makefile")
if makefile.is_file():
    content = makefile.read_text(encoding="utf-8")
    if "license-check" not in content:
        content = content.replace(
            ".PHONY: all clean distclean clean-tests run debug gdb lint format format-check lint-report quality \\",
            ".PHONY: all clean distclean clean-tests run debug gdb lint format format-check lint-report license-check quality \\",
        )
        target_block = (
            "license-check:\n"
            "\t@echo \"[LICENSE-CHECK] Verifying SPDX and copyright headers...\"\n"
            "\t@python3 scripts/check_license_headers.py --check\n\n"
            "quality:\n"
            "\t@$(MAKE) $(if $(findstring -j,$(MAKEFLAGS)),,-j$(NPROC)) format-check license-check lint-report test-host"
        )
        content = content.replace(
            "quality:\n"
            "\t@$(MAKE) $(if $(findstring -j,$(MAKEFLAGS)),,-j$(NPROC)) format-check lint-report test-host",
            target_block,
        )
        makefile.write_text(content, encoding="utf-8")
        print("[MAKEFILE] Added 'license-check' target and hooked into 'quality'.")
PY

# Apply headers across all tracked files (auto-detects SPDX from ./LICENSE unless --spdx is passed)
python3 scripts/check_license_headers.py --apply \
    --copyright "Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>" \
    "$@"

# Refresh generated arch/memory_config.hpp from arch/$(ARCH)/memory_config.hpp if Makefile exists
if [ -f Makefile ]; then
    make arch/memory_config.hpp >/dev/null 2>&1 || true
fi

# Format C/C++ files with clang-format if installed so formatting remains clean
if command -v clang-format >/dev/null 2>&1 && [ -f Makefile ]; then
    make format
fi

# Verify all headers pass
python3 scripts/check_license_headers.py --check