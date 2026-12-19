#!/usr/bin/env bash
# Build one pipa-alarm package in the aarch64 chroot with distcc.
# Compiles run on the host's aarch64-linux-gnu toolchain; makepkg and all
# packaging stay native in the ALARM rootfs.
#
# Usage:
#   build-pkg-distcc.sh <pkgname|path> [makepkg args...]
#
# Env:
#   MAKEPKG_ARGS  default: -d --noconfirm --skippgpcheck
#                 (deps are installed as root before makepkg; qemu cannot sudo)
#   PKG_OUT       output dir (default <repo>/pkgs)
#   DISTCC_HOSTS  distcc helper (default 127.0.0.1)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
ENTER_CHROOT="${ENTER_CHROOT:-$ROOT_DIR/PKGBUILDs-pipa/scripts/enter-chroot.sh}"
PKG_OUT="${PKG_OUT:-$ROOT_DIR/pkgs}"
DISTCC_HOSTS="${DISTCC_HOSTS:-127.0.0.1}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '==> %s\n' "$*"; }

(( $# )) || { sed -n '2,13p' "$0"; exit 2; }
pkg_arg="$1"; shift

if [[ -d "$pkg_arg" ]]; then
    PKG_DIR="$(cd "$pkg_arg" && pwd)"
elif [[ -d "$ROOT_DIR/PKGBUILDs-pipa/$pkg_arg" ]]; then
    PKG_DIR="$(cd "$ROOT_DIR/PKGBUILDs-pipa/$pkg_arg" && pwd)"
else
    die "package not found: $pkg_arg"
fi
[[ -f "$PKG_DIR/PKGBUILD" ]] || die "PKGBUILD not found in $PKG_DIR"

name="$(basename "$PKG_DIR")"
[[ -n "$name" && "$name" != "." && "$name" != ".." ]] || die "invalid package directory: $PKG_DIR"
WORK="$ROOT_DIR/build/local/$name"
MOUNT=/mnt/pipa-pkg

if ! systemctl is-active --quiet distccd-cross.service; then
    log "starting distccd-cross.service"
    sudo -n systemctl start distccd-cross.service
fi

rm -rf "$WORK"
mkdir -p "$WORK"
find "$PKG_DIR" -maxdepth 1 -type f -exec cp -a {} "$WORK/" \;

# qemu-user cannot honour the setuid bit, so makepkg -s (sudo pacman) fails.
# Install deps as root first, then run makepkg with --nodeps.
mapfile -t deps < <(bash -c '
    source "$1"
    for v in depends makedepends depends_aarch64 makedepends_aarch64; do
        declare -p "$v" >/dev/null 2>&1 || continue
        declare -n ref="$v"
        printf "%s\n" "${ref[@]}"
    done
' _ "$PKG_DIR/PKGBUILD" | sed '/^$/d' | sort -u)
if (( ${#deps[@]} )) && [[ ${SKIP_DEPS:-0} != 1 ]]; then
    # Skip deps already installed in the chroot (including locally built
    # pipa-* packages): pacman -S still resolves every target against the
    # synced repos and fails on repo-local names.
    {
        echo '#!/usr/bin/env bash'
        echo 'set -euo pipefail'
        echo 'missing=()'
        printf 'for d in'
        for d in "${deps[@]}"; do printf ' %q' "$d"; done
        printf '; do\n'
        echo '    base="${d%%[<>=]*}"'
        echo '    pacman -Q "$base" >/dev/null 2>&1 || missing+=("$d")'
        echo 'done'
        echo 'if (( ${#missing[@]} )); then'
        echo '    pacman -S --needed --noconfirm "${missing[@]}"'
        echo 'fi'
    } > "$WORK/install-deps.sh"
    chmod +x "$WORK/install-deps.sh"
    log "installing dependencies: ${deps[*]}"
    CHROOT_BINDS="$WORK:$MOUNT" \
        "$ENTER_CHROOT" -r -- "$MOUNT/install-deps.sh"
fi

args=(${MAKEPKG_ARGS:--d --noconfirm --skippgpcheck})
args+=("$@")
{
    echo 'set -euo pipefail'
    # Login shells reset PATH; re-add the distcc shims after profile loading.
    echo 'export PATH=/usr/lib/distcc:$PATH'
    echo "cd $MOUNT"
    if [[ ${DISTCC_VERBOSE:-0} == 1 ]]; then echo 'export DISTCC_VERBOSE=1'; fi
    printf 'makepkg'
    for arg in "${args[@]}"; do printf ' %q' "$arg"; done
    printf '\n'
} > "$WORK/build.sh"
chmod +x "$WORK/build.sh"

log "building $name in chroot via distcc"
CHROOT_BINDS="$WORK:$MOUNT" DISTCC=1 DISTCC_HOSTS="$DISTCC_HOSTS" \
    "$ENTER_CHROOT" -- "$MOUNT/build.sh"

mkdir -p "$PKG_OUT"
shopt -s nullglob
packages=("$WORK"/*.pkg.tar.*)
(( ${#packages[@]} )) || die "makepkg produced no package"
cp -f "${packages[@]}" "$PKG_OUT/"
log "done:"
for pkg in "${packages[@]}"; do ls -lh "$pkg"; done
