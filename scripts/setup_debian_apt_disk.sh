#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Build a test ext4 disk image containing unmodified Debian Bookworm arm64
# `dpkg` and `apt` (plus minimal runtime libraries, /etc/apt/sources.list,
# /var/lib/dpkg, and /etc/hosts + /etc/resolv.conf) for in-guest package
# management testing on Milo.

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
SIZE_MB="${3:-256}"

APT_PKGS=(
    "bash"
    "coreutils"
    "dash"
    "diffutils"
    "dpkg"
    "libc-bin"
    "apt"
    "tar"
    "gzip"
    "xz-utils"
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
    "hello"
)

for pkg in "${APT_PKGS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-APT"
done

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

# Extract runtime packages into the ext4 staging rootfs (excluding `hello`,
# which is staged as a .deb in /var/cache/apt/archives for in-guest dpkg -i).
EXTRACT_PKGS=()
for pkg in "${APT_PKGS[@]}"; do
    if [ "${pkg}" != "hello" ]; then
        EXTRACT_PKGS+=("${pkg}")
    fi
done
debian_extract_debs "${DEBS_DIR}" "${STAGE_DIR}" "${EXTRACT_PKGS[@]}"

mkdir -p "${STAGE_DIR}/etc/apt/apt.conf.d" \
         "${STAGE_DIR}/etc/apt/sources.list.d" \
         "${STAGE_DIR}/var/lib/dpkg/updates" \
         "${STAGE_DIR}/var/lib/dpkg/info" \
         "${STAGE_DIR}/var/lib/dpkg/triggers" \
         "${STAGE_DIR}/var/lib/apt/lists/partial" \
         "${STAGE_DIR}/var/cache/apt/archives/partial" \
         "${STAGE_DIR}/tmp" \
         "${STAGE_DIR}/dev" \
         "${STAGE_DIR}/proc" \
         "${STAGE_DIR}/sys" \
         "${STAGE_DIR}/run"

cp "${DEBS_DIR}/hello_${DEBIAN_ARCH}.deb" \
   "${STAGE_DIR}/var/cache/apt/archives/hello_${DEBIAN_ARCH}.deb"

cat > "${STAGE_DIR}/etc/apt/sources.list" <<'EOF'
deb [trusted=yes] http://deb.debian.org/debian bookworm main
EOF

cat > "${STAGE_DIR}/etc/apt/apt.conf.d/99milo" <<'EOF'
APT::Architecture "arm64";
APT::Architectures { "arm64"; };
APT::Sandbox::User "root";
Acquire::AllowInsecureRepositories "true";
Acquire::AllowDowngradeToInsecureRepositories "true";
Acquire::Check-Valid-Until "false";
Acquire::Check-Date "false";
Acquire::Languages "none";
Acquire::GzipIndexes "true";
EOF

printf "127.0.0.1 localhost\n::1 localhost\n" > "${STAGE_DIR}/etc/hosts"
printf "nameserver 10.0.2.3\n" > "${STAGE_DIR}/etc/resolv.conf"
printf "root:x:0:0:root:/root:/bin/bash\n_apt:x:100:65534::/nonexistent:/usr/sbin/nologin\n" > "${STAGE_DIR}/etc/passwd"
printf "root:x:0:\nnogroup:x:65534:\n" > "${STAGE_DIR}/etc/group"
: > "${STAGE_DIR}/var/lib/dpkg/status"
: > "${STAGE_DIR}/var/lib/dpkg/available"

# Ensure /bin/sh exists for dpkg maintainer scripts
if [ ! -e "${STAGE_DIR}/bin/sh" ] && [ -e "${STAGE_DIR}/bin/dash" ]; then
    ln -sf dash "${STAGE_DIR}/bin/sh"
fi

rm -f "${OUT_IMG}.tmp"
mkdir -p "$(dirname "${OUT_IMG}")"
mkfs.ext4 -F -q -d "${STAGE_DIR}" "${OUT_IMG}.tmp" "${SIZE_MB}M"
mv -f "${OUT_IMG}.tmp" "${OUT_IMG}"
echo "[DEBIAN-APT] Built ${OUT_IMG} (${SIZE_MB} MiB ext4 with Debian arm64 dpkg/apt)"
