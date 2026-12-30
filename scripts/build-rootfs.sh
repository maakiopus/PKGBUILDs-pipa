#!/usr/bin/env bash
# Build a raw ext4 root filesystem image for Xiaomi Pad 6 (pipa).
# Runs as root in a native aarch64 Arch Linux ARM container. No mounts, no
# loop devices, no chroot and no device flashing.
#
# Environment:
#   ROOTFS_DIR    staging tree                  (default /work/rootfs)
#   ALARM_TARBALL cached ALARM tarball          (default /work/alarm.tar.gz)
#   REPO_DIR      staged pipa-alarm repo        (default /work/repo)
#   OUT_DIR       image output                  (default /work/out)
#   REPO_NAME     pacman db name                 (default pipa-alarm)
#   ROOTFS_SIZE   sparse image size              (default 4G)
#   KVER          kernel version override        (auto-detected otherwise)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/common.sh
source "$SCRIPT_DIR/lib/common.sh"

ROOTFS_DIR="${ROOTFS_DIR:-/work/rootfs}"
ALARM_TARBALL="${ALARM_TARBALL:-/work/alarm.tar.gz}"
REPO_DIR="${REPO_DIR:-/work/repo}"
OUT_DIR="${OUT_DIR:-/work/out}"
REPO_NAME="${REPO_NAME:-pipa-alarm}"
ROOTFS_SIZE="${ROOTFS_SIZE:-4G}"
WORK_DIR="${WORK_DIR:-/work/image-work}"
LIST_FILE="${LIST_FILE:-$SCRIPT_DIR/base-image-packages.txt}"

require_bin mkinitcpio depmod
mkdir -p "$OUT_DIR" "$WORK_DIR"

fetch_alarm_tarball "$ALARM_TARBALL"
init_rootfs "$ROOTFS_DIR" "$ALARM_TARBALL"
configure_rootfs "$ROOTFS_DIR" "$REPO_DIR" "$REPO_NAME"
install_rootfs_packages "$ROOTFS_DIR" "$LIST_FILE"
configure_base_system "$ROOTFS_DIR"
restore_package_hooks "$ROOTFS_DIR" "$REPO_DIR"
prune_rootfs "$ROOTFS_DIR" "$REPO_NAME"
finalize_pacman_config "$ROOTFS_DIR" "$REPO_NAME"

KVER="$(detect_kernel_version "$ROOTFS_DIR")"
log "Kernel version: $KVER"

MERGED_CONF="$WORK_DIR/mkinitcpio.conf"
merged_initcpio_config "$ROOTFS_DIR" "$MERGED_CONF"

[[ -f "$ROOTFS_DIR/usr/lib/initcpio/install/pipafw" ]] || \
    die "pipafw initcpio hook missing; install pipa-kernel-hooks in the image"

# mkinitcpio -r only sets the module root: hook directories and add_file()
# paths still resolve on the container host. Stage a complete hook tree from
# the rootfs and point -D at it, then mirror firmware to the host so add_file
# copies real files instead of following symlinks into the staged tree.
HOOKS_ROOT="$WORK_DIR/hooks-root"
rm -rf "$HOOKS_ROOT"
mkdir -p "$HOOKS_ROOT"
cp -a "$ROOTFS_DIR/usr/lib/initcpio/." "$HOOKS_ROOT/"
[[ ! -d "$ROOTFS_DIR/etc/initcpio" ]] || cp -a "$ROOTFS_DIR/etc/initcpio/." "$HOOKS_ROOT/"
require_bin lsinitcpio
mkdir -p /usr/lib/firmware
cp -a "$ROOTFS_DIR/usr/lib/firmware/." /usr/lib/firmware/

KERNEL_ID="${KERNEL_ID:-linux-pipa}"
BOOT_DIR="$ROOTFS_DIR/boot/$KERNEL_ID"

depmod -b "$ROOTFS_DIR" "$KVER"
mkinitcpio -r "$ROOTFS_DIR" -k "$KVER" -c "$MERGED_CONF" -D "$HOOKS_ROOT" \
    -g "$BOOT_DIR/initramfs.img"
lsinitcpio -l "$BOOT_DIR/initramfs.img" | \
    grep -Fq 'usr/lib/firmware/qcom/sm8250/xiaomi/pipa/a650_zap.mbn' || \
    die "pipa firmware missing from generated initramfs"

[[ -s "$BOOT_DIR/Image.gz" ]] || die "$KERNEL_ID/Image.gz missing"
[[ -s "$BOOT_DIR/initramfs.img" ]] || die "$KERNEL_ID/initramfs.img missing"
[[ -s "$BOOT_DIR/dtbs/qcom/sm8250-xiaomi-pipa.dtb" ]] || die "pipa DTB missing"
[[ -s "$BOOT_DIR/cmdline.txt" ]] || die "$KERNEL_ID/cmdline.txt missing"

make_rootfs_image "$ROOTFS_DIR" "$OUT_DIR/rootfs.img" "$ROOTFS_SIZE"
log "Rootfs image ready: $OUT_DIR/rootfs.img"
