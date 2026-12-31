#!/usr/bin/env bash
# Generate a standalone Android boot.img for pipa from a staged rootfs tree.
# Mirrors the mkbootimg_pipa invocation in pipa-kernel-hooks/pipa-boot-update,
# but never runs qbootctl/blkid/dd and never touches a device.
#
# Environment:
#   ROOTFS_DIR  staged rootfs tree (default /work/rootfs)
#   OUT_DIR     image output       (default /work/out)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/common.sh
source "$SCRIPT_DIR/lib/common.sh"

ROOTFS_DIR="${ROOTFS_DIR:-/work/rootfs}"
OUT_DIR="${OUT_DIR:-/work/out}"
WORK_DIR="${WORK_DIR:-/work/image-work}"

require_bin mkbootimg_pipa cat tr
mkdir -p "$OUT_DIR" "$WORK_DIR"

KERNEL_ID="${KERNEL_ID:-linux-pipa}"
BOOT="$ROOTFS_DIR/boot/$KERNEL_ID"
IMAGE="$BOOT/Image.gz"
DTB="$BOOT/dtbs/qcom/sm8250-xiaomi-pipa.dtb"
RAMDISK="$BOOT/initramfs.img"
CMDLINE_FILE="$BOOT/cmdline.txt"

for file in "$IMAGE" "$DTB" "$RAMDISK" "$CMDLINE_FILE"; do
    [[ -s "$file" ]] || die "required boot file missing or empty: $file"
done

CMDLINE="$(tr -d '\n' < "$CMDLINE_FILE")"
[[ -n "$CMDLINE" ]] || die "empty kernel cmdline"

KERNEL_BLOB="$WORK_DIR/zImage.gz"
cat "$IMAGE" "$DTB" > "$KERNEL_BLOB"

mkbootimg_pipa \
    --kernel "$KERNEL_BLOB" \
    --ramdisk "$RAMDISK" \
    --cmdline "$CMDLINE" \
    --kernel_offset 0x00008000 \
    --ramdisk_offset 0x01000000 \
    --second_offset 0x00000000 \
    --tags_offset 0x00000100 \
    --header_version 0 \
    --pagesize 4096 \
    --hashtype sha1 \
    -o "$OUT_DIR/boot.img"

[[ -s "$OUT_DIR/boot.img" ]] || die "boot.img was not created"
log "Boot image ready: $OUT_DIR/boot.img"
