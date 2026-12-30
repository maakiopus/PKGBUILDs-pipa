#!/usr/bin/env bash
# Test suite for pipa-kernel-hooks/flashkernel.sh.
# Uses a fake /boot tree and stubbed boot tools; never touches a real device.
#
# Usage: bash pipa-kernel-hooks/tests/run-tests.sh

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SCRIPT="$REPO_ROOT/pipa-kernel-hooks/flashkernel.sh"
TEMPLATE="$REPO_ROOT/teto-boot/teto.cfg"
TMP="$(mktemp -d "${TMPDIR:-/tmp/opencode}/flashkernel-test.XXXXXX")"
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
assert_contains 'primary: existing teto default preserved' "$PIPA_TETO_CFG" 'default arch'
assert_contains 'primary: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

# 7. Two kernels: interactive selection updates primary in .autoflash and flashes chosen kernel.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'slot=a\n' > "$PIPA_AUTOFLASH_FILE"
python3 - "$SCRIPT" <<'PY'
import os, pty, subprocess, sys
script = sys.argv[1]
master, slave = pty.openpty()
p = subprocess.Popen(["bash", script], stdin=slave, stdout=slave,
                     stderr=slave, close_fds=True, start_new_session=True)
os.close(slave)
os.write(master, b"2\nY\n")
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
assert p.returncode == 0, out.decode(errors="replace")
PY
assert_contains 'interactive: kernel in .autoflash' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_contains 'interactive: slot preserved' "$PIPA_AUTOFLASH_FILE" 'slot=a'
assert_contains 'interactive: teto default' "$PIPA_TETO_CFG" 'default arch-dev'
assert_eq 'interactive: boot.img hash' "$(kernel_hash linux-pipa-dev)" "$(cat "$BOOT/boot.img")"
assert_contains 'interactive: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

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

# 13. Interactive primary with legacy empty .autoflash keeps auto-flashing enabled.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
: > "$PIPA_AUTOFLASH_FILE"
python3 - "$SCRIPT" <<'PY'
import os, pty, subprocess, sys
script = sys.argv[1]
master, slave = pty.openpty()
p = subprocess.Popen(["bash", script], stdin=slave, stdout=slave,
                     stderr=slave, close_fds=True, start_new_session=True)
os.close(slave)
os.write(master, b"2\nY\n")
while True:
    try:
        chunk = os.read(master, 4096)
    except OSError:
        break
    if not chunk:
        break
p.wait()
assert p.returncode == 0
PY
assert_contains 'legacy empty autoflash: kernel recorded' "$PIPA_AUTOFLASH_FILE" 'kernel=linux-pipa-dev'
assert_contains 'legacy empty autoflash: slot preserved' "$PIPA_AUTOFLASH_FILE" 'slot=a'
assert_contains 'legacy empty autoflash: dd target' "$LOG/dd" 'of=/dev/mockboot_a'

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

# 16. Interactive primary removes stale bare kernel-name lines from .autoflash.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
python3 - "$SCRIPT" <<'PY'
import os, pty, subprocess, sys
script = sys.argv[1]
master, slave = pty.openpty()
p = subprocess.Popen(["bash", script], stdin=slave, stdout=slave,
                     stderr=slave, close_fds=True, start_new_session=True)
os.close(slave)
os.write(master, b"2\nY\n")
while True:
    try:
        chunk = os.read(master, 4096)
    except OSError:
        break
    if not chunk:
        break
p.wait()
assert p.returncode == 0
PY
assert_eq 'stale bare line removed' $'kernel=linux-pipa-dev\nslot=a' "$(<"$PIPA_AUTOFLASH_FILE")"
run_hook >/dev/null
assert_eq 'stale bare line: next run uses new primary' "$(kernel_hash linux-pipa-dev)" "$(cat "$BOOT/boot.img")"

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

# 24. Valid managed default (non-primary) is preserved; stale default falls back.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-dev 7.4.0-10-pipa pipa-dev
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'default arch-dev\n' > "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_contains 'managed default preserved' "$PIPA_TETO_CFG" 'default arch-dev'
rm -rf "$BOOT/linux-pipa-dev"
run_hook >/dev/null
assert_contains 'removed kernel default fallback' "$PIPA_TETO_CFG" 'default arch'

# 25. Custom kernel folder with default arch-test is preserved across hook runs.
reset_state
make_kernel linux-pipa 7.4.0-9-pipa pipa-stable
make_kernel linux-pipa-test 7.4.0-10-pipa-test pipa-test
cp "$TEMPLATE" "$PIPA_TETO_CFG"
printf 'default arch-test\n' > "$PIPA_TETO_CFG"
printf 'kernel=linux-pipa\nslot=a\n' > "$PIPA_AUTOFLASH_FILE"
run_hook >/dev/null
assert_contains 'custom default preserved' "$PIPA_TETO_CFG" 'default arch-test'
assert_contains 'custom entry added' "$PIPA_TETO_CFG" 'entry arch-test'
assert_contains 'custom entry path' "$PIPA_TETO_CFG" 'LABEL=arch_rootfs:/boot/linux-pipa-test/Image'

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
fi

printf 'Passed: %d, Failed: %d\n' "$PASS" "$FAIL"
(( FAIL == 0 ))
