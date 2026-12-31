#!/usr/bin/env bash
# Shared helpers for the pipa base-image scripts.
# Sourced, not executed. All paths are absolute; no device is ever flashed.

COMMON_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

ALARM_URL='https://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz'
ALARM_GPG_KEY='68B3537F39A313B3E574D06777193F152BDBE6A6'
ALARM_GPG_KEY_URL='https://raw.githubusercontent.com/archlinuxarm/PKGBUILDs/master/core/archlinuxarm-keyring/archlinuxarm.gpg'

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
        # Fetch the ALARM keyring at build time instead of bundling it here.
        keyring="$gpg_home/archlinuxarm.gpg"
        log "Fetching ALARM signing key from $ALARM_GPG_KEY_URL"
        curl -fsSL --retry 3 -o "$keyring" "$ALARM_GPG_KEY_URL"
        [[ -s "$keyring" ]] || die "failed to fetch ALARM signing key"
        gpg --homedir "$gpg_home" --batch --quiet --import "$keyring"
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

# Insert a local repository before the ALARM repositories. pacman selects the
# first repository containing a package name regardless of version; appending
# would prefer ALARM packages (e.g. pipewire-audio) over locally rebuilt ones.
prepend_repo() {
    local conf="$1" name="$2" dir="$3" tmp
    tmp="$(mktemp)"
    awk -v name="$name" -v dir="$dir" '
        BEGIN { done = 0 }
        /^\[[^]]+\][[:space:]]*$/ {
            if (!done && $0 !~ /^\[options\][[:space:]]*$/) {
                printf "[%s]\nSigLevel = Optional TrustAll\nServer = file://%s\n\n", name, dir
                done = 1
            }
        }
        { print }
        END {
            if (!done)
                printf "\n[%s]\nSigLevel = Optional TrustAll\nServer = file://%s\n", name, dir
        }
    ' "$conf" > "$tmp"
    chmod 0644 "$tmp"
    mv "$tmp" "$conf"
}

# Add the staged pipa repo and make package installs non-flashing.
configure_rootfs() {
    local rootfs="$1" repo_dir="$2" repo_name="$3"
    [[ -d "$rootfs/etc" && -d "$repo_dir" ]] || die "bad rootfs or repo dir"

    prepend_repo "$rootfs/etc/pacman.conf" "$repo_name" "$repo_dir"
    # Keep hooks out of the staged rootfs: 91-install-kernel.hook would flash
    # the host's boot partition. The line is removed again before shipping.
    sed -i '0,/^\[options\][[:space:]]*$/s//&\nNoExtract = usr\/share\/libalpm\/hooks\/*/' \
        "$rootfs/etc/pacman.conf"
    grep -q '^NoExtract = usr/share/libalpm/hooks/\*$' "$rootfs/etc/pacman.conf" || \
        die "failed to add hook NoExtract to $rootfs/etc/pacman.conf"

    # 91-install-kernel.hook runs pipa-boot-update on install, which would flash
    # the host's boot partition. Move the stock hooks aside for the build and
    # restore them at the end; NoExtract keeps package hooks out meanwhile.
    if [[ -d "$rootfs/usr/share/libalpm/hooks" ]]; then
        mv "$rootfs/usr/share/libalpm/hooks" "$rootfs/usr/share/libalpm/hooks.build"
    fi
    mkdir -p "$rootfs/etc/pacman.d"
    [[ -d /etc/pacman.d/gnupg ]] && cp -a /etc/pacman.d/gnupg "$rootfs/etc/pacman.d/"
    log "Configured pacman in $rootfs with local repo $repo_name"
}

# NoExtract kept alpm hooks out of the staged rootfs. Put them back from the
# package archives (pacman cache and the staged repo) so the shipped image
# keeps working hooks. None of them are executed here.
restore_package_hooks() {
    local rootfs="$1" repo_dir="$2"
    local cache="$rootfs/var/cache/pacman/pkg"
    local name version pkg dir

    require_bin bsdtar

    while read -r name version; do
        for dir in "$cache" "$repo_dir"; do
            [[ -d "$dir" ]] || continue
            for pkg in "$dir/${name}-${version}-"*.pkg.tar.*; do
                [[ -f "$pkg" ]] || continue
                bsdtar -tf "$pkg" 2>/dev/null | grep -q '^usr/share/libalpm/hooks/' || continue
                bsdtar -xpf "$pkg" -C "$rootfs" 'usr/share/libalpm/hooks/*' || \
                    die "failed to restore hooks from $pkg"
            done
        done
    done < <(pacman --root "$rootfs" -Q)

    # Bring back the stock hooks that were moved aside during the build.
    if [[ -d "$rootfs/usr/share/libalpm/hooks.build" ]]; then
        mkdir -p "$rootfs/usr/share/libalpm/hooks"
        cp -a "$rootfs/usr/share/libalpm/hooks.build/." "$rootfs/usr/share/libalpm/hooks/"
        rm -rf "$rootfs/usr/share/libalpm/hooks.build"
    fi
    log "Restored package hooks in $rootfs"
}

