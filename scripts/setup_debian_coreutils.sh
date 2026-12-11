#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Stage unmodified precompiled Debian Bookworm arm64 coreutils (`ls`, `cp`, `mv`,
# `mkdir`, `stat`, `cat`, `rm`) and `mount`/`umount` together with their runtime
# shared libraries into a Milo initrd rootfs directory.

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

COREUTILS_PKGS=(
    coreutils
    mount
    libselinux1
    libpcre2-8-0
    libacl1
    libattr1
    libmount1
    libblkid1
)

for pkg in "${COREUTILS_PKGS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-COREUTILS"
done

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

debian_extract_debs "${DEBS_DIR}" "${EXTRACT_DIR}" "${COREUTILS_PKGS[@]}"

mkdir -p "${ROOTFS_DIR}/bin" \
         "${ROOTFS_DIR}/usr/bin" \
         "${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu"

for bin in ls cp mv mkdir cat rm mount umount; do
    install -m 0755 "${EXTRACT_DIR}/bin/${bin}" "${ROOTFS_DIR}/bin/${bin}"
done
install -m 0755 "${EXTRACT_DIR}/usr/bin/stat" "${ROOTFS_DIR}/usr/bin/stat"
ln -sf /usr/bin/stat "${ROOTFS_DIR}/bin/stat"

LIB_PATTERNS=(
    "libselinux.so.1*"
    "libpcre2-8.so.0*"
    "libacl.so.1*"
    "libattr.so.1*"
    "libmount.so.1*"
    "libblkid.so.1*"
)

for dir_pair in \
    "${EXTRACT_DIR}/lib/aarch64-linux-gnu:${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
    "${EXTRACT_DIR}/usr/lib/aarch64-linux-gnu:${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu"; do
    SRC_D="${dir_pair%%:*}"
    DST_D="${dir_pair##*:}"
    if [ -d "${SRC_D}" ]; then
        for pat in "${LIB_PATTERNS[@]}"; do
            debian_copy_lib_pattern "${SRC_D}" "${DST_D}" "${pat}"
        done
    fi
done

echo "[DEBIAN-COREUTILS] Staged precompiled arm64 coreutils and mount tools in ${ROOTFS_DIR}"
