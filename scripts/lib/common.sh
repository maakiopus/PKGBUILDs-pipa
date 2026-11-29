#!/usr/bin/env bash
# Shared helpers for the pipa base-image scripts.
# Sourced, not executed. All paths are absolute; no device is ever flashed.

COMMON_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

ALARM_URL='https://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz'
ALARM_GPG_KEY='68B3537F39A313B3E574D06777193F152BDBE6A6'

log() { printf '==> %s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

require_bin() {
    local bin
    for bin in "$@"; do
        command -v "$bin" >/dev/null 2>&1 || die "missing required command: $bin"
    done
}

# Download and verify the Arch Linux ARM aarch64 rootfs tarball.
# curl -k is required: archlinuxarm.org serves a cert with a mismatched CN.
fetch_alarm_tarball() {
    local dest="$1"
    require_bin curl md5sum
    mkdir -p "$(dirname "$dest")"

    if [[ ! -s "$dest" ]]; then
        log "Downloading $ALARM_URL"
        curl -k -fL --retry 3 -o "$dest" "$ALARM_URL"
    fi

    curl -k -fsSL --retry 3 -o "$dest.md5" "$ALARM_URL.md5"
    (cd "$(dirname "$dest")" && sed "s/  .*$/  $(basename "$dest")/" "$dest.md5" | md5sum -c -) \
        || die "ALARM tarball failed its published md5 check"

    # Signature check is mandatory. Verify against the pinned key fingerprint,
    # not just any key in the temporary keyring. Subshell keeps the EXIT trap
    # local and guarantees the keyring is removed on every path.
    require_bin gpg
    (
        set -e
        gpg_home="$(mktemp -d)"
        trap 'rm -rf "$gpg_home"' EXIT
        chmod 700 "$gpg_home"
        gpg --homedir "$gpg_home" --batch --quiet --import "$COMMON_DIR/archlinuxarm-key.asc"
        curl -k -fsSL --retry 3 -o "$dest.sig" "$ALARM_URL.sig"
        status="$(gpg --homedir "$gpg_home" --batch --status-fd 1 --verify "$dest.sig" "$dest" 2>/dev/null)"
        grep -q "^\[GNUPG:\] VALIDSIG $ALARM_GPG_KEY " <<<"$status" || \
            die "ALARM signature was not made by key $ALARM_GPG_KEY"
    ) || die "ALARM tarball failed its GPG signature check"
    log "ALARM tarball verified: $dest"
}

# Unpack into a clean staging directory.
init_rootfs() {
    local rootfs="$1" tarball="$2"
    require_bin tar
    [[ -s "$tarball" ]] || die "tarball missing: $tarball"
    rm -rf "$rootfs"
    mkdir -p "$rootfs"
    tar -xzf "$tarball" -C "$rootfs"
    log "Unpacked ALARM rootfs into $rootfs"
}

# Add the staged pipa repo and make package installs non-flashing.
configure_rootfs() {
    local rootfs="$1" repo_dir="$2" repo_name="$3"
    [[ -d "$rootfs/etc" && -d "$repo_dir" ]] || die "bad rootfs or repo dir"

    cat >> "$rootfs/etc/pacman.conf" <<EOF

[$repo_name]
SigLevel = Optional TrustAll
Server = file://$repo_dir

[options]
NoExtract = usr/share/libalpm/hooks/*
EOF

    # 91-install-kernel.hook runs flashkernel.sh on install, which would flash
    # the host's boot partition. Delete every alpm hook from the staged rootfs.
    find "$rootfs/usr/share/libalpm/hooks" -type f -delete 2>/dev/null || true
    mkdir -p "$rootfs/etc/pacman.d"
    [[ -d /etc/pacman.d/gnupg ]] && cp -a /etc/pacman.d/gnupg "$rootfs/etc/pacman.d/"
    log "Configured pacman in $rootfs with local repo $repo_name"
}

install_rootfs_packages() {
    local rootfs="$1" list="$2"
    require_bin pacman
    [[ -f "$list" ]] || die "package list missing: $list"

    mapfile -t packages < <(sed -E 's/#.*$//; s/^[[:space:]]+//; s/[[:space:]]+$//' "$list" | grep -v '^$')
    [[ ${#packages[@]} -gt 0 ]] || die "no packages in $list"

    pacman --root "$rootfs" --config "$rootfs/etc/pacman.conf" \
        -Syu --noconfirm --needed --noscriptlet --disable-sandbox base "${packages[@]}"
    log "Installed ${#packages[@]} package group(s) into $rootfs"
}

# Drop pacman caches and transient files so the shipped image stays small.
# The package database is kept; only downloaded archives and logs are removed.
prune_rootfs() {
    local rootfs="$1"
    pacman --root "$rootfs" --config "$rootfs/etc/pacman.conf" \
        -Scc --noconfirm --disable-sandbox >/dev/null 2>&1 || true
    rm -rf "$rootfs/var/cache/pacman/pkg/"* "$rootfs/var/tmp/"* "$rootfs/tmp/"*
    find "$rootfs/var/log" -type f -delete 2>/dev/null || true
    log "Pruned caches and temporary files in $rootfs"
}

configure_base_system() {
    local rootfs="$1"
    echo 'pipa' > "$rootfs/etc/hostname"
    printf '127.0.0.1\tlocalhost pipa\n' > "$rootfs/etc/hosts"
    # ALARM ships root:root and alarm:alarm. Lock both in the staged shadow
    # file so the published base image has no known credentials. Provision an
    # account/password on first boot before using the image.
    for account in root alarm; do
        if grep -q "^$account:" "$rootfs/etc/shadow"; then
            sed -i -E "s/^($account:)[^:]*:/\\1!:/" "$rootfs/etc/shadow"
        fi
    done
    for account in root alarm; do
        grep -Eq "^$account:!:" "$rootfs/etc/shadow" || die "failed to lock $account in $rootfs"
    done
    log "Locked default ALARM accounts in $rootfs"
    printf 'LABEL=arch_rootfs\t/\text4\tdefaults\t0\t1\n' > "$rootfs/etc/fstab"
    mkdir -p "$rootfs/etc/systemd/system/multi-user.target.wants"
    ln -sfn /usr/lib/systemd/system/getty@tty1.service \
        "$rootfs/etc/systemd/system/multi-user.target.wants/getty@tty1.service"
    log "Base system configured in $rootfs (no default passwords)"
}

# mkinitcpio supports a base config plus .conf drop-ins in newer versions.
# Merge them explicitly so older versions behave the same way.
merged_initcpio_config() {
    local rootfs="$1" out="$2"
    {
        cat "$rootfs/etc/mkinitcpio.conf"
        for dropin in "$rootfs"/etc/mkinitcpio.conf.d/*.conf; do
            [[ -f "$dropin" ]] && cat "$dropin"
        done
    } > "$out"
    printf '%s\n' "$out"
}

detect_kernel_version() {
    local rootfs="$1"
    if [[ -n "${KVER:-}" ]]; then
        printf '%s\n' "$KVER"
        return
    fi
    local best=""
    for dir in "$rootfs"/usr/lib/modules/*/; do
        [[ -d "$dir" ]] || continue
        local name
        name="$(basename "$dir")"
        [[ -f "$dir/vmlinuz" || -f "$dir/modules.dep" ]] || continue
        [[ -z "$best" || "$name" > "$best" ]] && best="$name"
    done
    [[ -n "$best" ]] || die "no installed kernel modules found in $rootfs"
    printf '%s\n' "$best"
}

make_rootfs_image() {
    local rootfs="$1" image="$2" size="${3:-4G}"
    require_bin truncate mkfs.ext4
    rm -f "$image"
    truncate -s "$size" "$image"
    # mkfs.ext4 -d cannot copy device nodes.
    find "$rootfs/dev" -mindepth 1 ! -type d -delete 2>/dev/null || true
    mkfs.ext4 -q -F -L arch_rootfs -d "$rootfs" "$image"
    log "Created $image ($size, LABEL=arch_rootfs)"
}
