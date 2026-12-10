#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Fetch and stage an unmodified precompiled Debian Bookworm arm64 GNU bash
# binary together with its runtime shared libraries (ld-linux-aarch64.so.1,
# libc.so.6, libtinfo.so.6) into a rootfs directory for Milo initrd packaging.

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
        echo "[DEBIAN-BASH] Downloading Debian ${DEBIAN_SUITE} (${DEBIAN_ARCH}) package index..."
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
        echo "[DEBIAN-BASH] ERROR: Package '${pkg}' not found in ${DEBIAN_SUITE}/${DEBIAN_ARCH} index." >&2
        exit 1
    fi

    echo "[DEBIAN-BASH] Downloading ${pkg} (${rel_path})..."
    local tmp_deb="${out_deb}.tmp.$$"
    curl -fsSL "${DEBIAN_MIRROR}/${rel_path}" -o "${tmp_deb}"
    mv -f "${tmp_deb}" "${out_deb}"
}

fetch_deb "bash"
fetch_deb "libc6"
fetch_deb "libtinfo6"

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

dpkg-deb -x "${DEBS_DIR}/bash_${DEBIAN_ARCH}.deb" "${EXTRACT_DIR}"
dpkg-deb -x "${DEBS_DIR}/libc6_${DEBIAN_ARCH}.deb" "${EXTRACT_DIR}"
dpkg-deb -x "${DEBS_DIR}/libtinfo6_${DEBIAN_ARCH}.deb" "${EXTRACT_DIR}"

mkdir -p "${ROOTFS_DIR}/bin" \
         "${ROOTFS_DIR}/etc" \
         "${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/usr/bin" \
         "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu"

# Install unmodified Debian arm64 bash binary and /bin/sh symlink
install -m 0755 "${EXTRACT_DIR}/bin/bash" "${ROOTFS_DIR}/bin/bash"
ln -sf bash "${ROOTFS_DIR}/bin/sh"

# Install glibc dynamic linker and libc.so.6
install -m 0755 "${EXTRACT_DIR}/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1" \
    "${ROOTFS_DIR}/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1"
ln -sf aarch64-linux-gnu/ld-linux-aarch64.so.1 "${ROOTFS_DIR}/lib/ld-linux-aarch64.so.1"

install -m 0755 "${EXTRACT_DIR}/lib/aarch64-linux-gnu/libc.so.6" \
    "${ROOTFS_DIR}/lib/aarch64-linux-gnu/libc.so.6"

# Install libtinfo.so.6 (resolving the real target file dynamically)
TINFO_LINK="${EXTRACT_DIR}/lib/aarch64-linux-gnu/libtinfo.so.6"
TINFO_REAL="$(readlink -f "${TINFO_LINK}")"
TINFO_BASE="$(basename "${TINFO_REAL}")"
install -m 0755 "${TINFO_REAL}" "${ROOTFS_DIR}/lib/aarch64-linux-gnu/${TINFO_BASE}"
ln -sf "${TINFO_BASE}" "${ROOTFS_DIR}/lib/aarch64-linux-gnu/libtinfo.so.6"

# Minimal /etc/passwd and /etc/group for glibc/bash user lookups
cat > "${ROOTFS_DIR}/etc/passwd" << 'EOF'
root:x:0:0:root:/:/bin/bash
EOF

cat > "${ROOTFS_DIR}/etc/group" << 'EOF'
root:x:0:
EOF

echo "[DEBIAN-BASH] Staged precompiled arm64 bash and runtime libraries in ${ROOTFS_DIR}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
bash "${SCRIPT_DIR}/setup_debian_coreutils.sh" "${DEBS_DIR}" "${ROOTFS_DIR}"
