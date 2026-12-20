#!/usr/bin/env python3
"""Fail a PR when a changed PKGBUILD does not bump pkgver or pkgrel."""

import os
import re
import subprocess
import sys


def git(*args: str) -> str:
    return subprocess.check_output(
        ("git", *args), text=True, stderr=subprocess.DEVNULL
    )


def field(text: str, key: str) -> str:
    match = re.search(rf"^{key}=(.+)$", text, re.MULTILINE)
    if match is None:
        return ""
    return match.group(1).strip().strip("'\"")


def main() -> int:
    base = os.environ.get("BASE_SHA", "")
    if not base:
        print("::error::BASE_SHA is required")
        return 1

    changed = git("diff", "--name-only", f"{base}...HEAD", "--", "*/PKGBUILD").splitlines()

    # Data files shipped by a package: editing them without touching the
    # PKGBUILD would silently ship stale contents (checksums included).
    data_paths = {
        "libcamera": (
            "libcamera/*.patch",
        ),
        "pipa-camera": (
            "pipa-camera/*.yaml",
            "pipa-camera/*.rules",
            "pipa-camera/LICENSE",
        ),
        "pipa-camera-app": (
            "pipa-camera-app/*.cpp",
            "pipa-camera-app/*.desktop",
        ),
        "pipa-orientation": (
            "pipa-orientation/main.rs",
            "pipa-orientation/Cargo.toml",
            "pipa-orientation/Cargo.lock",
            "pipa-orientation/*.service",
        ),
        "iio-sensor-proxy": (
            "iio-sensor-proxy/*.patch",
        ),
        "pipewire": (
            "pipewire/*.patch",
            "pipewire/*.install",
            "pipewire/*.conf",
        ),
        "qcom-va-driver": ("qcom-va-driver/*.patch",),
    }
    data_changed = {
        pkg: git(
            "diff", "--name-only", f"{base}...HEAD", "--", *globs
        ).splitlines()
        for pkg, globs in data_paths.items()
    }
    if not changed and not any(data_changed.values()):
        print("No package changes; nothing to check")
        return 0

    missing: list[str] = []
    for path in changed:
        try:
            new_text = git("show", f"HEAD:{path}")
        except subprocess.CalledProcessError:
            # A deleted package needs no version bump.
            continue
        try:
            old_text = git("show", f"{base}:{path}")
        except subprocess.CalledProcessError:
            # A newly added package has no previous version to bump.
            continue

        old_ver, old_rel = field(old_text, "pkgver"), field(old_text, "pkgrel")
        new_ver, new_rel = field(new_text, "pkgver"), field(new_text, "pkgrel")
        if not new_ver or not new_rel:
            print(f"::error::{path}: could not read pkgver/pkgrel")
            missing.append(path)
        elif (old_ver, old_rel) == (new_ver, new_rel):
            print(
                f"::error::{path}: pkgver/pkgrel unchanged "
                f"({new_ver}-{new_rel}); bump one of them"
            )
            missing.append(path)

    for pkg, files in data_changed.items():
        if files and f"{pkg}/PKGBUILD" not in changed:
            print(
                f"::error::{pkg} data changed without PKGBUILD update; "
                "update sha512sums and bump pkgrel"
            )
            missing.append(f"{pkg}/PKGBUILD")

    if missing:
        print(f"::error::Missing version bumps in: {', '.join(missing)}")
        return 1

    print(f"Verified version bumps in {len(changed)} PKGBUILD(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
