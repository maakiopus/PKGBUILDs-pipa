#!/usr/bin/env python3
"""Bump tag-tracked packages to their latest upstream release.

Each package's first source is its upstream tarball and the first sha512sum
belongs to it; the PKGBUILD builds the URL from $pkgver, so only pkgver,
pkgrel and that checksum change.
"""

import argparse
import hashlib
import json
import os
import re
import sys
import urllib.request

PACKAGES = (
    {
        "dir": "bankstown",
        "kind": "github",
        "repo": "chadmed/bankstown",
        "tag_prefix": "",
        "url": "https://github.com/chadmed/bankstown/archive/refs/tags/{ver}.tar.gz",
    },
    {
        "dir": "box64",
        "kind": "github",
        "repo": "ptitSeb/box64",
        "tag_prefix": "v",
        "url": "https://github.com/ptitSeb/box64/archive/v{ver}.tar.gz",
    },
    {
        "dir": "bootmac",
        "kind": "gitlab",
        "project": "postmarketOS/bootmac",
        "tag_prefix": "v",
        "url": "https://gitlab.postmarketos.org/postmarketOS/bootmac/-/archive/v{ver}/bootmac-v{ver}.tar.gz",
    },
    {
        "dir": "swclock-offset",
        "kind": "gitlab",
        "project": "postmarketOS/swclock-offset",
        "tag_prefix": "",
        "url": "https://gitlab.postmarketos.org/postmarketOS/swclock-offset/-/archive/{ver}/swclock-offset-{ver}.tar.gz",
    },
)
STABLE = re.compile(r"^\d+(\.\d+)+$")


def fetch(url):
    request = urllib.request.Request(
        url, headers={"User-Agent": "pipa-update-upstream"}
    )
    token = os.environ.get("GITHUB_TOKEN")
    if token and url.startswith("https://api.github.com/"):
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=60) as response:
        return response.read()


def version_key(version):
    return tuple(int(part) for part in re.findall(r"\d+", version))


def latest_tag(package):
    prefix = package["tag_prefix"]
    if package["kind"] == "github":
        base = f"https://api.github.com/repos/{package['repo']}"
        tags = [tag["name"] for tag in json.loads(fetch(base + "/tags?per_page=100"))]
    else:
        project = package["project"].replace("/", "%2F")
        base = f"https://gitlab.postmarketos.org/api/v4/projects/{project}"
        tags = [
            tag["name"]
            for tag in json.loads(fetch(base + "/repository/tags?per_page=100"))
        ]

    versions = [tag[len(prefix) :] for tag in tags if tag.startswith(prefix)]
    stable = [version for version in versions if STABLE.match(version)]
    if not stable:
        raise SystemExit(f"{package['dir']}: no stable tags found")
    return max(stable, key=version_key)


def tarball_sha512(url):
    digest = hashlib.sha512()
    request = urllib.request.Request(
        url, headers={"User-Agent": "pipa-update-upstream"}
    )
    with urllib.request.urlopen(request, timeout=300) as response:
        for chunk in iter(lambda: response.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def field(text, key):
    match = re.search(rf"^{key}=(.+)$", text, re.MULTILINE)
    return match.group(1).strip().strip("'\"") if match else ""


def rewrite(text, version, checksum):
    text = re.sub(
        r"^pkgver=.*$", f"pkgver={version}", text, count=1, flags=re.MULTILINE
    )
    text = re.sub(r"^pkgrel=.*$", "pkgrel=1", text, count=1, flags=re.MULTILINE)
    return re.sub(
        r"(sha512sums=\(\s*')[0-9a-f]{128}", rf"\g<1>{checksum}", text, count=1
    )


def update(package, root, dry_run):
    path = os.path.join(root, package["dir"], "PKGBUILD")
    text = open(path).read()
    current = field(text, "pkgver")
    latest = latest_tag(package)
    if version_key(latest) <= version_key(current):
        print(f"{package['dir']}: up to date ({current})")
        return False

    url = package["url"].format(ver=latest)
    checksum = tarball_sha512(url)
    print(f"{package['dir']}: {current} -> {latest} ({url})")
    if dry_run:
        return True
    open(path, "w").write(rewrite(text, latest, checksum))
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument(
        "packages", nargs="*", help="package dirs to check (default: all)"
    )
    args = parser.parse_args()

    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    selected = [p for p in PACKAGES if not args.packages or p["dir"] in args.packages]
    for package in selected:
        update(package, root, args.dry_run)
    return 0


if __name__ == "__main__":
    sys.exit(main())
