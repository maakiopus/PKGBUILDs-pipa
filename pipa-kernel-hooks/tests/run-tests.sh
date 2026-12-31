#!/usr/bin/env bash
# Test suite for pipa-kernel-hooks/pipa-boot-update.
# Uses a fake /boot tree and stubbed boot tools; never touches a real device.
#
# Usage: bash pipa-kernel-hooks/tests/run-tests.sh

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SCRIPT="$REPO_ROOT/pipa-kernel-hooks/pipa-boot-update"
TETO_SCRIPT="$REPO_ROOT/teto-boot/teto-config-update"
TEMPLATE="$REPO_ROOT/teto-boot/teto.cfg"
export PIPA_TETO_CONFIG_UPDATE="$TETO_SCRIPT"
export PIPA_TETO_AVAILABLE=1
export PIPA_UBOOT_AVAILABLE=1
TMP="$(mktemp -d "${TMPDIR:-/tmp/opencode}/pipa-boot-update-test.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

BOOT="$TMP/boot"
BIN="$TMP/bin"
LOG="$TMP/log"
mkdir -p "$BOOT/teto" "$BIN" "$LOG"
export PIPA_BOOT_ROOT="$BOOT"
export PIPA_TETO_CFG="$BOOT/teto/teto.cfg"
export PIPA_TETO_TEMPLATE="$TEMPLATE"
export PIPA_AUTOFLASH_FILE="$BOOT/.autoflash"
export PIPA_CMDLINE_FILE="$TMP/cmdline"
export PATH="$BIN:$PATH"
: > "$PIPA_CMDLINE_FILE"

cat > "$BIN/mkbootimg_pipa" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
kernel="" ramdisk="" cmdline="" out=""
while (( $# )); do
    case "$1" in
        --kernel) kernel="$2"; shift 2 ;;
        --ramdisk) ramdisk="$2"; shift 2 ;;
        --cmdline) cmdline="$2"; shift 2 ;;
        -o) out="$2"; shift 2 ;;
        *) shift ;;
    esac
done
[[ -s "$kernel" && -s "$ramdisk" && -n "$cmdline" ]] || exit 1
printf '%s\n' "$cmdline" > "${PIPA_TEST_LOG}/cmdline"
printf '%s\n' "$(sha256sum "$kernel" | cut -c1-12)" > "$out"
EOF

cat > "$BIN/qbootctl" <<'EOF'
#!/usr/bin/env bash
echo "Active slot: _a"
EOF

cat > "$BIN/blkid" <<'EOF'
#!/usr/bin/env bash
echo '/dev/mockboot_a: LABEL="boot_a"'
echo '/dev/mockboot_b: LABEL="boot_b"'
EOF

cat > "$BIN/dd" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$*" > "${PIPA_TEST_LOG}/dd"
EOF

cat > "$BIN/sync" <<'EOF'
#!/bin/sh
exit 0
EOF

cat > "$BIN/sudo" <<'EOF'
#!/bin/sh
exec "$@"
EOF

cat > "$BIN/uname" <<'EOF'
#!/bin/sh
if [[ "$1" == "-r" ]]; then
    printf '%s\n' "${PIPA_TEST_UNAME_R:-7.4.0-9-pipa}"
    exit 0
fi
exec /usr/bin/uname "$@"
EOF

