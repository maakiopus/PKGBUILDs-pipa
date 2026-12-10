#!/usr/bin/env bash
# Enter the Arch Linux ARM aarch64 rootfs used for local pipa-alarm builds.
#
# The distro binfmt registration points at /usr/bin/qemu-aarch64 (dynamic),
# which fails after chroot. This script temporarily swaps in a static qemu,
# mounts the usual pseudo filesystems, and restores binfmt on exit.
#
# Usage:
#   enter-chroot.sh                 interactive shell as $CHROOT_USER (alarm)
#   enter-chroot.sh -r              interactive shell as root
#   enter-chroot.sh -- CMD...       run CMD inside the chroot
#
# Env:
#   CHROOT        rootfs path            (default <repo>/../chroot/mp)
#   QEMU_STATIC   static qemu binary     (default ~/.local/bin/qemu-aarch64-static)
#   CHROOT_USER   unprivileged user      (default alarm)
#   CHROOT_BINDS  "src:dst src2:dst2" extra bind mounts into the chroot
#   DISTCC=1      put distcc compiler shims first in PATH (host cross compiler)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CHROOT="${CHROOT:-$ROOT_DIR/chroot/mp}"
QEMU_STATIC="${QEMU_STATIC:-$HOME/.local/bin/qemu-aarch64-static}"
CHROOT_USER="${CHROOT_USER:-alarm}"
CHROOT_BINDS="${CHROOT_BINDS:-}"
DISTCC="${DISTCC:-0}"
DISTCC_HOSTS="${DISTCC_HOSTS:-127.0.0.1}"
AS_ROOT=0

if (( EUID != 0 )); then
    # sudo resets HOME; pass resolved defaults through explicitly.
    exec sudo CHROOT="$CHROOT" QEMU_STATIC="$QEMU_STATIC" \
        CHROOT_USER="$CHROOT_USER" CHROOT_BINDS="$CHROOT_BINDS" \
        DISTCC="$DISTCC" DISTCC_HOSTS="$DISTCC_HOSTS" -- "$0" "$@"
fi

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

[[ -d "$CHROOT" ]] || die "rootfs not found: $CHROOT"
[[ -x "$QEMU_STATIC" ]] || die "static qemu not found: $QEMU_STATIC"

while (( $# )); do
    case "$1" in
        -r|--root) AS_ROOT=1; shift ;;
        --) shift; break ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) break ;;
    esac
done

BINFMT=/proc/sys/fs/binfmt_misc/qemu-aarch64
REGISTER=/proc/sys/fs/binfmt_misc/register
REG_LINE=':qemu-aarch64:M::\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00:\xff\xff\xff\xff\xff\xff\xff\x00\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff:'"${QEMU_STATIC}"':FP'
restore_binfmt=0
original_reg=''
mounted=()

# Install cleanup BEFORE touching binfmt so a failed swap cannot leave the
# host without a qemu-aarch64 registration.
cleanup() {
    local i
    for (( i = ${#mounted[@]} - 1; i >= 0; i-- )); do
        umount -l "${mounted[$i]}" 2>/dev/null || true
    done
    if (( restore_binfmt )); then
        printf -- '-1\n' > "$BINFMT" 2>/dev/null || true
        [[ -n "$original_reg" ]] && printf '%s' "$original_reg" > "$REGISTER" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

if [[ -f "$BINFMT" && -f "$REGISTER" ]]; then
    interpreter="$(awk '/^interpreter /{print $2}' "$BINFMT" || true)"
    if [[ "$interpreter" != "$QEMU_STATIC" ]]; then
        if [[ -f /usr/lib/binfmt.d/qemu-aarch64.conf ]]; then
            original_reg="$(cat /usr/lib/binfmt.d/qemu-aarch64.conf)"
        else
            die "cannot read original binfmt registration"
        fi
        restore_binfmt=1
        printf -- '-1\n' > "$BINFMT" || die "cannot unregister current binfmt entry"
        printf '%s' "$REG_LINE" > "$REGISTER" || die "cannot register static qemu"
        grep -q "$QEMU_STATIC" "$BINFMT" || die "static qemu binfmt registration failed"
    fi
fi

bind_mount() {
    local src="$1" dst="$2"
    [[ -e "$dst" ]] || mkdir -p "$dst"
    mount --bind "$src" "$dst"
    mounted+=("$dst")
}

bind_mount /proc "$CHROOT/proc"
bind_mount /sys "$CHROOT/sys"
bind_mount /dev "$CHROOT/dev"

# A bind of /dev does not propagate the host devpts submount, and bind-
# mounting host /dev/pts would alias the host mount (cleanup would unmount
# it on the host). Mount a fresh devpts instance inside the chroot instead.
mkdir -p "$CHROOT/dev/pts"
mount -t devpts devpts "$CHROOT/dev/pts" -o gid=5,mode=620,ptmxmode=666
mounted+=("$CHROOT/dev/pts")

# Pacman needs resolv.conf. Copy the host's onto the rootfs target path
# (the rootfs resolv.conf is a symlink into /run; binding onto the symlink
# would mount onto the host target). Best effort only.
resolv_dest="$CHROOT/etc/resolv.conf"
if [[ -L "$resolv_dest" ]]; then
    target="$(readlink "$resolv_dest")"
    case "$target" in
        /*) resolv_dest="$CHROOT$target" ;;
        *) resolv_dest="$(dirname "$resolv_dest")/$target" ;;
    esac
fi
if [[ -e "$CHROOT/etc/resolv.conf" && -f /etc/resolv.conf ]]; then
    mkdir -p "$(dirname "$resolv_dest")"
    cp -f /etc/resolv.conf "$resolv_dest" || true
fi

for spec in $CHROOT_BINDS; do
    src="${spec%%:*}"
    dst="${spec#*:}"
    [[ "$src" != "$spec" && "$dst" != "$spec" ]] || die "bad CHROOT_BINDS entry: $spec"
    bind_mount "$src" "$CHROOT$dst"
done

if (( AS_ROOT )); then
    userspec=()
    home=/root
else
    userspec=(--userspec="$CHROOT_USER:$CHROOT_USER")
    home="/home/$CHROOT_USER"
fi

chroot_env=(env HOME="$home" USER="${CHROOT_USER}" LOGNAME="${CHROOT_USER}")
if (( DISTCC )); then
    chroot_env+=(
        PATH="/usr/lib/distcc:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
        DISTCC_HOSTS="$DISTCC_HOSTS"
        DISTCC_BACKOFF_PERIOD=0
    )
fi

if (( $# )); then
    chroot "${userspec[@]}" "$CHROOT" "${chroot_env[@]}" \
        /bin/bash -lc "$*"
    exit $?
fi

if (( AS_ROOT )); then
    chroot "$CHROOT" "${chroot_env[@]}" /bin/bash -l
else
    chroot "${userspec[@]}" "$CHROOT" "${chroot_env[@]}" /bin/bash -l
fi
