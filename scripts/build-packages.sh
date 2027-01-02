#!/usr/bin/env bash
# Build changed PKGBUILDs in this repository and stage a local pacman repository.
# Unchanged packages are reused from the published pipa-alarm repo, so every
# artifact is present in the staged database even when nothing is rebuilt.
#
# Runs as root inside an Arch Linux ARM container on a native aarch64 host
# (GitHub ubuntu-24.04-arm + menci/archlinuxarm:base-devel). Never flashes a device.
#
# Environment:
#   SRC_DIR     checkout of PKGBUILDs-pipa             (default /work/src)
#   SEED_DIR    checkout of pipa-alarm (published repo) (default /work/seed)
#   OUT_DIR     staged package output                   (default /work/out)
#   REPO_NAME   pacman database name                    (default pipa-alarm)
#   ORDER_FILE  dependency-first build list             (default $SRC_DIR/packages.txt)
#   BASE_SHA    base commit for selective rebuild; empty means build all
#               (push base or manual workflow_dispatch base_sha)
#   EVENT_NAME  workflow event name (published-SHA override only on push)
#   BUILD_USER  unprivileged makepkg user               (default builder)
#   CCACHE_DIR  persistent ccache directory             (default /work/ccache)

set -euo pipefail

SRC_DIR="${SRC_DIR:-/work/src}"
SEED_DIR="${SEED_DIR:-/work/seed}"
OUT_DIR="${OUT_DIR:-/work/out}"
REPO_NAME="${REPO_NAME:-pipa-alarm}"
ORDER_FILE="${ORDER_FILE:-$SRC_DIR/packages.txt}"
EVENT_NAME="${EVENT_NAME:-}"
BASE_SHA="${BASE_SHA:-}"
BUILD_USER="${BUILD_USER:-builder}"
CCACHE_DIR="${CCACHE_DIR:-/work/ccache}"

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export LANG=C.UTF-8

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '==> %s\n' "$*"; }

# A push can land while the previous run is still publishing. For pushes, diff
# from the source commit recorded in the published package repo so no change is
# skipped. Manual workflow_dispatch base_sha overrides must be honored as given.
published_sha=""
if [[ -f "$SEED_DIR/repo/published-sha" ]]; then
    published_sha="$(tr -d '[:space:]' < "$SEED_DIR/repo/published-sha")"
else
    published_msg="$(git -C "$SEED_DIR" log -1 --format=%s 2>/dev/null || true)"
    if [[ "$published_msg" == *'@'* ]]; then
        published_sha="${published_msg##*@}"
        published_sha="${published_sha%% *}"
    fi
