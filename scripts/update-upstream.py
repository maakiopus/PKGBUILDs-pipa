#!/usr/bin/env python3
"""Bump tag-tracked packages to their latest upstream release.

Each package's first source is its upstream tarball and the first sha512sum
belongs to it; the PKGBUILD builds the URL from $pkgver, so only pkgver,
pkgrel and that checksum change.

Packages marked auto=False are boot/translation critical and stay manual;
pass --all or name them to check them by hand. box64 is deliberately absent:
it uses sha256sums and tags like v0.4.5-2, which this updater does not handle.
"""

import argparse
import hashlib
import json
import os
import random
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request

MAX_ATTEMPTS = 4
BACKOFF_CAP = 30
RETRY_AFTER_CAP = 120
USER_AGENT = "pipa-update-upstream"

PACKAGES = (
    {
        "dir": "bankstown",
        "kind": "github",
        "auto": True,
        "repo": "chadmed/bankstown",
        "tag_prefix": "",
        "marker": "chadmed/bankstown",
        "url": "https://github.com/chadmed/bankstown/archive/refs/tags/{ver}.tar.gz",
    },
    {
        "dir": "bootmac",
        "kind": "gitlab",
        "auto": False,
        "project": "postmarketOS/bootmac",
        "tag_prefix": "v",
        "marker": "postmarketOS/bootmac",
        "url": "https://gitlab.postmarketos.org/postmarketOS/bootmac/-/archive/v{ver}/bootmac-v{ver}.tar.gz",
    },
    {
        "dir": "swclock-offset",
        "kind": "gitlab",
        "auto": False,
        "project": "postmarketOS/swclock-offset",
        "tag_prefix": "",
        "marker": "postmarketOS/swclock-offset",
        "url": "https://gitlab.postmarketos.org/postmarketOS/swclock-offset/-/archive/{ver}/swclock-offset-{ver}.tar.gz",
    },
    {
        "dir": "proton-ge-dxvk2",
        "kind": "github",
        "auto": False,
        "repo": "GloriousEggroll/proton-ge-custom",
        "tag_prefix": "",
        "tag_regex": r"^GE-Proton\d+-\d+$",
        "version_var": "_srctag",
        "marker": "GloriousEggroll/proton-ge-custom",
        "url": "https://github.com/GloriousEggroll/proton-ge-custom/releases/download/{tag}/{tag}-aarch64.tar.gz",
    },
    {
        "dir": "proton-cachyos",
        "kind": "github",
        "auto": True,
        "repo": "CachyOS/proton-cachyos",
        "tag_prefix": "cachyos-",
        "tag_regex": r"^cachyos-\d+\.\d+-\d+-slr$",
        "version_var": "_tag",
        "marker": "CachyOS/proton-cachyos",
        "url": "https://github.com/CachyOS/proton-cachyos/releases/download/{tag}/proton-cachyos-{raw}-arm64.tar.xz",
    },
    {
        "dir": "mesa",
        "kind": "freedesktop",
        "auto": True,
        "project": "mesa/mesa",
        "tag_prefix": "mesa-",
        "marker": "archive.mesa3d.org",
        "source_var": "_srcver",
        "url": "https://archive.mesa3d.org/mesa-{ver}.tar.xz",
    },
    {
        "dir": "mangohud",
        "kind": "github",
        "auto": True,
        "git": True,
        "repo": "flightlessmango/MangoHud",
        "tag_prefix": "v",
        "marker": "flightlessmango/MangoHud",
        "url": "",
    },
)
MANUAL = {
    "fex-emu": "git commit pin",
    "fex-rootfs": "dated rootfs image",
    "gamescope": "Rocknix fork commit",
    "turnip": "Mesa devel commit",
}
STABLE = re.compile(r"^\d+(\.\d+)+$")
TAG_SAFE = re.compile(r"^[0-9A-Za-z._+-]+$")


def log(message):
    print(message, flush=True)


def request(url):
    headers = {"User-Agent": USER_AGENT}
    if url.startswith("https://api.github.com/"):
        token = os.environ.get("GITHUB_TOKEN")
        if token:
            headers["Authorization"] = f"Bearer {token}"
            headers["Accept"] = "application/vnd.github+json"
    elif url.startswith(
        ("https://gitlab.postmarketos.org/", "https://gitlab.nura.eco/")
    ):
        token = os.environ.get("NURA_GITLAB_TOKEN") or os.environ.get("GITLAB_TOKEN")
        if token:
            headers["PRIVATE-TOKEN"] = token
    return urllib.request.Request(url, headers=headers)


