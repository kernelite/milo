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
        echo "[DEBIAN-COREUTILS] Downloading Debian ${DEBIAN_SUITE} (${DEBIAN_ARCH}) package index..."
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
        echo "[DEBIAN-COREUTILS] ERROR: Package '${pkg}' not found in ${DEBIAN_SUITE}/${DEBIAN_ARCH} index." >&2
        exit 1
    fi

    echo "[DEBIAN-COREUTILS] Downloading ${pkg} (${rel_path})..."
    local tmp_deb="${out_deb}.tmp.$$"
    curl -fsSL "${DEBIAN_MIRROR}/${rel_path}" -o "${tmp_deb}"
    mv -f "${tmp_deb}" "${out_deb}"
}

for pkg in coreutils mount libselinux1 libpcre2-8-0 libacl1 libattr1 libmount1 libblkid1; do
    fetch_deb "${pkg}"
done

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

for pkg in coreutils mount libselinux1 libpcre2-8-0 libacl1 libattr1 libmount1 libblkid1; do
    dpkg-deb -x "${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb" "${EXTRACT_DIR}"
done

mkdir -p "${ROOTFS_DIR}/bin" \
         "${ROOTFS_DIR}/usr/bin" \
         "${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu"

for bin in ls cp mv mkdir cat rm mount umount; do
    install -m 0755 "${EXTRACT_DIR}/bin/${bin}" "${ROOTFS_DIR}/bin/${bin}"
done
install -m 0755 "${EXTRACT_DIR}/usr/bin/stat" "${ROOTFS_DIR}/usr/bin/stat"
ln -sf /usr/bin/stat "${ROOTFS_DIR}/bin/stat"

copy_lib_pattern() {
    local src_dir="$1"
    local dst_dir="$2"
    local pattern="$3"
    for src in "${src_dir}/"${pattern}; do
        if [ -L "${src}" ]; then
            local target
            target="$(readlink "${src}")"
            ln -sf "${target}" "${dst_dir}/$(basename "${src}")"
        elif [ -f "${src}" ]; then
            install -m 0755 "${src}" "${dst_dir}/$(basename "${src}")"
        fi
    done
}

for dir_pair in \
    "${EXTRACT_DIR}/lib/aarch64-linux-gnu:${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
    "${EXTRACT_DIR}/usr/lib/aarch64-linux-gnu:${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu"; do
    SRC_D="${dir_pair%%:*}"
    DST_D="${dir_pair##*:}"
    if [ -d "${SRC_D}" ]; then
        for pat in "libselinux.so.1*" "libpcre2-8.so.0*" "libacl.so.1*" "libattr.so.1*" "libmount.so.1*" "libblkid.so.1*"; do
            copy_lib_pattern "${SRC_D}" "${DST_D}" "${pat}"
        done
    fi
done

echo "[DEBIAN-COREUTILS] Staged precompiled arm64 coreutils and mount tools in ${ROOTFS_DIR}"
