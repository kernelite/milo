#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Stage unmodified precompiled Debian Bookworm arm64 Wayland clients
# (`wayland-info`, `weston-simple-shm`, `weston-simple-damage`) alongside Debian
# `bash` and their minimal shared-library dependencies into a Milo initrd rootfs.

set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 <debs-cache-dir> <staging-rootfs-dir>" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/lib/debian_stage.sh
source "${SCRIPT_DIR}/lib/debian_stage.sh"

DEBS_DIR="$1"
ROOTFS_DIR="$2"

bash "${SCRIPT_DIR}/setup_debian_bash.sh" "${DEBS_DIR}" "${ROOTFS_DIR}"

WAYLAND_PKGS=(
    wayland-utils
    weston
    libwayland-client0
    libffi8
    libdrm2
)

for pkg in "${WAYLAND_PKGS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-WAYLAND"
done

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

debian_extract_debs "${DEBS_DIR}" "${EXTRACT_DIR}" libc6 "${WAYLAND_PKGS[@]}"

mkdir -p "${ROOTFS_DIR}/usr/bin" \
         "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/lib/aarch64-linux-gnu"

for client in wayland-info weston-simple-shm weston-simple-damage; do
    install -m 0755 "${EXTRACT_DIR}/usr/bin/${client}" "${ROOTFS_DIR}/usr/bin/${client}"
done

# Copy glibc companion libraries needed by Wayland client libraries
for pat in "libpthread.so.0*" "libm.so.6*" "libdl.so.2*" "librt.so.1*"; do
    debian_copy_lib_pattern "${EXTRACT_DIR}/lib/aarch64-linux-gnu" \
        "${ROOTFS_DIR}/lib/aarch64-linux-gnu" "${pat}"
done

# Copy shared libraries required by wayland-info, weston-simple-shm, and weston-simple-damage
for pat in "libwayland-client.so.0*" "libffi.so.8*" "libdrm.so.2*"; do
    debian_copy_lib_pattern "${EXTRACT_DIR}/usr/lib/aarch64-linux-gnu" \
        "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu" "${pat}"
done

echo "[DEBIAN-WAYLAND] Staged wayland-info, weston-simple-shm, weston-simple-damage, and runtime libs in ${ROOTFS_DIR}"