def retry_delay(error, attempt):
    retry_after = error.headers.get("Retry-After") if error.headers else None
    if retry_after and retry_after.isdigit():
        return min(int(retry_after), RETRY_AFTER_CAP)
    return random.uniform(1, min(BACKOFF_CAP, 2**attempt))


def fetch(url, timeout=60):
    for attempt in range(1, MAX_ATTEMPTS + 1):
        try:
            with urllib.request.urlopen(request(url), timeout=timeout) as response:
                return response.read()
        except urllib.error.HTTPError as error:
            rate_limited = (
                error.code == 403 and error.headers.get("X-RateLimit-Remaining") == "0"
            )
            if not (rate_limited or error.code == 429 or 500 <= error.code < 600):
                raise
            if attempt == MAX_ATTEMPTS:
                raise
            delay = retry_delay(error, attempt)
            log(f"warning: {url}: HTTP {error.code}, retrying in {delay:.1f}s")
            time.sleep(delay)
        except (urllib.error.URLError, TimeoutError, ConnectionError) as error:
            if attempt == MAX_ATTEMPTS:
                raise
            delay = random.uniform(1, min(BACKOFF_CAP, 2**attempt))
            log(f"warning: {url}: {error}, retrying in {delay:.1f}s")
            time.sleep(delay)
    raise RuntimeError(f"unreachable retry loop for {url}")


def api_tags(base):
    page = 1
    while True:
        chunk = json.loads(fetch(f"{base}?per_page=100&page={page}"))
        for item in chunk:
            yield item["name"]
        if len(chunk) < 100:
            return
        page += 1


def version_key(version):
    return tuple(int(part) for part in re.findall(r"\d+", version))


def latest_tag(package):
    if package["kind"] == "github":
        base = f"https://api.github.com/repos/{package['repo']}/tags"
    elif package["kind"] == "freedesktop":
        project = package["project"].replace("/", "%2F")
        base = (
            f"https://gitlab.freedesktop.org/api/v4/projects/{project}/repository/tags"
        )
    else:
        project = package["project"].replace("/", "%2F")
        project_id = json.loads(
            fetch(f"https://gitlab.nura.eco/api/v4/projects/{project}")
        )["id"]
        base = f"https://gitlab.nura.eco/api/v4/projects/{project_id}/repository/tags"

    tags = list(api_tags(base))
    pattern = package.get("tag_regex")
    if pattern:
        matching = [
            tag for tag in tags if re.fullmatch(pattern, tag) and TAG_SAFE.match(tag)
        ]
        if not matching:
            raise ValueError(f"{package['dir']}: no stable tags found")
        return max(matching, key=version_key)

    prefix = package["tag_prefix"]
    versions = [tag[len(prefix) :] for tag in tags if tag.startswith(prefix)]
    stable = [
        version
        for version in versions
        if STABLE.match(version) and TAG_SAFE.match(version)
    ]
    if not stable:
        raise ValueError(f"{package['dir']}: no stable tags found")
    return max(stable, key=version_key)


def tarball_sha512(url):
    for attempt in range(1, MAX_ATTEMPTS + 1):
        digest = hashlib.sha512()
        try:
            with urllib.request.urlopen(request(url), timeout=180) as response:
                for chunk in iter(lambda: response.read(1 << 20), b""):
                    digest.update(chunk)
            return digest.hexdigest()
        except urllib.error.HTTPError as error:
            rate_limited = (
                error.code == 403 and error.headers.get("X-RateLimit-Remaining") == "0"
            )
            if not (rate_limited or error.code == 429 or 500 <= error.code < 600):
                raise
            if attempt == MAX_ATTEMPTS:
                raise
            delay = retry_delay(error, attempt)
            log(f"warning: {url}: HTTP {error.code}, retrying in {delay:.1f}s")
            time.sleep(delay)
        except (urllib.error.URLError, TimeoutError, ConnectionError) as error:
            if attempt == MAX_ATTEMPTS:
                raise
            delay = random.uniform(1, min(BACKOFF_CAP, 2**attempt))
            log(f"warning: {url}: {error}, retrying in {delay:.1f}s")
            time.sleep(delay)
    raise RuntimeError(f"unreachable retry loop for {url}")


def field(text, key):
    match = re.search(rf"^{key}\s*=\s*(.+)$", text, re.MULTILINE)
    return match.group(1).strip().strip("'\"") if match else ""


