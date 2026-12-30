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
# Test overrides: PIPA_BOOT_ROOT, PIPA_TETO_CFG, PIPA_TETO_TEMPLATE,
#                 PIPA_AUTOFLASH_FILE

set -uo pipefail

BOOT_ROOT="${PIPA_BOOT_ROOT:-/boot}"
TETO_CFG="${PIPA_TETO_CFG:-$BOOT_ROOT/teto/teto.cfg}"
TETO_TEMPLATE="${PIPA_TETO_TEMPLATE:-/usr/share/teto-boot/teto.cfg}"
AUTOFLASH_FILE="${PIPA_AUTOFLASH_FILE:-$BOOT_ROOT/.autoflash}"
CMDLINE_FILE="${PIPA_CMDLINE_FILE:-/proc/cmdline}"
DTB_REL="dtbs/qcom/sm8250-xiaomi-pipa.dtb"
TETO_PART="LABEL=arch_rootfs"
TETO_PART_OVERRIDE=""
MANAGED_PREFIX="# pipa-kernel-hooks:"

SUDO=()
(( EUID == 0 )) || SUDO=(sudo)

ALL_KERNELS=()
OLD_MANAGED_IDS=()
declare -A OLD_TITLE=()
declare -A OLD_DESC=()
declare -A OLD_MANAGED_MAP=()
declare -A CUSTOM_ENTRY_IDS=()
declare -A MANAGED_KERNEL_SEEN=()
SELECTED_KERNEL=""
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

entry_id_for() {
    local kernel="$1"
    case "$kernel" in
        linux-pipa)   printf 'arch' ;;
        linux-pipa-*) printf 'arch-%s' "${kernel#linux-pipa-}" ;;
        linux-*)      printf 'arch-%s' "${kernel#linux-}" ;;
        *)            printf 'arch-%s' "${kernel//[^a-zA-Z0-9_-]/}" ;;
    esac
}

title_for() {
    local kernel="$1"
    case "$kernel" in
        linux-pipa)   printf 'Arch Linux' ;;
        linux-pipa-*) printf 'Arch Linux (%s)' "${kernel#linux-pipa-}" ;;
        linux-*)      printf 'Arch Linux (%s)' "${kernel#linux-}" ;;
        *)            printf 'Arch Linux (%s)' "$kernel" ;;
    esac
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

