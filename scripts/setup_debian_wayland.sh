#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Stage unmodified precompiled Debian Bookworm arm64 Wayland clients
# (`wayland-info` and `weston-simple-shm`) alongside Debian `bash` and
# their minimal shared-library dependencies into a Milo initrd rootfs.

set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 <debs-cache-dir> <staging-rootfs-dir>" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEBS_DIR="$1"
ROOTFS_DIR="$2"

bash "${SCRIPT_DIR}/setup_debian_bash.sh" "${DEBS_DIR}" "${ROOTFS_DIR}"

DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://deb.debian.org/debian}"
DEBIAN_SUITE="${DEBIAN_SUITE:-bookworm}"
DEBIAN_ARCH="arm64"
PACKAGES_INDEX_URL="${DEBIAN_MIRROR}/dists/${DEBIAN_SUITE}/main/binary-${DEBIAN_ARCH}/Packages.xz"

fetch_deb() {
    local pkg="$1"
    local out_deb="${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb"
    if [ -f "${out_deb}" ]; then
        return 0
    fi

    local index_file="${DEBS_DIR}/Packages_${DEBIAN_SUITE}_${DEBIAN_ARCH}.txt"
    if [ ! -f "${index_file}" ]; then
        echo "[DEBIAN-WAYLAND] Downloading Debian ${DEBIAN_SUITE} (${DEBIAN_ARCH}) package index..."
        local tmp_index="${index_file}.tmp.$$"
        curl -fsSL "${PACKAGES_INDEX_URL}" | xz -dc > "${tmp_index}"
        mv -f "${tmp_index}" "${index_file}"
    fi

    local rel_path
    rel_path="$(awk -v target="${pkg}" '
        $0 == "Package: " target { in_pkg = 1; next }
        /^$/ { in_pkg = 0 }
        in_pkg && /^Filename: / { print $2; exit }
    ' "${index_file}")"

    if [ -z "${rel_path}" ]; then
        echo "[DEBIAN-WAYLAND] ERROR: Package '${pkg}' not found in ${DEBIAN_SUITE}/${DEBIAN_ARCH} index." >&2
        exit 1
    fi

    echo "[DEBIAN-WAYLAND] Downloading ${pkg} (${rel_path})..."
    local tmp_deb="${out_deb}.tmp.$$"
    curl -fsSL "${DEBIAN_MIRROR}/${rel_path}" -o "${tmp_deb}"
    mv -f "${tmp_deb}" "${out_deb}"
}

for pkg in wayland-utils weston libwayland-client0 libffi8 libdrm2; do
    fetch_deb "${pkg}"
done

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

for pkg in libc6 wayland-utils weston libwayland-client0 libffi8 libdrm2; do
    dpkg-deb -x "${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb" "${EXTRACT_DIR}"
done

mkdir -p "${ROOTFS_DIR}/usr/bin" "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu" "${ROOTFS_DIR}/lib/aarch64-linux-gnu"

install -m 0755 "${EXTRACT_DIR}/usr/bin/wayland-info" "${ROOTFS_DIR}/usr/bin/wayland-info"
install -m 0755 "${EXTRACT_DIR}/usr/bin/weston-simple-shm" "${ROOTFS_DIR}/usr/bin/weston-simple-shm"
install -m 0755 "${EXTRACT_DIR}/usr/bin/weston-simple-damage" "${ROOTFS_DIR}/usr/bin/weston-simple-damage"

# Copy glibc companion libraries (libpthread, libm, libdl, librt) needed by Wayland libs
for lib_glob in "libpthread.so.0*" "libm.so.6*" "libdl.so.2*" "librt.so.1*"; do
    for src in "${EXTRACT_DIR}/lib/aarch64-linux-gnu/"${lib_glob}; do
        if [ -e "${src}" ]; then
            cp -a "${src}" "${ROOTFS_DIR}/lib/aarch64-linux-gnu/"
        fi
    done
done

# Copy shared libraries required by wayland-info and weston-simple-shm
for lib_glob in "libwayland-client.so.0*" "libffi.so.8*" "libdrm.so.2*"; do
    for src in "${EXTRACT_DIR}/usr/lib/aarch64-linux-gnu/"${lib_glob}; do
        if [ -e "${src}" ]; then
            cp -a "${src}" "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu/"
        fi
    done
done

echo "[DEBIAN-WAYLAND] Staged wayland-info, weston-simple-shm, and runtime libs in ${ROOTFS_DIR}"
