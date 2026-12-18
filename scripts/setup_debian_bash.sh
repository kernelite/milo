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

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/lib/debian_stage.sh
source "${SCRIPT_DIR}/lib/debian_stage.sh"

DEBS_DIR="$1"
ROOTFS_DIR="$2"

for pkg in bash libc6 libtinfo6 libgcc-s1; do
    debian_fetch_deb "${DEBS_DIR}" "${pkg}" "DEBIAN-BASH"
done

EXTRACT_DIR="$(mktemp -d)"
trap 'rm -rf "${EXTRACT_DIR}"' EXIT

debian_extract_debs "${DEBS_DIR}" "${EXTRACT_DIR}" bash libc6 libtinfo6 libgcc-s1

mkdir -p "${ROOTFS_DIR}/bin" \
         "${ROOTFS_DIR}/dev" \
         "${ROOTFS_DIR}/etc" \
         "${ROOTFS_DIR}/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/proc" \
         "${ROOTFS_DIR}/run" \
         "${ROOTFS_DIR}/sys" \
         "${ROOTFS_DIR}/tmp" \
         "${ROOTFS_DIR}/usr/bin" \
         "${ROOTFS_DIR}/usr/lib/aarch64-linux-gnu" \
         "${ROOTFS_DIR}/var"

# Install unmodified Debian arm64 bash binary and /bin/sh symlink
install -m 0755 "${EXTRACT_DIR}/bin/bash" "${ROOTFS_DIR}/bin/bash"
ln -sf bash "${ROOTFS_DIR}/bin/sh"

# Install enter-debian helper for mounting Debian ext4 rootfs, starting wl_compositor,
# and entering the chroot or launching Chromium directly
install -m 0755 "${SCRIPT_DIR}/enter-debian" "${ROOTFS_DIR}/bin/enter-debian"

# Install lightweight /usr/bin/ldd wrapper backed by Debian ld-linux-aarch64.so.1
cat > "${ROOTFS_DIR}/usr/bin/ldd" << 'EOF'
#!/bin/bash
set -u
warn=
bind_now=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --version)
            echo "ldd (Milo Debian wrapper) 2.36"
            exit 0
            ;;
        --help)
            echo "Usage: ldd [OPTION]... FILE..."
            exit 0
            ;;
        -d|--data-relocs)
            warn=1
            shift
            ;;
        -r|--function-relocs)
            warn=1
            bind_now=1
            shift
            ;;
        -u|--unused|-v|--verbose)
            shift
            ;;
        --)
            shift
            break
            ;;
        -*)
            echo "ldd: unrecognized option '$1'" >&2
            exit 1
            ;;
        *)
            break
            ;;
    esac
done
if [ "$#" -eq 0 ]; then
    echo "ldd: missing file arguments" >&2
    exit 1
fi
rc=0
for f in "$@"; do
    if [ ! -e "$f" ]; then
        echo "ldd: $f: No such file or directory" >&2
        rc=1
        continue
    fi
    if [ "$#" -gt 1 ]; then
        echo "${f}:"
    fi
    if ! LD_WARN="${warn}" LD_BIND_NOW="${bind_now}" /lib/ld-linux-aarch64.so.1 --list "$f"; then
        rc=1
    fi
done
exit "$rc"
EOF
chmod 0755 "${ROOTFS_DIR}/usr/bin/ldd"

# Install glibc dynamic linker and libc.so.6
install -m 0755 "${EXTRACT_DIR}/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1" \
    "${ROOTFS_DIR}/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1"
ln -sf aarch64-linux-gnu/ld-linux-aarch64.so.1 "${ROOTFS_DIR}/lib/ld-linux-aarch64.so.1"

install -m 0755 "${EXTRACT_DIR}/lib/aarch64-linux-gnu/libc.so.6" \
    "${ROOTFS_DIR}/lib/aarch64-linux-gnu/libc.so.6"

# Install libtinfo.so.6 and libgcc_s.so.1 (needed by glibc pthread_exit/unwind)
debian_copy_lib_pattern "${EXTRACT_DIR}/lib/aarch64-linux-gnu" \
    "${ROOTFS_DIR}/lib/aarch64-linux-gnu" "libtinfo.so.6*"
for lib_dir in "${EXTRACT_DIR}/lib/aarch64-linux-gnu" "${EXTRACT_DIR}/usr/lib/aarch64-linux-gnu"; do
    if [ -d "${lib_dir}" ]; then
        debian_copy_lib_pattern "${lib_dir}" "${ROOTFS_DIR}/lib/aarch64-linux-gnu" "libgcc_s.so.1*"
    fi
done

# Minimal /etc configuration for glibc NSS, mount/libmount, and non-blocking shell startup
cat > "${ROOTFS_DIR}/etc/passwd" << 'EOF'
root:x:0:0:root:/:/bin/bash
EOF

cat > "${ROOTFS_DIR}/etc/group" << 'EOF'
root:x:0:
EOF

ln -sf /proc/mounts "${ROOTFS_DIR}/etc/mtab"

cat > "${ROOTFS_DIR}/etc/shells" << 'EOF'
/bin/sh
/bin/bash
EOF

cat > "${ROOTFS_DIR}/etc/hostname" << 'EOF'
milo
EOF

cat > "${ROOTFS_DIR}/etc/hosts" << 'EOF'
127.0.0.1 localhost milo
EOF

cat > "${ROOTFS_DIR}/etc/nsswitch.conf" << 'EOF'
passwd: files
group: files
shadow: files
hosts: files
networks: files
protocols: files
services: files
EOF

cat > "${ROOTFS_DIR}/etc/profile" << 'EOF'
export PATH="${PATH:-/bin:/usr/bin}"
export TMPDIR="${TMPDIR:-/tmp}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/0}"
EOF

echo "[DEBIAN-BASH] Staged precompiled arm64 bash and runtime libraries in ${ROOTFS_DIR}"

bash "${SCRIPT_DIR}/setup_debian_coreutils.sh" "${DEBS_DIR}" "${ROOTFS_DIR}"
