#!/usr/bin/env bash
# Optional combined GPT image: p1 = boot, p2 = rootfs.
# This is a convenience artifact. Flash each partition separately; never flash
# the whole disk image over a running device.
#
# Environment:
#   OUT_DIR        images and output            (default /work/out)
#   BOOT_SECTORS   p1 size in 512B sectors       (default 131072 = 64MiB)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/common.sh
source "$SCRIPT_DIR/lib/common.sh"

OUT_DIR="${OUT_DIR:-/work/out}"
BOOT_SECTORS="${BOOT_SECTORS:-131072}"

require_bin sgdisk dd stat
[[ -s "$OUT_DIR/boot.img" ]] || die "missing $OUT_DIR/boot.img"
[[ -s "$OUT_DIR/rootfs.img" ]] || die "missing $OUT_DIR/rootfs.img"

BOOT_IMG="$OUT_DIR/boot.img"
ROOTFS_IMG="$OUT_DIR/rootfs.img"
COMBINED="$OUT_DIR/base.img"

boot_size="$(stat -c%s "$BOOT_IMG")"
rootfs_size="$(stat -c%s "$ROOTFS_IMG")"
(( boot_size <= BOOT_SECTORS * 512 )) || die "boot.img does not fit in ${BOOT_SECTORS} sectors"

# First usable sector 2048, p1 = BOOT_SECTORS, p2 = remainder.
p2_start=$((2048 + BOOT_SECTORS))
# total is in 512B sectors; truncate needs bytes.
total=$((p2_start + rootfs_size / 512 + 4096))

rm -f "$COMBINED"
truncate -s "$((total * 512))" "$COMBINED"
sgdisk -Z "$COMBINED" >/dev/null
sgdisk -U "$COMBINED" >/dev/null
sgdisk -n "1:2048:+$BOOT_SECTORS" -c 1:pipa-boot -t 1:8300 "$COMBINED" >/dev/null
sgdisk -n "2:$p2_start:0" -c 2:arch_rootfs -t 2:8300 "$COMBINED" >/dev/null

dd if="$BOOT_IMG" of="$COMBINED" bs=512 seek=2048 conv=notrunc,sparse status=none
dd if="$ROOTFS_IMG" of="$COMBINED" bs=512 seek="$p2_start" conv=notrunc,sparse status=none

log "Combined image ready: $COMBINED (p1 boot, p2 arch_rootfs)"
log "Flash partitions individually; do not flash the whole disk."