choose_kernel() {
    local primary="$1" choice default_idx reply
    if (( ${#ALL_KERNELS[@]} == 1 )); then
        SELECTED_KERNEL="${ALL_KERNELS[0]}"
        SET_PRIMARY=0
        return 0
    fi
    SELECTED_KERNEL="$primary"
    SET_PRIMARY=0
    if ! can_prompt; then
        log "Multiple kernels found; using primary '$primary' (non-interactive)."
        return 0
    fi
    log "Multiple kernels installed:"
    for choice in "${!ALL_KERNELS[@]}"; do
        log "  $((choice + 1))) ${ALL_KERNELS[$choice]}"
    done
    default_idx="$(index_of "$primary" "${ALL_KERNELS[@]}" || printf '1')"
    reply="$(read_answer "Kernel to flash [$default_idx] (${primary}): " "$default_idx")"
    if [[ "$reply" =~ ^[0-9]+$ ]] && (( reply >= 1 && reply <= ${#ALL_KERNELS[@]} )); then
        SELECTED_KERNEL="${ALL_KERNELS[$((reply - 1))]}"
    elif in_array "$reply" "${ALL_KERNELS[@]}"; then
        SELECTED_KERNEL="$reply"
    fi
    reply="$(read_answer "Set $SELECTED_KERNEL as primary? [Y/n]: " "Y")"
    [[ "$reply" =~ ^[Yy]$ ]] && SET_PRIMARY=1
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
    printf '%s\n' "${lines[@]}" > "$tmp"
    chmod --reference="$AUTOFLASH_FILE" "$tmp" 2>/dev/null || chmod 0644 "$tmp"
    mv -f "$tmp" "$AUTOFLASH_FILE"
    log "Migrated $AUTOFLASH_FILE to key=value format"
}

# Return the managed kernel id for an entry block, if any.
# Input: preceding marker line, entry id, and the lines of the entry block.
block_managed_kernel() {
    local prev="$1" entry_id="$2" spec="" candidate
    shift 2
    if [[ "$prev" == "$MANAGED_PREFIX"* ]]; then
        printf '%s\n' "${prev#"$MANAGED_PREFIX"}"
        return 0
    fi
    for candidate in "${ALL_KERNELS[@]}"; do
        [[ "$entry_id" == "$(entry_id_for "$candidate")" ]] || continue
        spec="$(printf '%s\n' "$@" | sed -n 's/^[[:space:]]*kernel[[:space:]]\+//p' | head -n1)"
        if [[ "$spec" == *":/boot/$candidate/"* || "$spec" == *":/boot/Image"* ]]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

kernel_base() {
    local kernel="$1"
    if (( FLAT_LAYOUT )); then
        printf '/boot'
    else
        printf '/boot/%s' "$kernel"
    fi
}

render_kernel_entry() {
    local kernel="$1" base
    base="$(kernel_base "$kernel")"
    printf '%s\n' "$MANAGED_PREFIX$kernel"
    printf 'entry %s\n' "$(entry_id_for "$kernel")"
    printf '  title %s\n' "${OLD_TITLE[$kernel]:-$(title_for "$kernel")}"
    [[ -z "${OLD_DESC[$kernel]:-}" ]] || printf '  description %s\n' "${OLD_DESC[$kernel]}"
    printf '  kernel %s:%s/Image\n' "$TETO_PART" "$base"
    printf '  initrd %s:%s/initramfs.img\n' "$TETO_PART" "$base"
    printf '  dtb    %s:%s/%s\n' "$TETO_PART" "$base" "$DTB_REL"
    printf '  cmdline %s:%s/cmdline.txt\n' "$TETO_PART" "$base"
}

create_default_teto_cfg() {
    local primary="$1" tmp
    mkdir -p "$(dirname "$TETO_CFG")"
    tmp="$(mktemp "${TETO_CFG}.XXXXXX")" || die "cannot create temp file for $TETO_CFG"
    {
        printf 'default %s\n' "$(entry_id_for "$primary")"
        printf 'timeout 3\n\n'
        printf 'entry android\n  title Android\n\n'
        render_kernel_entry "$primary"
    } > "$tmp"
    chmod 0644 "$tmp"
    mv -f "$tmp" "$TETO_CFG"
    log "Created $TETO_CFG"
}

sanity_check_teto_cfg() {
    local lines=("$@") kernel kid line current key spec path want count
    for kernel in "${ALL_KERNELS[@]}"; do
        kid="$(entry_id_for "$kernel")"
        count=0
        for line in "${lines[@]}"; do
            [[ "$line" =~ ^[[:space:]]*entry[[:space:]]+([^[:space:]]+)$ ]] || continue
            [[ "${BASH_REMATCH[1]}" == "$kid" ]] && count=$((count + 1))
        done
        (( count == 1 )) || die "teto.cfg sanity check: expected 1 entry '$kid' for '$kernel', found $count"
        [[ -n "${CUSTOM_ENTRY_IDS[$kid]:-}" ]] && continue
        current=""
        for line in "${lines[@]}"; do
            if [[ "$line" =~ ^[[:space:]]*entry[[:space:]]+([^[:space:]]+)$ ]]; then
                current="${BASH_REMATCH[1]}"
                continue
            fi
            [[ "$current" == "$kid" ]] || continue
            [[ "$line" =~ ^[[:space:]]*(kernel|initrd|dtb|cmdline)[[:space:]]+([^[:space:]]+)$ ]] || continue
            key="${BASH_REMATCH[1]}"
            spec="${BASH_REMATCH[2]}"
            path="${spec#*:}"
            case "$key" in
                kernel)  want="$(kernel_base "$kernel")/Image" ;;
                initrd)  want="$(kernel_base "$kernel")/initramfs.img" ;;
                dtb)     want="$(kernel_base "$kernel")/$DTB_REL" ;;
                cmdline) want="$(kernel_base "$kernel")/cmdline.txt" ;;
            esac
            [[ "$path" == "$want" ]] || die "teto.cfg sanity check: '$kid' $key path '$path' != '$want'"
            [[ -s "$BOOT_ROOT/${path#/boot/}" ]] || die "teto.cfg sanity check: missing file for '$kid' $key: $path"
        done
    done
}

sync_teto_cfg() {
    local primary="$1" lines=() head=() kept=() out=()
    local i j n first_entry=-1 start end marker entry_id kernel line default_val="" new_default
    CUSTOM_ENTRY_IDS=()
    MANAGED_KERNEL_SEEN=()

    if [[ ! -f "$TETO_CFG" ]]; then
        if [[ -f "$TETO_TEMPLATE" ]]; then
            mkdir -p "$(dirname "$TETO_CFG")"
            cp "$TETO_TEMPLATE" "$TETO_CFG"
            log "Created $TETO_CFG from $TETO_TEMPLATE"
        elif (( TETO_ACTIVE )); then
            create_default_teto_cfg "$primary"
        else
            return 0
        fi
    fi

    while IFS= read -r line || [[ -n "$line" ]]; do
        lines+=("${line%$'\r'}")
    done < "$TETO_CFG"
    n=${#lines[@]}

    for (( i = 0; i < n; i++ )); do
        [[ "${lines[$i]}" =~ ^[[:space:]]*entry[[:space:]]+ ]] && { first_entry=$i; break; }
    done
    (( first_entry >= 0 )) || first_entry=$n

    for (( i = 0; i < first_entry; i++ )); do
        line="${lines[$i]}"
        if [[ "$line" =~ ^[[:space:]]*default[[:space:]]+ ]]; then
            default_val="${line##*[[:space:]]}"
            continue
        fi
        head+=("$line")
    done

    i=$first_entry
    while (( i < n )); do
        [[ "${lines[$i]}" =~ ^[[:space:]]*entry[[:space:]]+ ]] || { i=$((i + 1)); continue; }
        start=$i
        end=$n
        for (( j = start + 1; j < n; j++ )); do
            [[ "${lines[$j]}" =~ ^[[:space:]]*entry[[:space:]]+ ]] && { end=$((j - 1)); break; }
        done
        marker=""
        for (( j = start - 1; j >= 0; j-- )); do
            [[ -n "${lines[$j]//[[:space:]]/}" ]] || continue
            [[ "${lines[$j]}" == "$MANAGED_PREFIX"* ]] && marker="${lines[$j]}"
            break
        done
        entry_id="${lines[$start]##*[[:space:]]}"
        local block=("${lines[@]:start:end - start + 1}")
        if kernel="$(block_managed_kernel "$marker" "$entry_id" "${block[@]}")"; then
            if [[ -z "${MANAGED_KERNEL_SEEN[$kernel]:-}" ]]; then
                MANAGED_KERNEL_SEEN["$kernel"]=1
                OLD_MANAGED_IDS+=("$entry_id")
                OLD_MANAGED_MAP["$entry_id"]="$kernel"
                local bline
                for bline in "${block[@]}"; do
                    [[ "$bline" =~ ^[[:space:]]*title[[:space:]]+(.+)$ ]] && \
                        OLD_TITLE["$kernel"]="${BASH_REMATCH[1]}"
                    [[ "$bline" =~ ^[[:space:]]*description[[:space:]]+(.+)$ ]] && \
                        OLD_DESC["$kernel"]="${BASH_REMATCH[1]}"
                    if [[ -z "$TETO_PART_OVERRIDE" && "$bline" =~ ^[[:space:]]*kernel[[:space:]]+([^:]+): ]]; then
                        TETO_PART_OVERRIDE="${BASH_REMATCH[1]}"
                    fi
                done
            fi
        else
            CUSTOM_ENTRY_IDS["$entry_id"]=1
            while (( ${#block[@]} )); do
                local last="${block[${#block[@]} - 1]}"
                [[ -z "${last//[[:space:]]/}" || "$last" == "$MANAGED_PREFIX"* ]] || break
                unset "block[$(( ${#block[@]} - 1 ))]"
                block=("${block[@]}")
            done
            (( ${#block[@]} )) && kept+=("" "${block[@]}")
        fi
        i=$((end + 1))
    done

    new_default="$(entry_id_for "$primary")"
    local default_kernel=""
    if [[ -z "$default_val" ]]; then
        :
    elif (( SET_PRIMARY )); then
        new_default="$(entry_id_for "$primary")"
    elif [[ -n "${OLD_MANAGED_MAP[$default_val]:-}" ]]; then
        default_kernel="${OLD_MANAGED_MAP[$default_val]}"
        if in_array "$default_kernel" "${ALL_KERNELS[@]}"; then
            new_default="$default_val"
        else
            new_default="$(entry_id_for "$primary")"
        fi
    else
        new_default="$default_val"
    fi

    while (( ${#head[@]} )); do
        local head_last="${head[${#head[@]} - 1]}"
        [[ -z "${head_last//[[:space:]]/}" || "$head_last" == "$MANAGED_PREFIX"* ]] || break
        unset "head[$(( ${#head[@]} - 1 ))]"
        head=("${head[@]}")
    done
    [[ -z "$TETO_PART_OVERRIDE" ]] || TETO_PART="$TETO_PART_OVERRIDE"

    # teto supports at most 8 entries (BOOT_CFG_MAX in boot_cfg.h).
    local kept_entries=0
    for line in "${kept[@]}"; do
        [[ "$line" =~ ^[[:space:]]*entry[[:space:]]+ ]] && kept_entries=$((kept_entries + 1))
    done
    if (( kept_entries + ${#ALL_KERNELS[@]} > 8 )); then
        die "$((kept_entries + ${#ALL_KERNELS[@]})) entries exceed teto limit of 8; refusing to rewrite $TETO_CFG"
    fi

    (( ${#head[@]} )) || head=("")
    out+=("default $new_default")
    for line in "${head[@]}"; do
        [[ "$line" =~ ^[[:space:]]*default[[:space:]]+ ]] && continue
        out+=("$line")
    done
    for kernel in "${ALL_KERNELS[@]}"; do
        local kid
        kid="$(entry_id_for "$kernel")"
        if [[ -n "${CUSTOM_ENTRY_IDS[$kid]:-}" ]]; then
            printf 'Warning: keeping custom entry %s for %s\n' "$kid" "$kernel" >&2
            continue
        fi
        out+=("")
        while IFS= read -r line; do
            out+=("$line")
        done < <(render_kernel_entry "$kernel")
    done
    for line in "${kept[@]}"; do
        out+=("$line")
    done

    sanity_check_teto_cfg "${out[@]}"

    local rendered=""
    for line in "${out[@]}"; do
        rendered+="$line"$'\n'
    done
    while [[ "$rendered" == *$'\n\n' ]]; do
        rendered="${rendered%$'\n'}"
    done

    local tmp
    tmp="$(mktemp "${TETO_CFG}.XXXXXX")" || die "cannot create temp file for $TETO_CFG"
    printf '%s' "$rendered" > "$tmp"
    if cmp -s "$tmp" "$TETO_CFG"; then
        rm -f "$tmp"
        return 0
    fi
    chmod --reference="$TETO_CFG" "$tmp" 2>/dev/null || chmod 0644 "$tmp"
    mv -f "$tmp" "$TETO_CFG"
    log "Updated $TETO_CFG for ${#ALL_KERNELS[@]} kernel(s), default $new_default"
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

    # Never silently overwrite the teto bootloader on boot_b from a non-teto boot.
    if [[ "$slot" == "b" && "$TETO_ACTIVE" -eq 0 ]] && \
       [[ -f "$TETO_CFG" || -f /usr/lib/teto-boot/teto_bootloader.img || -f /usr/bin/teto-flash-bootloader ]]; then
        if ! can_prompt; then
            die "teto is installed on boot_b; refusing to auto-flash boot_b without bootloader=teto"
        fi
        reply="$(read_answer "WARNING: teto is installed on boot_b. Overwrite boot_b with boot.img? [y/N]: " "N")"
        [[ "$reply" =~ ^[Yy]$ ]] || die "aborted to protect teto on boot_b"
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
    local legacy
    mapfile -t ALL_KERNELS < <(discover_kernels)
    if (( ${#ALL_KERNELS[@]} == 0 )); then
        legacy="$(legacy_kernel_id)" || die "no kernel found under $BOOT_ROOT"
        ALL_KERNELS=("$legacy")
        log "Warning: using legacy flat /boot layout for '$legacy'"
    fi

    parse_autoflash
    grep -qw "bootloader=teto" "$CMDLINE_FILE" 2>/dev/null && TETO_ACTIVE=1
    migrate_legacy_cmdline

    choose_kernel "$(primary_kernel)"
    select_file_root
    if (( SET_PRIMARY )); then
        write_autoflash_primary "$SELECTED_KERNEL"
        AUTOFLASH_KERNEL="$SELECTED_KERNEL"
    fi
    migrate_autoflash "$(primary_kernel)"

    if [[ -f "$TETO_CFG" || "$TETO_ACTIVE" -eq 1 ]]; then
        sync_teto_cfg "$(primary_kernel)"
    fi

    if (( TETO_ACTIVE )); then
        sync
        log "teto: boot config synced for '$SELECTED_KERNEL'; boot_a/boot_b left untouched"
        return 0
    fi

    build_boot_img
    flash_boot_img
}

main "$@"
