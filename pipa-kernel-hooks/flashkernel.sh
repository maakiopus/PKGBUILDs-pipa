#!/bin/bash
# Build/flash the Android boot image for pipa and keep the optional teto
# bootloader config in sync with the kernels installed under /boot.
#
# Kernel layout: /boot/<kernel-name>/{Image,Image.gz,initramfs.img,cmdline.txt,
#                dtbs/qcom/sm8250-xiaomi-pipa.dtb}
# Boot config:   /boot/.autoflash (optional)
#   empty or slot=a|b  -> auto-flash the active (or selected) slot
#   kernel=<name>      -> primary kernel (default teto entry)
#   slot=a|b           -> auto-flash that slot
#   Legacy "a"/"b" and bare kernel names are still accepted.
#
# Teto config is owned by the separate teto-config-update script.
# Test overrides: PIPA_BOOT_ROOT, PIPA_TETO_CFG, PIPA_TETO_TEMPLATE,
#                 PIPA_AUTOFLASH_FILE, PIPA_TETO_CONFIG_UPDATE

set -uo pipefail

BOOT_ROOT="${PIPA_BOOT_ROOT:-/boot}"
TETO_CFG="${PIPA_TETO_CFG:-$BOOT_ROOT/teto/teto.cfg}"
TETO_TEMPLATE="${PIPA_TETO_TEMPLATE:-/usr/share/teto-boot/teto.cfg}"
AUTOFLASH_FILE="${PIPA_AUTOFLASH_FILE:-$BOOT_ROOT/.autoflash}"
CMDLINE_FILE="${PIPA_CMDLINE_FILE:-/proc/cmdline}"
DTB_REL="dtbs/qcom/sm8250-xiaomi-pipa.dtb"

SUDO=()
(( EUID == 0 )) || SUDO=(sudo)

ALL_KERNELS=()
SELECTED_KERNEL=""
CLI_KERNEL=""
CLI_KERNEL_SEEN=0
FILE_ROOT=""
FLAT_LAYOUT=0
SET_PRIMARY=0
AUTOFLASH_KERNEL=""
AUTOFLASH_SLOT=""
AUTOFLASH_ENABLED=0
AUTOFLASH_LEGACY=0
TETO_ACTIVE=0
CLEANUP_FILES=()

log() { printf '%s\n' "$*"; }
die() { printf 'Error: %s\n' "$*" >&2; exit 1; }

cleanup() {
    local f
    for f in "${CLEANUP_FILES[@]}"; do
        rm -f "$f"
    done
}
trap cleanup EXIT

usage() {
    cat <<'EOF'
Usage: flashkernel.sh [--kernel KERNEL]

Build the pipa boot image from an installed kernel and flash it when
/boot/.autoflash enables a slot, or update /boot/teto/teto.cfg when teto is
installed.

  -k, --kernel KERNEL  Use KERNEL (or its teto entry id) without prompting.
                       This also sets it as the primary/default kernel.
  -h, --help           Show this help.
EOF
}