fi
if [[ "$EVENT_NAME" == 'push' && -n "$BASE_SHA" && ${#published_sha} -ge 7 ]] &&
   git -C "$SRC_DIR" cat-file -e "${published_sha}^{commit}" 2>/dev/null &&
   git -C "$SRC_DIR" merge-base --is-ancestor "$published_sha" HEAD; then
    log "Base from last published repo: ${published_sha:0:12} (push base was ${BASE_SHA:0:12})"
    BASE_SHA="$published_sha"
fi

# makepkg resolves dependencies from the published repo checkout, so that
# checkout must always reflect the current artifact set — including freshly
# built packages — or dependents pick up stale PKGBUILD dependencies.
clear_db() {
    local dir="$1" artifact
    for artifact in \
        "$REPO_NAME.db" "$REPO_NAME.db.tar.gz" \
        "$REPO_NAME.db.sig" "$REPO_NAME.db.tar.gz.sig" \
        "$REPO_NAME.files" "$REPO_NAME.files.tar.gz" \
        "$REPO_NAME.files.sig" "$REPO_NAME.files.tar.gz.sig" \
        "$REPO_NAME.db.old" "$REPO_NAME.db.tar.gz.old" \
        "$REPO_NAME.db.sig.old" "$REPO_NAME.db.tar.gz.sig.old" \
        "$REPO_NAME.files.old" "$REPO_NAME.files.tar.gz.old" \
        "$REPO_NAME.files.sig.old" "$REPO_NAME.files.tar.gz.sig.old"; do
        rm -f "$dir/$artifact"
    done
}

rebuild_db() {
    local dir="$1"
    clear_db "$dir"
    (
        cd "$dir"
        local -a packages=()
        local artifact
        for artifact in ./*.pkg.tar.*; do
            [[ -e "$artifact" ]] || continue
            # repo-add errors on .sig files and leaves the DB unmodified.
            [[ "$artifact" != *.sig ]] || continue
            packages+=("$artifact")
        done
        (( ${#packages[@]} )) || return 0
        log "repo-add: $dir"
        local repo_add_args
        if [[ -n "${REPO_SIGN_KEY:-}" ]]; then
            repo_add_args=(-s -k "$REPO_SIGN_KEY" "$REPO_NAME.db.tar.gz")
        else
            repo_add_args=("$REPO_NAME.db.tar.gz")
        fi
        repo-add "${repo_add_args[@]}" "${packages[@]}" || die "repo-add failed in $dir"
        ln -sfn "$REPO_NAME.db.tar.gz" "$REPO_NAME.db" || die "db symlink failed in $dir"
        if [[ -f "$REPO_NAME.db.tar.gz.sig" ]]; then
            ln -sfn "$REPO_NAME.db.tar.gz.sig" "$REPO_NAME.db.sig" || \
                die "db sig symlink failed in $dir"
        fi
        if [[ -f "$REPO_NAME.files.tar.gz" ]]; then
            ln -sfn "$REPO_NAME.files.tar.gz" "$REPO_NAME.files" || \
                die "files symlink failed in $dir"
        fi
        if [[ -f "$REPO_NAME.files.tar.gz.sig" ]]; then
            ln -sfn "$REPO_NAME.files.tar.gz.sig" "$REPO_NAME.files.sig" || \
                die "files sig symlink failed in $dir"
        fi
        log "repo-add done: $dir"
    )
}

refresh_seed_db() {
    rebuild_db "$SEED_DIR/repo"
    # makepkg's pacman calls read the local sync db; refresh it after every
    # rebuild so dependents never resolve an artifact we just replaced.
    pacman -Sy --noconfirm --disable-sandbox >/dev/null 2>&1 || true
}

sync_seed_repo() {
    find "$SEED_DIR/repo" -maxdepth 1 -type f -name '*.pkg.tar.*' -delete
    cp -a "$OUT_DIR"/*.pkg.tar.* "$SEED_DIR/repo"/ 2>/dev/null || true
    refresh_seed_db
}

remove_artifacts_by_name() {
    local dir="$1" wanted="$2" artifact pkgname
    for artifact in "$dir"/*.pkg.tar.*; do
        [[ -e "$artifact" ]] || continue
        pkgname="$(tar -xOf "$artifact" .PKGINFO 2>/dev/null | \
            sed -nE 's/^pkgname = //p' | head -1 || true)"
        if [[ "$pkgname" == "$wanted" ]]; then
            rm -f "$artifact" "$artifact.sig"
        fi
    done
}

[[ -d "$SRC_DIR" ]] || die "SRC_DIR does not exist: $SRC_DIR"
[[ -f "$ORDER_FILE" ]] || die "order file not found: $ORDER_FILE"
mkdir -p "$OUT_DIR" /usr/local/etc

PACMAN_CONF=/usr/local/etc/pacman-ci.conf
PACMAN_BASE_CONF=/usr/local/etc/pacman-base.conf
PACMAN_WRAPPER=/usr/local/bin/pacman-ci
CONFIG_FILE=/usr/local/etc/makepkg-build.conf
BUILD_ROOT="${BUILD_ROOT:-/work/build}"

# ---------------------------------------------------------------------------
# Validate packages.txt. A dependency MUST be listed above its dependents.
# Cycles cannot be expressed in a linear file, and the check fails early on a
# bad edit instead of halfway through a CI build.
# ---------------------------------------------------------------------------
mapfile -t PACKAGES < <(
    sed -E 's/#.*$//; s/^[[:space:]]+//; s/[[:space:]]+$//' "$ORDER_FILE" | grep -v '^$'
)
[[ ${#PACKAGES[@]} -gt 0 ]] || die "no packages listed in $ORDER_FILE"

for name in "${PACKAGES[@]}"; do
    [[ -f "$SRC_DIR/$name/PKGBUILD" ]] || die "$name is listed in $ORDER_FILE but has no PKGBUILD"
done

declare -A REQUIRES=()
declare -A SEEN=()
line_no=0
while IFS= read -r raw; do
    line_no=$((line_no + 1))
    name="${raw%%#*}"
    name="${name//[[:space:]]/}"
    [[ -n "$name" ]] || continue

    deps=""
    [[ "$raw" == *"# requires:"* ]] && deps="${raw##*# requires:}"
    REQUIRES["$name"]="$deps"
    for dep in $deps; do
        [[ -n "${SEEN[$dep]:-}" ]] || die "$ORDER_FILE:$line_no: '$dep' must be listed before '$name'"
    done
    SEEN["$name"]=1
done < "$ORDER_FILE"
log "Validated build order: ${PACKAGES[*]}"

# Ensure the unprivileged builder user exists early so PKGBUILD evaluation
# never runs as root.
id -u "$BUILD_USER" >/dev/null 2>&1 || useradd -m -s /bin/bash "$BUILD_USER"

read_pkg_versions() {
    local pkgbuild="$1"
    if [[ "$(id -u)" -eq 0 ]]; then
        runuser -u "$BUILD_USER" -- python3 "$SRC_DIR/scripts/package-versions.py" "$pkgbuild"
    else
        python3 "$SRC_DIR/scripts/package-versions.py" "$pkgbuild"
    fi
}

published_artifact_exists() {
    local dir="$1" pkg_name="$2" ver_rel="$3" artifact
    for artifact in "$dir/$pkg_name-$ver_rel-"*.pkg.tar.*; do
        [[ -f "$artifact" && "$artifact" != *.sig ]] && return 0
    done
    return 1
}

# Every package name the source tree intends to publish. Anything published
# outside this set is stale and gets removed below.
declare -A WANTED=()
if [[ -f "$SRC_DIR/scripts/package-versions.py" ]]; then
    for name in "${PACKAGES[@]}"; do
        versions="$(read_pkg_versions "$SRC_DIR/$name/PKGBUILD")"
        while IFS=' ' read -r pkg_name _; do
            [[ -n "$pkg_name" ]] && WANTED["$pkg_name"]=1
        done <<< "$versions"
    done
fi
if [[ -f "$SRC_DIR/scripts/keep-packages.txt" ]]; then
    while IFS= read -r keep_name; do
        [[ -n "$keep_name" && "$keep_name" != \#* ]] && WANTED["$keep_name"]=1
    done < "$SRC_DIR/scripts/keep-packages.txt"
fi

# ---------------------------------------------------------------------------
# Select what to rebuild. Only changes under a listed package directory count;
# CI/script edits do not rebuild packages. A package push rebuilds that package
# and every dependent. Schedule/manual runs (no BASE_SHA) build everything.
# ---------------------------------------------------------------------------
have_base=0
[[ -n "$BASE_SHA" ]] && git -C "$SRC_DIR" cat-file -e "$BASE_SHA^{commit}" 2>/dev/null && have_base=1

declare -A REBUILD=()
BUILD_ALL=0
if [[ "$have_base" -eq 0 ]]; then
    BUILD_ALL=1
    log "No valid BASE_SHA; rebuilding all packages"
else
    while IFS= read -r path; do
        top="${path%%/*}"
        [[ -n "${SEEN[$top]:-}" ]] && REBUILD["$top"]=1
    done < <(git -C "$SRC_DIR" diff --name-only "$BASE_SHA" HEAD --)

    # Self-healing: rebuild anything whose expected version is absent from the
    # published repo. This covers skipped pushes, manual repo edits and any
    # other source/published desync without a full rebuild.
    if [[ -f "$SRC_DIR/scripts/package-versions.py" ]]; then
        for name in "${PACKAGES[@]}"; do
            [[ -n "${REBUILD[$name]:-}" ]] && continue
            versions="$(read_pkg_versions "$SRC_DIR/$name/PKGBUILD")"
            while IFS=' ' read -r pkg_name ver_rel; do
                [[ -n "$pkg_name" ]] || continue
                if ! published_artifact_exists "$SEED_DIR/repo" "$pkg_name" "$ver_rel"; then
                    log "Repair $name: no published $pkg_name $ver_rel"
                    REBUILD["$name"]=1
                    break
                fi
            done <<< "$versions"
        done
    fi

    if [[ "$BUILD_ALL" -eq 0 ]]; then
        # Dependents must be rebuilt when any dependency changes.
        changed=1
        while [[ "$changed" -eq 1 ]]; do
            changed=0
            for name in "${PACKAGES[@]}"; do
                [[ -n "${REBUILD[$name]:-}" ]] && continue
                for dep in ${REQUIRES["$name"]:-}; do
                    if [[ -n "${REBUILD[$dep]:-}" ]]; then
                        REBUILD["$name"]=1
                        changed=1
                        break
                    fi
                done
            done
        done
    fi
fi

if [[ "$BUILD_ALL" -eq 1 ]]; then
    for name in "${PACKAGES[@]}"; do REBUILD["$name"]=1; done
fi

selected=()
for name in "${PACKAGES[@]}"; do
    [[ -n "${REBUILD[$name]:-}" ]] && selected+=("$name")
done
log "Rebuilding ${#selected[@]}/${#PACKAGES[@]} packages: ${selected[*]:-none}"

# ---------------------------------------------------------------------------
# Reuse published artifacts so skipped packages remain in the staged database.
# ---------------------------------------------------------------------------
if [[ -d "$SEED_DIR/repo" ]]; then
    cp -a "$SEED_DIR/repo"/*.pkg.tar.* "$OUT_DIR"/ 2>/dev/null || true
fi

# Never re-seed packages that were deleted in an earlier commit.
if [[ -f "$SRC_DIR/scripts/deleted-packages.txt" ]]; then
    while IFS= read -r old_name; do
        [[ -n "$old_name" && "$old_name" != \#* ]] || continue
        rm -f "$OUT_DIR/$old_name-"*.pkg.tar.*
    done < "$SRC_DIR/scripts/deleted-packages.txt"
fi

# A PKGBUILD deleted in an earlier push must stay purged too. Derive those
# package names from history instead of relying on a hand-maintained denylist.
if [[ -f "$SRC_DIR/scripts/removed-packages.py" ]]; then
    while IFS= read -r old_name; do
        [[ -n "$old_name" ]] || continue
        for artifact in "$OUT_DIR"/*.pkg.tar.*; do
            [[ -e "$artifact" ]] || continue
            pkgname="$(tar -xOf "$artifact" .PKGINFO 2>/dev/null | \
                sed -nE 's/^pkgname = //p' | head -1 || true)"
            [[ "$pkgname" == "$old_name" ]] && rm -f "$artifact" "$artifact.sig"
        done
    done < <(python3 "$SRC_DIR/scripts/removed-packages.py" "$SRC_DIR")
fi

# Drop package artifacts of packages deleted in this push. The database is
# rebuilt from the remaining artifacts, so no repo-remove is needed here.
if [[ "$have_base" -eq 1 ]]; then
    while IFS= read -r dir; do
        [[ -n "$dir" ]] || continue
        [[ -z "${SEEN[$dir]:-}" ]] || continue
        old_pkgbuild="$(git -C "$SRC_DIR" show "$BASE_SHA:$dir/PKGBUILD" 2>/dev/null || true)"
        [[ -n "$old_pkgbuild" ]] || continue
        mapfile -t old_names < <(printf '%s\n' "$old_pkgbuild" | sed -nE 's/^pkgname=(.*)/\1/p' | sed -E 's/^\(|\)$//g')
        for old_name in "${old_names[@]}"; do
            old_name="${old_name//[\" ]/}"
            [[ -n "$old_name" ]] || continue
            rm -f "$OUT_DIR/$old_name-"*.pkg.tar.*
            log "Removed deleted package $old_name"
        done
    done < <(git -C "$SRC_DIR" diff --name-only --diff-filter=D "$BASE_SHA" HEAD -- | cut -d/ -f1 | sort -u)
fi

# Remove published artifacts that no PKGBUILD in this repo produces.
if [[ ${#WANTED[@]} -gt 0 ]]; then
    for artifact in "$OUT_DIR"/*.pkg.tar.*; do
        [[ -e "$artifact" ]] || continue
        pkgname="$(tar -xOf "$artifact" .PKGINFO 2>/dev/null | \
            sed -nE 's/^pkgname = //p' | head -1 || true)"
        if [[ -n "$pkgname" && -z "${WANTED[$pkgname]:-}" ]]; then
            rm -f "$artifact" "$artifact.sig"
            log "Removed unlisted package $pkgname"
        fi
    done
fi

# Rebuild the database from scratch. Every artifact is in $OUT_DIR (seed copy
# plus freshly built packages), so the old database must go first:
# repo-add against an existing db warns "entry already existed" and can retain
# stale entries. Drop the .old backups left by earlier repo-add runs too.
clear_db "$OUT_DIR"

# Align the published checkout with the pruned artifact set before makepkg
# starts resolving dependencies from it.
sync_seed_repo

# ---------------------------------------------------------------------------
# Reproducible timestamps and native package format.
# ---------------------------------------------------------------------------
if [[ -z "${SOURCE_DATE_EPOCH:-}" ]] && git -C "$SRC_DIR" rev-parse --git-dir >/dev/null 2>&1; then
    SOURCE_DATE_EPOCH="$(git -C "$SRC_DIR" log -1 --format=%ct)"
fi
SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-315532800}"
export SOURCE_DATE_EPOCH
export PKGEXT='.pkg.tar.xz'
log "SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH PKGEXT=$PKGEXT"

# ---------------------------------------------------------------------------
# Add pipa-alarm to every pacman config in the container before installing
# anything, so makedepends shipped by our repo are always resolvable. The
# unprivileged builder gets a restricted wrapper for its pacman calls.
# ---------------------------------------------------------------------------
# Put pipa-alarm before the ALARM repositories: pacman gives precedence to
# the first repository containing a package name, regardless of version.
# Appending it would select ALARM's pipewire-audio/pipewire-libcamera over the
# rebuilt pipa split packages and break dependency resolution.
prepend_local_repo() {
    local conf="$1" tmp
    tmp="$(mktemp)"
    awk -v dir="$SEED_DIR/repo" '
        BEGIN { done = 0 }
        /^\[[^]]+\][[:space:]]*$/ {
            if (!done && $0 !~ /^\[options\][[:space:]]*$/) {
                printf "[pipa-alarm]\nSigLevel = Optional TrustAll\nServer = file://%s\n\n", dir
                done = 1
            }
        }
        { print }
        END {
            if (!done)
                printf "\n[pipa-alarm]\nSigLevel = Optional TrustAll\nServer = file://%s\n", dir
        }
    ' "$conf" > "$tmp"
    chmod 0644 "$tmp"
    mv "$tmp" "$conf"
}
cp /etc/pacman.conf "$PACMAN_BASE_CONF"
prepend_local_repo "$PACMAN_BASE_CONF"
cp "$PACMAN_BASE_CONF" /etc/pacman.conf
cp "$PACMAN_BASE_CONF" "$PACMAN_CONF"

pacman-key --init >/dev/null
pacman-key --populate archlinuxarm >/dev/null
pipa_key_fpr="$(gpg --batch --show-keys --with-colons "$SRC_DIR/scripts/pipa-alarm.gpg" | \
    awk -F: '$1 == "fpr" { print $10; exit }')"
[[ -n "$pipa_key_fpr" ]] || die "could not read pipa-alarm key fingerprint"
pacman-key --add "$SRC_DIR/scripts/pipa-alarm.gpg" >/dev/null
pacman-key --lsign-key "$pipa_key_fpr" >/dev/null

pacman -Syu --noconfirm --needed --disable-sandbox \
    base-devel git meson ninja cmake python python-mako glslang \
    wayland-protocols xmlto docbook-xsl kmod inetutils bc uboot-tools dtc \
    squashfs-tools sudo zstd pacman-contrib ccache >/dev/null

cat > "$PACMAN_WRAPPER" <<'EOF'
#!/bin/sh
# Root-only pacman entry point for makepkg. Explicit allowlist: nothing else.
set -eu

CONFIG=/usr/local/etc/pacman-ci.conf
die() { printf 'pacman-ci: %s\n' "$*" >&2; exit 1; }

safe_name() {
    [ -n "$1" ] || return 1
    # grep, not a case bracket: '<' and '>' cannot appear in POSIX sh bracket
    # expressions on every /bin/sh implementation.
    printf '%s' "$1" | LC_ALL=C grep -Eq '^[a-zA-Z0-9@._+><=~-]+$'
}

[ "$#" -ge 1 ] || die 'missing operation'

# The container base kernel conflicts with ours. Resolve virtual kernel deps to
# pipa's packages explicitly, so pacman never picks a generic linux provider.
args="$*"
set --
for arg in $args; do
    case "$arg" in
        linux) arg=linux-pipa ;;
        linux-headers) arg=linux-pipa-headers ;;
        mkbootimg) arg=mkbootimg-pipa ;;
    esac
    set -- "$@" "$arg"
done

# makepkg puts global flags before the operation:
#   pacman-ci --noconfirm -S --asdeps <pkgs>
# Locate the operation anywhere in argv; validate every token; preserve order.
op=''
for arg do
    case "$arg" in
        -Q|--query|-Qq|-Qi|--query-info|-Qe|-T|--deptest|-S|--sync)
            [ -z "$op" ] || die 'multiple operations'
            op="$arg"
            ;;
        --noconfirm|--asdeps|--needed|--noprogressbar|--quiet|-q|--disable-sandbox)
            ;;
        -*)
            die "option not allowed: $arg"
            ;;
        *)
            safe_name "$arg" || die "invalid package name: $arg"
            ;;
    esac
done
[ -n "$op" ] || die 'missing operation'

case "$op" in
    -S|--sync)
        confirm=0 asdeps=0
        for arg do
            case "$arg" in
                --noconfirm) confirm=1 ;;
                --asdeps) asdeps=1 ;;
            esac
        done
        [ "$confirm" -eq 1 ] && [ "$asdeps" -eq 1 ] || \
            die '-S requires --noconfirm --asdeps'
        ;;
esac

exec /usr/bin/pacman --config "$CONFIG" --disable-sandbox "$@"
EOF
chmod 755 "$PACMAN_WRAPPER"

cp /etc/makepkg.conf "$CONFIG_FILE"
cat >> "$CONFIG_FILE" <<EOF

PACMAN="$PACMAN_WRAPPER"
PACMAN_AUTH=sudo
PKGEXT=".pkg.tar.xz"
BUILDENV=(!distcc color ccache check !sign)
CCACHE_DIR="$CCACHE_DIR"
MAKEFLAGS="-j$(nproc)"
# SRCDEST defaults to the build dir, so noextract sources (the fexsysroot
# *.pkg.tar.zst) land beside the built packages and get published as if they
# were repo artifacts. Keep downloads in their own directory.
SRCDEST="$BUILD_ROOT/sources"
EOF

install -d -m 755 /etc/sudoers.d
printf '%s ALL=(root) NOPASSWD: %s\n' "$BUILD_USER" "$PACMAN_WRAPPER" > /etc/sudoers.d/"$BUILD_USER"
chmod 440 /etc/sudoers.d/"$BUILD_USER"

rm -rf "$BUILD_ROOT"
mkdir -p "$BUILD_ROOT" "$BUILD_ROOT/sources"
mkdir -p "$CCACHE_DIR"
chown -R "$BUILD_USER":"$BUILD_USER" "$BUILD_ROOT" "$OUT_DIR" "$CCACHE_DIR"

declare -A FAILED=()
built=0 failed=0 skipped=0

for name in "${PACKAGES[@]}"; do
    srcdir="$SRC_DIR/$name"
    pkgdir="$BUILD_ROOT/$name"

    if [[ -z "${REBUILD[$name]:-}" ]]; then
        log "SKIP $name (unchanged)"
        skipped=$((skipped + 1))
        continue
    fi

    skip_dependency=""
    for dep in ${REQUIRES["$name"]:-}; do
        [[ -n "${FAILED[$dep]:-}" ]] && skip_dependency="$dep"
    done
    if [[ -n "$skip_dependency" ]]; then
        log "SKIP $name (dependency $skip_dependency failed)"
        FAILED["$name"]=1
        failed=$((failed + 1))
        continue
    fi

    # Hide old versions from dependency resolution while building. Keep the
    # staged copy as a fallback: if the rebuild fails, the published artifact
    # must stay available instead of disappearing from the repo.
    versions="$(read_pkg_versions "$srcdir/PKGBUILD")"
    mapfile -t old_names < <(printf '%s\n' "$versions" | awk '{print $1}')
    for old_name in "${old_names[@]}"; do
        [[ -n "$old_name" ]] && remove_artifacts_by_name "$SEED_DIR/repo" "$old_name"
    done
    refresh_seed_db

    log "Building $name"
    cp -a "$srcdir" "$pkgdir"
    chown -R "$BUILD_USER":"$BUILD_USER" "$pkgdir"

    # -p selects an alternate PKGBUILD; --config selects makepkg.conf.
    if runuser -u "$BUILD_USER" -- env \
        PKGEXT="$PKGEXT" \
        SOURCE_DATE_EPOCH="$SOURCE_DATE_EPOCH" \
        MAKEFLAGS="-j$(nproc)" \
        CCACHE_DIR="$CCACHE_DIR" \
        bash -c "cd '$pkgdir' && makepkg --config '$CONFIG_FILE' -s --noconfirm --skippgpcheck --nocheck"; then
        for old_name in "${old_names[@]}"; do
            old_name="${old_name//[\" ]/}"
            [[ -n "$old_name" ]] && remove_artifacts_by_name "$OUT_DIR" "$old_name"
        done
        for artifact in "$pkgdir"/*.pkg.tar.*; do
            [[ -e "$artifact" ]] || continue
            mv -f "$artifact" "$OUT_DIR"/
            log "  -> $(basename "$artifact")"
        done
        sync_seed_repo
        built=$((built + 1))
    else
        log "FAILED $name (keeping previously published artifacts)" >&2
        FAILED["$name"]=1
        failed=$((failed + 1))
        sync_seed_repo
    fi
    rm -rf "$pkgdir"
done

# ---------------------------------------------------------------------------
# Sign every published artifact. makepkg builds with !sign, but clients use
# SigLevel = Required, so each package needs a valid .sig next to it.
# ---------------------------------------------------------------------------
# Drop orphan signatures left from a seed where the tarball was missing.
for sig in "$OUT_DIR"/*.sig; do
    [[ -e "$sig" ]] || continue
    [[ -e "${sig%.sig}" ]] || rm -f "$sig"
done
if [[ -n "${REPO_SIGN_KEY:-}" ]]; then
    for artifact in "$OUT_DIR"/*.pkg.tar.xz; do
        [[ -e "$artifact" ]] || continue
        if [[ -f "$artifact.sig" ]] && gpg --batch --verify "$artifact.sig" "$artifact" >/dev/null 2>&1; then
            continue
        fi
        gpg --batch --yes --detach-sign -u "$REPO_SIGN_KEY" "$artifact" ||
            die "failed to sign $(basename "$artifact")"
    done
fi

# Stage the public key beside the repo db. Deployment rsyncs REPO_DIR with
# --delete, so clients can fetch /repo/pipa-alarm.gpg only if it is staged.
install -m644 "$SRC_DIR/scripts/pipa-alarm.gpg" "$OUT_DIR/pipa-alarm.gpg"

# ---------------------------------------------------------------------------
# Refresh the pacman database from the staged artifacts.
# ---------------------------------------------------------------------------
rebuild_db "$OUT_DIR"

log "Built $built, skipped $skipped, failed $failed"
if [[ "$failed" -gt 0 ]]; then
    # Keep staged artifacts for upload/debugging, but let the workflow skip
    # publishing the package repo while reporting the failed packages.
    printf '%s\n' "${!FAILED[@]}" | sort > "$OUT_DIR/.build-failures"
    log "Failed packages: $(tr '\n' ' ' < "$OUT_DIR/.build-failures")"
fi
exit 0
