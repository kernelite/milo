#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

set -euo pipefail

REPO_ROOT="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
cd "$REPO_ROOT"

if [ ! -f scripts/check_license_headers.py ]; then
    echo "Error: scripts/check_license_headers.py not found." >&2
    exit 1
fi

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