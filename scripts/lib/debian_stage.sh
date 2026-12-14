#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Shared helpers for fetching precompiled Debian arm64 .deb packages and
# staging runtime shared libraries and symlinks into a Milo initrd rootfs.

DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://deb.debian.org/debian}"
DEBIAN_SUITE="${DEBIAN_SUITE:-bookworm}"
DEBIAN_ARCH="${DEBIAN_ARCH:-arm64}"
PACKAGES_INDEX_URL="${DEBIAN_MIRROR}/dists/${DEBIAN_SUITE}/main/binary-${DEBIAN_ARCH}/Packages.xz"

debian_fetch_deb() {
    local debs_dir="$1"
    local pkg="$2"
    local log_tag="${3:-DEBIAN}"

    mkdir -p "${debs_dir}"

    local out_deb="${debs_dir}/${pkg}_${DEBIAN_ARCH}.deb"
    if [ -s "${out_deb}" ]; then
        return 0
    fi

    local index_file="${debs_dir}/Packages_${DEBIAN_SUITE}_${DEBIAN_ARCH}.txt"
    if [ ! -s "${index_file}" ]; then
        echo "[${log_tag}] Downloading Debian ${DEBIAN_SUITE} (${DEBIAN_ARCH}) package index..."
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
        echo "[${log_tag}] ERROR: Package '${pkg}' not found in ${DEBIAN_SUITE}/${DEBIAN_ARCH} index." >&2
        return 1
    fi

    echo "[${log_tag}] Downloading ${pkg} (${rel_path})..."
    local tmp_deb="${out_deb}.tmp.$$"
    curl -fsSL "${DEBIAN_MIRROR}/${rel_path}" -o "${tmp_deb}"
    mv -f "${tmp_deb}" "${out_deb}"
}

debian_extract_debs() {
    local debs_dir="$1"
    local extract_dir="$2"
    shift 2
    local pkg
    for pkg in "$@"; do
        dpkg-deb -x "${debs_dir}/${pkg}_${DEBIAN_ARCH}.deb" "${extract_dir}"
    done
}

debian_copy_lib_pattern() {
    local src_dir="$1"
    local dst_dir="$2"
    local pattern="$3"

    local had_nullglob=0
    if shopt -q nullglob; then
        had_nullglob=1
    else
        shopt -s nullglob
    fi

    local matches=( "${src_dir}/"${pattern} )

    if [ "${had_nullglob}" -eq 0 ]; then
        shopt -u nullglob
    fi

    local src
    for src in "${matches[@]}"; do
        if [ -L "${src}" ]; then
            local target
            target="$(readlink "${src}")"
            ln -sf "${target}" "${dst_dir}/$(basename "${src}")"
        elif [ -f "${src}" ]; then
            install -m 0755 "${src}" "${dst_dir}/$(basename "${src}")"
        fi
    done
}
