#!/usr/bin/env bash
# Verify kernel PKGBUILD package() installs one kernel folder and only the pipa DTB.
# Runs package() with stubbed make; no kernel compilation or device access.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp/opencode}/kernel-pkg-test.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

assert_eq() {
    local label="$1" expected="$2" actual="$3"
    if [[ "$expected" == "$actual" ]]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'FAIL %s: expected <%s>, got <%s>\n' "$label" "$expected" "$actual" >&2
    fi
}

assert_file() {
    local label="$1" file="$2"
    if [[ -s "$file" ]]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'FAIL %s: missing or empty %s\n' "$label" "$file" >&2
    fi
}

mkdir -p "$TMP/bin"
cat > "$TMP/bin/make" <<'EOF'
#!/usr/bin/env bash
# Stub modules_install only; record all make invocations.
printf '%s\n' "$*" >> "${KERNEL_PKG_LOG}"
for arg in "$@"; do
    case "$arg" in
        INSTALL_MOD_PATH=*)
            modpath="${arg#INSTALL_MOD_PATH=}"
            kver="$(<"$KERNEL_PKG_SRC/version")"
            mkdir -p "$modpath/lib/modules/$kver"
            ln -sfn /usr/src/linux "$modpath/lib/modules/$kver/build"
            ;;
    esac
done
EOF
chmod +x "$TMP/bin/make"
export PATH="$TMP/bin:$PATH"

check_kernel() {
    local pkgbase="$1" pkgrel="$2"
    local dir="$TMP/$pkgbase"
    local srcdir="$dir/linux-7.4" pkgdir="$dir/pkg"
    local kver="7.4.0-${pkgrel}-${pkgbase#linux}"
    mkdir -p "$srcdir/arch/arm64/boot/dts/qcom" "$pkgdir"
    printf 'kernel\n' > "$srcdir/arch/arm64/boot/Image"
    printf 'kernel.gz\n' > "$srcdir/arch/arm64/boot/Image.gz"
    printf 'dtb\n' > "$srcdir/arch/arm64/boot/dts/qcom/sm8250-xiaomi-pipa.dtb"
    printf 'root=PARTLABEL=userdata rw\n' > "$srcdir/cmdline.txt"
    cp "$REPO_ROOT/$pkgbase/linux-pipa.preset" "$srcdir/linux-pipa.preset"
    printf '%s\n' "$kver" > "$srcdir/version"

    export KERNEL_PKG_LOG="$dir/make.log"
    export KERNEL_PKG_SRC="$srcdir"
    (
        cd "$dir" || exit 1
        # shellcheck disable=SC1090
        source "$REPO_ROOT/$pkgbase/PKGBUILD"
        _package
    )

    assert_file "$pkgbase: Image" "$pkgdir/boot/$pkgbase/Image"
    assert_file "$pkgbase: Image.gz" "$pkgdir/boot/$pkgbase/Image.gz"
    assert_file "$pkgbase: pipa DTB" "$pkgdir/boot/$pkgbase/dtbs/qcom/sm8250-xiaomi-pipa.dtb"
    assert_file "$pkgbase: cmdline.txt" "$pkgdir/boot/$pkgbase/cmdline.txt"
    assert_file "$pkgbase: .kernel-release" "$pkgdir/boot/$pkgbase/.kernel-release"
    assert_eq "$pkgbase: .kernel-release value" "$kver" "$(<"$pkgdir/boot/$pkgbase/.kernel-release")"
    assert_file "$pkgbase: preset" "$pkgdir/etc/mkinitcpio.d/$pkgbase.preset"
    assert_eq "$pkgbase: preset image" "default_image=\"/boot/$pkgbase/initramfs.img\"" \
        "$(grep '^default_image=' "$pkgdir/etc/mkinitcpio.d/$pkgbase.preset")"
    assert_eq "$pkgbase: exactly one DTB" "1" "$(find "$pkgdir/boot" -name '*.dtb' | wc -l)"
    assert_eq "$pkgbase: no flat boot files" "0" \
        "$(find "$pkgdir/boot" -maxdepth 1 -type f | wc -l)"
    assert_eq "$pkgbase: no whole-tree dtbs_install" "0" \
        "$(grep -c 'dtbs_install' "$KERNEL_PKG_LOG" || true)"
    assert_eq "$pkgbase: single DTB build target" "1" \
        "$(grep -c 'make .*DTC_FLAGS="-@" qcom/sm8250-xiaomi-pipa.dtb' "$REPO_ROOT/$pkgbase/PKGBUILD")"
}

check_kernel linux-pipa 9
check_kernel linux-pipa-dev 10

assert_eq "build-kernel-cross: single DTB target" "1" \
    "$(grep -c 'DTC_FLAGS="-@" Image Image.gz qcom/sm8250-xiaomi-pipa.dtb modules' \
        "$REPO_ROOT/scripts/build-kernel-cross.sh")"

printf 'Passed: %d, Failed: %d\n' "$PASS" "$FAIL"
(( FAIL == 0 ))
