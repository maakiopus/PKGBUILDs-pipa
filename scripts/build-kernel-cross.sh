#!/usr/bin/env bash
# Build a pipa kernel (linux-pipa or linux-pipa-dev) with the host's
# aarch64 cross compiler instead of qemu.
#
# Kernel compile is freestanding, so it does not need the ALARM sysroot: the
# host's aarch64-linux-gnu-gcc emits the same aarch64 Image/modules/dtbs.
# Only makepkg's package() runs under qemu, which takes seconds.
#
# Usage:
#   build-kernel-cross.sh             cross-build kernel, then package it
#   build-kernel-cross.sh --no-package   cross-build only, leave artifacts in BUILD_DIR
#   build-kernel-cross.sh --package-only  skip recompile, repackage existing BUILD_DIR
#
# Env:
#   CROSS       cross toolchain prefix      (default aarch64-linux-gnu-)
#   JOBS        parallel jobs               (default nproc)
#   PKGBUILD_DIR kernel package dir       (default .../linux-pipa)
#   BUILD_DIR   persistent in-tree build    (default <repo>/build/<pkgbase>)
#   SRC_DEST    downloaded source tarballs  (default <repo>/build/sources)
#   WORK_DIR    staging for makepkg          (default <repo>/build/<pkgbase>-pkgwork)
#   PKG_OUT     finished package output     (default <repo>/pkgs)
#   CCACHE_DIR  ccache directory             (default ~/.cache/ccache)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PKGBUILD_DIR="${PKGBUILD_DIR:-$ROOT_DIR/PKGBUILDs-pipa/linux-pipa}"
SRC_DEST="${SRC_DEST:-$ROOT_DIR/build/sources}"
# BUILD_DIR/WORK_DIR defaults derive from pkgbase after parsing below.
PKG_OUT="${PKG_OUT:-$ROOT_DIR/pkgs}"
CROSS="${CROSS:-aarch64-linux-gnu-}"
JOBS="${JOBS:-$(nproc)}"
CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache}"
export CCACHE_DIR
CONFIG="${CONFIG:-$PKGBUILD_DIR/config-qcom-sm8250-pipa.aarch64}"
ENTER_CHROOT="${ENTER_CHROOT:-$ROOT_DIR/PKGBUILDs-pipa/scripts/enter-chroot.sh}"

KERNEL_MNT=/mnt/pipa-kernel
WORK_MNT=/mnt/pipa-work

DO_PACKAGE=1
SKIP_BUILD=0
case "${1:-}" in
    --no-package) DO_PACKAGE=0 ;;
    --package-only) SKIP_BUILD=1 ;;
    -h|--help) sed -n '2,22p' "$0"; exit 0 ;;
    '') ;;
    *) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
esac

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '==> %s\n' "$*"; }

PKGBUILD="$PKGBUILD_DIR/PKGBUILD"
[[ -f "$PKGBUILD" ]] || die "PKGBUILD not found: $PKGBUILD"
command -v ccache >/dev/null || die "ccache not installed"
[[ -f "$CONFIG" ]] || die "kernel config not found: $CONFIG"
[[ -f "$ENTER_CHROOT" ]] || die "enter-chroot.sh not found: $ENTER_CHROOT"

