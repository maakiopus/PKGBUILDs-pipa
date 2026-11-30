#!/usr/bin/env python3
"""List package names from PKGBUILDs deleted anywhere in the repo history.

Used by CI to purge published artifacts whose source package was removed, even
when the removal happened in an earlier push. A PKGBUILD that exists again in
HEAD is ignored, so re-added packages are never purged.
"""

import re
import subprocess
import sys
from pathlib import Path


def git(repo: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ("git", "-C", str(repo), *args),
        check=check,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )


def package_names(pkgbuild: str) -> set[str]:
    names: set[str] = set()
    array = re.search(r"^pkgname=\(([^)]*)\)", pkgbuild, re.MULTILINE | re.DOTALL)
    if array:
        raw = array.group(1)
    else:
        scalar = re.search(r"^pkgname=(.+)$", pkgbuild, re.MULTILINE)
        raw = scalar.group(1) if scalar else ""
    for token in re.findall(r"[^\s#'\"]+", raw):
        if token and not token.startswith("$"):
            names.add(token)
    return names


def main() -> int:
    repo = Path(sys.argv[1] if len(sys.argv) > 1 else ".")
    listed = git(repo, "log", "--diff-filter=D", "--name-only", "--format=", "--", "*/PKGBUILD")
    paths = dict.fromkeys(line for line in listed.stdout.splitlines() if line.endswith("/PKGBUILD"))

    names: set[str] = set()
    for path in paths:
        if git(repo, "cat-file", "-e", f"HEAD:{path}", check=False).returncode == 0:
            continue  # re-added since deletion
        commits = git(repo, "log", "--diff-filter=D", "--format=%H", "--", path).stdout.splitlines()
        for commit in commits:
            old = git(repo, "show", f"{commit}^:{path}", check=False)
            if old.returncode == 0:
                names.update(package_names(old.stdout))
                break

    for name in sorted(names):
        print(name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
