#!/usr/bin/env python3
"""Decide whether a base image rebuild is needed and describe the change.

The base image is only rebuilt when a package that is actually installed into
it changes. Everything else (e.g. gamescope) is irrelevant to the image.

Outputs (GITHUB_OUTPUT):
  changed   true/false
  packages  comma-separated changed base packages
  summary   one-line overview used in release notes
"""

import os
import subprocess
import sys
from datetime import datetime, timezone

# Top-level PKGBUILD directories that contribute packages listed in
# scripts/base-image-packages.txt. firmware-xiaomi-pipa provides all
# linux-firmware-pipa-* split packages; bluez and libssc come from ALARM
# extra. iio-sensor-proxy is published from this repo (claim-race fix) and
# is refreshed by the full pacman -Syu on every image build like the rest.
BASE_DIRS = {
    "linux-pipa-dev",
    "firmware-xiaomi-pipa",
    "hexagonrpcd",
    "mkbootimg-pipa",
    "qbootctl",
    "pipa-kernel-hooks",
    "device-xiaomi-pipa",
    "bootmac",
    "swclock-offset",
    "libcamera",
    "pipewire",
    "pipa-camera",
    "pipa-camera-app",
    "pipa-orientation",
    "iio-sensor-proxy",
}

# Data files whose edits must rebuild the owning package (and the image)
# even when the PKGBUILD itself is untouched.
DATA_PATHS = (
    "libcamera/*.patch",
    "pipa-camera/*.yaml",
    "pipa-camera-app/*.cpp",
    "pipa-camera-app/*.desktop",
    "pipa-camera/*.rules",
    "pipa-camera/LICENSE",
    "pipa-orientation/main.rs",
    "pipa-orientation/Cargo.toml",
    "pipa-orientation/Cargo.lock",
    "pipa-orientation/*.service",
    "iio-sensor-proxy/*.patch",
    "pipewire/*.patch",
    "pipewire/*.install",
    "pipewire/*.conf",
)


def git(*args: str) -> str:
    return subprocess.check_output(
        ("git", *args), text=True, stderr=subprocess.DEVNULL
    ).strip()


def main() -> int:
    trigger = os.environ.get("TRIGGER", "workflow_dispatch")
    head = os.environ.get("HEAD_SHA") or git("rev-parse", "HEAD")
    base = os.environ.get("BASE_SHA") or git("rev-parse", f"{head}~1")

    changed: set[str] = set()
    try:
        paths = git("diff", "--name-only", base, head, "--", "*/PKGBUILD", *DATA_PATHS)
        for path in paths.splitlines():
            directory = path.split("/", 1)[0]
            if directory in BASE_DIRS:
                changed.add(directory)
    except subprocess.CalledProcessError:
        # No usable base commit: treat as a full refresh.
        trigger = "workflow_dispatch"

    if trigger != "workflow_run":
        summary = (
            f"Full base refresh ({trigger}) — all base packages reinstalled "
            "with pacman -Syu; caches pruned."
        )
        changed = set(BASE_DIRS)
    elif not changed:
        summary = f"No base packages changed in {head[:12]}; image build skipped."
    else:
        names = ", ".join(sorted(changed))
        summary = (
            f"Base packages changed in {head[:12]}: {names}. "
            "Full pacman -Syu applied; caches pruned."
        )

    out = os.environ.get("GITHUB_OUTPUT")
    if out:
        with open(out, "a", encoding="utf-8") as fh:
            fh.write(
                f"changed={'false' if trigger == 'workflow_run' and not changed else 'true'}\n"
            )
            fh.write(f"packages={','.join(sorted(changed))}\n")
            fh.write(f"summary={summary}\n")

    notes = os.environ.get("RELEASE_NOTES")
    if notes:
        lines = [
            "# Pipa base images",
            "",
            f"Generated: {datetime.now(timezone.utc):%Y-%m-%d %H:%M UTC}",
            f"Source commit: `{head[:12]}`",
            f"Trigger: {trigger}",
            "",
            summary,
            "",
            "## Images",
            "",
            "| File | Flash to | Notes |",
            "| --- | --- | --- |",
            "| `boot.img` | `boot_ab` (single boot) or `boot_b` (dual boot) | kernel, DTB and initramfs |",
            "| `rootfs.img.zst` | `userdata` or the `linux` partition | ext4, `LABEL=arch_rootfs` |",
            "| `base.img.zst` | nothing | combined GPT image for tooling; do not flash over a running device |",
            "",
            "Verify with `sha256sum -c SHA256SUMS` and decompress with `zstd -d`.",
            "",
            "## Flashing",
            "",
            "Single boot:",
            "",
            "```",
            "fastboot flash boot_ab boot.img",
            "fastboot flash userdata rootfs.img",
            "fastboot erase dtbo",
            "fastboot reboot",
            "```",
            "",
            "Dual boot (Android on slot A, Linux on slot B):",
            "",
            "```",
            "fastboot flash boot_b boot.img",
            "fastboot flash linux rootfs.img",
            "fastboot erase dtbo_b",
            "fastboot set_active b",
            "fastboot reboot",
            "```",
            "",
            "## First boot",
            "",
            "- Default login: `root` / `root`. Change it with `passwd`.",
            "- Grow the filesystem: `resize2fs /dev/disk/by-label/arch_rootfs`.",
            "- The pipa-alarm repository is preconfigured in `/etc/pacman.conf`.",
            "- Full guide: <https://maakiopus.github.io/pipa-alarm/wiki/>",
            "",
            "## Changed base package sets",
            "",
        ]
        lines += [f"- {name}" for name in sorted(changed)] or ["- (full refresh)"]
        lines += [
            "",
            "Package sources: <https://github.com/maakiopus/PKGBUILDs-pipa>",
            "",
        ]
        with open(notes, "w", encoding="utf-8") as fh:
            fh.write("\n".join(lines))

    print(summary)
    return 0


if __name__ == "__main__":
    sys.exit(main())