# Parse the PKGBUILD by sourcing it (assignments + function definitions only
# in these PKGBUILDs) so source URLs expand exactly as makepkg sees them.
mapfile -t _vals < <(bash -c '
    source "$1" >/dev/null 2>&1
    printf "%s\n" "$pkgbase" "$pkgver" "$pkgrel" "$_srcname"
    printf "%s\n" "${source[@]}"
    printf -- "--SUMS--\n"
    printf "%s\n" "${sha512sums[@]}"
' _ "$PKGBUILD")
pkgbase="${_vals[0]:-}"
pkgver="${_vals[1]:-}"
pkgrel="${_vals[2]:-}"
srcname="${_vals[3]:-}"
marker=$(printf '%s\n' "${_vals[@]}" | grep -nx -- '--SUMS--' | cut -d: -f1)
(( marker > 4 )) || die "failed to parse PKGBUILD sha512sums"
sources=("${_vals[@]:4:marker-5}")
sums=("${_vals[@]:marker}")
[[ -n "$pkgbase" && -n "$pkgver" && -n "$pkgrel" && -n "$srcname" ]] || die "failed to parse PKGBUILD"
(( ${#sources[@]} )) || die "PKGBUILD has no sources"
(( ${#sources[@]} == ${#sums[@]} )) || die "PKGBUILD source/sha512sums count mismatch"

BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build/$pkgbase}"
WORK_DIR="${WORK_DIR:-$ROOT_DIR/build/${pkgbase}-pkgwork}"
PATCH_DIR="${PATCH_DIR:-$ROOT_DIR/build/${pkgbase}-patches}"

# First source is the kernel tarball ("name::url" renames handled). Later
# *.patch entries apply to the extracted tree, in source order. A remote
# patch archive with an apply.sh/series pair (e.g. linux-pipa-patches) is
# extracted and its series applied first.
archive_url="${sources[0]##*::}"
tarball="$SRC_DEST/${archive_url##*/}"
kernel_sum="${sums[0]:-SKIP}"
patches=()
patch_archive_file=""
patch_archive_url=""
patch_archive_sum=""
patch_git_url=""
patch_git_dir=""
patch_git_ref=""
patch_source_dir=""
for idx in "${!sources[@]}"; do
    (( idx == 0 )) && continue
    entry="${sources[$idx]}"
    if [[ "$entry" == *"::"* ]]; then
        name="${entry%%::*}"
        url="${entry#*::}"
    else
        name="${entry##*/}"
        url="$entry"
    fi
    if [[ "$url" == git+* ]]; then
        [[ -z "$patch_archive_file" && -z "$patch_git_url" ]] || die "multiple patch archives not supported"
        patch_git_url="${url%%#*}"
        patch_git_ref="${url#*#}"
        patch_git_dir="$SRC_DEST/$name"
        continue
    fi
    case "$name" in
        *.patch)
            patches+=("$name")
            ;;
        *.tar.gz|*.tar.xz|*.tar.zst|*.tgz)
            [[ "$url" == *"://"* ]] || continue
            [[ -z "$patch_archive_file" && -z "$patch_git_url" ]] || die "multiple patch archives not supported"
            patch_archive_file="$SRC_DEST/$name"
            patch_archive_url="$url"
            patch_archive_sum="${sums[$idx]}"
            ;;
    esac
done

if (( SKIP_BUILD == 0 )); then
    mkdir -p "$SRC_DEST" "$CCACHE_DIR"

    # Verify the cached tarball against the PKGBUILD's first sha512sum.
    # SKIP means a mutable branch archive: always re-fetch (ccache keeps the
    # rebuild cheap). Downloads land in a temp file first so a failed or
    # corrupt fetch never poisons the cache.
    need_download=0
    if [[ ! -f "$tarball" ]]; then
        need_download=1
    elif [[ "$kernel_sum" == SKIP ]]; then
        need_download=1
        log "source checksum is SKIP (mutable archive); refreshing $tarball"
    elif [[ "$(sha512sum "$tarball" | cut -d' ' -f1)" != "$kernel_sum" ]]; then
        need_download=1
        log "cached tarball failed checksum; re-downloading"
    fi
    if (( need_download )); then
        log "downloading $archive_url"
        tmp_tarball="$tarball.tmp.$$"
        curl -fsSL --retry 3 -o "$tmp_tarball" "$archive_url"
        if [[ "$kernel_sum" != SKIP && "$(sha512sum "$tmp_tarball" | cut -d' ' -f1)" != "$kernel_sum" ]]; then
            rm -f "$tmp_tarball"
            die "downloaded tarball checksum mismatch: $archive_url"
        fi
        mv "$tmp_tarball" "$tarball"
    fi

    if [[ -n "$patch_archive_file" ]]; then
        need_download=0
        if [[ ! -f "$patch_archive_file" ]]; then
            need_download=1
        elif [[ "$patch_archive_sum" == SKIP ]]; then
            need_download=1
            log "patch archive checksum is SKIP (mutable archive); refreshing $patch_archive_file"
        elif [[ "$(sha512sum "$patch_archive_file" | cut -d' ' -f1)" != "$patch_archive_sum" ]]; then
            need_download=1
            log "cached patch archive failed checksum; re-downloading"
        fi
        if (( need_download )); then
            log "downloading $patch_archive_url"
            tmp_archive="$patch_archive_file.tmp.$$"
            curl -fsSL --retry 3 -o "$tmp_archive" "$patch_archive_url"
            if [[ "$patch_archive_sum" != SKIP && "$(sha512sum "$tmp_archive" | cut -d' ' -f1)" != "$patch_archive_sum" ]]; then
                rm -f "$tmp_archive"
                die "downloaded patch archive checksum mismatch: $patch_archive_url"
            fi
            mv "$tmp_archive" "$patch_archive_file"
        fi
    fi

    if [[ -n "$patch_git_url" ]]; then
        local_ref="${patch_git_ref#branch=}"
        local_ref="${local_ref#commit=}"
        [[ -n "$local_ref" ]] || die "git patch source has no branch/commit: $patch_git_url"
        if [[ ! -d "$patch_git_dir/.git" ]]; then
            log "cloning patch source ${patch_git_url#git+}"
            git clone --quiet "${patch_git_url#git+}" "$patch_git_dir"
        fi
        git -C "$patch_git_dir" fetch --quiet origin "$local_ref"
        git -C "$patch_git_dir" checkout --quiet FETCH_HEAD
        patch_source_dir="$patch_git_dir"
    fi

    # Stamp the build tree with tarball + patch archive + patch hashes. Any
    # mismatch (new version, changed patch set, half-applied patches) forces
    # re-extract instead of silently building a stale or unpatched tree.
    stamp="$srcname $(sha512sum "$tarball" | cut -d' ' -f1)"
    if [[ -n "$patch_source_dir" ]]; then
        stamp+=" patches:$(git -C "$patch_source_dir" rev-parse HEAD)"
    elif [[ -n "$patch_archive_file" ]]; then
        stamp+=" patches:$(sha512sum "$patch_archive_file" | cut -d' ' -f1)"
    fi
    for p in "${patches[@]}"; do
        stamp+=" $p:$(sha512sum "$PKGBUILD_DIR/$p" | cut -d' ' -f1)"
    done
    stamp_file="$BUILD_DIR/.pipa-build-stamp"

    fresh=0
    if [[ ! -f "$BUILD_DIR/Makefile" || ! -f "$stamp_file" || "$(cat "$stamp_file")" != "$stamp" ]]; then
        log "extracting kernel source to $BUILD_DIR"
        mkdir -p "$(dirname "$BUILD_DIR")"
        rm -rf "$BUILD_DIR" "$(dirname "$BUILD_DIR")/$srcname"
        tar -xf "$tarball" -C "$(dirname "$BUILD_DIR")"
        [[ -d "$BUILD_DIR" ]] || mv "$(dirname "$BUILD_DIR")/$srcname" "$BUILD_DIR"
        fresh=1
    fi

    cd "$BUILD_DIR"
    # Patches apply once, on the freshly extracted tree; the stamp is written
    # only after every patch succeeds.
    if (( fresh )); then
        if [[ -n "$patch_source_dir" ]]; then
            log "applying patch series from $patch_source_dir"
            sh "$patch_source_dir/apply.sh" "$BUILD_DIR"
        elif [[ -n "$patch_archive_file" ]]; then
            log "extracting patch archive $(basename "$patch_archive_file")"
            rm -rf "$PATCH_DIR"
            mkdir -p "$PATCH_DIR"
            tar -xf "$patch_archive_file" -C "$PATCH_DIR"
            local patch_apply="$PATCH_DIR/apply.sh"
            if [[ ! -f "$patch_apply" ]]; then
                local wrapper
                for wrapper in "$PATCH_DIR"/*/; do
                    [[ -f "$wrapper/apply.sh" ]] || continue
                    patch_apply="$wrapper/apply.sh"
                    break
                done
            fi
            [[ -f "$patch_apply" ]] || die "patch archive has no apply.sh: $patch_archive_file"
            log "applying patch series from $(dirname "$patch_apply")"
            sh "$patch_apply" "$BUILD_DIR"
        fi
        for p in "${patches[@]}"; do
            log "applying $p"
            patch -d "$BUILD_DIR" -p1 -i "$PKGBUILD_DIR/$p"
        done
        printf '%s\n' "$stamp" > "$stamp_file"
    fi
    cp -f "$CONFIG" .config
    printf -- '-%s\n' "$pkgrel" > localversion.10-pkgrel
    printf '%s\n' "${pkgbase#linux}" > localversion.20-pkgname
    make ARCH=arm64 CROSS_COMPILE="$CROSS" CC="ccache ${CROSS}gcc" olddefconfig

    # LDFLAGS from the host would break the kernel build (as in the PKGBUILD).
    unset LDFLAGS
    make_args=(ARCH=arm64 CROSS_COMPILE="$CROSS" CC="ccache ${CROSS}gcc")

    log "prepare ($pkgver-$pkgrel, $JOBS jobs)"
    make -j"$JOBS" "${make_args[@]}" prepare

    log "cross-compile Image / pipa DTB / modules"
    make -j"$JOBS" "${make_args[@]}" DTC_FLAGS="-@" Image Image.gz qcom/sm8250-xiaomi-pipa.dtb modules

    make -s ARCH=arm64 CROSS_COMPILE="$CROSS" CC="ccache ${CROSS}gcc" kernelrelease > version
    log "kernel release: $(<version)"
    ls -lh arch/arm64/boot/Image arch/arm64/boot/Image.gz
fi

(( DO_PACKAGE )) || exit 0

# Packaging rebuilds scripts/* host tools for aarch64 inside the chroot. If
# packaging fails, the EXIT trap restores x86-64 tools so the next host
# cross-build does not die with exec-format errors.
restore_host_tools() {
    log "restoring host-side build tools"
    cd "$BUILD_DIR" || return 0
    mapfile -d '' host_tools < <(while IFS= read -r -d '' f; do
        case "$(file -b "$f")" in ELF*) printf '%s\0' "$f" ;; esac
    done < <(find scripts -type f -perm -u+x -print0))
    if (( ${#host_tools[@]} )); then rm -f "${host_tools[@]}"; fi
    find scripts -type f -name '*.o' -delete
    make -j"$JOBS" ARCH=arm64 CROSS_COMPILE="$CROSS" scripts
}
needs_restore=0
restore_if_needed() {
    if (( needs_restore )); then
        restore_host_tools ||
            printf 'WARNING: host tool restore failed; delete %s/scripts objects\n' "$BUILD_DIR" >&2
    fi
}
trap restore_if_needed EXIT

# Assemble the package in the aarch64 rootfs using makepkg --repackage.
# build() is skipped; package() consumes the cross-built tree through a bind
# mount. This keeps packaging logic identical to CI.
log "staging makepkg work dir"
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR/pkg/src" "$WORK_DIR/sources"
cp -a "$PKGBUILD" "$WORK_DIR/pkg/"
find "$PKGBUILD_DIR" -maxdepth 1 -type f ! -name PKGBUILD -exec cp -a {} "$WORK_DIR/pkg/" \;
# --repackage --noextract --skipinteg does not consume the tarball; copy it
# only when present (e.g. --package-only after SRC_DEST was cleaned).
if [[ -f "$tarball" ]]; then
    cp -f "$tarball" "$WORK_DIR/sources/"
fi
# --noextract skips makepkg's source staging; place auxiliary files in srcdir.
find "$PKGBUILD_DIR" -maxdepth 1 -type f ! -name PKGBUILD -exec cp -a {} "$WORK_DIR/pkg/src/" \;
ln -s "$KERNEL_MNT" "$WORK_DIR/pkg/src/$srcname"

cat > "$WORK_DIR/repackage.sh" <<EOF
set -euo pipefail
JOBS=$JOBS

# Cross-compiled host tools are x86-64. The headers package ships them, so
# rebuild them natively for aarch64 before packaging.
cd /mnt/pipa-kernel
mapfile -d '' tools < <(while IFS= read -r -d '' f; do
    case "\$(file -b "\$f")" in ELF*) printf '%s\\0' "\$f" ;; esac
done < <(find scripts -type f -perm -u+x -print0))
if (( \${#tools[@]} )); then rm -f "\${tools[@]}"; fi
find scripts -type f -name '*.o' -delete
make -j"\$JOBS" ARCH=arm64 scripts

cd /mnt/pipa-work/pkg
cp /etc/makepkg.conf /tmp/makepkg-cross.conf
printf 'SRCDEST=%s\n' /mnt/pipa-work/sources >> /tmp/makepkg-cross.conf
printf 'PKGDEST=%s\n' /mnt/pipa-work/pkg >> /tmp/makepkg-cross.conf
makepkg --config /tmp/makepkg-cross.conf --repackage --noextract \
    --skipinteg --nodeps --noconfirm
EOF
chmod +x "$WORK_DIR/repackage.sh"

log "running makepkg --repackage in chroot"
needs_restore=1
CHROOT_BINDS="$BUILD_DIR:$KERNEL_MNT $WORK_DIR:$WORK_MNT" \
    "$ENTER_CHROOT" -- "$WORK_MNT/repackage.sh"
needs_restore=0
restore_host_tools

mkdir -p "$PKG_OUT"
shopt -s nullglob
packages=("$WORK_DIR"/pkg/*.pkg.tar.*)
(( ${#packages[@]} )) || die "makepkg produced no package"
cp -f "${packages[@]}" "$PKG_OUT/"
log "done:"
for pkg in "${packages[@]}"; do ls -lh "$pkg"; done
