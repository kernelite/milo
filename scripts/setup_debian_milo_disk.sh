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
    "dbus-daemon"
    "dbus-system-bus-common"
    "libdbus-1-3"
    "libexpat1"
    "libapparmor1"
    "libaudit1"
    "libcap-ng0"
)

for pkg in "${MILO_BASE_PKGS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-MILO"
done

# Stage unmodified .deb archives for offline dpkg -i/-l/-r verification (#547).
OFFLINE_DEBS=(
    "hello"
    "libgcc-s1"
    "zlib1g"
)
for pkg in "${OFFLINE_DEBS[@]}"; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-MILO"
done

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

debian_extract_debs "${DEBS_DIR}" "${STAGE_DIR}" "${MILO_BASE_PKGS[@]}"

# Ensure core mountpoints, runtime directories, dpkg/apt state, and /bin/sh exist.
mkdir -p "${STAGE_DIR}/dev" \
         "${STAGE_DIR}/dev/shm" \
         "${STAGE_DIR}/proc" \
         "${STAGE_DIR}/sys" \
         "${STAGE_DIR}/tmp" \
         "${STAGE_DIR}/run/user/0" \
         "${STAGE_DIR}/root" \
         "${STAGE_DIR}/etc/apt/apt.conf.d" \
         "${STAGE_DIR}/etc/apt/sources.list.d" \
         "${STAGE_DIR}/var/lib/dpkg/updates" \
         "${STAGE_DIR}/var/lib/dpkg/info" \
         "${STAGE_DIR}/var/lib/dpkg/triggers" \
         "${STAGE_DIR}/var/lib/apt/lists/partial" \
         "${STAGE_DIR}/var/cache/apt/archives/partial"

chmod 1777 "${STAGE_DIR}/tmp" "${STAGE_DIR}/dev/shm"

cat > "${STAGE_DIR}/etc/apt/sources.list" <<EOF
deb [trusted=yes] http://deb.debian.org/debian ${DEBIAN_SUITE} main
EOF

cat > "${STAGE_DIR}/etc/apt/apt.conf.d/99milo" <<EOF
APT::Architecture "${DEBIAN_ARCH}";
APT::Architectures { "${DEBIAN_ARCH}"; };
APT::Sandbox::User "root";
Acquire::AllowInsecureRepositories "true";
Acquire::AllowDowngradeToInsecureRepositories "true";
Acquire::Check-Valid-Until "false";
Acquire::Check-Date "false";
Acquire::Languages "none";
Acquire::GzipIndexes "true";
EOF

printf "milo\n" > "${STAGE_DIR}/etc/hostname"
printf "127.0.0.1 localhost milo\n::1 localhost\n" > "${STAGE_DIR}/etc/hosts"
printf "nameserver 10.0.2.3\n" > "${STAGE_DIR}/etc/resolv.conf"
printf "root:x:0:0:root:/root:/bin/bash\n_apt:x:100:65534::/nonexistent:/usr/sbin/nologin\nmessagebus:x:101:101::/nonexistent:/usr/sbin/nologin\n" > "${STAGE_DIR}/etc/passwd"
printf "root:x:0:\nnogroup:x:65534:\nmessagebus:x:101:\n" > "${STAGE_DIR}/etc/group"
: > "${STAGE_DIR}/var/lib/dpkg/status"
: > "${STAGE_DIR}/var/lib/dpkg/available"

for pkg in "${OFFLINE_DEBS[@]}"; do
    cp "${DEBS_DIR}/${pkg}_${DEBIAN_ARCH}.deb" \
       "${STAGE_DIR}/var/cache/apt/archives/${pkg}_${DEBIAN_ARCH}.deb"
done

if [ ! -e "${STAGE_DIR}/bin/sh" ] && [ -e "${STAGE_DIR}/bin/dash" ]; then
    ln -sf dash "${STAGE_DIR}/bin/sh"
fi

rm -f "${OUT_IMG}.tmp"
mkdir -p "$(dirname "${OUT_IMG}")"
# Disable metadata_csum until ext4 CRC32C support (#551) lands in kernel/fs/ext2.
mkfs.ext4 -F -q -O ^metadata_csum -d "${STAGE_DIR}" "${OUT_IMG}.tmp" "${SIZE_MB}M"
mv -f "${OUT_IMG}.tmp" "${OUT_IMG}"
e2fsck -fn "${OUT_IMG}"
echo "[DEBIAN-MILO] Built ${OUT_IMG} (${SIZE_MB} MiB ext4 from unmodified Debian ${DEBIAN_SUITE}/${DEBIAN_ARCH} .debs)"
