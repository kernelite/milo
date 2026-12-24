#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Build a reproducible ext4 preview rootfs image (build/debian-milo.img)
# strictly from unmodified upstream Debian Bookworm arm64 .deb archives.
# Reuses scripts/lib/debian_stage.sh with cached .deb downloads and zero
# source compilation of distro packages.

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
SIZE_MB="${3:-512}"

# Core unmodified Debian Bookworm arm64 desktop/base preview packages.
MILO_BASE_PKGS=(
    "base-files"
    "bash"
    "coreutils"
    "dash"
    "diffutils"
    "dpkg"
    "apt"
    "findutils"
    "grep"
    "gzip"
    "sed"
    "tar"
    "xz-utils"
    "libc-bin"
    "libc6"
    "libapt-pkg6.0"
    "libstdc++6"
    "libgcc-s1"
    "zlib1g"
    "libbz2-1.0"
    "liblzma5"
    "libzstd1"
    "liblz4-1"
    "libgcrypt20"
    "libgpg-error0"
    "libxxhash0"
    "libudev1"
    "libsystemd0"
    "libcap2"
    "libmd0"
    "libpcre2-8-0"
    "libselinux1"
    "libseccomp2"
    "libgmp10"
    "libhogweed6"
    "libnettle8"
    "libgnutls30"
    "libp11-kit0"
    "libtasn1-6"
    "libidn2-0"
    "libunistring2"
    "libffi8"
    "libtinfo6"
    "libacl1"
    "libattr1"
    "debian-archive-keyring"
    "ca-certificates"
    "iproute2"
)

for pkg in "${MILO_BASE_PKGS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-MILO"
done

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

debian_extract_debs "${DEBS_DIR}" "${STAGE_DIR}" "${MILO_BASE_PKGS[@]}"

# Ensure core mountpoints and /bin/sh exist.
mkdir -p "${STAGE_DIR}/dev" \
         "${STAGE_DIR}/dev/shm" \
         "${STAGE_DIR}/proc" \
         "${STAGE_DIR}/sys" \
         "${STAGE_DIR}/tmp" \
         "${STAGE_DIR}/run"

if [ ! -e "${STAGE_DIR}/bin/sh" ] && [ -e "${STAGE_DIR}/bin/dash" ]; then
    ln -sf dash "${STAGE_DIR}/bin/sh"
fi

rm -f "${OUT_IMG}.tmp"
mkdir -p "$(dirname "${OUT_IMG}")"
# Disable metadata_csum until ext4 CRC32C support (#551) lands in kernel/fs/ext2.
mkfs.ext4 -F -q -O ^metadata_csum -d "${STAGE_DIR}" "${OUT_IMG}.tmp" "${SIZE_MB}M"
mv -f "${OUT_IMG}.tmp" "${OUT_IMG}"
echo "[DEBIAN-MILO] Built ${OUT_IMG} (${SIZE_MB} MiB ext4 from unmodified Debian ${DEBIAN_SUITE}/${DEBIAN_ARCH} .debs)"