while (( $# )); do
    case "$1" in
        -k|--kernel)
            shift
            (( $# )) || die "--kernel requires a kernel name"
            (( CLI_KERNEL_SEEN == 0 )) || die "--kernel specified more than once"
            [[ -n "$1" ]] || die "--kernel requires a non-empty kernel name"
            CLI_KERNEL="$1"
            CLI_KERNEL_SEEN=1
            shift
            ;;
        --kernel=*)
            (( CLI_KERNEL_SEEN == 0 )) || die "--kernel specified more than once"
            CLI_KERNEL="${1#*=}"
            [[ -n "$CLI_KERNEL" ]] || die "--kernel requires a non-empty kernel name"
            CLI_KERNEL_SEEN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown argument '$1' (try --help)"
            ;;
    esac
done

can_prompt() {
    [[ -t 0 ]] && return 0
    { exec 3<>/dev/tty; } 2>/dev/null || return 1
    exec 3<&-
    return 0
}

read_answer() {
    local prompt="$1" default="$2" answer=""
    if [[ -t 0 ]]; then
        read -rp "$prompt" answer || answer=""
    elif exec 3<>/dev/tty 2>/dev/null; then
        read -rp "$prompt" answer <&3 || answer=""
        exec 3<&-
    else
        answer="$default"
    fi
    [[ -n "$answer" ]] || answer="$default"
    printf '%s\n' "$answer"
}

in_array() {
    local needle="$1" item
    shift
    for item in "$@"; do
        [[ "$item" == "$needle" ]] && return 0
    done
    return 1
}

index_of() {
    local needle="$1" i
    shift
    for (( i = 1; i <= $#; i++ )); do
        [[ "${!i}" == "$needle" ]] && { printf '%s\n' "$i"; return 0; }
    done
    return 1
}

kernel_valid() {
    local dir="$BOOT_ROOT/$1"
    [[ -s "$dir/Image.gz" ]] || return 1
    [[ -s "$dir/$DTB_REL" ]] || return 1
    return 0
}

legacy_kernel_id() {
    [[ -s "$BOOT_ROOT/Image.gz" ]] || return 1
    [[ -s "$BOOT_ROOT/$DTB_REL" ]] || return 1
    printf 'linux-pipa\n'
}

discover_kernels() {
    local dir name out=()
    [[ -d "$BOOT_ROOT" ]] || return 0
    for dir in "$BOOT_ROOT"/*/; do
        [[ -d "$dir" ]] || continue
        name="$(basename "$dir")"
        [[ "$name" == "teto" ]] && continue
        kernel_valid "$name" || continue
        out+=("$name")
    done
    (( ${#out[@]} )) || return 0
    printf '%s\n' "${out[@]}" | sort
}

kernel_release() {
    local kernel="$1"
    if [[ -r "$BOOT_ROOT/$kernel/.kernel-release" ]]; then
        tr -d '\r\n' < "$BOOT_ROOT/$kernel/.kernel-release"
    else
        printf 'unknown\n'
    fi
}

parse_autoflash() {
    [[ -f "$AUTOFLASH_FILE" ]] || return 0
    AUTOFLASH_ENABLED=1
    local line seen_content=0
    while IFS= read -r line || [[ -n "$line" ]]; do
        line="${line%$'\r'}"
        [[ -n "${line//[[:space:]]/}" ]] || continue
        [[ "${line:0:1}" == "#" ]] && continue
        seen_content=1
        case "$line" in
            kernel=*)
                AUTOFLASH_KERNEL="${line#kernel=}"
                AUTOFLASH_KERNEL="${AUTOFLASH_KERNEL//[[:space:]]/}"
                ;;
            slot=*)
                AUTOFLASH_SLOT="${line#slot=}"
                AUTOFLASH_SLOT="${AUTOFLASH_SLOT//[[:space:]]/}"
                AUTOFLASH_SLOT="${AUTOFLASH_SLOT#_}"
                ;;
            a|b|_a|_b)
                AUTOFLASH_SLOT="${line#_}"
                AUTOFLASH_LEGACY=1
                ;;
            *)
                AUTOFLASH_KERNEL="${line//[[:space:]]/}"
                AUTOFLASH_LEGACY=1
                ;;
        esac
    done < "$AUTOFLASH_FILE"
    # kernel=... alone records the primary kernel; it does not enable flashing.
    [[ "$seen_content" -eq 0 || -n "$AUTOFLASH_SLOT" ]] || AUTOFLASH_ENABLED=0
}

running_kernel_id() {
    local kver id
    kver="$(uname -r 2>/dev/null)" || return 1
    for id in "${ALL_KERNELS[@]}"; do
        [[ -r "$BOOT_ROOT/$id/.kernel-release" ]] || continue
        [[ "$(tr -d '\n' < "$BOOT_ROOT/$id/.kernel-release")" == "$kver" ]] || continue
        printf '%s\n' "$id"
        return 0
    done
    return 1
}

primary_kernel() {
    local candidate
    for candidate in "$AUTOFLASH_KERNEL" "$(running_kernel_id 2>/dev/null)" "linux-pipa" "${ALL_KERNELS[0]}"; do
        [[ -n "$candidate" ]] || continue
        if in_array "$candidate" "${ALL_KERNELS[@]}"; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    printf '%s\n' "${ALL_KERNELS[0]}"
}

resolve_kernel() {
    local want="$1" kernel
    for kernel in "${ALL_KERNELS[@]}"; do
        [[ "$kernel" == "$want" ]] && { printf '%s\n' "$kernel"; return 0; }
    done
    case "$want" in
        arch) want="linux-pipa" ;;
        arch-*) want="linux-pipa-${want#arch-}" ;;
    esac
    for kernel in "${ALL_KERNELS[@]}"; do
        [[ "$kernel" == "$want" ]] && { printf '%s\n' "$kernel"; return 0; }
    done
    return 1
}

kernel_markers() {
    local kernel="$1" primary="$2" marker=""
    [[ "$kernel" == "$primary" ]] && marker+=" [current primary]"
    [[ "$kernel" == "$(running_kernel_id 2>/dev/null || true)" ]] && marker+=" [running]"
    printf '%s' "$marker"
}

choose_kernel() {
    local primary="$1" i kernel reply chosen default_idx
    if (( ${#ALL_KERNELS[@]} == 1 )); then
        SELECTED_KERNEL="${ALL_KERNELS[0]}"
        SET_PRIMARY=0
        return 0
    fi
    SELECTED_KERNEL="$primary"
    SET_PRIMARY=0
    if ! can_prompt; then
        log "Multiple kernels are installed:"
        for i in "${!ALL_KERNELS[@]}"; do
            kernel="${ALL_KERNELS[$i]}"
            log "  - $kernel ($(kernel_release "$kernel"))$(kernel_markers "$kernel" "$primary")"
        done
        log "No terminal is available (for example, a pacman hook without a TTY); keeping current primary '$primary'."
        log "To choose another kernel, run one of:"
        log "  sudo flashkernel.sh --kernel <name>"
        log "  sudo teto-config-update --default <name>"
        return 0
    fi
    log "Multiple kernels are installed:"
    for i in "${!ALL_KERNELS[@]}"; do
        kernel="${ALL_KERNELS[$i]}"
        log "  $((i + 1))) $kernel ($(kernel_release "$kernel"))$(kernel_markers "$kernel" "$primary")"
    done
    if (( TETO_ACTIVE )); then
        log "Why: teto-boot needs one kernel as its default boot entry."
        log "teto-boot is active, so boot.img is not flashed; boot_a/boot_b stay untouched."
    else
        log "Why: flashkernel builds boot.img from one kernel and records it as the default."
    fi
    if (( TETO_ACTIVE )) || teto_present; then
        log "Other kernels stay available in the teto boot menu."
    fi
    default_idx="$(index_of "$primary" "${ALL_KERNELS[@]}" || printf '1')"
    while true; do
        reply="$(read_answer "Enter kernel number or name [$default_idx] ($primary), or press Enter to keep it: " "$default_idx")"
        if [[ "$reply" =~ ^[0-9]+$ ]] && (( reply >= 1 && reply <= ${#ALL_KERNELS[@]} )); then
            chosen="${ALL_KERNELS[$((reply - 1))]}"
            break
        fi
        if chosen="$(resolve_kernel "$reply")"; then
            break
        fi
        log "Invalid choice '$reply': enter a number from 1 to ${#ALL_KERNELS[@]} or an installed kernel name."
    done
    SELECTED_KERNEL="$chosen"
    if [[ "$chosen" != "$primary" ]]; then
        SET_PRIMARY=1
    fi
    return 0
}

write_autoflash_primary() {
    local kernel="$1" tmp line slot lines=() has_slot=0
    mkdir -p "$BOOT_ROOT"
    if [[ -f "$AUTOFLASH_FILE" ]]; then
        while IFS= read -r line || [[ -n "$line" ]]; do
            # Replace the old kernel marker and drop bare kernel names so they
            # cannot override the new primary on the next parse.
            [[ "$line" == kernel=* ]] && continue
            case "$line" in
                slot=*|a|b|_a|_b)
                    has_slot=1
                    lines+=("$line")
                    ;;
                ''|'#'*)
                    lines+=("$line")
                    ;;
            esac
        done < "$AUTOFLASH_FILE"
    fi
    tmp="$(mktemp "${AUTOFLASH_FILE}.XXXXXX")" || die "cannot create temp file for $AUTOFLASH_FILE"
    CLEANUP_FILES+=("$tmp")
    printf 'kernel=%s\n' "$kernel" > "$tmp"
    (( ${#lines[@]} )) && printf '%s\n' "${lines[@]}" >> "$tmp"
    # A legacy empty .autoflash enabled auto-flashing on the active slot.
    # Preserve that behaviour instead of silently disabling it.
    if (( AUTOFLASH_ENABLED && ! has_slot )); then
        slot="$(active_slot)" || slot=""
        [[ -z "$slot" ]] || printf 'slot=%s\n' "$slot" >> "$tmp"
    fi
    chmod 0644 "$tmp"
    mv -f "$tmp" "$AUTOFLASH_FILE"
    log "Primary kernel recorded in $AUTOFLASH_FILE: $kernel"
}

migrate_autoflash() {
    (( AUTOFLASH_LEGACY )) || return 0
    [[ -f "$AUTOFLASH_FILE" ]] || return 0
    local kernel="$1" tmp line lines=() has_kernel=0 has_slot=0
    while IFS= read -r line || [[ -n "$line" ]]; do
        case "$line" in
            kernel=*)
                has_kernel=1
                lines+=("$line")
                ;;
            slot=*)
                has_slot=1
                lines+=("$line")
                ;;
            ''|'#'*)
                lines+=("$line")
                ;;
            # Drop legacy bare slot/kernel lines.
        esac
    done < "$AUTOFLASH_FILE"
    (( has_kernel )) || lines+=("kernel=$kernel")
    if (( ! has_slot )) && [[ -n "$AUTOFLASH_SLOT" ]]; then
        lines+=("slot=$AUTOFLASH_SLOT")
    fi
    tmp="$(mktemp "${AUTOFLASH_FILE}.XXXXXX")" || die "cannot create temp file for $AUTOFLASH_FILE"
    CLEANUP_FILES+=("$tmp")
    printf '%s\n' "${lines[@]}" > "$tmp"
    chmod --reference="$AUTOFLASH_FILE" "$tmp" 2>/dev/null || chmod 0644 "$tmp"
    mv -f "$tmp" "$AUTOFLASH_FILE"
    log "Migrated $AUTOFLASH_FILE to key=value format"
}

migrate_legacy_cmdline() {
    local src="$BOOT_ROOT/cmdline.txt" saved="$BOOT_ROOT/cmdline.txt.pacsave"
    local marker="$BOOT_ROOT/.cmdline-migrated" kernel
    [[ -f "$marker" ]] && return 0
    [[ -d "$BOOT_ROOT/linux-pipa" ]] || return 0
    [[ -f "$src" || -f "$saved" ]] || { : > "$marker"; return 0; }
    [[ -f "$saved" ]] && src="$saved"
    for kernel in "${ALL_KERNELS[@]}"; do
        [[ -d "$BOOT_ROOT/$kernel" ]] || continue
        cp -f "$src" "$BOOT_ROOT/$kernel/cmdline.txt"
        log "Migrated $src to /boot/$kernel/cmdline.txt"
    done
    rm -f "$BOOT_ROOT/cmdline.txt" "$BOOT_ROOT/cmdline.txt.pacsave"
    : > "$marker"
}

select_file_root() {
    # Choose one root for the whole run. Never mix files from different
    # kernels or fall back to flat /boot for a missing per-kernel file.
    if [[ -d "$BOOT_ROOT/$SELECTED_KERNEL" ]]; then
        FILE_ROOT="$BOOT_ROOT/$SELECTED_KERNEL"
        FLAT_LAYOUT=0
    else
        FILE_ROOT="$BOOT_ROOT"
        FLAT_LAYOUT=1
    fi
}

require_boot_file() {
    local rel="$1"
    [[ -s "$FILE_ROOT/$rel" ]] || die "missing $rel for '$SELECTED_KERNEL' in $FILE_ROOT"
    printf '%s\n' "$FILE_ROOT/$rel"
}

build_boot_img() {
    local image dtb initrd cmdline_file blob tmp_img cmdline
    image="$(require_boot_file Image.gz)"
    dtb="$(require_boot_file "$DTB_REL")"
    initrd="$(require_boot_file initramfs.img)"
    cmdline_file="$(require_boot_file cmdline.txt)"

    cmdline="$(tr -d '\n' < "$cmdline_file")"
    [[ -n "$cmdline" ]] || die "empty kernel cmdline in $cmdline_file"

    blob="$(mktemp "${BOOT_ROOT}/.zImage.gz.XXXXXX")" || die "cannot create temp kernel blob"
    CLEANUP_FILES+=("$blob")
    tmp_img="$(mktemp "${BOOT_ROOT}/.boot.img.XXXXXX")" || die "cannot create temp boot image"
    CLEANUP_FILES+=("$tmp_img")

    cat "$image" "$dtb" > "$blob"
    mkbootimg_pipa \
        --kernel "$blob" \
        --ramdisk "$initrd" \
        --cmdline "$cmdline" \
        --kernel_offset 0x00008000 \
        --ramdisk_offset 0x01000000 \
        --second_offset 0x00000000 \
        --tags_offset 0x00000100 \
        --header_version 0 \
        --pagesize 4096 \
        --hashtype sha1 \
        -o "$tmp_img" || die "mkbootimg_pipa failed to create boot.img"
    [[ -s "$tmp_img" ]] || die "boot.img was not created or is empty"
    mv -f "$tmp_img" "$BOOT_ROOT/boot.img"
    log "Generated $BOOT_ROOT/boot.img from '$SELECTED_KERNEL'"
}

active_slot() {
    local slot=""
    if [[ -n "$AUTOFLASH_SLOT" ]]; then
        [[ "$AUTOFLASH_SLOT" == "a" || "$AUTOFLASH_SLOT" == "b" ]] || return 1
        printf '%s\n' "$AUTOFLASH_SLOT"
        return 0
    fi
    slot="$("${SUDO[@]}" qbootctl -a 2>/dev/null | grep -oP 'Active slot:\s*\K\S+' || true)"
    slot="${slot#_}"
    [[ "$slot" == "a" || "$slot" == "b" ]] || return 1
    printf '%s\n' "$slot"
}

teto_config_update() {
    local helper="${PIPA_TETO_CONFIG_UPDATE:-}" script_dir
    if [[ -z "$helper" ]]; then
        script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
        if [[ -x "$script_dir/teto-config-update" ]]; then
            helper="$script_dir/teto-config-update"
        elif command -v teto-config-update >/dev/null 2>&1; then
            helper="$(command -v teto-config-update)"
        else
            die "teto-config-update helper not found"
        fi
    fi
    PIPA_BOOT_ROOT="$BOOT_ROOT" \
    PIPA_TETO_CFG="$TETO_CFG" \
    PIPA_TETO_TEMPLATE="$TETO_TEMPLATE" \
    PIPA_AUTOFLASH_FILE="$AUTOFLASH_FILE" \
        "$helper" "$@"
}

teto_present() {
    [[ -f "$TETO_CFG" || -f /usr/lib/teto-boot/teto_bootloader.img || -f /usr/bin/teto-flash-bootloader ]]
}

flash_boot_img() {
    local slot device reply
    if [[ "$AUTOFLASH_ENABLED" -eq 0 ]]; then
        if ! can_prompt; then
            log "Automatic flashing skipped; no slot configured in $AUTOFLASH_FILE."
            log "To flash the boot image to the active slot, run: sudo /usr/bin/flashkernel.sh"
            log "To enable automatic flashing, add 'slot=a' or 'slot=b' to $AUTOFLASH_FILE."
            return 0
        fi
        slot="$(active_slot)" || die "failed to detect active slot"
        reply="$(read_answer "Flash boot.img for '$SELECTED_KERNEL' to active slot '$slot'? [y/N]: " "N")"
        [[ "$reply" =~ ^[Yy]$ ]] || { log "Aborted by user."; return 1; }
        log "Add 'slot=a' or 'slot=b' to $AUTOFLASH_FILE to enable automatic flashing."
    else
        slot="$(active_slot)" || die "failed to detect active slot or invalid slot in $AUTOFLASH_FILE"
    fi

    if [[ "$slot" == "b" ]] && teto_present; then
        log "WARNING: teto-boot is installed on boot_b."
        log "Flashing boot.img to boot_b will erase the teto bootloader and boot menu."
        if ! can_prompt; then
            die "teto-boot is installed on boot_b; refusing to auto-flash boot_b (flashing it would wipe teto)"
        fi
        reply="$(read_answer "Type y to wipe teto-boot and overwrite boot_b with boot.img? [y/N]: " "N")"
        [[ "$reply" =~ ^[Yy]$ ]] || die "aborted to protect teto on boot_b"
    elif [[ "$slot" == "a" ]] && teto_present; then
        log "Note: teto-boot is installed on boot_b; flashing boot_a does not erase it."
    fi

    device="$("${SUDO[@]}" blkid | grep "\"boot_${slot}\"" | awk '{print $1}' | tr -d ':')"
    [[ -n "$device" ]] || die "no partition found for boot_${slot}"

    log "Writing $BOOT_ROOT/boot.img to $device (boot_${slot})"
    "${SUDO[@]}" dd if="$BOOT_ROOT/boot.img" of="$device" bs=1M status=progress conv=fsync \
        || die "failed to flash boot image"
    sync
    log "Flashed '$SELECTED_KERNEL' to $device"
}

main() {
    local legacy primary resolved kernel
    mapfile -t ALL_KERNELS < <(discover_kernels)
    if (( ${#ALL_KERNELS[@]} == 0 )); then
        legacy="$(legacy_kernel_id)" || die "no kernel found under $BOOT_ROOT"
        ALL_KERNELS=("$legacy")
        log "Warning: using legacy flat /boot layout for '$legacy'"
    fi

    parse_autoflash
    grep -qw "bootloader=teto" "$CMDLINE_FILE" 2>/dev/null && TETO_ACTIVE=1
    migrate_legacy_cmdline

    if [[ -n "$CLI_KERNEL" ]]; then
        resolved="$(resolve_kernel "$CLI_KERNEL")" || \
            die "unknown kernel '$CLI_KERNEL' (installed: ${ALL_KERNELS[*]})"
        SELECTED_KERNEL="$resolved"
        SET_PRIMARY=1
        log "Selected kernel '$SELECTED_KERNEL' with --kernel"
    else
        choose_kernel "$(primary_kernel)"
    fi

    select_file_root
    if (( SET_PRIMARY )); then
        write_autoflash_primary "$SELECTED_KERNEL"
        AUTOFLASH_KERNEL="$SELECTED_KERNEL"
    fi
    migrate_autoflash "$(primary_kernel)"

    if [[ -f "$TETO_CFG" || "$TETO_ACTIVE" -eq 1 ]]; then
        if (( SET_PRIMARY )); then
            teto_config_update --primary "$SELECTED_KERNEL" --default "$SELECTED_KERNEL" --no-prompt --no-autoflash || exit 1
        else
            teto_config_update --primary "$SELECTED_KERNEL" --no-prompt --no-autoflash || exit 1
        fi
    fi

    if (( TETO_ACTIVE )); then
        sync
        log "teto-boot is active: not flashing boot.img (flashing boot_b would erase teto); boot_a/boot_b left untouched"
        return 0
    fi

    build_boot_img
    flash_boot_img
}

main "$@"