chmod +x "$BIN"/*
export PIPA_TEST_LOG="$LOG"

PASS=0
FAIL=0

reset_state() {
    rm -rf "$BOOT" "$LOG"
    mkdir -p "$BOOT/teto" "$LOG"
    : > "$PIPA_CMDLINE_FILE"
}

make_kernel() {
    local id="$1" kver="$2" tag="$3"
    local dir="$BOOT/$id"
    mkdir -p "$dir/dtbs/qcom"
    printf '%s\n' "$tag" > "$dir/Image.gz"
    printf '%s\n' "$tag" > "$dir/Image"
    printf '%s\n' "$tag" > "$dir/dtbs/qcom/sm8250-xiaomi-pipa.dtb"
    printf '%s\n' "$tag-initrd" > "$dir/initramfs.img"
    printf 'root=PARTLABEL=userdata rw %s\n' "$tag" > "$dir/cmdline.txt"
    printf '%s\n' "$kver" > "$dir/.kernel-release"
}

kernel_hash() {
    local id="$1"
    ( cat "$BOOT/$id/Image.gz"; cat "$BOOT/$id/dtbs/qcom/sm8250-xiaomi-pipa.dtb" ) \
        | sha256sum | cut -c1-12
}

assert_eq() {
    local label="$1" expected="$2" actual="$3"
    if [[ "$expected" == "$actual" ]]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'FAIL %s: expected <%s>, got <%s>\n' "$label" "$expected" "$actual" >&2
    fi
}

assert_contains() {
    local label="$1" file="$2" needle="$3"
    if [[ -f "$file" ]] && grep -Fq -- "$needle" "$file"; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'FAIL %s: <%s> missing from %s\n' "$label" "$needle" "$file" >&2
    fi
}

assert_not_contains() {
    local label="$1" file="$2" needle="$3"
    if [[ ! -f "$file" ]] || ! grep -Fq -- "$needle" "$file"; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'FAIL %s: <%s> unexpectedly present in %s\n' "$label" "$needle" "$file" >&2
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

assert_no_file() {
    local label="$1" file="$2"
    if [[ ! -e "$file" ]]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'FAIL %s: unexpected %s\n' "$label" "$file" >&2
    fi
}

run_hook() {
    bash "$SCRIPT" "$@"
}

# 1. Single kernel, no teto, no .autoflash: build boot.img, skip flashing.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
out="$(run_hook)"
assert_eq 'single: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_eq 'single: boot.img hash' "$(kernel_hash linux-pipa)" "$(cat "$BOOT/boot.img")"
assert_contains 'single: cmdline' "$LOG/cmdline" 'root=PARTLABEL=userdata rw pipa-stable'
assert_no_file 'single: no teto.cfg' "$PIPA_TETO_CFG"

# 2. Legacy .autoflash containing only slot letter.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_contains 'legacy autoflash: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

# 3. New .autoflash with kernel + slot.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'kernel=linux-pipa\nslot=b\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_contains 'new autoflash: dd target' "$LOG/dd" 'of=/dev/mockboot_b'

# 4. Teto config sync is idempotent.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
run_hook >/dev/null
first="$(<"$PIPA_TETO_CFG")"
mtime1="$(stat -c %Y.%y "$PIPA_TETO_CFG")"
run_hook >/dev/null
second="$(<"$PIPA_TETO_CFG")"
mtime2="$(stat -c %Y.%y "$PIPA_TETO_CFG")"
assert_eq 'teto: content unchanged' "$first" "$second"
assert_eq 'teto: mtime unchanged' "$mtime1" "$mtime2"
assert_contains 'teto: default' "$PIPA_TETO_CFG" 'default arch'
assert_contains 'teto: per-kernel image' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa/Image'
assert_eq 'teto: no flash' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 5. Two kernels: teto active, second entry added, no slot flash.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
echo 'bootloader=teto root=PARTLABEL=userdata' > "$PIPA_CMDLINE_FILE"
printf 'slot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_contains 'multi teto: dev entry' "$PIPA_TETO_CFG" 'entry arch-dev'
assert_contains 'multi teto: dev image' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa-dev/Image'
assert_contains 'multi teto: default preserved' "$PIPA_TETO_CFG" 'default arch'
assert_eq 'multi teto: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 6. Two kernels: non-interactive picks primary from .autoflash and updates teto default.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa-dev\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'primary: boot.img from dev' "$(kernel_hash linux-pipa-dev)" "$(cat "$BOOT/boot.img")"
assert_eq 'primary: teto default follows primary' 'default arch-dev' "$(head -n1 "$PIPA_TETO_CFG")"
assert_contains 'primary: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

# 7. Two kernels: .autoflash selects primary without prompting, even on a TTY.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa-dev\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
python3 - "$SCRIPT" "$TMP/tty.out" <<'PY'
import os, pty, subprocess, sys
script, outpath = sys.argv[1], sys.argv[2]
master, slave = pty.openpty()
p = subprocess.Popen(["bash", script], stdin=slave, stdout=subprocess.PIPE,
                     stderr=subprocess.STDOUT, close_fds=True)
os.close(slave)
try:
    out, _ = p.communicate(timeout=5)
except subprocess.TimeoutExpired:
    p.kill()
    out, _ = p.communicate()
    raise SystemExit("hook waited for input")
finally:
    os.close(master)
open(outpath, "wb").write(out)
assert p.returncode == 0, out.decode(errors="replace")
PY
assert_contains 'tty: pointer' "$TMP/tty.out" "Multiple kernels installed; using 'linux-pipa-dev'"
assert_contains 'tty: autoflash pointer' "$TMP/tty.out" 'set kernel= in'
assert_not_contains 'tty: no prompt' "$TMP/tty.out" 'Enter kernel number'
assert_contains 'tty: kernel in .autoflash' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_contains 'tty: slot preserved' "$PIPA_AUTOFLASH_FILE" 'slot=a'
assert_contains 'tty: teto default' "$PIPA_TETO_CFG" 'default arch-dev'
assert_eq 'tty: boot.img hash' "$(kernel_hash linux-pipa-dev)" "$(cat "$BOOT/boot.img")"
assert_contains 'tty: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

# 8. Custom teto entries and settings are preserved.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cat > "$PIPA_TETO_CFG" <<'EOF'
default android
timeout 5
pass_fbcon_rotate 1

# pipa-kernel-hooks:linux-pipa
entry arch
  title Arch Linux
  kernel LABEL=arch_rootfs:/boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline LABEL=arch_rootfs:/boot/cmdline.txt

entry android
  title Android

entry custom
  title My Custom Entry
  kernel LABEL=custom:/boot/custom/Image
  initrd LABEL=custom:/boot/custom/initramfs.img
  dtb    LABEL=custom:/boot/custom/dtb.dtb
EOF
run_hook >/dev/null
assert_contains 'custom: default preserved' "$PIPA_TETO_CFG" 'default android'
assert_contains 'custom: timeout preserved' "$PIPA_TETO_CFG" 'timeout 5'
assert_contains 'custom: pass_fbcon_rotate preserved' "$PIPA_TETO_CFG" 'pass_fbcon_rotate 1'
assert_contains 'custom: entry preserved' "$PIPA_TETO_CFG" 'title My Custom Entry'
assert_contains 'custom: legacy arch upgraded' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa/Image'
assert_contains 'custom: new kernel added' "$PIPA_TETO_CFG" 'entry arch-dev'
assert_eq 'custom: single android entry' '1' "$(grep -c '^entry android$' "$PIPA_TETO_CFG")"
assert_eq 'custom: single arch entry' '1' "$(grep -c '^entry arch$' "$PIPA_TETO_CFG")"
assert_eq 'custom: single managed marker' '1' "$(grep -c '^# pipa-kernel-hooks:linux-pipa$' "$PIPA_TETO_CFG")"

# 9. Removed kernel: managed entry dropped, stale managed default falls back.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'default arch-dev\n' > "$PIPA_TETO_CFG"
rm -rf "$BOOT/linux-pipa-dev"
run_hook >/dev/null
assert_not_contains 'removal: no arch-dev' "$PIPA_TETO_CFG" 'entry arch-dev'
assert_contains 'removal: default fallback' "$PIPA_TETO_CFG" 'default arch'

# 10. Legacy flat /boot layout still works.
reset_state
mkdir -p "$BOOT/dtbs/qcom"
printf 'legacy\n' > "$BOOT/Image.gz"
printf 'legacy\n' > "$BOOT/Image"
printf 'legacy\n' > "$BOOT/dtbs/qcom/sm8250-xiaomi-pipa.dtb"
printf 'legacy\n' > "$BOOT/initramfs.img"
printf 'root=PARTLABEL=userdata rw legacy\n' > "$BOOT/cmdline.txt"
printf '7.4.0-9-pipa\n' > "$BOOT/.kernel-release"
run_hook >/dev/null
assert_eq 'legacy: boot.img hash' "$(cat "$BOOT/Image.gz" "$BOOT/dtbs/qcom/sm8250-xiaomi-pipa.dtb" | sha256sum | cut -c1-12)" "$(cat "$BOOT/boot.img")"

# 11. Kernel-only autoflash does not implicitly enable slot flashing.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'kernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook > "$TMP/primary-only.out"
assert_eq 'primary-only: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_contains 'primary-only: hint printed' "$TMP/primary-only.out" 'Automatic flashing skipped'

# 12. Missing initramfs fails cleanly.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
rm "$BOOT/linux-pipa/initramfs.img"
if run_hook >"$TMP/err" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL missing initramfs: expected failure\n' >&2
else
    assert_contains 'missing initramfs: error message' "$TMP/err" "missing initramfs.img for 'linux-pipa'"
fi

# 13. Empty .autoflash keeps legacy auto-flashing enabled without prompting.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
: > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/empty.out" 2>&1
assert_contains 'legacy empty autoflash: pointer' "$TMP/empty.out" "using 'linux-pipa'"
assert_contains 'legacy empty autoflash: dd target' "$LOG/dd" 'of=/dev/mockboot_a'
assert_eq 'legacy empty autoflash: boot.img hash' "$(kernel_hash linux-pipa)" "$(cat "$BOOT/boot.img")"

# 14. Never mix a per-kernel root with legacy flat files.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
rm "$BOOT/linux-pipa-dev/initramfs.img"
printf 'legacy\n' > "$BOOT/initramfs.img"
printf 'kernel=linux-pipa-dev\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
if run_hook >"$TMP/mixed.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL mixed roots: expected failure\n' >&2
else
    assert_contains 'mixed roots: error message' "$TMP/mixed.out" "missing initramfs.img for 'linux-pipa-dev'"
    assert_no_file 'mixed roots: no boot.img' "$BOOT/boot.img"
    assert_no_file 'mixed roots: no dd' "$LOG/dd"
fi

# 15. Migrate customized legacy cmdline.txt.pacsave into the kernel folder once.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'root=PARTLABEL=userdata rw video=DSI-1:panel_orientation=normal\n' > "$BOOT/cmdline.txt.pacsave"
printf 'root=PARTLABEL=userdata rw\n' > "$BOOT/cmdline.txt"
printf 'slot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_contains 'cmdline migration: new folder' "$BOOT/linux-pipa/cmdline.txt" 'panel_orientation=normal'
assert_contains 'cmdline migration: boot.img cmdline' "$LOG/cmdline" 'panel_orientation=normal'
assert_no_file 'cmdline migration: legacy removed' "$BOOT/cmdline.txt"
assert_no_file 'cmdline migration: pacsave removed' "$BOOT/cmdline.txt.pacsave"
# A later run must not clobber edits made to the new path.
printf 'root=PARTLABEL=userdata rw panel_orientation=upside_down\n' > "$BOOT/linux-pipa/cmdline.txt"
run_hook >/dev/null
assert_contains 'cmdline migration: later edits kept' "$LOG/cmdline" 'panel_orientation=upside_down'

# 16. Legacy bare kernel line migrates to key=value without prompting.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'stale bare line removed' $'slot=a\nkernel=linux-pipa' "$(<"$PIPA_AUTOFLASH_FILE")"
run_hook >/dev/null
assert_eq 'stale bare line: next run uses migrated primary' "$(kernel_hash linux-pipa)" "$(cat "$BOOT/boot.img")"

# 17. Managed entries keep user-edited title/description while paths are refreshed.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 7

# pipa-kernel-hooks:linux-pipa
entry arch
  title My Custom Arch
  description Custom description
  kernel LABEL=arch_rootfs:/boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline LABEL=arch_rootfs:/boot/cmdline.txt

entry android
  title Android
EOF
run_hook >/dev/null
assert_contains 'managed title preserved' "$PIPA_TETO_CFG" '  title My Custom Arch'
assert_contains 'managed description preserved' "$PIPA_TETO_CFG" '  description Custom description'
assert_contains 'managed paths refreshed' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa/Image'
assert_contains 'managed timeout preserved' "$PIPA_TETO_CFG" 'timeout 7'
assert_eq 'managed entry count' '2' "$(grep -c '^entry ' "$PIPA_TETO_CFG")"
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
run_hook >/dev/null
assert_eq 'managed second run unchanged' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"

# 18. Install hook triggers on kernel and teto-boot changes.
assert_contains 'hook triggers on teto-boot' "$REPO_ROOT/pipa-kernel-hooks/91-install-kernel.hook" 'Target = teto-boot'
assert_contains 'hook triggers on teto.cfg install' "$REPO_ROOT/pipa-kernel-hooks/91-install-kernel.hook" 'Target = boot/teto/teto.cfg'

# 19. Flat /boot layout keeps flat teto.cfg paths (no nonexistent kernel folder).
reset_state
mkdir -p "$BOOT/dtbs/qcom" "$BOOT/teto"
printf 'legacy\n' > "$BOOT/Image.gz"
printf 'legacy\n' > "$BOOT/Image"
printf 'legacy\n' > "$BOOT/dtbs/qcom/sm8250-xiaomi-pipa.dtb"
printf 'legacy\n' > "$BOOT/initramfs.img"
printf 'root=PARTLABEL=userdata rw legacy\n' > "$BOOT/cmdline.txt"
printf '7.4.0-9-pipa\n' > "$BOOT/.kernel-release"
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 0

# pipa-kernel-hooks:linux-pipa
entry arch
  title Arch Linux
  kernel LABEL=arch_rootfs:/boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline LABEL=arch_rootfs:/boot/cmdline.txt

entry android
  title Android
EOF
run_hook >/dev/null
assert_contains 'flat layout: flat kernel path kept' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/Image'
assert_not_contains 'flat layout: no folder path' "$PIPA_TETO_CFG" '/boot/linux-pipa/Image'

# 20. Custom partition spec in managed entry is preserved.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 0

# pipa-kernel-hooks:linux-pipa
entry arch
  title Arch Linux
  kernel PARTLABEL=cust:/boot/Image
  initrd PARTLABEL=cust:/boot/initramfs.img
  dtb    PARTLABEL=cust:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline PARTLABEL=cust:/boot/cmdline.txt

entry android
  title Android
EOF
run_hook >/dev/null
assert_contains 'partition spec: preserved' "$PIPA_TETO_CFG" 'PARTLABEL=cust:/boot/linux-pipa/Image'
assert_contains 'partition spec: initrd' "$PIPA_TETO_CFG" 'PARTLABEL=cust:/boot/linux-pipa/initramfs.img'

# 21. Refuse auto-flashing boot_b when teto is installed (non-teto boot).
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'slot=b\n' > "$PIPA_AUTOFLASH_FILE"
if run_hook >"$TMP/protect.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL boot_b protection: expected refusal\n' >&2
else
    assert_contains 'boot_b protection: error' "$TMP/protect.out" 'refusing to auto-flash boot_b'
    assert_no_file 'boot_b protection: no dd' "$LOG/dd"
fi

# 22. Missing template under active teto still creates a valid default cfg.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
echo 'bootloader=teto' > "$PIPA_CMDLINE_FILE"
export PIPA_TETO_TEMPLATE="$TMP/nonexistent-template.cfg"
run_hook >/dev/null
assert_file 'fallback teto.cfg created' "$PIPA_TETO_CFG"
assert_contains 'fallback teto.cfg: default' "$PIPA_TETO_CFG" 'default arch'
assert_contains 'fallback teto.cfg: kernel' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa/Image'
assert_contains 'fallback teto.cfg: android' "$PIPA_TETO_CFG" 'entry android'
export PIPA_TETO_TEMPLATE="$TEMPLATE"

# 23. 8-entry overflow fails loudly instead of silently keeping stale paths.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
{
    printf 'default arch\ntimeout 0\n\n'
    for i in $(seq 1 8); do
        printf 'entry custom%d\n  title Custom %d\n  kernel LABEL=arch_rootfs:/teto/c%d/Image\n  initrd LABEL=arch_rootfs:/teto/c%d/initrd\n  dtb LABEL=arch_rootfs:/teto/c%d/dtb\n\n' \
            "$i" "$i" "$i" "$i" "$i"
    done
} > "$PIPA_TETO_CFG"
if run_hook >"$TMP/overflow.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL 8-entry overflow: expected failure\n' >&2
else
    assert_contains '8-entry overflow: error' "$TMP/overflow.out" 'exceed teto limit of 8'
fi

# 24. Stale managed default follows the selected primary; removed default falls back.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'default arch-dev\n' > "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'managed default follows primary' 'default arch' "$(head -n1 "$PIPA_TETO_CFG")"
rm -rf "$BOOT/linux-pipa-dev"
run_hook >/dev/null
assert_contains 'removed kernel default fallback' "$PIPA_TETO_CFG" 'default arch'

# 25. Stale managed kernel defaults (e.g. old test entry) follow the primary.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-test 7.4.0-10-pipa-test pipa-test
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'default arch-test\n' > "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'old managed default follows primary' 'default arch' "$(head -n1 "$PIPA_TETO_CFG")"
assert_contains 'extra kernel entry added' "$PIPA_TETO_CFG" 'entry arch-test'
assert_contains 'extra kernel entry path' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa-test/Image'

# 26. Legacy single-character slot .autoflash auto-migrates to key=value.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'b\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'legacy migrate: format' $'kernel=linux-pipa\nslot=b' "$(<"$PIPA_AUTOFLASH_FILE")"
assert_contains 'legacy migrate: dd target' "$LOG/dd" 'of=/dev/mockboot_b'
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
run_hook >/dev/null
assert_eq 'legacy migrate: idempotent' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"

# 27. Legacy bare kernel-name entry migrates without enabling auto-flash.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
printf 'linux-pipa-dev\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'legacy kernel migrate: format' 'kernel=linux-pipa-dev' "$(<"$PIPA_AUTOFLASH_FILE")"
assert_no_file 'legacy kernel migrate: no dd' "$LOG/dd"

# 28. Custom user entry with a managed id is preserved, no duplicate or override.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 9

entry arch
  title My Custom Arch
  kernel LABEL=arch_rootfs:/boot/custom/Image
  initrd LABEL=arch_rootfs:/boot/custom/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/custom/dtb.dtb
  cmdline LABEL=arch_rootfs:/boot/custom/cmdline.txt

entry android
  title Android
EOF
run_hook >"$TMP/custom.out" 2>&1
assert_eq 'custom id: single arch entry' '1' "$(grep -c '^entry arch$' "$PIPA_TETO_CFG")"
assert_contains 'custom id: custom path kept' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/custom/Image'
assert_contains 'custom id: custom title kept' "$PIPA_TETO_CFG" '  title My Custom Arch'
assert_contains 'custom id: timeout kept' "$PIPA_TETO_CFG" 'timeout 9'
assert_eq 'custom id: no managed marker' '0' "$(grep -c '^# pipa-kernel-hooks:' "$PIPA_TETO_CFG")"

# 29. Duplicate managed entries for one kernel collapse to one.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 0

# pipa-kernel-hooks:linux-pipa
entry arch
  title Arch Linux
  kernel LABEL=arch_rootfs:/boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline LABEL=arch_rootfs:/boot/cmdline.txt

# pipa-kernel-hooks:linux-pipa
entry arch
  title Arch Linux Duplicate
  kernel LABEL=arch_rootfs:/boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline LABEL=arch_rootfs:/boot/cmdline.txt

entry android
  title Android
EOF
run_hook >/dev/null
assert_eq 'dup managed: single arch entry' '1' "$(grep -c '^entry arch$' "$PIPA_TETO_CFG")"
assert_eq 'dup managed: single marker' '1' "$(grep -c '^# pipa-kernel-hooks:linux-pipa$' "$PIPA_TETO_CFG")"

# 30. Sanity check rejects a kernel entry whose Image file is missing.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
rm "$BOOT/linux-pipa/Image"
cp "$TEMPLATE" "$PIPA_TETO_CFG"
if run_hook >"$TMP/sanity.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL sanity check: expected failure\n' >&2
else
    assert_contains 'sanity check: missing Image error' "$TMP/sanity.out" "missing file for 'arch' kernel: /boot/linux-pipa/Image"
    assert_eq 'sanity check: config untouched' "$(cat "$TEMPLATE")" "$(cat "$PIPA_TETO_CFG")"
fi

# 31. Interactive TTY hook with multiple kernels exits without prompting.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
echo 'bootloader=teto' > "$PIPA_CMDLINE_FILE"
python3 - "$SCRIPT" "$TMP/prompt.out" <<'PY'
import os, pty, subprocess, sys
script, outpath = sys.argv[1], sys.argv[2]
master, slave = pty.openpty()
p = subprocess.Popen(["bash", script], stdin=slave, stdout=subprocess.PIPE,
                     stderr=subprocess.STDOUT, close_fds=True)
os.close(slave)
try:
    out, _ = p.communicate(timeout=5)
except subprocess.TimeoutExpired:
    p.kill()
    p.communicate()
    raise SystemExit("hook waited for input")
finally:
    os.close(master)
open(outpath, "wb").write(out)
assert p.returncode == 0, out.decode(errors="replace")
PY
assert_contains 'tty hook: kernel selected' "$TMP/prompt.out" "using 'linux-pipa'"
assert_contains 'tty hook: autoflash pointer' "$TMP/prompt.out" 'set kernel= in'
assert_not_contains 'tty hook: no prompt' "$TMP/prompt.out" 'Enter kernel number'
assert_not_contains 'tty hook: no long explanation' "$TMP/prompt.out" 'Why:'
assert_eq 'tty hook: default kept' 'default arch' "$(head -n1 "$PIPA_TETO_CFG")"

# 32. --kernel selects the kernel non-interactively and updates defaults.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'slot=a\n' > "$PIPA_AUTOFLASH_FILE"
out="$(run_hook --kernel linux-pipa-dev)"
assert_contains '--kernel: autoflash kernel' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_contains '--kernel: autoflash slot kept' "$PIPA_AUTOFLASH_FILE" 'slot=a'
assert_eq '--kernel: teto default' 'default arch-dev' "$(head -n1 "$PIPA_TETO_CFG")"
assert_eq '--kernel: boot.img' "$(kernel_hash linux-pipa-dev)" "$(cat "$BOOT/boot.img")"
assert_contains '--kernel: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

# 33. --kernel accepts a teto entry id and rejects unknown names.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
run_hook --kernel arch-dev >/dev/null
assert_eq '--kernel entry id: teto default' 'default arch-dev' "$(head -n1 "$PIPA_TETO_CFG")"
if run_hook --kernel does-not-exist >"$TMP/badkernel.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL --kernel unknown: expected failure\n' >&2
else
    assert_contains '--kernel unknown: error' "$TMP/badkernel.out" "unknown kernel 'does-not-exist'"
fi

# 34. Standalone teto-config-update --default updates both config sources.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 7
pass_fbcon_rotate 1

entry android
  title Android
EOF
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >/dev/null
assert_eq 'teto-update: default' 'default arch-dev' "$(head -n1 "$PIPA_TETO_CFG")"
assert_contains 'teto-update: timeout kept' "$PIPA_TETO_CFG" 'timeout 7'
assert_contains 'teto-update: pass_fbcon_rotate kept' "$PIPA_TETO_CFG" 'pass_fbcon_rotate 1'
assert_contains 'teto-update: android entry added' "$PIPA_TETO_CFG" 'entry android'
assert_eq 'teto-update: autoflash kernel' $'kernel=linux-pipa-dev\nslot=a' "$(<"$PIPA_AUTOFLASH_FILE")"
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >/dev/null
assert_eq 'teto-update: idempotent' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"

# 35. Standalone teto-config-update asks which kernel should be default.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
python3 - "$TETO_SCRIPT" "$TMP/teto-prompt.out" <<'PY'
import fcntl, os, pty, select, subprocess, sys, termios, time
script, outpath = sys.argv[1], sys.argv[2]
master, slave = pty.openpty()
def setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
p = subprocess.Popen(["bash", script], stdin=subprocess.DEVNULL,
                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                     close_fds=True, preexec_fn=setup)
os.close(slave)
out = b""
deadline = time.time() + 10
prompt_seen = False
while time.time() < deadline and p.poll() is None:
    ready, _, _ = select.select([p.stdout], [], [], 0.1)
    if not ready:
        continue
    chunk = os.read(p.stdout.fileno(), 4096)
    if not chunk:
        break
    out += chunk
    if b"Default boot entry" in out:
        prompt_seen = True
        os.write(master, b"2\n")
        break
if prompt_seen:
    while time.time() < deadline:
        ready, _, _ = select.select([p.stdout], [], [], 0.1)
        if not ready:
            if p.poll() is not None:
                break
            continue
        chunk = os.read(p.stdout.fileno(), 4096)
        if not chunk:
            break
        out += chunk
if p.poll() is None:
    p.kill()
p.wait()
os.close(master)
open(outpath, "wb").write(out)
assert prompt_seen, "prompt did not appear before input"
assert p.returncode == 0, out.decode(errors="replace")
PY
assert_contains 'teto prompt: kernel list' "$TMP/teto-prompt.out" 'Installed kernels:'
assert_contains 'teto prompt: explains default' "$TMP/teto-prompt.out" 'Select which kernel should boot by default'
assert_contains 'teto prompt: question' "$TMP/teto-prompt.out" 'Default boot entry'
assert_eq 'teto prompt: default selected' 'default arch-dev' "$(sed -n '1p' "$PIPA_TETO_CFG")"
assert_contains 'teto prompt: autoflash updated' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'

# 36. Custom default (android) is preserved non-interactively.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
sed -i 's/^default arch$/default android/' "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
bash "$TETO_SCRIPT" --primary linux-pipa --no-prompt >/dev/null
assert_eq 'custom default: preserved' 'default android' "$(head -n1 "$PIPA_TETO_CFG")"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >/dev/null
assert_eq 'custom default: explicit flag overrides' 'default arch-dev' "$(head -n1 "$PIPA_TETO_CFG")"

# 37. Invalid existing custom config is rejected without touching the file.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
cat >> "$PIPA_TETO_CFG" <<'EOF'

entry broken
  title Broken
  kernel /boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb LABEL=arch_rootfs:/boot/dtbs/qcom/sm8250-xiaomi-pipa.dtb
EOF
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
if bash "$TETO_SCRIPT" --default linux-pipa --no-prompt >"$TMP/teto-invalid.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL invalid custom config: expected failure\n' >&2
else
    assert_contains 'invalid custom config: error' "$TMP/teto-invalid.out" 'invalid kernel spec'
    assert_eq 'invalid custom config: untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"
fi

# 38. Invalid default id is rejected before changing anything.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
if bash "$TETO_SCRIPT" --default no-such-kernel --no-prompt >"$TMP/teto-bad-default.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL invalid default: expected failure\n' >&2
else
    assert_contains 'invalid default: error' "$TMP/teto-bad-default.out" 'unknown default kernel or entry id'
    assert_eq 'invalid default: untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"
fi

# 39. teto wipe warning is printed when a flash targets boot_b.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'slot=b\n' > "$PIPA_AUTOFLASH_FILE"
if run_hook >"$TMP/teto-warn.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL teto warning: expected refusal\n' >&2
else
    assert_contains 'teto warning: installed' "$TMP/teto-warn.out" 'teto-boot is installed on boot_b'
    assert_contains 'teto warning: erase' "$TMP/teto-warn.out" 'erase the teto bootloader'
fi

# 40. --help documents the kernel flag and teto helper does too.
bash "$SCRIPT" --help > "$TMP/flash-help.out"
bash "$TETO_SCRIPT" --help > "$TMP/teto-help.out"
assert_contains 'pipa-boot-update help: --kernel' "$TMP/flash-help.out" '--kernel KERNEL'
assert_contains 'teto helper help: --default' "$TMP/teto-help.out" '--default KERNEL'

# 41. Non-interactive pacman hook output has a short .autoflash pointer.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
run_hook >"$TMP/noninteractive.out" 2>&1
assert_contains 'noninteractive: selected kernel' "$TMP/noninteractive.out" "using 'linux-pipa'"
assert_contains 'noninteractive: autoflash pointer' "$TMP/noninteractive.out" "set kernel= in $PIPA_AUTOFLASH_FILE to change default"
assert_not_contains 'noninteractive: no old list' "$TMP/noninteractive.out" 'Multiple kernels are installed:'
assert_not_contains 'noninteractive: no prompt' "$TMP/noninteractive.out" 'Enter kernel number'

# 42. Global settings after the last managed entry are preserved.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch
timeout 3

entry android
  title Android

# pipa-kernel-hooks:linux-pipa
entry arch
  title Arch Linux
  kernel LABEL=arch_rootfs:/boot/linux-pipa/Image
  initrd LABEL=arch_rootfs:/boot/linux-pipa/initramfs.img
  dtb    LABEL=arch_rootfs:/boot/linux-pipa/dtbs/qcom/sm8250-xiaomi-pipa.dtb
  cmdline LABEL=arch_rootfs:/boot/linux-pipa/cmdline.txt

timeout 9
pass_fbcon_rotate 1
EOF
bash "$TETO_SCRIPT" --default linux-pipa --no-prompt --no-autoflash >/dev/null
assert_contains 'trailing managed globals: timeout' "$PIPA_TETO_CFG" 'timeout 9'
assert_contains 'trailing managed globals: rotate' "$PIPA_TETO_CFG" 'pass_fbcon_rotate 1'
assert_contains 'trailing managed globals: entry kept' "$PIPA_TETO_CFG" 'entry android'

# 43. Global settings after the last custom entry are preserved, not rejected.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default android
timeout 3

entry android
  title Android

entry custom
  title Custom
  kernel LABEL=custom:/boot/Image
  initrd LABEL=custom:/boot/initramfs.img
  dtb LABEL=custom:/boot/dtb

timeout 7
pass_fbcon_rotate 1
EOF
bash "$TETO_SCRIPT" --default android --no-prompt --no-autoflash >/dev/null
assert_contains 'trailing custom globals: timeout' "$PIPA_TETO_CFG" 'timeout 7'
assert_contains 'trailing custom globals: rotate' "$PIPA_TETO_CFG" 'pass_fbcon_rotate 1'
assert_contains 'trailing custom globals: custom intact' "$PIPA_TETO_CFG" 'entry custom'

# 44. Full kernel/initrd/dtb spec byte limit matches BOOT_PATH_MAX (191).
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
pad="$(printf '%0189d' 0)"; pad="${pad//0/x}"
cat >> "$PIPA_TETO_CFG" <<EOF

entry too-long
  title Too Long
  kernel LABEL=arch_rootfs:/$pad
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb LABEL=arch_rootfs:/boot/dtb
EOF
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
if bash "$TETO_SCRIPT" --default linux-pipa --no-prompt --no-autoflash >"$TMP/spec-long.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL long spec: expected failure\n' >&2
else
    assert_contains 'long spec: error' "$TMP/spec-long.out" 'invalid kernel spec'
    assert_eq 'long spec: config untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"
fi

# 45. UTF-8 text limits are counted in bytes, not characters.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
title_utf8="$(printf 'é%.0s' $(seq 1 24))"
cat >> "$PIPA_TETO_CFG" <<EOF

entry utf8-title
  title $title_utf8
  kernel LABEL=arch_rootfs:/boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb LABEL=arch_rootfs:/boot/dtb
EOF
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
if bash "$TETO_SCRIPT" --default linux-pipa --no-prompt --no-autoflash >"$TMP/title-bytes.out" 2>&1; then
    FAIL=$((FAIL + 1))
    printf 'FAIL byte title limit: expected failure\n' >&2
else
    assert_contains 'byte title limit: error' "$TMP/title-bytes.out" 'title too long (max 47 bytes)'
    assert_eq 'byte title limit: config untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"
fi

# 46. Empty or duplicate option values are rejected instead of ignored.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
if run_hook --kernel= >"$TMP/empty-kernel.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL empty --kernel=: expected failure\n' >&2
else
    assert_contains 'empty --kernel=: error' "$TMP/empty-kernel.out" 'non-empty kernel name'
fi
if run_hook --kernel linux-pipa --kernel linux-pipa >"$TMP/dup-kernel.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL duplicate --kernel: expected failure\n' >&2
else
    assert_contains 'duplicate --kernel: error' "$TMP/dup-kernel.out" 'specified more than once'
fi
cp "$TEMPLATE" "$PIPA_TETO_CFG"
if bash "$TETO_SCRIPT" --default= --no-prompt >"$TMP/empty-default.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL empty --default=: expected failure\n' >&2
else
    assert_contains 'empty --default=: error' "$TMP/empty-default.out" 'non-empty kernel or entry id'
fi

# 47. Helper resolves conflicting .autoflash kernel=/legacy lines like pipa-boot-update.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'default arch-dev\n' > "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa-dev\nlinux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
bash "$TETO_SCRIPT" --no-prompt --no-autoflash >/dev/null
assert_eq 'autoflash conflict: last kernel wins' 'default arch' "$(head -n1 "$PIPA_TETO_CFG")"

# 48. bootloader=teto updates the config, never flashes, and preserves bootloader=.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'bootloader=teto\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook --kernel linux-pipa-dev >/dev/null
assert_eq 'bootloader=teto: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'bootloader=teto: no boot.img' "$BOOT/boot.img"
assert_contains 'bootloader=teto: key preserved' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'bootloader=teto: kernel updated' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_eq 'bootloader=teto: teto default updated' 'default arch-dev' "$(head -n1 "$PIPA_TETO_CFG")"

# 49. bootloader=teto conflicts with slot=; noninteractive skips safely.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'bootloader=teto\nslot=a\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
run_hook >"$TMP/teto-slot-conflict.out" 2>&1
assert_contains 'bootloader=teto slot conflict: error' "$TMP/teto-slot-conflict.out" 'conflicts with slot=a'
assert_contains 'bootloader=teto slot conflict: skipped' "$TMP/teto-slot-conflict.out" 'bootloader management skipped'
assert_eq 'bootloader=teto slot conflict: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'bootloader=teto slot conflict: no boot.img' "$BOOT/boot.img"
assert_eq 'bootloader=teto slot conflict: autoflash untouched' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"

# 50. Unknown bootloader values skip safely instead of breaking updates.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'bootloader=grub\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/unknown-bootloader.out" 2>&1
assert_contains 'unknown bootloader: pipa-boot-update' "$TMP/unknown-bootloader.out" "unknown bootloader 'grub'"
assert_no_file 'unknown bootloader: no boot.img' "$BOOT/boot.img"
assert_eq 'unknown bootloader: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
bash "$TETO_SCRIPT" --default linux-pipa --no-prompt >"$TMP/unknown-bootloader-teto.out" 2>&1 || true
assert_contains 'unknown bootloader: teto helper' "$TMP/unknown-bootloader-teto.out" "unknown bootloader 'grub'"

# 51. /boot/.external-bootloader stops all management with a clear warning.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
: > "$BOOT/.external-bootloader"
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
run_hook >"$TMP/external.out" 2>&1
assert_contains 'external marker: warning' "$TMP/external.out" 'external-bootloader exists; bootloader management is disabled'
assert_contains 'external marker: manual update note' "$TMP/external.out" 'Update the external bootloader manually'
assert_eq 'external marker: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'external marker: no boot.img' "$BOOT/boot.img"
assert_eq 'external marker: teto cfg untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"
assert_eq 'external marker: autoflash untouched' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >"$TMP/external-teto.out" 2>&1
assert_contains 'external marker: teto helper warning' "$TMP/external-teto.out" 'external-bootloader exists; bootloader management is disabled'
assert_eq 'external marker: teto helper cfg untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"

# 52. bootloader=uboot generates extlinux.conf without touching slots or teto.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
printf 'bootloader=uboot\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_eq 'uboot: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'uboot: no boot.img' "$BOOT/boot.img"
assert_no_file 'uboot: no teto.cfg' "$PIPA_TETO_CFG"
assert_file 'uboot: extlinux.conf created' "$BOOT/extlinux/extlinux.conf"
assert_contains 'uboot: default' "$BOOT/extlinux/extlinux.conf" 'DEFAULT linux-pipa'
assert_contains 'uboot: stable label' "$BOOT/extlinux/extlinux.conf" 'LABEL linux-pipa'
assert_contains 'uboot: stable image' "$BOOT/extlinux/extlinux.conf" '  LINUX /linux-pipa/Image'
assert_contains 'uboot: stable initrd' "$BOOT/extlinux/extlinux.conf" '  INITRD /linux-pipa/initramfs.img'
assert_contains 'uboot: stable dtb' "$BOOT/extlinux/extlinux.conf" '  FDT /linux-pipa/dtbs/qcom/sm8250-xiaomi-pipa.dtb'
assert_contains 'uboot: stable cmdline' "$BOOT/extlinux/extlinux.conf" '  APPEND root=PARTLABEL=userdata rw pipa-stable bootloader=uboot'
assert_contains 'uboot: dev label' "$BOOT/extlinux/extlinux.conf" 'LABEL linux-pipa-dev'
assert_contains 'uboot: dev title' "$BOOT/extlinux/extlinux.conf" '  MENU LABEL Arch Linux (dev)'
assert_not_contains 'uboot: no /boot path prefix' "$BOOT/extlinux/extlinux.conf" 'LINUX /boot/'
before_extlinux="$(sha256sum "$BOOT/extlinux/extlinux.conf")"
run_hook >/dev/null
assert_eq 'uboot: idempotent' "$before_extlinux" "$(sha256sum "$BOOT/extlinux/extlinux.conf")"

# 53. bootloader=uboot --kernel updates DEFAULT and preserves bootloader=.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
printf 'root=PARTLABEL=userdata rw pipa-dev bootloader=uboot\n' > "$BOOT/linux-pipa-dev/cmdline.txt"
printf 'bootloader=uboot\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook --kernel linux-pipa-dev >/dev/null
assert_contains 'uboot primary: default' "$BOOT/extlinux/extlinux.conf" 'DEFAULT linux-pipa-dev'
assert_contains 'uboot primary: bootloader preserved' "$PIPA_AUTOFLASH_FILE" 'bootloader=uboot'
assert_contains 'uboot primary: kernel updated' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_eq 'uboot primary: marker not duplicated' '1' "$(grep -c '^  APPEND root=PARTLABEL=userdata rw pipa-dev bootloader=uboot$' "$BOOT/extlinux/extlinux.conf")"
assert_eq 'uboot primary: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 54. bootloader=uboot conflicts with slot=; noninteractive skips safely.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'bootloader=uboot\nslot=b\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/uboot-slot-conflict.out" 2>&1
assert_contains 'uboot slot conflict: error' "$TMP/uboot-slot-conflict.out" 'conflicts with slot=b'
assert_contains 'uboot slot conflict: skipped' "$TMP/uboot-slot-conflict.out" 'bootloader management skipped'
assert_no_file 'uboot slot conflict: no extlinux' "$BOOT/extlinux/extlinux.conf"
assert_eq 'uboot slot conflict: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 55. A uboot cmdline marker skips safely if bootloader=uboot is missing.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
printf 'bootloader=uboot root=PARTLABEL=userdata rw\n' > "$PIPA_CMDLINE_FILE"
run_hook >"$TMP/uboot-marker-guard.out" 2>&1
assert_contains 'uboot marker guard: error' "$TMP/uboot-marker-guard.out" 'bootloader=uboot is active but'
assert_contains 'uboot marker guard: skipped' "$TMP/uboot-marker-guard.out" 'bootloader management skipped'
assert_eq 'uboot marker guard: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'uboot marker guard: no boot.img' "$BOOT/boot.img"

# 56. Invalid uboot kernel files leave the existing extlinux.conf untouched.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
printf 'bootloader=uboot\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
before_extlinux="$(sha256sum "$BOOT/extlinux/extlinux.conf")"
rm -f "$BOOT/linux-pipa-dev/initramfs.img"
if run_hook >"$TMP/uboot-missing-initrd.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL uboot missing initrd: expected failure\n' >&2
else
    assert_contains 'uboot missing initrd: error' "$TMP/uboot-missing-initrd.out" "missing initramfs.img for 'linux-pipa-dev'"
    assert_eq 'uboot missing initrd: config untouched' "$before_extlinux" "$(sha256sum "$BOOT/extlinux/extlinux.conf")"
fi

# 57. teto helper skips uboot mode and preserves bootloader= when updating.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'bootloader=uboot\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >"$TMP/teto-uboot.out" 2>&1
assert_contains 'teto helper uboot: warning' "$TMP/teto-uboot.out" 'sets bootloader=uboot; teto configuration was left untouched'
assert_eq 'teto helper uboot: cfg untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"
printf 'bootloader=teto\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >/dev/null
assert_contains 'teto helper preserve: bootloader kept' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'teto helper preserve: kernel updated' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'

# 58. Malformed .autoflash settings skip safely without changing files.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
before_cfg="$(sha256sum "$PIPA_TETO_CFG")"
printf 'unknown=1\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
run_hook >"$TMP/malformed-key.out" 2>&1
assert_contains 'malformed key: error' "$TMP/malformed-key.out" "unknown setting 'unknown'"
assert_contains 'malformed key: skipped' "$TMP/malformed-key.out" 'bootloader management skipped'
assert_eq 'malformed key: autoflash untouched' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"
assert_eq 'malformed key: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'malformed key: no boot.img' "$BOOT/boot.img"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >"$TMP/malformed-key-teto.out" 2>&1
assert_contains 'malformed key: teto helper skips' "$TMP/malformed-key-teto.out" 'left untouched'
assert_eq 'malformed key: teto cfg untouched' "$before_cfg" "$(sha256sum "$PIPA_TETO_CFG")"

# 59. Invalid values in .autoflash are reported and skipped safely.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nkernel=linux-pipa-dev\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/duplicate-kernel.out" 2>&1
assert_contains 'duplicate kernel: error' "$TMP/duplicate-kernel.out" 'duplicate kernel= setting'
assert_no_file 'duplicate kernel: no boot.img' "$BOOT/boot.img"
printf 'kernel=does-not-exist\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/missing-kernel.out" 2>&1
assert_contains 'missing kernel: error' "$TMP/missing-kernel.out" "kernel 'does-not-exist' is not installed"
assert_no_file 'missing kernel: no boot.img' "$BOOT/boot.img"
printf 'slot=c\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/bad-slot.out" 2>&1
assert_contains 'bad slot: error' "$TMP/bad-slot.out" 'invalid slot value'
assert_eq 'bad slot: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
printf 'bootloader=\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >"$TMP/empty-bootloader.out" 2>&1
assert_contains 'empty bootloader: error' "$TMP/empty-bootloader.out" 'bootloader= requires teto or uboot'

# 60. Bootloader availability is checked before accepting a mode.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'bootloader=teto\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
env PIPA_TETO_AVAILABLE=0 bash "$SCRIPT" >"$TMP/no-teto.out" 2>&1
assert_contains 'no teto: error' "$TMP/no-teto.out" 'bootloader=teto is configured but teto-boot is not installed'
assert_contains 'no teto: skipped' "$TMP/no-teto.out" 'bootloader management skipped'
assert_eq 'no teto: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
assert_no_file 'no teto: no boot.img' "$BOOT/boot.img"
printf 'bootloader=uboot\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
env PIPA_UBOOT_AVAILABLE=0 bash "$SCRIPT" >"$TMP/no-uboot.out" 2>&1
assert_contains 'no uboot: error' "$TMP/no-uboot.out" 'bootloader=uboot is configured but uboot-pipa is not installed'
assert_contains 'no uboot: skipped' "$TMP/no-uboot.out" 'bootloader management skipped'
assert_no_file 'no uboot: no extlinux' "$BOOT/extlinux/extlinux.conf"

# 61. Interactive repair offers only installed bootloaders and rewrites config.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
printf 'bootloader=grub\nkernel=missing\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
python3 - "$SCRIPT" "$TMP/repair.out" <<'PY'
import os, pty, subprocess, sys
script, outpath = sys.argv[1], sys.argv[2]
env = os.environ.copy()
env["PIPA_UBOOT_AVAILABLE"] = "0"
env["PIPA_TETO_AVAILABLE"] = "1"
master, slave = pty.openpty()
p = subprocess.Popen(["bash", script], stdin=slave, stdout=slave,
                     stderr=slave, close_fds=True, start_new_session=True, env=env)
os.close(slave)
os.write(master, b"y\n2\n")
out = b""
while True:
    try:
        chunk = os.read(master, 4096)
    except OSError:
        break
    if not chunk:
        break
    out += chunk
p.wait()
open(outpath, "wb").write(out)
assert p.returncode == 0, out.decode(errors="replace")
PY
assert_contains 'repair: prompt' "$TMP/repair.out" 'Repair'
assert_contains 'repair: available teto' "$TMP/repair.out" 'teto-boot menu'
assert_not_contains 'repair: unavailable uboot hidden' "$TMP/repair.out" 'U-Boot (extlinux)'
assert_contains 'repair: result line' "$TMP/repair.out" 'Repaired'
assert_contains 'repair: bootloader written' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'repair: kernel written' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa'
assert_not_contains 'repair: slot removed' "$PIPA_AUTOFLASH_FILE" 'slot='
assert_file 'repair: teto cfg created' "$PIPA_TETO_CFG"
assert_eq 'repair: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 61b. A failure after an interactive question still writes to stderr.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'bootloader=grub\n' > "$PIPA_AUTOFLASH_FILE"
python3 - "$SCRIPT" "$TMP/stderr.out" <<'PY'
import fcntl, os, pty, subprocess, sys, termios
script, errpath = sys.argv[1], sys.argv[2]
env = os.environ.copy()
env["PIPA_UBOOT_AVAILABLE"] = "0"
env["PIPA_TETO_AVAILABLE"] = "1"
env["PIPA_TETO_CONFIG_UPDATE"] = "/nonexistent/teto-config-update"
master, slave = pty.openpty()
def setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
p = subprocess.Popen(["bash", script], stdin=subprocess.DEVNULL,
                     stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                     close_fds=True, preexec_fn=setup, env=env)
os.close(slave)
os.write(master, b"y\n2\n")
try:
    out, err = p.communicate(timeout=5)
except subprocess.TimeoutExpired:
    p.kill()
    out, err = p.communicate()
    raise SystemExit("hook timed out")
finally:
    os.close(master)
open(errpath, "wb").write(err)
assert p.returncode != 0, out.decode(errors="replace")
PY
assert_contains 'stderr after prompt: error kept' "$TMP/stderr.out" '/nonexistent/teto-config-update'

# 62. --bootloader switches mode and removes conflicting slot settings.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
printf 'slot=b\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook --bootloader teto >/dev/null
assert_contains 'switch teto: bootloader' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'switch teto: kernel preserved' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa'
assert_not_contains 'switch teto: slot removed' "$PIPA_AUTOFLASH_FILE" 'slot='
assert_file 'switch teto: teto cfg' "$PIPA_TETO_CFG"
assert_eq 'switch teto: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
run_hook --bootloader uboot >/dev/null
assert_contains 'switch uboot: bootloader' "$PIPA_AUTOFLASH_FILE" 'bootloader=uboot'
assert_not_contains 'switch uboot: slot removed' "$PIPA_AUTOFLASH_FILE" 'slot='
assert_file 'switch uboot: extlinux' "$BOOT/extlinux/extlinux.conf"
run_hook --bootloader legacy >/dev/null
assert_not_contains 'switch legacy: bootloader removed' "$PIPA_AUTOFLASH_FILE" 'bootloader='
assert_contains 'switch legacy: kernel preserved' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa'
assert_file 'switch legacy: boot.img built' "$BOOT/boot.img"
assert_eq 'switch legacy: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 63. --bootloader rejects missing packages and repairs malformed config.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'slot=a\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
if env PIPA_TETO_AVAILABLE=0 bash "$SCRIPT" --bootloader teto >"$TMP/switch-missing.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL switch missing package: expected failure\n' >&2
else
    assert_contains 'switch missing package: error' "$TMP/switch-missing.out" 'teto-boot is not installed'
    assert_eq 'switch missing package: autoflash untouched' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"
fi
printf 'malformed line\nbootloader=grub\n' > "$PIPA_AUTOFLASH_FILE"
run_hook --bootloader teto >/dev/null
assert_contains 'switch repair: bootloader' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'switch repair: kernel' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa'
assert_not_contains 'switch repair: no malformed line' "$PIPA_AUTOFLASH_FILE" 'malformed line'
assert_file 'switch repair: teto cfg' "$PIPA_TETO_CFG"

# 64. --bootloader legacy works while the running kernel is booted through teto.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'bootloader=teto\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
printf 'bootloader=teto root=PARTLABEL=userdata rw\n' > "$PIPA_CMDLINE_FILE"
run_hook --bootloader legacy >/dev/null
assert_not_contains 'switch legacy under teto: bootloader removed' "$PIPA_AUTOFLASH_FILE" 'bootloader='
assert_file 'switch legacy under teto: boot.img built' "$BOOT/boot.img"

# 65. teto-boot installation offers switching bootloader management.
assert_contains 'teto install: switch prompt' "$REPO_ROOT/teto-boot/teto-boot.install" 'Switch bootloader management to teto-boot?'
assert_contains 'teto install: switch helper' "$REPO_ROOT/teto-boot/teto-boot.install" 'pipa-boot-update --bootloader teto'

# 66. Switching from a conflicting managed config to legacy does not enable flashing.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
printf 'bootloader=uboot\nslot=b\nkernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook --bootloader legacy >/dev/null
assert_not_contains 'legacy switch: bootloader removed' "$PIPA_AUTOFLASH_FILE" 'bootloader='
assert_not_contains 'legacy switch: old slot not enabled' "$PIPA_AUTOFLASH_FILE" 'slot='
assert_file 'legacy switch: boot.img built' "$BOOT/boot.img"
assert_eq 'legacy switch: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"

# 67. Failed --bootloader switch restores .autoflash.
reset_state
mkdir -p "$BOOT/dtbs/qcom"
printf 'flat\n' > "$BOOT/Image.gz"
printf 'flat\n' > "$BOOT/dtbs/qcom/sm8250-xiaomi-pipa.dtb"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
if run_hook --bootloader uboot >"$TMP/switch-fail.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL failed switch: expected failure\n' >&2
else
    assert_contains 'failed switch: error' "$TMP/switch-fail.out" "missing Image for 'linux-pipa'"
    assert_eq 'failed switch: autoflash restored' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"
    assert_eq 'failed switch: no backup left' '0' "$(find "$BOOT" -maxdepth 1 -name '.autoflash.backup.*' | wc -l)"
    assert_eq 'failed switch: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
fi

# 67b. Failed teto switch restores .autoflash when teto config validation fails.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
cat > "$PIPA_TETO_CFG" <<'EOF'
default arch

entry broken
  title Broken
  kernel /boot/Image
  initrd LABEL=arch_rootfs:/boot/initramfs.img
  dtb LABEL=arch_rootfs:/boot/dtb
EOF
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
before_autoflash="$(sha256sum "$PIPA_AUTOFLASH_FILE")"
if run_hook --bootloader teto >"$TMP/switch-teto-fail.out" 2>&1; then
    FAIL=$((FAIL + 1)); printf 'FAIL failed teto switch: expected failure\n' >&2
else
    assert_contains 'failed teto switch: error' "$TMP/switch-teto-fail.out" 'invalid kernel spec'
    assert_eq 'failed teto switch: autoflash restored' "$before_autoflash" "$(sha256sum "$PIPA_AUTOFLASH_FILE")"
fi

# 68. Whitespace-padded bootloader= is preserved by both config writers.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf ' bootloader=teto \n kernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
run_hook --kernel linux-pipa-dev >/dev/null
assert_contains 'padded bootloader: preserved by hook' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'padded bootloader: kernel updated' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_no_file 'padded bootloader: no boot.img' "$BOOT/boot.img"
assert_eq 'padded bootloader: no dd' '' "$(cat "$LOG/dd" 2>/dev/null || true)"
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa-dev pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf ' bootloader=teto \n kernel=linux-pipa\n' > "$PIPA_AUTOFLASH_FILE"
bash "$TETO_SCRIPT" --default linux-pipa-dev --no-prompt >/dev/null
assert_contains 'padded bootloader: preserved by teto helper' "$PIPA_AUTOFLASH_FILE" 'bootloader=teto'
assert_contains 'padded bootloader: teto helper kernel updated' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'

# 69. teto install prompt aborts on EOF.
assert_contains 'teto install: EOF aborts switch' "$REPO_ROOT/teto-boot/teto-boot.install" 'if ! read -r reply < /dev/tty'

printf 'Passed: %d, Failed: %d\n' "$PASS" "$FAIL"
(( FAIL == 0 ))