def rewrite(text, version, checksum=None, version_var="pkgver"):
    if version_var == "pkgver":
        text = re.sub(
            r"^pkgver\s*=.*$", f"pkgver={version}", text, count=1, flags=re.MULTILINE
        )
    else:
        text = re.sub(
            rf"^{re.escape(version_var)}\s*=.*$",
            f"{version_var}={version}",
            text,
            count=1,
            flags=re.MULTILINE,
        )
    text = re.sub(r"^pkgrel\s*=.*$", "pkgrel=1", text, count=1, flags=re.MULTILINE)
    if checksum is None:
        return text
    text, replacements = re.subn(
        r"(sha512sums=\(\s*['\"])[0-9a-f]{128}", rf"\g<1>{checksum}", text, count=1
    )
    if replacements != 1:
        raise ValueError("could not find the first sha512sums entry")
    return text


def write_atomic(path, text):
    temporary = f"{path}.tmp.{os.getpid()}"
    try:
        with open(temporary, "w") as handle:
            handle.write(text)
        syntax = subprocess.run(
            ["bash", "-n", temporary], capture_output=True, text=True
        )
        if syntax.returncode != 0:
            raise ValueError(
                f"syntax error in the rewritten PKGBUILD: {syntax.stderr.strip()}"
            )
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def first_source(text):
    match = re.search(r"^source=\(\s*['\"]([^'\"]+)", text, re.MULTILINE)
    return match.group(1) if match else ""


def update(package, root, dry_run):
    path = os.path.join(root, package["dir"], "PKGBUILD")
    if not os.path.isfile(path):
        log(f"{package['dir']}: not in the tree, skipping")
        return False
    with open(path) as handle:
        text = handle.read()
    if package["marker"] not in text:
        raise ValueError(f"marker {package['marker']!r} not in {path}")

    version_var = package.get("version_var", "pkgver")
    current = field(text, version_var)
    if not current:
        raise ValueError(f"no {version_var} in the PKGBUILD")
    source = first_source(text)
    source_var = package.get("source_var", version_var)
    if source_var != version_var:
        source_version = field(text, source_var)
        if source_version not in ("$pkgver", "${pkgver}"):
            log(
                f"{package['dir']}: {source_var}={source_version} (RC or pinned), manual update"
            )
            return False
    version_ref = re.search(rf"\$(?:\{{?{re.escape(source_var)}\}}?)", source)
    url_ref = re.search(r"\$url", source)
    git_source = package.get("git", False)
    valid_source = (
        "git+" in source and version_ref
        if git_source
        else "tar." in source and (version_ref or url_ref)
    )
    if not valid_source:
        raise ValueError(f"first source does not track the version: {source!r}")

    latest = latest_tag(package)
    if version_key(latest) <= version_key(current):
        log(f"{package['dir']}: up to date ({current})")
        return False

    if dry_run:
        log(f"{package['dir']}: would update {current} -> {latest}")
        return True

    if package.get("git"):
        new_text = rewrite(text, latest, version_var=version_var)
        if field(new_text, version_var) != latest:
            raise ValueError(f"{version_var} was not rewritten")
        log(f"{package['dir']}: {current} -> {latest} (git source)")
        write_atomic(path, new_text)
        return True

    raw = latest
    prefix = package.get("tag_prefix", "")
    if prefix and latest.startswith(prefix):
        raw = latest[len(prefix) :]
    checksum = tarball_sha512(package["url"].format(ver=latest, tag=latest, raw=raw))
    new_text = rewrite(text, latest, checksum, version_var)
    if field(new_text, version_var) != latest:
        raise ValueError(f"{version_var} was not rewritten")
    if not re.search(r"sha512sums=\(\s*['\"]" + checksum, new_text):
        raise ValueError("new checksum is not the first sha512sums entry")

    log(f"{package['dir']}: {current} -> {latest} ({checksum[:12]})")
    write_atomic(path, new_text)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument(
        "--all", action="store_true", help="also check packages marked manual"
    )
    parser.add_argument(
        "packages", nargs="*", help="package dirs to check (default: all auto)"
    )
    args = parser.parse_args()

    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    requested = set(args.packages)
    selected = [
        package
        for package in PACKAGES
        if (not requested or package["dir"] in requested)
        and (package["auto"] or args.all or package["dir"] in requested)
    ]
    manual = [package["dir"] for package in PACKAGES if not package["auto"]]
    if manual and not requested and not args.all:
        log(f"manual (not auto-updated): {', '.join(manual)}")
    if not requested and not args.all:
        log(
            "manual (no updater): "
            + ", ".join(f"{name} ({why})" for name, why in MANUAL.items())
        )

    failures = []
    for package in selected:
        try:
            update(package, root, args.dry_run)
        except Exception as error:
            failures.append(package["dir"])
            print(f"error: {package['dir']}: {error}", file=sys.stderr, flush=True)

    if failures:
        print(
            f"failed: {', '.join(failures)}; successful updates were kept",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