# Point the shipped image at the public repository instead of the build-time
# staging directory, and drop build-only pacman options.
finalize_pacman_config() {
    local rootfs="$1" repo_name="$2"
    local conf="$rootfs/etc/pacman.conf"
    local url="https://alarm.maaki.cc/repo/"
    local gpgdir="$rootfs/etc/pacman.d/gnupg"
    local key
    key="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/pipa-alarm.gpg"
    local fingerprint="EE38C665B60ABB17D5C225E66609F7308409D3AF"

    [[ -f "$conf" ]] || die "missing $conf"
    [[ -d "$gpgdir" ]] || die "missing $gpgdir"
    [[ -f "$key" ]] || die "missing repository key $key"

    # Trust the package signing key in the shipped keyring.
    pacman-key --gpgdir "$gpgdir" --add "$key" >/dev/null 2>&1 || \
        die "failed to add the repository key"
    pacman-key --gpgdir "$gpgdir" --lsign-key "$fingerprint" >/dev/null 2>&1 || \
        die "failed to locally sign the repository key"
    install -Dm644 "$key" "$rootfs/usr/share/pacman/keyrings/pipa-alarm.gpg"

    awk -v name="$repo_name" -v url="$url" '
        $0 == "[" name "]" { in_repo = 1; print; next }
        /^\[/ { in_repo = 0 }
        in_repo && /^SigLevel/ { print "SigLevel = Required DatabaseRequired"; next }
        in_repo && /^Server/ { print "Server = " url; next }
        /^NoExtract = usr\/share\/libalpm\/hooks\/\*$/ { next }
        { print }
    ' "$conf" > "$conf.tmp"
    chmod 0644 "$conf.tmp"
    mv "$conf.tmp" "$conf"

    # The build-time sync database would resolve stale filenames against the
    # public repo. Drop it so the first -Syu rebuilds it.
    rm -f "$rootfs/var/lib/pacman/sync/$repo_name.db" \
          "$rootfs/var/lib/pacman/sync/$repo_name.files"

    grep -qxF "Server = $url" "$conf" || die "public repo missing from $conf"
    ! grep -q "^Server = file://" "$conf" || die "build-time repo left in $conf"
    ! grep -q "^NoExtract = usr/share/libalpm/hooks" "$conf" || die "hook NoExtract left in $conf"
    log "Pointed $conf at $url"
}

# The ALARM tarball ships linux-aarch64, which conflicts on the virtual
# "linux" provided by linux-pipa. Drop it and its headers so linux-pipa is the
# only kernel in the staged rootfs. -Rdd skips reverse-dependency checks.
remove_alarm_kernel() {
    local rootfs="$1"
    local -a installed=() stale=() pkg
    mapfile -t installed < <(pacman --root "$rootfs" -Qq 2>/dev/null || true)
    for pkg in "${installed[@]}"; do
        case "$pkg" in
            linux-aarch64*) stale+=("$pkg") ;;
        esac
    done
    ((${#stale[@]})) || return 0
    log "Removing conflicting ALARM kernel packages: ${stale[*]}"
    pacman --root "$rootfs" --config "$rootfs/etc/pacman.conf" \
        -Rdd --noconfirm --disable-sandbox "${stale[@]}"

    # -Rdd can leave module directories behind (files owned by other packages
    # or unowned). detect_kernel_version would then pick the newer ALARM dir.
    find "$rootfs/usr/lib/modules" -mindepth 1 -maxdepth 1 -type d ! -name '*-pipa*' \
        -exec rm -rf {} + 2>/dev/null || true
}

install_rootfs_packages() {
    local rootfs="$1" list="$2"
    require_bin pacman
    [[ -f "$list" ]] || die "package list missing: $list"

    mapfile -t packages < <(sed -E 's/#.*$//; s/^[[:space:]]+//; s/[[:space:]]+$//' "$list" | grep -v '^$')
    [[ ${#packages[@]} -gt 0 ]] || die "no packages in $list"

    remove_alarm_kernel "$rootfs"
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
    # ALARM ships root:root and alarm:alarm. Keep a known root password for
    # the first login, but lock the secondary account. The wiki tells users to
    # change it immediately.
    local root_hash='$6$pipa2026$vhqRYIm14lWTDP9i0P0Uky4r08ZC7qwbWkUCM7OcyPQsi8lISrTtHLzjRJ5mQRjUst2N.aVABaqj8v58B/msG.'
    if grep -q '^root:' "$rootfs/etc/shadow"; then
        sed -i -E "s|^root:[^:]*:|root:${root_hash}:|" "$rootfs/etc/shadow"
    fi
    grep -qF "root:${root_hash}:" "$rootfs/etc/shadow" || die "failed to set root password in $rootfs"

    if grep -q '^alarm:' "$rootfs/etc/shadow"; then
        sed -i -E 's/^(alarm:)[^:]*:/\1!:/' "$rootfs/etc/shadow"
    fi
    grep -Eq '^alarm:!:' "$rootfs/etc/shadow" || die "failed to lock alarm in $rootfs"
    log "Set the default root password and locked alarm in $rootfs"
    printf 'LABEL=arch_rootfs\t/\text4\tdefaults\t0\t1\n' > "$rootfs/etc/fstab"
    mkdir -p "$rootfs/etc/systemd/system/multi-user.target.wants"
    ln -sfn /usr/lib/systemd/system/getty@tty1.service \
        "$rootfs/etc/systemd/system/multi-user.target.wants/getty@tty1.service"
    log "Base system configured in $rootfs (default root password set)"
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
        [[ -f "$dir/vmlinuz" || -f "$dir/modules.dep" || \
           -f "$dir/modules.builtin" || -d "$dir/kernel" ]] || continue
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
