#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Build a test ext4 disk image containing unmodified Debian Bookworm arm64
# Chromium and its full transitive runtime dependency tree for browser Bring-Up
# and syscall/ABI gap auditing on Milo.

set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 <debs-cache-dir> <out-ext4-img> [size-mb]" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/lib/debian_stage.sh
source "${SCRIPT_DIR}/lib/debian_stage.sh"

DEBS_DIR="$1"
OUT_IMG="$2"
SIZE_MB="${3:-1280}"

mkdir -p "${DEBS_DIR}"

INDEX_FILE="${DEBS_DIR}/Packages_${DEBIAN_SUITE}_${DEBIAN_ARCH}.txt"
if [ ! -s "${INDEX_FILE}" ]; then
    echo "[DEBIAN-CHROMIUM] Downloading Debian ${DEBIAN_SUITE} (${DEBIAN_ARCH}) package index..."
    tmp_index="${INDEX_FILE}.tmp.$$"
    curl -fsSL "${PACKAGES_INDEX_URL}" | xz -dc > "${tmp_index}"
    mv -f "${tmp_index}" "${INDEX_FILE}"
fi

# Resolve transitive Depends + Pre-Depends of chromium and base userland tools.
mapfile -t CHROMIUM_PKGS < <(python3 - "${INDEX_FILE}" <<'PY'
import sys

index_path = sys.argv[1]
pkgs = {}
cur = {}
with open(index_path, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        line = line.rstrip("\n")
        if not line:
            if "Package" in cur:
                pkgs[cur["Package"]] = cur
            cur = {}
        elif ": " in line and not line.startswith(" "):
            k, v = line.split(": ", 1)
            cur[k] = v
    if "Package" in cur:
        pkgs[cur["Package"]] = cur

provides = {}
for name, info in pkgs.items():
    if "Provides" in info:
        for p in info["Provides"].split(","):
            p = p.strip().split()[0]
            provides.setdefault(p, name)

roots = ["chromium", "bash", "coreutils", "dash", "libc-bin"]
seen = set()
queue = list(roots)
while queue:
    p = queue.pop(0)
    if p in seen:
        continue
    if p not in pkgs:
        if p in provides:
            p = provides[p]
        else:
            continue
    if p in seen:
        continue
    seen.add(p)
    deps = pkgs[p].get("Depends", "") + ", " + pkgs[p].get("Pre-Depends", "")
    for clause in deps.split(","):
        clause = clause.strip()
        if not clause:
            continue
        alt = clause.split("|")[0].strip().split()[0].split(":")[0]
        if alt and alt not in seen:
            queue.append(alt)

for pkg in sorted(seen):
    print(pkg)
PY
)

echo "[DEBIAN-CHROMIUM] Resolved ${#CHROMIUM_PKGS[@]} packages."

for pkg in "${CHROMIUM_PKGS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-CHROMIUM"
done

STAGE_DIR="$(dirname "${OUT_IMG}")/rootfs-debian-chromium-disk"
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}"

echo "[DEBIAN-CHROMIUM] Extracting ${#CHROMIUM_PKGS[@]} packages into ${STAGE_DIR}..."
for pkg in "${CHROMIUM_PKGS[@]}"; do
    dpkg-deb -x "${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb" "${STAGE_DIR}"
done

# Strip documentation, manpages, and locales to keep the test disk image compact.
rm -rf "${STAGE_DIR}/usr/share/doc" \
       "${STAGE_DIR}/usr/share/man" \
       "${STAGE_DIR}/usr/share/info" \
       "${STAGE_DIR}/usr/share/locale"

mkdir -p "${STAGE_DIR}/etc" \
         "${STAGE_DIR}/tmp" \
         "${STAGE_DIR}/dev" \
         "${STAGE_DIR}/dev/shm" \
         "${STAGE_DIR}/proc" \
         "${STAGE_DIR}/sys" \
         "${STAGE_DIR}/run"

printf "127.0.0.1 localhost\n::1 localhost\n" > "${STAGE_DIR}/etc/hosts"
printf "nameserver 10.0.2.3\n" > "${STAGE_DIR}/etc/resolv.conf"
printf "root:x:0:0:root:/root:/bin/bash\n" > "${STAGE_DIR}/etc/passwd"
printf "root:x:0:\n" > "${STAGE_DIR}/etc/group"

if [ ! -e "${STAGE_DIR}/bin/sh" ] && [ -e "${STAGE_DIR}/bin/dash" ]; then
    ln -sf dash "${STAGE_DIR}/bin/sh"
fi

rm -f "${OUT_IMG}.tmp"
mkdir -p "$(dirname "${OUT_IMG}")"
mkfs.ext4 -F -q -d "${STAGE_DIR}" "${OUT_IMG}.tmp" "${SIZE_MB}M"
mv -f "${OUT_IMG}.tmp" "${OUT_IMG}"
echo "[DEBIAN-CHROMIUM] Built ${OUT_IMG} (${SIZE_MB} MiB ext4 with Debian arm64 Chromium)"
