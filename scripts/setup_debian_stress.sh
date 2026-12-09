#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Stage Debian Bookworm arm64 `stress-ng` and `make` (+ glibc/runtime libs)
# into a target rootfs directory for Milo EL0 stress testing.

set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 <debs-cache-dir> <staging-rootfs-dir>" >&2
    exit 1
fi

DEBS_DIR="$1"
ROOTFS_DIR="$2"

DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://deb.debian.org/debian}"
DEBIAN_SUITE="${DEBIAN_SUITE:-bookworm}"
DEBIAN_ARCH="arm64"
PACKAGES_INDEX_URL="${DEBIAN_MIRROR}/dists/${DEBIAN_SUITE}/main/binary-${DEBIAN_ARCH}/Packages.xz"

mkdir -p "${DEBS_DIR}"

fetch_deb() {
    local pkg="$1"
    local out_deb="${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb"
    if [ -f "${out_deb}" ]; then
        return 0
    fi

    local index_file="${DEBS_DIR}/Packages_${DEBIAN_SUITE}_${DEBIAN_ARCH}.txt"
    if [ ! -f "${index_file}" ]; then
        echo "[DEBIAN-STRESS] Downloading Debian ${DEBIAN_SUITE} (${DEBIAN_ARCH}) package index..."
        curl -fsSL "${PACKAGES_INDEX_URL}" | xz -dc > "${index_file}.tmp"
        mv "${index_file}.tmp" "${index_file}"
    fi

    local rel_path
    rel_path="$(awk -v target="${pkg}" '
        $0 == "Package: " target { in_pkg = 1; next }
        /^$/ { in_pkg = 0 }
        in_pkg && /^Filename: / { print $2; exit }
    ' "${index_file}")"

    if [ -z "${rel_path}" ]; then
        echo "[DEBIAN-STRESS] ERROR: Package '${pkg}' not found in ${DEBIAN_SUITE}/${DEBIAN_ARCH} index." >&2
        exit 1
    fi

    echo "[DEBIAN-STRESS] Downloading ${pkg} (${rel_path})..."
    curl -fsSL "${DEBIAN_MIRROR}/${rel_path}" -o "${out_deb}.tmp"
    mv "${out_deb}.tmp" "${out_deb}"
}

for pkg in stress-ng make libc6 libbsd0 libmd0 libz1; do
    fetch_deb "${pkg}"
done

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

for pkg in stress-ng make libc6 libbsd0 libmd0 libz1; do
    dpkg-deb -x "${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb" "${EXTRACT_DIR}"
done

mkdir -p "${ROOTFS_DIR}/bin" \
         "${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/usr/bin" \
         "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu"

for bin_path in "${EXTRACT_DIR}/usr/bin/stress-ng" "${EXTRACT_DIR}/usr/bin/make"; do
    if [ -f "${bin_path}" ]; then
        install -m 0755 "${bin_path}" "${ROOTFS_DIR}/usr/bin/$(basename "${bin_path}")"
    fi
done

for lib_dir in "${EXTRACT_DIR}/lib/aarch64-linux-gnu" "${EXTRACT_DIR}/usr/lib/aarch64-linux-gnu"; do
    if [ -d "${lib_dir}" ]; then
        cp -a "${lib_dir}/." "${ROOTFS_DIR}/lib/aarch64-linux-gnu/"
    fi
done

echo "[DEBIAN-STRESS] Staged stress-ng and make into ${ROOTFS_DIR}."
